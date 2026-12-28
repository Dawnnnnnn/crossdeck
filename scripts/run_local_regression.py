#!/usr/bin/env python3
"""
CrossDeck full-dimension local parallel regression gate (Dimensions A-F).

Covers all 6 regression dimensions with ccache acceleration, isolated build/run
directories (zero repository pollution, no leftover logs/), and per-dimension
summary reporting.

Usage:
  python3 -B scripts/run_local_regression.py
  python3 -B scripts/run_local_regression.py --suite p2p,qos --jobs 8
  python3 -B scripts/run_local_regression.py --asan --suite security
  python3 -B scripts/run_local_regression.py --fast
  python3 -B scripts/run_local_regression.py --list
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass, field
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from typing import Callable, Dict, Iterable, List, Optional, Sequence, Set, Tuple

REPO_ROOT = Path(__file__).resolve().parents[1]
MINIRTC_DIR = REPO_ROOT / "deps" / "submodules" / "minirtc"
DESKTOP_DIR = REPO_ROOT / "apps" / "desktop"
CLI_DIR = REPO_ROOT / "apps" / "cli"
ANDROID_DIR = REPO_ROOT / "apps" / "android"
WIRE_DIR = REPO_ROOT / "libs" / "wire"
CONTROLLER_DIR = REPO_ROOT / "libs" / "controller"

SUITE_ORDER = ("p2p", "qos", "video", "security", "android", "static")
SUITE_LABELS = {
    "p2p": "A. P2P / NAT / Connectivity",
    "qos": "B. Low-Latency / QoS / Bitrate / FileTransfer",
    "video": "C. Video / Render / Capture / Audio",
    "security": "D. Launch / Security / Auth / Wire / MCP / Py",
    "android": "E. Android Native / JNI / Guards / Pure-JVM",
    "static": "F. Static / Slint UI / Packaging Guards",
}
SUITE_ALIASES = {
    "a": "p2p",
    "b": "qos",
    "c": "video",
    "d": "security",
    "e": "android",
    "f": "static",
}

SOTA_WAVE3_SHIM_SOURCE = r"""
#include "hdr_mode_policy.h"
#include "log.h"
#include "minirtc.h"
#include "vaapi_dynamic_loader.h"

extern "C" int MiniRtcSetLogDirectory(const char* log_directory) {
  if (!log_directory || !*log_directory) {
    return -1;
  }
  try {
    minirtc::InitLogger(log_directory);
    return 0;
  } catch (...) {
    return -1;
  }
}

extern "C" int MiniRtcQueryVideoCapabilities(MiniRtcVideoCapabilities* caps) {
  if (!caps || caps->struct_size < minirtc::kLegacyVideoCapabilitiesStructSize) {
    return -1;
  }
  try {
    minirtc::ProbedVideoCapabilities probed{};
    auto& loader = minirtc::VaapiDynamicLoader::Instance();
    if (loader.Available()) {
      const auto& info = loader.ProbeInfo();
      probed.hevc_hw_encode = info.h265_encode;
      probed.hevc_hw_decode = info.h265_decode;
      probed.hevc_10bit_hw_encode = info.h265_10bit_encode;
      probed.hevc_10bit_hw_decode = info.h265_10bit_decode;
      probed.av1_10bit_hw_encode = info.av1_10bit_encode;
      probed.av1_10bit_hw_decode = info.av1_10bit_decode;
    }
    return minirtc::PopulateVideoCapabilities(caps, probed);
  } catch (...) {
    return -1;
  }
}
"""


@dataclass
class CaseResult:
    name: str
    suite: str
    status: str  # "PASS", "FAIL", "SKIP"
    duration: float
    detail: str = ""
    output: str = ""


@dataclass
class TestCase:
    name: str
    suite: str
    description: str
    runner: Callable[["BuildContext"], CaseResult]
    also_in: Tuple[str, ...] = ()
    heavy: bool = False
    serial_run: bool = False
    precompile: Optional[Callable[["BuildContext"], Tuple[bool, str]]] = None


class BuildContext:
    def __init__(
        self,
        jobs: int,
        asan: bool,
        verbose: bool,
        allow_missing_libnice: bool,
        allow_missing_mcp: bool,
    ) -> None:
        self.jobs = max(1, jobs)
        self.asan = asan
        self.verbose = verbose
        self.allow_missing_libnice = allow_missing_libnice
        self.allow_missing_mcp = allow_missing_mcp

        self.cxx = os.environ.get("CXX", "g++")
        self.ccache = shutil.which("ccache")
        self.nice_prefix = Path(
            os.environ.get(
                "CROSSDESK_NICE_PREFIX",
                str(Path.home() / ".cache" / "crossdesk-ci" / "nice-install"),
            )
        )

        repo_hash = hashlib.sha1(str(REPO_ROOT).encode("utf-8")).hexdigest()[:8]
        profile = "asan" if asan else "default"
        self.build_root = Path("/tmp/crossdesk-local-regression") / f"{repo_hash}-{profile}"
        self.obj_dir = self.build_root / "obj"
        self.lib_dir = self.build_root / "lib"
        self.bin_dir = self.build_root / "bin"
        self.gen_dir = self.build_root / "gen"
        self.run_root = self.build_root / "run"
        for d in (self.obj_dir, self.lib_dir, self.bin_dir, self.gen_dir, self.run_root):
            d.mkdir(parents=True, exist_ok=True)

        self._lock = threading.Lock()
        self._p2p_run_lock = threading.Lock()
        self._built_libs: Dict[str, Tuple[bool, str]] = {}
        self._pkg_cache: Dict[Tuple[str, ...], Tuple[List[str], List[str]]] = {}
        self._has_hpke: Optional[bool] = None
        self._minirtc_inc_dirs: Optional[List[str]] = None

    def cxx_cmd(self) -> List[str]:
        return [self.ccache, self.cxx] if self.ccache else [self.cxx]

    def san_compile_flags(self) -> List[str]:
        if not self.asan:
            return []
        return ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g"]

    def san_link_flags(self) -> List[str]:
        if not self.asan:
            return []
        return ["-fsanitize=address,undefined"]

    def runtime_env(self) -> Dict[str, str]:
        env = os.environ.copy()
        if self.asan:
            env.setdefault("ASAN_OPTIONS", "detect_leaks=0:halt_on_error=1")
            env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1:halt_on_error=1")
        return env

    def minirtc_all_inc_dirs(self) -> List[str]:
        with self._lock:
            if self._minirtc_inc_dirs is None:
                src_root = MINIRTC_DIR / "src"
                dirs = [str(src_root)]
                for p in sorted(src_root.rglob("*")):
                    if p.is_dir():
                        dirs.append(str(p))
                self._minirtc_inc_dirs = dirs
            return list(self._minirtc_inc_dirs)

    def pkg_config(self, packages: Sequence[str], extra_pc_dir: Optional[Path] = None) -> Tuple[List[str], List[str]]:
        key = (str(extra_pc_dir or ""), *packages)
        with self._lock:
            if key in self._pkg_cache:
                return self._pkg_cache[key]
        env = os.environ.copy()
        if extra_pc_dir and extra_pc_dir.is_dir():
            prev = env.get("PKG_CONFIG_PATH", "")
            env["PKG_CONFIG_PATH"] = f"{extra_pc_dir}:{prev}" if prev else str(extra_pc_dir)
        cflags = subprocess.check_output(
            ["pkg-config", "--cflags", *packages], env=env, text=True
        ).split()
        libs = subprocess.check_output(
            ["pkg-config", "--libs", *packages], env=env, text=True
        ).split()
        with self._lock:
            self._pkg_cache[key] = (cflags, libs)
        return cflags, libs

    def has_openssl_hpke(self) -> bool:
        with self._lock:
            if self._has_hpke is not None:
                return self._has_hpke
        probe = subprocess.run(
            [self.cxx, "-x", "c++", "-E", "-"],
            input="#if __has_include(<openssl/hpke.h>)\nOK\n#else\n#error no hpke\n#endif\n",
            text=True,
            capture_output=True,
        )
        ok = probe.returncode == 0
        with self._lock:
            self._has_hpke = ok
        return ok

    def compile_object(
        self, src: Path, obj: Path, flags: Sequence[str]
    ) -> Tuple[bool, str]:
        obj.parent.mkdir(parents=True, exist_ok=True)
        cmd = [*self.cxx_cmd(), *flags, *self.san_compile_flags(), "-c", str(src), "-o", str(obj)]
        proc = subprocess.run(cmd, capture_output=True, text=True)
        if proc.returncode != 0:
            return False, f"compile failed: {src}\n{proc.stdout}\n{proc.stderr}".strip()
        return True, ""

    def ensure_static_lib(
        self,
        lib_name: str,
        sources: Sequence[Path],
        flags: Sequence[str],
    ) -> Tuple[bool, Path, str]:
        archive = self.lib_dir / f"lib{lib_name}.a"
        with self._lock:
            cached = self._built_libs.get(lib_name)
        if cached is not None:
            return cached[0], archive, cached[1]

        obj_subdir = self.obj_dir / lib_name
        obj_subdir.mkdir(parents=True, exist_ok=True)
        objs: List[Path] = []
        work: List[Tuple[Path, Path]] = []
        for idx, src in enumerate(sources):
            stem = hashlib.sha1(str(src).encode("utf-8")).hexdigest()[:8]
            obj = obj_subdir / f"{idx:02d}_{src.stem}_{stem}.o"
            objs.append(obj)
            work.append((src, obj))

        errors: List[str] = []
        with ThreadPoolExecutor(max_workers=self.jobs) as pool:
            futs = [pool.submit(self.compile_object, s, o, flags) for s, o in work]
            for f in as_completed(futs):
                ok, err = f.result()
                if not ok:
                    errors.append(err)

        if errors:
            msg = "\n".join(errors)
            with self._lock:
                self._built_libs[lib_name] = (False, msg)
            return False, archive, msg

        if archive.exists():
            archive.unlink()
        ar_proc = subprocess.run(
            ["ar", "rcs", str(archive), *(str(o) for o in objs)],
            capture_output=True,
            text=True,
        )
        if ar_proc.returncode != 0:
            msg = f"ar failed for {lib_name}:\n{ar_proc.stdout}\n{ar_proc.stderr}".strip()
            with self._lock:
                self._built_libs[lib_name] = (False, msg)
            return False, archive, msg

        with self._lock:
            self._built_libs[lib_name] = (True, "")
        return True, archive, ""

    def build_and_run_cpp(
        self,
        name: str,
        suite: str,
        sources: Sequence[Path],
        cflags: Sequence[str],
        ldflags: Sequence[str] = (),
        run_in_repo_root: bool = False,
        timeout: int = 90,
        args: Sequence[str] = (),
        serial_run: bool = False,
    ) -> CaseResult:
        t0 = time.monotonic()
        exe = self.bin_dir / name
        # Always compile each translation unit with `-c` so ccache achieves 100% hit rate
        # (ccache skips direct multi-source compile+link invocations).
        obj_subdir = self.obj_dir / f"case_{name}"
        obj_subdir.mkdir(parents=True, exist_ok=True)
        objs: List[Path] = []
        for idx, src in enumerate(sources):
            stem = hashlib.sha1(str(src).encode("utf-8")).hexdigest()[:8]
            obj = obj_subdir / f"{idx:02d}_{src.stem}_{stem}.o"
            ok, err = self.compile_object(src, obj, cflags)
            if not ok:
                elapsed = time.monotonic() - t0
                return CaseResult(name, suite, "FAIL", elapsed, "compile failed", err)
            objs.append(obj)

        link_cmd = [
            self.cxx,
            *(str(o) for o in objs),
            *ldflags,
            *self.san_link_flags(),
            "-o",
            str(exe),
        ]
        link = subprocess.run(link_cmd, capture_output=True, text=True)
        if link.returncode != 0:
            elapsed = time.monotonic() - t0
            out = "\n".join(x for x in (link.stdout.strip(), link.stderr.strip()) if x)
            return CaseResult(name, suite, "FAIL", elapsed, "link failed", out)

        run_dir: Optional[Path] = None
        try:
            if run_in_repo_root:
                cwd = REPO_ROOT
            else:
                run_dir = Path(tempfile.mkdtemp(prefix=f"{name}-", dir=str(self.run_root)))
                cwd = run_dir
            if serial_run:
                with self._p2p_run_lock:
                    proc = subprocess.run(
                        [str(exe), *args],
                        cwd=str(cwd),
                        env=self.runtime_env(),
                        capture_output=True,
                        text=True,
                        timeout=timeout,
                    )
            else:
                proc = subprocess.run(
                    [str(exe), *args],
                    cwd=str(cwd),
                    env=self.runtime_env(),
                    capture_output=True,
                    text=True,
                    timeout=timeout,
                )
            elapsed = time.monotonic() - t0
            out = "\n".join(x for x in (proc.stdout.strip(), proc.stderr.strip()) if x)
            if proc.returncode != 0:
                return CaseResult(name, suite, "FAIL", elapsed, f"exit {proc.returncode}", out)
            return CaseResult(name, suite, "PASS", elapsed, "", out)
        except subprocess.TimeoutExpired as exc:
            elapsed = time.monotonic() - t0
            out = ((exc.stdout or "") + "\n" + (exc.stderr or "")).strip()
            return CaseResult(name, suite, "FAIL", elapsed, f"timeout ({timeout}s)", out)
        finally:
            if run_dir and run_dir.exists():
                shutil.rmtree(run_dir, ignore_errors=True)

    # ---- Shared static archives ----

    def p2p_common_flags(self) -> Tuple[List[str], List[str]]:
        cflags, libs = self.pkg_config(
            ("glib-2.0", "gio-2.0", "gobject-2.0", "openssl"),
            extra_pc_dir=self.nice_prefix / "lib" / "pkgconfig",
        )
        flags = [
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Wno-unused-parameter",
            "-Wno-unused-variable",
            "-DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_WARN",
            "-DSPDLOG_FMT_EXTERNAL",
            "-DASIO_STANDALONE",
            f"-I{self.nice_prefix / 'include'}",
            f"-I{MINIRTC_DIR / 'src' / 'api'}",
            f"-I{MINIRTC_DIR / 'src' / 'common'}",
            f"-I{MINIRTC_DIR / 'src' / 'log'}",
            f"-I{MINIRTC_DIR / 'src' / 'ice'}",
            f"-I{MINIRTC_DIR / 'src' / 'statistics'}",
            f"-I{MINIRTC_DIR / 'src' / 'transport'}",
            f"-I{MINIRTC_DIR / 'src' / 'ws'}",
            *cflags,
        ]
        return flags, libs

    def ensure_ice_p2p_lib(self) -> Tuple[bool, Path, str]:
        flags, _ = self.p2p_common_flags()
        core_sources = [
            MINIRTC_DIR / "src/ice/ice_agent.cpp",
            MINIRTC_DIR / "src/ice/ice_path_cache.cpp",
            MINIRTC_DIR / "src/ice/path_intelligence.cpp",
            MINIRTC_DIR / "src/ice/port_mapping.cpp",
            MINIRTC_DIR / "src/ice/punch_budget.cpp",
            MINIRTC_DIR / "src/ice/punch_config.cpp",
            MINIRTC_DIR / "src/ice/punch_coordinator.cpp",
            MINIRTC_DIR / "src/ice/punch_firewall.cpp",
            MINIRTC_DIR / "src/ice/punch_protocol.cpp",
            MINIRTC_DIR / "src/ice/punch_runtime.cpp",
            MINIRTC_DIR / "src/ice/punch_scheduler.cpp",
            MINIRTC_DIR / "src/ice/stun_fallback.cpp",
            MINIRTC_DIR / "src/ice/stun_probe.cpp",
            MINIRTC_DIR / "src/ice/tcp_punch.cpp",
            MINIRTC_DIR / "src/statistics/io_statistics.cpp",
            MINIRTC_DIR / "src/transport/route_quality_monitor.cpp",
            MINIRTC_DIR / "src/log/log.cpp",
            MINIRTC_DIR / "src/common/common.cpp",
        ]
        return self.ensure_static_lib("ice_p2p", core_sources, flags)

    def qos_common_flags(self) -> List[str]:
        inc_flags = [f"-I{d}" for d in self.minirtc_all_inc_dirs()]
        return [
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Wno-unused-parameter",
            "-Wno-unused-variable",
            "-Wno-unused-but-set-variable",
            "-Wno-reorder",
            "-Wno-unused-function",
            "-DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO",
            "-DSPDLOG_FMT_EXTERNAL",
            *inc_flags,
        ]

    def ensure_qos_lib(self) -> Tuple[bool, Path, str]:
        flags = self.qos_common_flags()
        qos_sources = [
            MINIRTC_DIR / "src/qos/acknowledged_bitrate_estimator.cc",
            MINIRTC_DIR / "src/qos/acknowledged_bitrate_estimator_interface.cc",
            MINIRTC_DIR / "src/qos/aimd_rate_control.cc",
            MINIRTC_DIR / "src/qos/alr_detector.cc",
            MINIRTC_DIR / "src/qos/bitrate_estimator.cc",
            MINIRTC_DIR / "src/qos/bitrate_prober.cc",
            MINIRTC_DIR / "src/qos/bwe_defines.cc",
            MINIRTC_DIR / "src/qos/congestion_control.cpp",
            MINIRTC_DIR / "src/qos/congestion_control_feedback_generator.cc",
            MINIRTC_DIR / "src/qos/congestion_control_feedback_tracker.cc",
            MINIRTC_DIR / "src/qos/delay_based_bwe.cc",
            MINIRTC_DIR / "src/qos/histogram.cc",
            MINIRTC_DIR / "src/qos/inter_arrival_delta.cc",
            MINIRTC_DIR / "src/qos/interval_budget.cc",
            MINIRTC_DIR / "src/qos/link_capacity_estimator.cc",
            MINIRTC_DIR / "src/qos/loss_based_bwe_v2.cc",
            MINIRTC_DIR / "src/qos/nack_requester.cc",
            MINIRTC_DIR / "src/qos/pacing_controller.cc",
            MINIRTC_DIR / "src/qos/packet_loss_tracker.cc",
            MINIRTC_DIR / "src/qos/prioritized_packet_queue.cc",
            MINIRTC_DIR / "src/qos/probe_bitrate_estimator.cc",
            MINIRTC_DIR / "src/qos/probe_controller.cc",
            MINIRTC_DIR / "src/qos/robust_throughput_estimator.cc",
            MINIRTC_DIR / "src/qos/rtp_rtcp_defines.cc",
            MINIRTC_DIR / "src/qos/send_side_bandwidth_estimation.cc",
            MINIRTC_DIR / "src/qos/trendline_estimator.cc",
            MINIRTC_DIR / "src/common/api/transport/network_types.cc",
            MINIRTC_DIR / "src/common/api/units/data_rate.cc",
            MINIRTC_DIR / "src/common/api/units/data_size.cc",
            MINIRTC_DIR / "src/common/api/units/frequency.cc",
            MINIRTC_DIR / "src/common/api/units/time_delta.cc",
            MINIRTC_DIR / "src/common/api/units/timestamp.cc",
            MINIRTC_DIR / "src/common/rtc_base/numerics/exp_filter.cc",
            MINIRTC_DIR / "src/common/rtc_base/numerics/event_based_exponential_moving_average.cc",
            MINIRTC_DIR / "src/common/rtc_base/bitrate_tracker.cc",
            MINIRTC_DIR / "src/common/rtc_base/rate_statistics.cc",
            MINIRTC_DIR / "src/log/log.cpp",
        ]
        return self.ensure_static_lib("minirtc_qos", qos_sources, flags)

    def ensure_wire_lib(self) -> Tuple[bool, Path, str]:
        wire_sources = [
            WIRE_DIR / "src/app_version.cpp",
            WIRE_DIR / "src/file_transfer.cpp",
            WIRE_DIR / "src/port_forward_protocol.cpp",
            WIRE_DIR / "src/remote_action.cpp",
            WIRE_DIR / "src/remote_app_protocol.cpp",
        ]
        flags = [
            "-std=c++17",
            "-O2",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src' / 'api'}",
        ]
        return self.ensure_static_lib("crossdesk_wire", wire_sources, flags)


# =============================================================================
# Dimension A: P2P / NAT / Connectivity
# =============================================================================

P2P_SUITES = (
    "libnice_top1_test",
    "libnice_resilience_test",
    "stun_probe_test",
    "tcp_punch_test",
    "punch_v2_engine_test",
    "udp_punch_fallback_test",
    "p2p_e2e_simulation_test",
    "p2p_full_stack_e2e_test",
    "p2p_infra_test",
    "path_intelligence_test",
    "route_quality_monitor_test",
)


def make_p2p_precompiler(test_name: str) -> Callable[[BuildContext], Tuple[bool, str]]:
    def _compile(ctx: BuildContext) -> Tuple[bool, str]:
        libnice_a = ctx.nice_prefix / "lib" / "libnice.a"
        if not libnice_a.is_file():
            return True, ""
        ok, ice_lib, err = ctx.ensure_ice_p2p_lib()
        if not ok:
            return False, err
        cflags, pkg_libs = ctx.p2p_common_flags()
        src = MINIRTC_DIR / "tests" / f"{test_name}.cpp"
        obj = ctx.obj_dir / "p2p_tests" / f"{test_name}.o"
        ok_obj, err_obj = ctx.compile_object(src, obj, cflags)
        if not ok_obj:
            return False, err_obj
        exe = ctx.bin_dir / test_name
        link_cmd = [
            ctx.cxx,
            str(obj),
            str(ice_lib),
            str(libnice_a),
            *pkg_libs,
            "-lspdlog",
            "-lfmt",
            "-lpthread",
            *ctx.san_link_flags(),
            "-o",
            str(exe),
        ]
        link = subprocess.run(link_cmd, capture_output=True, text=True)
        if link.returncode != 0:
            out = "\n".join(x for x in (link.stdout.strip(), link.stderr.strip()) if x)
            return False, out
        return True, ""

    return _compile


def make_p2p_runner(test_name: str) -> Callable[[BuildContext], CaseResult]:
    def _run(ctx: BuildContext) -> CaseResult:
        t0 = time.monotonic()
        libnice_a = ctx.nice_prefix / "lib" / "libnice.a"
        if not libnice_a.is_file():
            msg = (
                f"Missing patched static libnice at {libnice_a}. "
                "Restore CI libnice cache or set CROSSDESK_NICE_PREFIX."
            )
            status = "SKIP" if ctx.allow_missing_libnice else "FAIL"
            return CaseResult(test_name, "p2p", status, time.monotonic() - t0, msg)
        exe = ctx.bin_dir / test_name
        if not exe.is_file():
            ok, err = make_p2p_precompiler(test_name)(ctx)
            if not ok:
                return CaseResult(test_name, "p2p", "FAIL", time.monotonic() - t0, "compile/link failed", err)
        run_dir = Path(tempfile.mkdtemp(prefix=f"{test_name}-", dir=str(ctx.run_root)))
        try:
            proc = subprocess.run(
                [str(exe)],
                cwd=str(run_dir),
                env=ctx.runtime_env(),
                capture_output=True,
                text=True,
                timeout=120,
            )
            elapsed = time.monotonic() - t0
            out = "\n".join(x for x in (proc.stdout.strip(), proc.stderr.strip()) if x)
            if proc.returncode != 0:
                return CaseResult(test_name, "p2p", "FAIL", elapsed, f"exit {proc.returncode}", out)
            return CaseResult(test_name, "p2p", "PASS", elapsed, "", out)
        except subprocess.TimeoutExpired as exc:
            elapsed = time.monotonic() - t0
            out = ((exc.stdout or "") + "\n" + (exc.stderr or "")).strip()
            return CaseResult(test_name, "p2p", "FAIL", elapsed, "timeout (120s)", out)
        finally:
            shutil.rmtree(run_dir, ignore_errors=True)

    return _run


def run_turn_policy_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="turn_policy_test",
        suite="p2p",
        sources=[MINIRTC_DIR / "tests/ice/turn_policy_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            f"-I{MINIRTC_DIR / 'src/ice'}",
            f"-I{MINIRTC_DIR / 'src/common'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
    )


# =============================================================================
# Dimension B: Low-Latency / QoS / Bitrate / File Transfer
# =============================================================================


def run_audio_e2e_stereo_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    try:
        opus_cflags, opus_libs = ctx.pkg_config(("opus",))
    except (subprocess.CalledProcessError, FileNotFoundError) as exc:
        return CaseResult(
            "audio_e2e_stereo_test",
            "qos",
            "FAIL",
            time.monotonic() - t0,
            "pkg-config opus unavailable (install libopus-dev)",
            str(exc),
        )
    flags = [
        *ctx.qos_common_flags(),
        *opus_cflags,
        f"-I{WIRE_DIR / 'include'}",
        f"-I{DESKTOP_DIR / 'src'}",
        f"-I{DESKTOP_DIR / 'src/gui'}",
    ]
    sources = [
        MINIRTC_DIR / "tests/audio_e2e_stereo_test.cpp",
        MINIRTC_DIR / "src/media/audio/encode/audio_encoder.cpp",
        MINIRTC_DIR / "src/media/audio/decode/audio_decoder.cpp",
        MINIRTC_DIR / "src/rtp/rtp_packet/rtp_packet.cpp",
        MINIRTC_DIR / "src/frame/video_frame.cpp",
        MINIRTC_DIR / "src/frame/native_nv12_frame.cpp",
        MINIRTC_DIR / "src/log/log.cpp",
    ]
    return ctx.build_and_run_cpp(
        name="audio_e2e_stereo_test",
        suite="qos",
        sources=sources,
        cflags=flags,
        ldflags=[*opus_libs, "-lspdlog", "-lfmt", "-lpthread"],
        timeout=90,
    )


def run_qos_low_latency_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, qos_lib, err = ctx.ensure_qos_lib()
    if not ok:
        return CaseResult("qos_low_latency_test", "qos", "FAIL", time.monotonic() - t0, "libminirtc_qos failed", err)
    return ctx.build_and_run_cpp(
        name="qos_low_latency_test",
        suite="qos",
        sources=[MINIRTC_DIR / "tests/qos_low_latency_test.cpp"],
        cflags=ctx.qos_common_flags(),
        ldflags=[str(qos_lib), "-lspdlog", "-lfmt", "-lpthread"],
    )


def run_lan_low_latency_pacer_test(ctx: BuildContext) -> CaseResult:
    unit_sources = sorted((MINIRTC_DIR / "src/common/api/units").glob("*.cc"))
    return ctx.build_and_run_cpp(
        name="lan_low_latency_pacer_test",
        suite="qos",
        sources=[MINIRTC_DIR / "tests/lan_low_latency_pacer_test.cpp", *unit_sources],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Wno-unused-variable",
            f"-I{MINIRTC_DIR / 'src/common'}",
            f"-I{MINIRTC_DIR / 'src/qos'}",
        ],
    )


def run_amf_low_latency_rate_control_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="amf_low_latency_rate_control_test",
        suite="qos",
        sources=[MINIRTC_DIR / "tests/amf_low_latency_rate_control_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{MINIRTC_DIR / 'src/common'}",
            f"-I{MINIRTC_DIR / 'src/media/video/encode'}",
            f"-I{MINIRTC_DIR / 'src/media/video/encode/amf'}",
            f"-I{MINIRTC_DIR / 'src/transport'}",
        ],
    )


def run_video_latency_jitter_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="video_latency_jitter_test",
        suite="qos",
        sources=[DESKTOP_DIR / "tests/video_latency_jitter_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{DESKTOP_DIR / 'src/gui'}",
        ],
    )


def run_io_statistics_bitrate_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="io_statistics_bitrate_test",
        suite="qos",
        sources=[
            MINIRTC_DIR / "tests/io_statistics_bitrate_test.cpp",
            MINIRTC_DIR / "src/statistics/io_statistics.cpp",
        ],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{MINIRTC_DIR / 'src/statistics'}",
            f"-I{MINIRTC_DIR / 'src/log'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=["-lpthread"],
    )


def run_sota_wave3_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, qos_lib, err = ctx.ensure_qos_lib()
    if not ok:
        return CaseResult("sota_wave3_test", "qos", "FAIL", time.monotonic() - t0, "libminirtc_qos failed", err)
    libnice_a = ctx.nice_prefix / "lib" / "libnice.a"
    if not libnice_a.is_file():
        msg = (
            f"Missing patched static libnice at {libnice_a} (required by sota_wave3_test IceAgent ECN checks)."
        )
        status = "SKIP" if ctx.allow_missing_libnice else "FAIL"
        return CaseResult("sota_wave3_test", "qos", status, time.monotonic() - t0, msg)
    ok_ice, ice_lib, err_ice = ctx.ensure_ice_p2p_lib()
    if not ok_ice:
        return CaseResult("sota_wave3_test", "qos", "FAIL", time.monotonic() - t0, "libice_p2p failed", err_ice)

    shim_path = ctx.gen_dir / "sota_wave3_shim.cpp"
    if not shim_path.exists() or shim_path.read_text(encoding="utf-8") != SOTA_WAVE3_SHIM_SOURCE:
        shim_path.write_text(SOTA_WAVE3_SHIM_SOURCE, encoding="utf-8")

    # Pitfall #1: MUST use SPDLOG_LEVEL_INFO (never WARN) so Test 6 LOG_INFO writes files.
    pkg_cflags, pkg_libs = ctx.pkg_config(
        ("glib-2.0", "gio-2.0", "gobject-2.0", "openssl"),
        extra_pc_dir=ctx.nice_prefix / "lib" / "pkgconfig",
    )
    flags = [
        *ctx.qos_common_flags(),
        *pkg_cflags,
        "-DASIO_STANDALONE",
        "-Wno-sign-compare",
        "-Wno-missing-field-initializers",
        f"-I{ctx.nice_prefix / 'include'}",
    ]
    sources = [
        MINIRTC_DIR / "tests/sota_wave3_test.cpp",
        shim_path,
        MINIRTC_DIR / "src/fec/fec_adaptation_controller.cpp",
        MINIRTC_DIR / "src/fec/fec_encoder.cpp",
        MINIRTC_DIR / "src/fec/fec_decoder.cpp",
        MINIRTC_DIR / "src/fec/rs_small.cpp",
        MINIRTC_DIR / "src/fec/rtp_fec.cpp",
        MINIRTC_DIR / "src/common/clock/system_clock.cpp",
        MINIRTC_DIR / "src/frame/video_frame.cpp",
        MINIRTC_DIR / "src/frame/native_nv12_frame.cpp",
        MINIRTC_DIR / "src/signaling/client_diagnostics.cpp",
    ]
    return ctx.build_and_run_cpp(
        name="sota_wave3_test",
        suite="qos",
        sources=sources,
        cflags=flags,
        # Keep libminirtc_qos.a ahead of libice_p2p.a so log.o comes from the INFO build.
        ldflags=[str(qos_lib), str(ice_lib), str(libnice_a), *pkg_libs, "-lspdlog", "-lfmt", "-ldl", "-lpthread"],
        timeout=120,
    )


def run_file_browser_directory_store_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="file_browser_directory_store_test",
        suite="qos",
        sources=[
            DESKTOP_DIR / "tests/file_browser_directory_store_test.cpp",
            DESKTOP_DIR / "src/common/private_file.cpp",
        ],
        cflags=[
            "-std=c++20",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{CONTROLLER_DIR / 'include'}",
        ],
        ldflags=["-lcrypto", "-lpthread"],
    )


# =============================================================================
# Dimension C: Video / Render / Capture / Audio
# =============================================================================


def run_audio_latency_policy_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="audio_latency_policy_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/audio_latency_policy_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{MINIRTC_DIR / 'src/media/audio/decode'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
    )


def run_color_pipeline_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="color_pipeline_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/color_pipeline_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{MINIRTC_DIR / 'src/shared'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
            f"-I{DESKTOP_DIR / 'src'}",
        ],
        run_in_repo_root=True,
    )


def run_windows_capture_latency_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="windows_capture_latency_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/windows_capture_latency_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src/platform/windows/screen_capturer'}",
            f"-I{DESKTOP_DIR / 'src'}",
        ],
        run_in_repo_root=True,
    )


def run_wgc_window_family_compositor_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="wgc_window_family_compositor_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/wgc_window_family_compositor_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src/screen_capturer'}",
            f"-I{DESKTOP_DIR / 'src/platform/windows/screen_capturer'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        run_in_repo_root=True,
    )


def run_crossdeck_vda_backend_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="crossdeck_vda_backend_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/crossdeck_vda_backend_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/screen_capturer'}",
        ],
        run_in_repo_root=True,
    )


def run_mac_privacy_sck_policy_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="mac_privacy_sck_policy_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/mac_privacy_sck_policy_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
    )


def run_macos_metal_layer_policy_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="macos_metal_layer_policy_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/macos_metal_layer_policy_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
        ],
        run_in_repo_root=True,
    )


def run_mac_remote_app_popup_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="mac_remote_app_popup_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/mac_remote_app_popup_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/screen_capturer'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
    )


def run_video_callback_lifetime_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="video_callback_lifetime_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/video_callback_lifetime_test.cpp"],
        cflags=["-std=c++17", "-O2"],
        run_in_repo_root=True,
    )


def run_cursor_position_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("cursor_position_test", "video", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="cursor_position_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/cursor_position_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{DESKTOP_DIR / 'src/gui/runtime'}",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=[str(wire_lib), "-lpthread"],
    )


def run_relative_mouse_injection_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="relative_mouse_injection_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/relative_mouse_injection_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src/platform/windows/input'}",
            f"-I{DESKTOP_DIR / 'src/platform/windows/input/mouse'}",
            f"-I{DESKTOP_DIR / 'src/platform/common/input'}",
            f"-I{DESKTOP_DIR / 'src'}",
        ],
    )


def run_remote_app_popup_input_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("remote_app_popup_input_test", "video", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="remote_app_popup_input_test",
        suite="video",
        sources=[DESKTOP_DIR / "tests/remote_app_popup_input_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
        ldflags=[str(wire_lib), "-lpthread"],
    )


# =============================================================================
# Dimension D: Launch / Security / Auth / Persistence / Protocol / MCP / Python
# =============================================================================


def run_linux_autostart_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="linux_autostart_test",
        suite="security",
        sources=[
            DESKTOP_DIR / "tests/linux_autostart_test.cpp",
            DESKTOP_DIR / "src/platform/linux/autostart.cpp",
            DESKTOP_DIR / "src/log/rd_log.cpp",
        ],
        cflags=[
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO",
            "-DSPDLOG_FMT_EXTERNAL",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{DESKTOP_DIR / 'src/log'}",
        ],
        ldflags=["-lspdlog", "-lfmt", "-lpthread"],
        timeout=60,
    )


def run_desktop_security_hardening_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("desktop_security_hardening_test", "security", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    # desktop_security_hardening_test.cpp provides lightweight stubs for autostart,
    # proxy_settings, TrustedDevices, DesktopAutomation platform hooks and LinuxRuntimeDaemon.
    sources = [
        DESKTOP_DIR / "tests/desktop_security_hardening_test.cpp",
        DESKTOP_DIR / "src/common/private_file.cpp",
        DESKTOP_DIR / "src/common/desktop_automation.cpp",
        DESKTOP_DIR / "src/config_center/config_center.cpp",
        DESKTOP_DIR / "src/gui/features/settings/port_forwarding_store.cpp",
        DESKTOP_DIR / "src/gui/runtime/device_login.cpp",
        DESKTOP_DIR / "src/log/rd_log.cpp",
    ]
    cflags = [
        "-std=c++20",
        "-O2",
        "-DCROSSDESK_PUBLIC_PROXY_WSS_PORT=9099",
        "-DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO",
        "-DSPDLOG_FMT_EXTERNAL",
        f"-I{DESKTOP_DIR / 'src'}",
        f"-I{DESKTOP_DIR / 'src/common'}",
        f"-I{DESKTOP_DIR / 'src/config_center'}",
        f"-I{DESKTOP_DIR / 'src/autostart'}",
        f"-I{DESKTOP_DIR / 'src/log'}",
        f"-I{DESKTOP_DIR / 'src/gui'}",
        f"-I{DESKTOP_DIR / 'src/gui/runtime'}",
        f"-I{WIRE_DIR / 'include'}",
        f"-I{CONTROLLER_DIR / 'include'}",
        f"-I{MINIRTC_DIR / 'src/api'}",
    ]
    return ctx.build_and_run_cpp(
        name="desktop_security_hardening_test",
        suite="security",
        sources=sources,
        cflags=cflags,
        ldflags=[str(wire_lib), "-lcrypto", "-lspdlog", "-lfmt", "-ldl", "-lpthread"],
        timeout=120,
    )


def run_mac_unlock_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    if not ctx.has_openssl_hpke():
        return CaseResult(
            "mac_unlock_test",
            "security",
            "SKIP",
            time.monotonic() - t0,
            "<openssl/hpke.h> unavailable (OpenSSL < 3.2; covered by macOS CI)",
        )
    return ctx.build_and_run_cpp(
        name="mac_unlock_test",
        suite="security",
        sources=[
            DESKTOP_DIR / "tests/mac_unlock_test.cpp",
            DESKTOP_DIR / "src/gui/runtime/unlock_exchange.cpp",
            DESKTOP_DIR / "src/common/windows_unlock_credentials.cpp",
        ],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
        ldflags=["-lcrypto", "-lpthread"],
    )


def run_update_checker_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("update_checker_test", "security", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="update_checker_test",
        suite="security",
        sources=[
            DESKTOP_DIR / "tests/update_checker_test.cpp",
            DESKTOP_DIR / "src/version_checker/update_checker.cpp",
            DESKTOP_DIR / "src/log/rd_log.cpp",
        ],
        cflags=[
            "-std=c++17",
            "-O2",
            "-DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO",
            "-DSPDLOG_FMT_EXTERNAL",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/version_checker'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{DESKTOP_DIR / 'src/log'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
        ldflags=[str(wire_lib), "-lspdlog", "-lfmt", "-lpthread"],
    )


def run_update_controller_remote_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="update_controller_remote_test",
        suite="security",
        sources=[
            DESKTOP_DIR / "tests/update_controller_remote_test.cpp",
            DESKTOP_DIR / "src/updater/update_controller.cpp",
            DESKTOP_DIR / "src/common/private_file.cpp",
        ],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
        ],
        ldflags=["-lcrypto", "-lpthread"],
    )


def run_wire_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("wire_test", "security", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="wire_test",
        suite="security",
        sources=[WIRE_DIR / "tests/wire_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=[str(wire_lib), "-lpthread"],
    )


def run_keyboard_state_wire_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("keyboard_state_wire_test", "security", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="keyboard_state_wire_test",
        suite="security",
        sources=[WIRE_DIR / "tests/keyboard_state_wire_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=[str(wire_lib), "-lpthread"],
    )


def run_repository_structure_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="repository_structure_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/repository_structure_test.cpp"],
        cflags=["-std=c++17", "-O2"],
        run_in_repo_root=True,
    )


def run_connection_status_protocol_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="connection_status_protocol_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/connection_status_protocol_test.cpp"],
        cflags=["-std=c++17", "-O2"],
        run_in_repo_root=True,
    )


def run_disconnect_lock_policy_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="disconnect_lock_policy_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/disconnect_lock_policy_test.cpp"],
        cflags=[
            "-std=c++20",
            "-O2",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
    )


def run_path_manager_portable_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="path_manager_portable_test",
        suite="security",
        sources=[
            DESKTOP_DIR / "tests/path_manager_portable_test.cpp",
            DESKTOP_DIR / "src/path_manager/path_manager.cpp",
            DESKTOP_DIR / "src/platform/linux/path_backend.cpp",
        ],
        cflags=[
            "-std=c++17",
            "-O2",
            "-DCROSSDESK_PORTABLE=1",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/path_manager'}",
        ],
    )


def run_macos_keyboard_modifier_state_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="macos_keyboard_modifier_state_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/macos_keyboard_modifier_state_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src/platform/macos/input'}",
        ],
    )


def run_linux_unicode_hex_input_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="linux_unicode_hex_input_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/linux_unicode_hex_input_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src/platform/linux/input'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
    )


def run_windows_pipe_security_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="windows_pipe_security_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/windows_pipe_security_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{DESKTOP_DIR / 'src/platform/windows/service'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
        run_in_repo_root=True,
    )


def run_windows_privacy_ddcci_pacer_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="windows_privacy_ddcci_pacer_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/windows_privacy_ddcci_pacer_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
        run_in_repo_root=True,
    )


def run_windows_sas_guard_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="windows_sas_guard_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/windows_sas_guard_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src/platform/windows/service'}",
        ],
        run_in_repo_root=True,
    )


def run_windows_unattended_policy_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="windows_unattended_policy_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/windows_unattended_policy_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{DESKTOP_DIR / 'src'}",
        ],
    )


def run_windows_mouse_controller_safety_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="windows_mouse_controller_safety_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/windows_mouse_controller_safety_test.cpp"],
        cflags=["-std=c++17", "-O2"],
        run_in_repo_root=True,
    )


def run_windows_service_mouse_ipc_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="windows_service_mouse_ipc_test",
        suite="security",
        sources=[DESKTOP_DIR / "tests/windows_service_mouse_ipc_test.cpp"],
        cflags=["-std=c++17", "-O2"],
        run_in_repo_root=True,
    )


def run_remote_shell_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("remote_shell_test", "security", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="remote_shell_test",
        suite="security",
        sources=[
            DESKTOP_DIR / "tests/remote_shell_test.cpp",
            DESKTOP_DIR / "src/config_center/config_center.cpp",
            DESKTOP_DIR / "src/common/private_file.cpp",
            DESKTOP_DIR / "src/log/rd_log.cpp",
        ],
        cflags=[
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Wno-unused-parameter",
            "-DCROSSDESK_PUBLIC_PROXY_WSS_PORT=9099",
            "-DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO",
            "-DSPDLOG_FMT_EXTERNAL",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{DESKTOP_DIR / 'src/common'}",
            f"-I{DESKTOP_DIR / 'src/config_center'}",
            f"-I{DESKTOP_DIR / 'src/autostart'}",
            f"-I{DESKTOP_DIR / 'src/log'}",
            f"-I{DESKTOP_DIR / 'src/gui'}",
            f"-I{DESKTOP_DIR / 'src/gui/runtime'}",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{CONTROLLER_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=[str(wire_lib), "-lcrypto", "-lspdlog", "-lfmt", "-ldl", "-lpthread"],
        timeout=90,
    )


def run_cli_connect_ipc_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="cli_connect_ipc_test",
        suite="security",
        sources=[
            DESKTOP_DIR / "tests/cli_connect_ipc_test.cpp",
            DESKTOP_DIR / "src/platform/common/posix_instance_activation.cpp",
        ],
        cflags=[
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{DESKTOP_DIR / 'src'}",
        ],
        ldflags=["-lpthread"],
        timeout=60,
    )


def run_cli_probe_connect_shell_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("cli_probe_connect_shell_test", "security", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="cli_probe_connect_shell_test",
        suite="security",
        sources=[
            CLI_DIR / "tests/cli_probe_connect_shell_test.cpp",
            CONTROLLER_DIR / "src/latest_frame.cpp",
            CLI_DIR / "terminal_io_posix.cpp",
        ],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            f"-I{CLI_DIR}",
            f"-I{CONTROLLER_DIR / 'include'}",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=[str(wire_lib), "-lpthread"],
        timeout=60,
    )


def run_controller_session_telemetry_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("controller_session_telemetry_test", "security", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="controller_session_telemetry_test",
        suite="security",
        sources=[
            CLI_DIR / "tests/controller_session_telemetry_test.cpp",
            CONTROLLER_DIR / "src/controller_session.cpp",
            CONTROLLER_DIR / "src/latest_frame.cpp",
        ],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            f"-I{CLI_DIR}",
            f"-I{DESKTOP_DIR / 'src'}",
            f"-I{CONTROLLER_DIR / 'include'}",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=[str(wire_lib), "-lpthread"],
        timeout=90,
    )


def _find_main_worktree_root() -> Optional[Path]:
    proc = subprocess.run(
        ["git", "rev-parse", "--git-common-dir"],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        return None
    common = Path(proc.stdout.strip())
    if not common.is_absolute():
        common = (REPO_ROOT / common).resolve()
    if common.name == ".git":
        return common.parent
    return None


def run_mcp_security_tests(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    node = shutil.which("node")
    if not node:
        return CaseResult("mcp_security_tests", "security", "SKIP", time.monotonic() - t0, "node not installed")

    mcp_dir = REPO_ROOT / "apps" / "mcp"
    node_modules = mcp_dir / "node_modules"
    dist_dir = mcp_dir / "dist"
    staging_dir: Optional[Path] = None

    try:
        if node_modules.is_dir() and dist_dir.is_dir():
            run_cwd = mcp_dir
        else:
            # In git worktrees, reuse main worktree's node_modules/dist inside an
            # isolated /tmp staging directory without touching this worktree.
            main_root = _find_main_worktree_root()
            main_mcp = (main_root / "apps" / "mcp") if main_root else None
            if main_mcp and (main_mcp / "node_modules").is_dir() and (main_mcp / "dist").is_dir():
                staging_dir = Path(tempfile.mkdtemp(prefix="mcp-stage-", dir=str(ctx.run_root)))
                stage_apps = staging_dir / "apps"
                stage_mcp = stage_apps / "mcp"
                stage_mcp.mkdir(parents=True, exist_ok=True)
                shutil.copy2(mcp_dir / "package.json", stage_mcp / "package.json")
                shutil.copytree(mcp_dir / "test", stage_mcp / "test")
                if (mcp_dir / "integrations").is_dir():
                    shutil.copytree(mcp_dir / "integrations", stage_mcp / "integrations")
                (stage_mcp / "node_modules").symlink_to(main_mcp / "node_modules")
                (stage_mcp / "dist").symlink_to(main_mcp / "dist")
                if (REPO_ROOT / "apps" / "cli").is_dir():
                    (stage_apps / "cli").symlink_to(REPO_ROOT / "apps" / "cli")
                run_cwd = stage_mcp
            else:
                msg = "apps/mcp/node_modules or dist missing (run `cd apps/mcp && npm ci && npm run build`)"
                status = "SKIP" if ctx.allow_missing_mcp else "FAIL"
                return CaseResult("mcp_security_tests", "security", status, time.monotonic() - t0, msg)

        test_files = sorted((run_cwd / "test").glob("*.test.mjs"))
        proc = subprocess.run(
            [node, "--test", *(str(p) for p in test_files)],
            cwd=str(run_cwd),
            capture_output=True,
            text=True,
            timeout=60,
        )
        elapsed = time.monotonic() - t0
        out = "\n".join(x for x in (proc.stdout.strip(), proc.stderr.strip()) if x)
        if proc.returncode != 0:
            return CaseResult("mcp_security_tests", "security", "FAIL", elapsed, f"exit {proc.returncode}", out)
        return CaseResult("mcp_security_tests", "security", "PASS", elapsed, "", out)
    finally:
        if staging_dir and staging_dir.exists():
            shutil.rmtree(staging_dir, ignore_errors=True)


PYTHON_TEST_FILES = (
    ".github/scripts/test_cache_fingerprint.py",
    ".github/scripts/test_cache_policy.py",
    ".github/scripts/test_configure_cli_dependencies.py",
    ".github/scripts/test_update_version_manifest.py",
    ".github/scripts/test_xmake_version_check.py",
    "apps/android/test/build_native_test.py",
    "apps/desktop/tests/linux_launcher_test.py",
    "apps/desktop/tests/windows_autostart_task_test.py",
    "apps/ios/tests/app_update_checker_test.py",
    "apps/ios/tests/build_minirtc_ios_test.py",
    "apps/ios/tests/network_statistics_test.py",
    "apps/ios/tests/privacy_controls_test.py",
    "apps/ios/tests/recent_connection_test.py",
    "apps/ios/tests/third_party_licenses_test.py",
    "apps/ios/tests/video_settings_test.py",
)


def make_python_test_runner(rel_path: str) -> Callable[[BuildContext], CaseResult]:
    test_name = "py:" + Path(rel_path).stem

    def _run(ctx: BuildContext) -> CaseResult:
        t0 = time.monotonic()
        path = REPO_ROOT / rel_path
        if not path.is_file():
            return CaseResult(test_name, "security", "FAIL", time.monotonic() - t0, f"missing {rel_path}")
        proc = subprocess.run(
            [sys.executable, "-B", str(path)],
            cwd=str(REPO_ROOT),
            capture_output=True,
            text=True,
            timeout=60,
        )
        elapsed = time.monotonic() - t0
        out = "\n".join(x for x in (proc.stdout.strip(), proc.stderr.strip()) if x)
        if proc.returncode != 0:
            return CaseResult(test_name, "security", "FAIL", elapsed, f"exit {proc.returncode}", out)
        return CaseResult(test_name, "security", "PASS", elapsed, "", out)

    return _run


# =============================================================================
# Dimension E: Android Native C++ + JNI 1-to-1 + UI Guards + Pure JVM
# =============================================================================


def run_android_video_pipeline_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="android_video_pipeline_test",
        suite="android",
        sources=[ANDROID_DIR / "test/native/video_pipeline_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{ANDROID_DIR / 'native'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=["-lpthread"],
    )


def run_android_audio_output_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="android_audio_output_test",
        suite="android",
        sources=[ANDROID_DIR / "test/native/audio_output_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            f"-I{ANDROID_DIR / 'test/native/stubs'}",
            f"-I{ANDROID_DIR / 'native'}",
        ],
        ldflags=["-lpthread"],
    )


def run_android_diagnostic_log_ring_test(ctx: BuildContext) -> CaseResult:
    return ctx.build_and_run_cpp(
        name="android_diagnostic_log_ring_test",
        suite="android",
        sources=[ANDROID_DIR / "test/native/diagnostic_log_ring_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{ANDROID_DIR / 'native'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=["-lpthread"],
    )


def run_android_controller_protocol_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("android_controller_protocol_test", "android", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="android_controller_protocol_test",
        suite="android",
        sources=[ANDROID_DIR / "test/native/controller_protocol_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            f"-I{ANDROID_DIR / 'native'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
            f"-I{WIRE_DIR / 'include'}",
        ],
        ldflags=[str(wire_lib), "-lpthread"],
    )


def run_android_port_forward_bridge_test(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ok, wire_lib, err = ctx.ensure_wire_lib()
    if not ok:
        return CaseResult("android_port_forward_bridge_test", "android", "FAIL", time.monotonic() - t0, "wire lib failed", err)
    return ctx.build_and_run_cpp(
        name="android_port_forward_bridge_test",
        suite="android",
        sources=[ANDROID_DIR / "test/native/port_forward_bridge_test.cpp"],
        cflags=[
            "-std=c++17",
            "-O2",
            "-DASIO_STANDALONE",
            f"-I{ANDROID_DIR / 'native'}",
            f"-I{WIRE_DIR / 'include'}",
            f"-I{CONTROLLER_DIR / 'include'}",
            f"-I{MINIRTC_DIR / 'src/api'}",
        ],
        ldflags=[str(wire_lib), "-lpthread"],
    )


def _strip_c_comments(text: str) -> str:
    # Preserve newlines for accurate diagnostics while removing // and /* */ comments and strings.
    pattern = re.compile(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*[\s\S]*?\*/'
    )

    def _repl(match: re.Match[str]) -> str:
        token = match.group(0)
        if token.startswith(("/",)):
            return "\n" * token.count("\n")
        return '""'

    return pattern.sub(_repl, text)


def run_android_jni_binding_check(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    java_root = ANDROID_DIR / "app/src/main/java"
    native_root = ANDROID_DIR / "native"

    java_natives: Set[str] = set()
    java_decl_re = re.compile(
        r"\b(?:(?:public|protected|private|static|final|synchronized|strictfp)\s+)*"
        r"native\s+(?:(?:public|protected|private|static|final|synchronized|strictfp)\s+)*"
        r"[\w$.<>\[\]]+\s+([A-Za-z_]\w*)\s*\("
    )
    for java_file in sorted(java_root.rglob("*.java")):
        stripped = _strip_c_comments(java_file.read_text(encoding="utf-8"))
        for match in java_decl_re.finditer(stripped):
            java_natives.add(match.group(1))

    cpp_exports: Set[str] = set()
    jni_method_re = re.compile(r"\bJNI_METHOD\s*\(\s*([A-Za-z_]\w*)\s*\)")
    for cpp_file in sorted(native_root.glob("*.cpp")):
        text = cpp_file.read_text(encoding="utf-8")
        # Exclude `#define JNI_METHOD(name)` macro definition line.
        filtered_lines = [
            line for line in text.splitlines() if not re.match(r"^\s*#\s*define\s+JNI_METHOD\b", line)
        ]
        stripped = _strip_c_comments("\n".join(filtered_lines))
        for match in jni_method_re.finditer(stripped):
            cpp_exports.add(match.group(1))

    missing_in_cpp = sorted(java_natives - cpp_exports)
    orphan_in_cpp = sorted(cpp_exports - java_natives)
    elapsed = time.monotonic() - t0

    if not java_natives or missing_in_cpp or orphan_in_cpp:
        lines = [
            f"Java native methods: {len(java_natives)}, C++ JNI_METHOD exports: {len(cpp_exports)}",
        ]
        if missing_in_cpp:
            lines.append(f"Missing in native/*.cpp: {', '.join(missing_in_cpp)}")
        if orphan_in_cpp:
            lines.append(f"Orphan in native/*.cpp: {', '.join(orphan_in_cpp)}")
        return CaseResult(
            "android_jni_binding_check",
            "android",
            "FAIL",
            elapsed,
            "JNI 1-to-1 mismatch",
            "\n".join(lines),
        )
    return CaseResult(
        "android_jni_binding_check",
        "android",
        "PASS",
        elapsed,
        f"{len(java_natives)}/{len(cpp_exports)} exact match",
    )


def run_android_ui_regression_guards(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    errors: List[str] = []

    sc_path = ANDROID_DIR / "app/src/main/java/cn/crossdesk/mobile/SessionControls.java"
    sc_text = sc_path.read_text(encoding="utf-8")
    sc_code = _strip_c_comments(sc_text)

    if "protected void onMeasure(" not in sc_code or "super.onMeasure(" not in sc_code:
        errors.append("SessionControls.java missing onMeasure re-measure guard (landscape scroll regression)")
    if not re.search(r"if\s*\(\s*resized\s*\)\s*super\.onMeasure\s*\(", sc_code):
        errors.append("SessionControls.java missing `if (resized) super.onMeasure(...)` re-measure after panelHeight probe")
    if "protected void onSizeChanged(" not in sc_code:
        errors.append("SessionControls.java missing onSizeChanged re-constraint")
    if sc_code.count("View.SCROLLBARS_OUTSIDE_OVERLAY") < 2:
        errors.append("SessionControls.java must set View.SCROLLBARS_OUTSIDE_OVERLAY on menuScroll instances")
    if re.search(r"menuScroll\s*\.\s*setFillViewport\s*\(\s*true\s*\)", sc_code):
        errors.append("SessionControls.java regressed: menuScroll.setFillViewport(true) breaks landscape scrolling")

    ma_path = ANDROID_DIR / "app/src/main/java/cn/crossdesk/mobile/MainActivity.java"
    ma_code = _strip_c_comments(ma_path.read_text(encoding="utf-8"))
    if "final RemoteVideoView sessionVideo" not in ma_code:
        errors.append("MainActivity.java missing local `final RemoteVideoView sessionVideo` capture (exit NPE guard)")
    if "if (video != sessionVideo || sessionVideo == null) return;" not in ma_code:
        errors.append("MainActivity.java missing stale/null sessionVideo guard in keyboardInsetChanged")

    elapsed = time.monotonic() - t0
    if errors:
        return CaseResult(
            "android_ui_regression_guards",
            "android",
            "FAIL",
            elapsed,
            f"{len(errors)} guard violation(s)",
            "\n".join(errors),
        )
    return CaseResult("android_ui_regression_guards", "android", "PASS", elapsed, "SessionControls + MainActivity OK")


def _find_jdk_tool(name: str) -> Optional[str]:
    found = shutil.which(name)
    if found:
        return found
    java_home = os.environ.get("JAVA_HOME")
    if java_home:
        cand = Path(java_home) / "bin" / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    return None


def run_android_pure_jvm_tests(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    javac = _find_jdk_tool("javac")
    java = _find_jdk_tool("java")
    if not javac or not java:
        return CaseResult(
            "android_pure_jvm_tests",
            "android",
            "SKIP",
            time.monotonic() - t0,
            "javac/java not installed (executed in build-android-arm64 CI)",
        )
    ver_proc = subprocess.run([javac, "-version"], capture_output=True, text=True)
    ver_text = (ver_proc.stdout + " " + ver_proc.stderr).strip()
    vm = re.search(r"javac\s+(\d+)", ver_text)
    if vm and int(vm.group(1)) < 17:
        return CaseResult(
            "android_pure_jvm_tests",
            "android",
            "SKIP",
            time.monotonic() - t0,
            f"JDK {vm.group(1)} < 17 (executed in build-android-arm64 CI with JDK 17)",
        )

    jvm_root = ANDROID_DIR / "test" / "jvm"
    prod_pkg = ANDROID_DIR / "app/src/main/java/cn/crossdesk/mobile"
    sources = [
        jvm_root / "org/json/JSONException.java",
        jvm_root / "org/json/JSONObject.java",
        jvm_root / "org/json/JSONArray.java",
        jvm_root / "stubs/cn/crossdesk/mobile/L10n.java",
        jvm_root / "stubs/cn/crossdesk/mobile/RemoteShortcuts.java",
        jvm_root / "stubs/cn/crossdesk/mobile/RemoteVersionCheck.java",
        jvm_root / "stubs/cn/crossdesk/mobile/NativeSession.java",
        jvm_root / "stubs/android/content/SharedPreferences.java",
        prod_pkg / "AppUpdatePackage.java",
        prod_pkg / "AppUpdateChecker.java",
        prod_pkg / "RemoteNetworkStatistics.java",
        prod_pkg / "RecentConnectionPresence.java",
        prod_pkg / "RemoteViewport.java",
        prod_pkg / "TwoFingerScroll.java",
        prod_pkg / "TwoFingerGesture.java",
        prod_pkg / "RemoteVideoSettings.java",
        prod_pkg / "RemotePrivacyScreen.java",
        prod_pkg / "RemoteScreenLockState.java",
        jvm_root / "AndroidPureJvmTests.java",
    ]
    missing = [str(p) for p in sources if not p.is_file()]
    if missing:
        return CaseResult(
            "android_pure_jvm_tests",
            "android",
            "FAIL",
            time.monotonic() - t0,
            "missing Java test/prod sources",
            "\n".join(missing),
        )

    out_dir = Path(tempfile.mkdtemp(prefix="android-jvm-", dir=str(ctx.run_root)))
    try:
        comp = subprocess.run(
            [javac, "-encoding", "UTF-8", "--release", "17", "-d", str(out_dir), *(str(s) for s in sources)],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if comp.returncode != 0:
            elapsed = time.monotonic() - t0
            out = "\n".join(x for x in (comp.stdout.strip(), comp.stderr.strip()) if x)
            return CaseResult("android_pure_jvm_tests", "android", "FAIL", elapsed, "javac failed", out)

        run = subprocess.run(
            [java, "-cp", str(out_dir), "cn.crossdesk.mobile.AndroidPureJvmTests"],
            capture_output=True,
            text=True,
            timeout=60,
        )
        elapsed = time.monotonic() - t0
        out = "\n".join(x for x in (run.stdout.strip(), run.stderr.strip()) if x)
        if run.returncode != 0:
            return CaseResult("android_pure_jvm_tests", "android", "FAIL", elapsed, f"exit {run.returncode}", out)
        return CaseResult("android_pure_jvm_tests", "android", "PASS", elapsed, "", out)
    finally:
        shutil.rmtree(out_dir, ignore_errors=True)


# =============================================================================
# Dimension F: Static / Slint UI / Packaging Guards
# =============================================================================


def run_version_check_client(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    proc = subprocess.run(
        [sys.executable, "-B", str(REPO_ROOT / "scripts/version.py"), "check", "client"],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
        timeout=30,
    )
    elapsed = time.monotonic() - t0
    out = "\n".join(x for x in (proc.stdout.strip(), proc.stderr.strip()) if x)
    return CaseResult(
        "version_check_client",
        "static",
        "PASS" if proc.returncode == 0 else "FAIL",
        elapsed,
        "" if proc.returncode == 0 else f"exit {proc.returncode}",
        out,
    )


def run_localization_check(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    proc = subprocess.run(
        [sys.executable, "-B", str(REPO_ROOT / "localization/generate.py"), "--check"],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
        timeout=30,
    )
    elapsed = time.monotonic() - t0
    out = "\n".join(x for x in (proc.stdout.strip(), proc.stderr.strip()) if x)
    return CaseResult(
        "localization_check",
        "static",
        "PASS" if proc.returncode == 0 else "FAIL",
        elapsed,
        "" if proc.returncode == 0 else f"exit {proc.returncode}",
        out,
    )


BARE_MOUSE_CURSOR_VALUES = {
    "default",
    "none",
    "help",
    "pointer",
    "progress",
    "wait",
    "crosshair",
    "text",
    "alias",
    "copy",
    "move",
    "no-drop",
    "not-allowed",
    "grab",
    "grabbing",
    "col-resize",
    "row-resize",
    "n-resize",
    "e-resize",
    "s-resize",
    "w-resize",
    "ne-resize",
    "nw-resize",
    "se-resize",
    "sw-resize",
    "ew-resize",
    "ns-resize",
    "nesw-resize",
    "nwse-resize",
}


def _strip_slint_comments_and_strings(text: str) -> str:
    """Replace // comments, /* */ comments, and string literals preserving line count."""
    out: List[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
        elif ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i = min(n, i + 2)
        elif ch == '"':
            out.append('"')
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    if text[i + 1] == "\n":
                        out.append("\n")
                    i += 2
                    continue
                if text[i] == '"':
                    out.append('"')
                    i += 1
                    break
                if text[i] == "\n":
                    out.append("\n")
                i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def run_slint_static_lint(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    ui_dir = DESKTOP_DIR / "src/gui/ui"
    slint_files = sorted(ui_dir.glob("*.slint"))
    errors: List[str] = []

    comp_header_re = re.compile(r"\b(?:export\s+)?component\s+([A-Za-z_][\w-]*)\b")
    elem_id_re = re.compile(r"(?<![:\w-])([A-Za-z_][\w-]*)\s*:=\s*[A-Z][A-Za-z0-9_-]*")
    mouse_cursor_stmt_re = re.compile(r"\bmouse-cursor\s*:\s*([^;{}]+)")
    ident_re = re.compile(r"(?<![.\w-])([a-z][a-z-]*)(?![\w-])")

    for slint_file in slint_files:
        raw = slint_file.read_text(encoding="utf-8")
        cleaned = _strip_slint_comments_and_strings(raw)
        rel = slint_file.relative_to(REPO_ROOT)

        # 1) Check zero bare mouse-cursor enum literals (must be qualified with MouseCursor.)
        for m in mouse_cursor_stmt_re.finditer(cleaned):
            expr = m.group(1)
            line_no = cleaned.count("\n", 0, m.start()) + 1
            # Remove any qualified `MouseCursor.<ident>` before scanning for bare cursor keywords.
            expr_without_qualified = re.sub(r"\bMouseCursor\s*\.\s*[a-z-]+", "", expr)
            # Also strip `identifier.field` accesses so e.g. `root.default` isn't flagged.
            expr_without_fields = re.sub(r"[A-Za-z_][\w-]*\s*\.\s*[A-Za-z_][\w-]*", "", expr_without_qualified)
            for im in ident_re.finditer(expr_without_fields):
                word = im.group(1)
                if word in BARE_MOUSE_CURSOR_VALUES:
                    errors.append(
                        f"{rel}:{line_no}: bare mouse-cursor value '{word}' (must use MouseCursor.{word})"
                    )

        # 2) Check zero duplicate element ids within each top-level component scope
        depth = 0
        current_comp: Optional[str] = None
        comp_depth = 0
        seen_ids: Dict[str, int] = {}
        pending_comp: Optional[str] = None

        for line_no, line in enumerate(cleaned.splitlines(), start=1):
            if depth == 0 and pending_comp is None:
                cm = comp_header_re.search(line)
                if cm:
                    pending_comp = cm.group(1)

            if current_comp is not None:
                for em in elem_id_re.finditer(line):
                    elem_id = em.group(1)
                    if elem_id in seen_ids:
                        errors.append(
                            f"{rel}:{line_no}: duplicate element id '{elem_id}' in component "
                            f"'{current_comp}' (previous at line {seen_ids[elem_id]})"
                        )
                    else:
                        seen_ids[elem_id] = line_no

            for ch in line:
                if ch == "{":
                    depth += 1
                    if pending_comp is not None and current_comp is None:
                        current_comp = pending_comp
                        comp_depth = depth
                        seen_ids = {}
                        pending_comp = None
                elif ch == "}":
                    depth = max(0, depth - 1)
                    if current_comp is not None and depth < comp_depth:
                        current_comp = None
                        seen_ids = {}

    elapsed = time.monotonic() - t0
    if errors:
        return CaseResult(
            "slint_static_lint",
            "static",
            "FAIL",
            elapsed,
            f"{len(errors)} Slint violation(s)",
            "\n".join(errors),
        )
    return CaseResult(
        "slint_static_lint",
        "static",
        "PASS",
        elapsed,
        f"{len(slint_files)} .slint files clean",
    )


def run_shell_syntax_check(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    scripts: List[Path] = []
    for p in sorted(REPO_ROOT.rglob("*.sh")):
        rel = p.relative_to(REPO_ROOT)
        parts = rel.parts
        if ".git" in parts or "deps" in parts or "build" in parts or "node_modules" in parts:
            continue
        scripts.append(p)

    errors: List[str] = []
    for script in scripts:
        proc = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
        if proc.returncode != 0:
            errors.append(f"{script.relative_to(REPO_ROOT)}: {(proc.stderr or proc.stdout).strip()}")

    elapsed = time.monotonic() - t0
    if errors:
        return CaseResult(
            "shell_syntax_check",
            "static",
            "FAIL",
            elapsed,
            f"{len(errors)} shell syntax error(s)",
            "\n".join(errors),
        )
    return CaseResult(
        "shell_syntax_check",
        "static",
        "PASS",
        elapsed,
        f"{len(scripts)} .sh scripts OK",
    )


def run_macos_pkg_upgrade_guard(ctx: BuildContext) -> CaseResult:
    t0 = time.monotonic()
    errors: List[str] = []
    required_patterns = (
        (
            "BundleIsVersionChecked=false",
            re.compile(r"<key>BundleIsVersionChecked</key>\s*<false\s*/>"),
        ),
        (
            "BundleIsRelocatable=false",
            re.compile(r"<key>BundleIsRelocatable</key>\s*<false\s*/>"),
        ),
    )
    for arch in ("arm64", "x64"):
        script = DESKTOP_DIR / f"scripts/macos/pkg_{arch}.sh"
        if not script.is_file():
            errors.append(f"missing {script.relative_to(REPO_ROOT)}")
            continue
        content = script.read_text(encoding="utf-8")
        for label, pat in required_patterns:
            if not pat.search(content):
                errors.append(f"{script.relative_to(REPO_ROOT)} missing {label}")

    elapsed = time.monotonic() - t0
    if errors:
        return CaseResult(
            "macos_pkg_upgrade_guard",
            "static",
            "FAIL",
            elapsed,
            f"{len(errors)} macOS pkg guard violation(s)",
            "\n".join(errors),
        )
    return CaseResult(
        "macos_pkg_upgrade_guard",
        "static",
        "PASS",
        elapsed,
        "pkg_arm64.sh + pkg_x64.sh verified",
    )


# =============================================================================
# Registry & Orchestration
# =============================================================================


def build_registry() -> List[TestCase]:
    cases: List[TestCase] = []

    # Dimension A: P2P / NAT / Connectivity
    for t in P2P_SUITES:
        cases.append(
            TestCase(
                name=t,
                suite="p2p",
                description=f"MiniRTC P2P/ICE suite ({t})",
                runner=make_p2p_runner(t),
                heavy=(t == "p2p_e2e_simulation_test"),
                serial_run=True,
                precompile=make_p2p_precompiler(t),
            )
        )
    cases.append(
        TestCase(
            name="turn_policy_test",
            suite="p2p",
            description="MiniRTC TURN policy contract",
            runner=run_turn_policy_test,
        )
    )

    # Dimension B: Low-Latency / QoS / Bitrate / FileTransfer
    cases.extend(
        [
            TestCase(
                name="qos_low_latency_test",
                suite="qos",
                description="QoS/GCC/ALR/CCFB low-latency suite",
                runner=run_qos_low_latency_test,
            ),
            TestCase(
                name="audio_e2e_stereo_test",
                suite="qos",
                also_in=("video",),
                description="Real libopus 2ch stereo E2E waveform, RED/JB/ring underrun & 1ch isolation",
                runner=run_audio_e2e_stereo_test,
            ),
            TestCase(
                name="lan_low_latency_pacer_test",
                suite="qos",
                description="LAN low-latency pacer",
                runner=run_lan_low_latency_pacer_test,
            ),
            TestCase(
                name="amf_low_latency_rate_control_test",
                suite="qos",
                description="AMF low-latency rate control",
                runner=run_amf_low_latency_rate_control_test,
            ),
            TestCase(
                name="video_latency_jitter_test",
                suite="qos",
                description="Desktop video latency & jitter",
                runner=run_video_latency_jitter_test,
            ),
            TestCase(
                name="io_statistics_bitrate_test",
                suite="qos",
                description="IOStatistics bitrate measurement",
                runner=run_io_statistics_bitrate_test,
                heavy=True,
            ),
            TestCase(
                name="sota_wave3_test",
                suite="qos",
                also_in=("p2p", "video"),
                description="SOTA Wave3 (Not-ECT+ClientDiag / RS-FEC+L4S+LTR+ROI / 120f ALooper+VA-API)",
                runner=run_sota_wave3_test,
            ),
            TestCase(
                name="file_browser_directory_store_test",
                suite="qos",
                description="File browser directory store (C++20)",
                runner=run_file_browser_directory_store_test,
            ),
        ]
    )

    # Dimension C: Video / Render / Capture / Audio
    cases.extend(
        [
            TestCase("audio_latency_policy_test", "video", "Audio jitter & latency policy", run_audio_latency_policy_test),
            TestCase("color_pipeline_test", "video", "SDR/HDR color pipeline", run_color_pipeline_test),
            TestCase("windows_capture_latency_test", "video", "DXGI capture schedule latency", run_windows_capture_latency_test),
            TestCase("wgc_window_family_compositor_test", "video", "WGC window family compositor", run_wgc_window_family_compositor_test),
            TestCase("crossdeck_vda_backend_test", "video", "CrossDeck VDA backend policy", run_crossdeck_vda_backend_test),
            TestCase("mac_privacy_sck_policy_test", "video", "macOS privacy & SCK capture policy", run_mac_privacy_sck_policy_test),
            TestCase("macos_metal_layer_policy_test", "video", "macOS Metal layer immutability & scale policy", run_macos_metal_layer_policy_test),
            TestCase("mac_remote_app_popup_test", "video", "macOS remote app popup capture", run_mac_remote_app_popup_test),
            TestCase("video_callback_lifetime_test", "video", "Video callback lifetime safety", run_video_callback_lifetime_test),
            TestCase("cursor_position_test", "video", "Cursor & display geometry", run_cursor_position_test),
            TestCase("relative_mouse_injection_test", "video", "Relative mouse injection", run_relative_mouse_injection_test),
            TestCase("remote_app_popup_input_test", "video", "Remote app popup input mapping", run_remote_app_popup_input_test),
        ]
    )

    # Dimension D: Launch / Security / Auth / Persistence / Protocol / MCP / Python
    cases.extend(
        [
            TestCase(
                "desktop_security_hardening_test",
                "security",
                "Desktop security, file transfer, Vault & ACL hardening (C++20)",
                run_desktop_security_hardening_test,
                heavy=True,
            ),
            TestCase("mac_unlock_test", "security", "macOS/Windows HPKE unlock exchange & vault CRUD", run_mac_unlock_test),
            TestCase("update_checker_test", "security", "Desktop update checker state machine", run_update_checker_test),
            TestCase("update_controller_remote_test", "security", "Updater remote check_only concurrency & conflict guards", run_update_controller_remote_test),
            TestCase("wire_test", "security", "CrossDeck wire protocol codec", run_wire_test),
            TestCase("keyboard_state_wire_test", "security", "Keyboard state wire codec", run_keyboard_state_wire_test),
            TestCase("repository_structure_test", "security", "Repository structure contract", run_repository_structure_test),
            TestCase("connection_status_protocol_test", "security", "Connection status protocol contract", run_connection_status_protocol_test),
            TestCase("disconnect_lock_policy_test", "security", "Disconnect lock policy (C++20)", run_disconnect_lock_policy_test),
            TestCase("path_manager_portable_test", "security", "Portable path manager", run_path_manager_portable_test),
            TestCase("macos_keyboard_modifier_state_test", "security", "macOS keyboard modifier state", run_macos_keyboard_modifier_state_test),
            TestCase("linux_unicode_hex_input_test", "security", "Linux Unicode hex input", run_linux_unicode_hex_input_test),
            TestCase("linux_autostart_test", "security", "Linux autostart idempotency & error-safe behavior", run_linux_autostart_test),
            TestCase("windows_pipe_security_test", "security", "Windows pipe security & helper policy", run_windows_pipe_security_test),
            TestCase("windows_privacy_ddcci_pacer_test", "security", "Windows privacy DDC/CI pacer & UIAccess", run_windows_privacy_ddcci_pacer_test),
            TestCase("windows_sas_guard_test", "security", "Windows SAS guard", run_windows_sas_guard_test),
            TestCase("windows_unattended_policy_test", "security", "Windows unattended policy", run_windows_unattended_policy_test),
            TestCase("windows_mouse_controller_safety_test", "security", "Windows mouse controller safety", run_windows_mouse_controller_safety_test),
            TestCase("windows_service_mouse_ipc_test", "security", "Windows service mouse IPC", run_windows_service_mouse_ipc_test),
            TestCase("remote_shell_test", "security", "Remote shell protocol, host PTY/exec runtime & policy", run_remote_shell_test),
            TestCase("cli_connect_ipc_test", "security", "Desktop CLI --connect single-instance IPC handoff (C++20)", run_cli_connect_ipc_test),
            TestCase("cli_probe_connect_shell_test", "security", "CLI probe, GUI connect handoff & shell/exec framing/TTY", run_cli_probe_connect_shell_test),
            TestCase("controller_session_telemetry_test", "security", "ControllerSession telemetry + real CLI<->Host PTY E2E", run_controller_session_telemetry_test),
            TestCase("mcp_security_tests", "security", "apps/mcp security test suite (node --test)", run_mcp_security_tests),
        ]
    )
    for py_rel in PYTHON_TEST_FILES:
        cases.append(
            TestCase(
                name="py:" + Path(py_rel).stem,
                suite="security",
                description=f"Python unit test ({py_rel})",
                runner=make_python_test_runner(py_rel),
            )
        )

    # Dimension E: Android Native C++ + JNI 1-to-1 + UI Guards + Pure JVM
    cases.extend(
        [
            TestCase("android_video_pipeline_test", "android", "Android native video pipeline", run_android_video_pipeline_test),
            TestCase("android_audio_output_test", "android", "Android native AAudio lock-free ring", run_android_audio_output_test),
            TestCase("android_diagnostic_log_ring_test", "android", "Android native redacted diagnostic log ring", run_android_diagnostic_log_ring_test),
            TestCase("android_controller_protocol_test", "android", "Android native controller protocol wire round-trip", run_android_controller_protocol_test),
            TestCase("android_port_forward_bridge_test", "android", "Android native port-forward bridge", run_android_port_forward_bridge_test),
            TestCase("android_jni_binding_check", "android", "Android Java native <-> JNI_METHOD 1-to-1 check", run_android_jni_binding_check),
            TestCase("android_ui_regression_guards", "android", "Android SessionControls scroll & MainActivity exit NPE guards", run_android_ui_regression_guards),
            TestCase("android_pure_jvm_tests", "android", "Android pure-JVM production class tests (JDK 17)", run_android_pure_jvm_tests),
        ]
    )

    # Dimension F: Static / UI / Packaging Guards
    cases.extend(
        [
            TestCase("version_check_client", "static", "scripts/version.py check client", run_version_check_client),
            TestCase("localization_check", "static", "localization/generate.py --check", run_localization_check),
            TestCase("slint_static_lint", "static", "Slint duplicate element id & bare mouse-cursor guard", run_slint_static_lint),
            TestCase("shell_syntax_check", "static", "bash -n syntax check across all repo .sh scripts", run_shell_syntax_check),
            TestCase("macos_pkg_upgrade_guard", "static", "macOS pkg_{arm64,x64}.sh BundleIsVersionChecked/Relocatable=false guard", run_macos_pkg_upgrade_guard),
        ]
    )

    return cases


def parse_suites(raw_suites: Sequence[str]) -> Set[str]:
    selected: Set[str] = set()
    for item in raw_suites:
        for token in item.split(","):
            key = token.strip().lower()
            if not key:
                continue
            if key == "all":
                return set(SUITE_ORDER)
            key = SUITE_ALIASES.get(key, key)
            if key not in SUITE_LABELS:
                raise SystemExit(
                    f"Unknown suite '{token}'. Choose from: all, {', '.join(SUITE_ORDER)}"
                )
            selected.add(key)
    return selected or set(SUITE_ORDER)


def prebuild_shared_libs(ctx: BuildContext, selected_cases: Sequence[TestCase]) -> None:
    names = {c.name for c in selected_cases}
    need_p2p = (any(t in names for t in P2P_SUITES) or "sota_wave3_test" in names) and (
        ctx.nice_prefix / "lib" / "libnice.a"
    ).is_file()
    need_qos = bool({"qos_low_latency_test", "sota_wave3_test"} & names)
    need_wire = bool(
        {
            "cursor_position_test",
            "remote_app_popup_input_test",
            "desktop_security_hardening_test",
            "update_checker_test",
            "wire_test",
            "keyboard_state_wire_test",
            "remote_shell_test",
            "cli_probe_connect_shell_test",
            "controller_session_telemetry_test",
            "android_controller_protocol_test",
            "android_port_forward_bridge_test",
        }
        & names
    )
    if need_p2p:
        ctx.ensure_ice_p2p_lib()
    if need_qos:
        ctx.ensure_qos_lib()
    if need_wire:
        ctx.ensure_wire_lib()


def format_summary_table(results: Sequence[CaseResult], total_wall: float) -> Tuple[str, str]:
    by_suite: Dict[str, List[CaseResult]] = {s: [] for s in SUITE_ORDER}
    for r in results:
        by_suite[r.suite].append(r)

    lines: List[str] = []
    md_lines: List[str] = [
        "## CrossDeck Full-Dimension Regression Summary",
        "",
        "| Dimension | Total | PASS | FAIL | SKIP | Sum Time |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    header = f"{'Dimension':<48} {'Total':>5} {'PASS':>5} {'FAIL':>5} {'SKIP':>5} {'SumTime':>9}"
    sep = "-" * len(header)
    lines.extend(["", sep, header, sep])

    tot = tot_p = tot_f = tot_s = 0
    tot_cpu = 0.0
    for s in SUITE_ORDER:
        items = by_suite[s]
        if not items:
            continue
        p = sum(1 for r in items if r.status == "PASS")
        f = sum(1 for r in items if r.status == "FAIL")
        sk = sum(1 for r in items if r.status == "SKIP")
        dur = sum(r.duration for r in items)
        tot += len(items)
        tot_p += p
        tot_f += f
        tot_s += sk
        tot_cpu += dur
        label = SUITE_LABELS[s]
        lines.append(f"{label:<48} {len(items):>5} {p:>5} {f:>5} {sk:>5} {dur:>8.2f}s")
        md_lines.append(f"| {label} | {len(items)} | {p} | {f} | {sk} | {dur:.2f}s |")

    lines.append(sep)
    lines.append(
        f"{'TOTAL (wall ' + f'{total_wall:.2f}s)':<48} {tot:>5} {tot_p:>5} {tot_f:>5} {tot_s:>5} {tot_cpu:>8.2f}s"
    )
    lines.append(sep)
    md_lines.append(
        f"| **TOTAL (wall {total_wall:.2f}s)** | **{tot}** | **{tot_p}** | **{tot_f}** | **{tot_s}** | **{tot_cpu:.2f}s** |"
    )
    return "\n".join(lines), "\n".join(md_lines)


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="CrossDeck full-dimension local parallel regression gate."
    )
    parser.add_argument(
        "--suite",
        action="append",
        default=[],
        help="Dimensions to run: all, p2p, qos, video, security, android, static (comma-separated or repeated).",
    )
    parser.add_argument(
        "--jobs",
        type=int,
        default=min(os.cpu_count() or 4, 12),
        help="Max parallel compile/test workers (default: min(nproc, 12)).",
    )
    parser.add_argument(
        "--fast",
        action="store_true",
        help="Skip heavy/long-running suites for rapid local iteration.",
    )
    parser.add_argument(
        "--asan",
        action="store_true",
        help="Compile and run C++ tests with AddressSanitizer + UBSan.",
    )
    parser.add_argument(
        "--list",
        action="store_true",
        help="List all registered test cases grouped by dimension and exit.",
    )
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="Print stdout/stderr of passing tests as well.",
    )
    parser.add_argument(
        "--clean",
        action="store_true",
        help="Clean /tmp/crossdesk-local-regression build directory before running.",
    )
    parser.add_argument(
        "--allow-missing-libnice",
        action="store_true",
        help="Mark P2P suites SKIP instead of FAIL when libnice.a is absent.",
    )
    parser.add_argument(
        "--allow-missing-mcp",
        action="store_true",
        help="Mark apps/mcp tests SKIP instead of FAIL when node_modules/dist are absent.",
    )
    parser.add_argument(
        "--ci-summary",
        default="",
        help="Append Markdown summary table to this path (e.g. $GITHUB_STEP_SUMMARY).",
    )
    args = parser.parse_args(argv)

    registry = build_registry()
    selected_suites = parse_suites(args.suite)
    selected_cases = [
        c
        for c in registry
        if (c.suite in selected_suites or any(s in selected_suites for s in c.also_in))
        and (not args.fast or not c.heavy)
    ]

    if args.list:
        for s in SUITE_ORDER:
            items = [c for c in selected_cases if c.suite == s]
            if not items:
                continue
            print(f"\n[{SUITE_LABELS[s]}] ({len(items)})")
            for c in items:
                tags: List[str] = []
                if c.heavy:
                    tags.append("heavy")
                if c.also_in:
                    tags.append("also:" + ",".join(c.also_in))
                suffix = f" ({'; '.join(tags)})" if tags else ""
                print(f"  - {c.name:<38} {c.description}{suffix}")
        print(f"\nTotal selected: {len(selected_cases)}")
        return 0

    ctx = BuildContext(
        jobs=args.jobs,
        asan=args.asan,
        verbose=args.verbose,
        allow_missing_libnice=args.allow_missing_libnice,
        allow_missing_mcp=args.allow_missing_mcp,
    )
    if args.clean and ctx.build_root.exists():
        shutil.rmtree(ctx.build_root, ignore_errors=True)
        ctx = BuildContext(
            jobs=args.jobs,
            asan=args.asan,
            verbose=args.verbose,
            allow_missing_libnice=args.allow_missing_libnice,
            allow_missing_mcp=args.allow_missing_mcp,
        )

    had_repo_logs = (REPO_ROOT / "logs").exists()
    print(
        f"CrossDeck regression gate: {len(selected_cases)} cases | "
        f"suites={','.join(sorted(selected_suites, key=SUITE_ORDER.index))} | "
        f"jobs={ctx.jobs} | ccache={'yes' if ctx.ccache else 'no'} | "
        f"asan={'yes' if ctx.asan else 'no'} | build={ctx.build_root}",
        flush=True,
    )

    wall_t0 = time.monotonic()
    prebuild_shared_libs(ctx, selected_cases)

    # Phase 1: precompile serial-run binaries in parallel alongside regular cases.
    parallel_cases = [c for c in selected_cases if not c.serial_run]
    serial_cases = [c for c in selected_cases if c.serial_run]

    results_map: Dict[str, CaseResult] = {}
    precompile_failures: Dict[str, str] = {}

    with ThreadPoolExecutor(max_workers=ctx.jobs) as pool:
        precompile_futs = {
            pool.submit(c.precompile, ctx): c
            for c in serial_cases
            if c.precompile is not None
        }
        case_futs = {pool.submit(c.runner, ctx): c for c in parallel_cases}

        for fut in as_completed(list(precompile_futs) + list(case_futs)):
            if fut in precompile_futs:
                c = precompile_futs[fut]
                ok, err = fut.result()
                if not ok:
                    precompile_failures[c.name] = err
                continue
            case = case_futs[fut]
            try:
                res = fut.result()
            except Exception as exc:  # pragma: no cover
                res = CaseResult(case.name, case.suite, "FAIL", 0.0, f"exception: {exc}")
            results_map[case.name] = res
            detail_part = f" — {res.detail}" if res.detail else ""
            print(
                f"  [{res.status:<4}] [{res.suite:<8}] {res.name:<38} ({res.duration:5.2f}s){detail_part}",
                flush=True,
            )
            if args.verbose and res.status == "PASS" and res.output:
                print(res.output, flush=True)

    # Phase 2: run timing-sensitive P2P/ICE suites serially on an idle CPU.
    for case in serial_cases:
        if case.name in precompile_failures:
            res = CaseResult(
                case.name, case.suite, "FAIL", 0.0, "compile/link failed", precompile_failures[case.name]
            )
        else:
            try:
                res = case.runner(ctx)
            except Exception as exc:  # pragma: no cover
                res = CaseResult(case.name, case.suite, "FAIL", 0.0, f"exception: {exc}")
        results_map[case.name] = res
        detail_part = f" — {res.detail}" if res.detail else ""
        print(
            f"  [{res.status:<4}] [{res.suite:<8}] {res.name:<38} ({res.duration:5.2f}s){detail_part}",
            flush=True,
        )
        if args.verbose and res.status == "PASS" and res.output:
            print(res.output, flush=True)

    ordered_results = [results_map[c.name] for c in selected_cases]
    total_wall = time.monotonic() - wall_t0

    if not had_repo_logs and (REPO_ROOT / "logs").exists():
        ordered_results.append(
            CaseResult(
                "repo_cleanliness_guard",
                "static",
                "FAIL",
                0.0,
                "Unexpected logs/ directory created in repository root",
            )
        )

    text_table, md_table = format_summary_table(ordered_results, total_wall)
    print(text_table, flush=True)

    failures = [r for r in ordered_results if r.status == "FAIL"]
    if failures:
        print("\n=== FAILURE DETAILS ===", file=sys.stderr)
        for r in failures:
            print(f"\n--- FAIL: {r.name} ({r.suite}) [{r.detail}] ---", file=sys.stderr)
            if r.output:
                print(r.output, file=sys.stderr)

    if args.ci_summary:
        with open(args.ci_summary, "a", encoding="utf-8") as fh:
            fh.write(md_table + "\n")
            if failures:
                fh.write("\n### Failures\n")
                for r in failures:
                    fh.write(f"- `{r.name}` ({r.suite}): {r.detail}\n")

    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
