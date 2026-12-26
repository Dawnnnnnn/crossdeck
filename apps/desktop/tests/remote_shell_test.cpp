/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include <shell_protocol.h>
#include <stream_names.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "config_center/config_center.h"
#include "gui/runtime/shell_runtime.h"

#if !defined(_WIN32)
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include "platform/linux/runtime_daemon.h"
#endif

// Lightweight ConfigCenter stubs for standalone compilation without GUI/MiniRTC.
namespace crossdesk {
bool EnableAutostart(const std::string&) { return true; }
bool DisableAutostart(const std::string&) { return true; }
bool IsAutostartEnabled(const std::string&) { return false; }
bool ValidProxySettings(const ProxySettings& proxy) {
  return proxy.mode == ProxyMode::Off || !proxy.url.empty();
}
bool LoadProxyPassword(const ProxySettings&, const std::filesystem::path&,
                       std::string&) {
  return false;
}
bool SaveProxyPassword(ProxySettings&, const std::filesystem::path&,
                       const std::string&) {
  return true;
}
void RemoveProxyPassword(const ProxySettings&, const std::filesystem::path&) {}

namespace platform {
bool MigrateLegacyAutostart(const std::string&) { return false; }
#if defined(__linux__) && !defined(__OHOS__)
LinuxRuntimeDaemon& LinuxRuntimeDaemon::Instance() {
  static LinuxRuntimeDaemon instance;
  return instance;
}
LinuxRuntimeDaemon::~LinuxRuntimeDaemon() = default;
bool LinuxRuntimeDaemon::SetEnabled(bool, std::string&) { return true; }
#endif
}  // namespace platform
}  // namespace crossdesk

extern "C" {
MiniRtcPeerPtr* MiniRtcCreatePeerWithNetworkProxy(const MiniRtcParams*,
                                                  const char*,
                                                  MiniRtcVideoCodec,
                                                  const MiniRtcNetworkProxy*) {
  return nullptr;
}
MiniRtcPeerPtr* MiniRtcCreatePeerWithSignalingProxy(const MiniRtcParams*,
                                                    const char*,
                                                    MiniRtcVideoCodec,
                                                    const char*) {
  return nullptr;
}
int MiniRtcSetIcePathCacheDirectory(MiniRtcPeerPtr*, const char*) { return 0; }
int MiniRtcNormalizeNetworkProxy(const char*, size_t, char*, size_t) {
  return -1;
}
int MiniRtcNormalizeSignalingProxy(const char*, size_t, char*, size_t) {
  return -1;
}
int MiniRtcParseSignalServerAddress(const char*, size_t,
                                    MiniRtcSignalServerAddress*) {
  return -1;
}
}

namespace {

using namespace crossdesk;
using namespace crossdesk::shell_protocol;

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
  _putenv_s(name, value ? value : "");
#else
  if (value) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}

struct CapturedFrame {
  std::string remote_id;
  FrameHeader header{};
  std::string payload;
};

class FrameCollector {
 public:
  void Push(const std::string& remote_id, const char* data, std::size_t size) {
    FrameView fv{};
    if (!DecodeFrame(data, size, &fv)) return;
    CapturedFrame cf{};
    cf.remote_id = remote_id;
    cf.header = fv.header;
    if (fv.payload && fv.payload_size > 0) {
      cf.payload.assign(fv.payload, fv.payload_size);
    }
    {
      std::lock_guard lock(mutex_);
      frames_.push_back(std::move(cf));
    }
    cv_.notify_all();
  }

  template <typename Pred>
  bool WaitUntil(Pred&& pred, int timeout_ms = 5000) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return pred(frames_); });
  }

  std::vector<CapturedFrame> Snapshot() const {
    std::lock_guard lock(mutex_);
    return frames_;
  }

  static std::string CollectStreamFrom(const std::vector<CapturedFrame>& fs,
                                       uint32_t session_id, FrameType type) {
    std::string out;
    for (const auto& f : fs) {
      if (f.header.session_id == session_id && f.header.type == type) {
        out.append(f.payload);
      }
    }
    return out;
  }

  std::string CollectStream(uint32_t session_id, FrameType type) const {
    std::lock_guard lock(mutex_);
    return CollectStreamFrom(frames_, session_id, type);
  }

  bool HasFrame(uint32_t session_id, FrameType type) const {
    std::lock_guard lock(mutex_);
    for (const auto& f : frames_) {
      if (f.header.session_id == session_id && f.header.type == type) {
        return true;
      }
    }
    return false;
  }

  void Clear() {
    std::lock_guard lock(mutex_);
    frames_.clear();
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<CapturedFrame> frames_;
};

bool TestConfigCenterRemoteShellPolicy() {
  bool ok = true;
  SetEnvVar("CROSSDECK_REMOTE_SHELL_MODE", nullptr);

  const auto root =
      std::filesystem::temp_directory_path() / "crossdeck-remote-shell-cfg-test";
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  std::filesystem::create_directories(root, ec);
  const auto ini_path = root / "config.ini";

  // 1. Default must be disabled (fail-closed).
  {
    ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
    ok &= Expect(cfg.GetRemoteShellMode() == ConfigCenter::kRemoteShellModeDisabled,
                 "default remote_shell_mode must be Disabled (0)");
    ok &= Expect(!cfg.IsRemoteShellEnabled(),
                 "IsRemoteShellEnabled() must be false by default");
    ok &= Expect(cfg.GetRemoteShellStatusSummary() == "disabled",
                 "default GetRemoteShellStatusSummary() must be disabled");
  }

  // 2. Persist prompt & enabled modes and reload.
  for (int mode :
       {ConfigCenter::kRemoteShellModePrompt,
        ConfigCenter::kRemoteShellModeEnabled,
        ConfigCenter::kRemoteShellModeDisabled}) {
    {
      ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
      ok &= Expect(cfg.SetRemoteShellMode(mode) == 0 &&
                       cfg.GetRemoteShellMode() == mode,
                   "SetRemoteShellMode must persist valid mode");
    }
    {
      ConfigCenter reloaded(ini_path, ConfigCenter::LoadMode::ReadOnly);
      ok &= Expect(reloaded.GetRemoteShellMode() == mode,
                   "reloaded remote_shell_mode must match persisted mode");
    }
  }

  // 3. Invalid value in config.ini falls back to disabled and repairs.
  {
    std::ofstream out(ini_path, std::ios::binary | std::ios::trunc);
    out << "[Settings]\nremote_shell_mode = bogus_value\n";
  }
  {
    ConfigCenter repaired(ini_path, ConfigCenter::LoadMode::RepairFile);
    ok &= Expect(repaired.GetRemoteShellMode() ==
                     ConfigCenter::kRemoteShellModeDisabled,
                 "invalid remote_shell_mode in INI must fall back to disabled");
  }

  // 4. Environment variable override works without mutating persisted INI.
  {
    ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
    SetEnvVar("CROSSDECK_REMOTE_SHELL_MODE", "enabled");
    ok &= Expect(cfg.GetRemoteShellMode() == ConfigCenter::kRemoteShellModeEnabled &&
                     cfg.IsRemoteShellEnabled() &&
                     cfg.GetRemoteShellStatusSummary() == "enabled",
                 "CROSSDECK_REMOTE_SHELL_MODE=enabled env override failed");
    SetEnvVar("CROSSDECK_REMOTE_SHELL_MODE", "prompt");
    ok &= Expect(cfg.GetRemoteShellMode() == ConfigCenter::kRemoteShellModePrompt &&
                     cfg.GetRemoteShellStatusSummary() == "prompt",
                 "CROSSDECK_REMOTE_SHELL_MODE=prompt env override failed");
    // Explicit non-empty invalid env must fail-closed to Disabled even when
    // persisted mode is Enabled.
    ok &= Expect(cfg.SetRemoteShellMode(ConfigCenter::kRemoteShellModeEnabled) == 0,
                 "SetRemoteShellMode(Enabled) must succeed");
    SetEnvVar("CROSSDECK_REMOTE_SHELL_MODE", "bogus_env_mode");
    ok &= Expect(cfg.GetRemoteShellMode() == ConfigCenter::kRemoteShellModeDisabled &&
                     !cfg.IsRemoteShellEnabled() &&
                     cfg.GetRemoteShellStatusSummary() == "disabled",
                 "invalid non-empty CROSSDECK_REMOTE_SHELL_MODE must fail-closed to disabled");
    SetEnvVar("CROSSDECK_REMOTE_SHELL_MODE", nullptr);
    ok &= Expect(cfg.GetRemoteShellMode() == ConfigCenter::kRemoteShellModeEnabled,
                 "clearing CROSSDECK_REMOTE_SHELL_MODE must restore persisted mode");
    ok &= Expect(cfg.SetRemoteShellMode(ConfigCenter::kRemoteShellModeDisabled) == 0,
                 "reset remote_shell_mode back to Disabled");
  }

  std::filesystem::remove_all(root, ec);
  return ok;
}

bool TestSecurityPoliciesAndAudit() {
  bool ok = true;
  FrameCollector collector;
  std::mutex audit_mutex;
  std::vector<std::string> audit_logs;

  ShellRuntime rt(
      [&](const std::string& id, const char* data, std::size_t size) {
        collector.Push(id, data, size);
        return 0;
      },
      [&](bool, const std::string& msg) {
        std::lock_guard lock(audit_mutex);
        audit_logs.push_back(msg);
      });

  // 1. Default Disabled mode strictly rejects Open and Exec.
  {
    OpenRequest open_req{};
    open_req.shell = "bash";
    const auto open_wire = EncodeOpen(1, open_req);
    rt.OnHostFrame("peer-disabled@secret123", open_wire.data(), open_wire.size());
    const auto frames = collector.Snapshot();
    ErrorEvent err{};
    FrameView fv{};
    const auto err_raw = EncodeError(1, kErrorDisabled, "");
    (void)err_raw;
    ok &= Expect(frames.size() == 1 &&
                     frames[0].header.type == FrameType::Error &&
                     frames[0].header.session_id == 1 &&
                     rt.ActiveSessionCount() == 0,
                 "disabled mode must immediately reject Open with Error frame");
    if (!frames.empty()) {
      fv.header = frames[0].header;
      fv.payload = frames[0].payload.data();
      fv.payload_size = frames[0].payload.size();
      ok &= Expect(DecodeError(fv, &err) && err.code == kErrorDisabled,
                   "disabled mode error code must be \"disabled\"");
    }
    collector.Clear();

    ExecRequest exec_req{};
    exec_req.command = "echo should_never_run";
    const auto exec_wire = EncodeExec(2, exec_req);
    rt.OnHostFrame("peer-disabled", exec_wire.data(), exec_wire.size());
    const auto exec_frames = collector.Snapshot();
    ok &= Expect(exec_frames.size() == 1 &&
                     exec_frames[0].header.type == FrameType::Error &&
                     rt.ActiveSessionCount() == 0,
                 "disabled mode must immediately reject Exec");
    collector.Clear();
  }

  // 2. LocalSystem guard rejects even when Enabled.
  {
    rt.SetHostPolicy(RemoteShellMode::Enabled);
    rt.SetForceLocalSystemForTest(true);
    ok &= Expect(!rt.QueryHostCapabilities().allowed,
                 "LocalSystem host must advertise remote_shell_allowed=false");
    OpenRequest open_req{};
    const auto open_wire = EncodeOpen(3, open_req);
    rt.OnHostFrame("peer-sys", open_wire.data(), open_wire.size());
    const auto frames = collector.Snapshot();
    ok &= Expect(frames.size() == 1 &&
                     frames[0].header.type == FrameType::Error &&
                     rt.ActiveSessionCount() == 0,
                 "LocalSystem guard must reject Open");
    if (!frames.empty()) {
      FrameView fv{frames[0].header, frames[0].payload.data(),
                   frames[0].payload.size()};
      ErrorEvent err{};
      ok &= Expect(DecodeError(fv, &err) &&
                       err.code == kErrorLocalSystemForbidden,
                   "LocalSystem error code must be \"local_system_forbidden\"");
    }
    rt.SetForceLocalSystemForTest(false);
    collector.Clear();
  }

  // 3. Prompt mode denies unapproved peer until approved.
  {
    rt.SetHostPolicy(RemoteShellMode::Prompt);
    ExecRequest req{};
    req.command = "echo prompt_ok";
    const auto wire = EncodeExec(10, req);
    rt.OnHostFrame("peer-prompt", wire.data(), wire.size());
    const auto denied = collector.Snapshot();
    ok &= Expect(denied.size() == 1 &&
                     denied[0].header.type == FrameType::Error,
                 "prompt mode must reject unapproved peer with prompt_required");
    if (!denied.empty()) {
      FrameView fv{denied[0].header, denied[0].payload.data(),
                   denied[0].payload.size()};
      ErrorEvent err{};
      ok &= Expect(DecodeError(fv, &err) && err.code == kErrorPromptRequired,
                   "prompt mode error code must be \"prompt_required\"");
    }
    collector.Clear();

    rt.ApprovePeer("peer-prompt");
    rt.OnHostFrame("peer-prompt", wire.data(), wire.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       for (const auto& f : fs) {
                         if (f.header.session_id == 10 &&
                             f.header.type == FrameType::Exit) {
                           return true;
                         }
                       }
                       return false;
                     },
                     5000),
                 "approved peer in prompt mode must execute cleanly");
    collector.Clear();
  }

  // 4. Audit logs must NEVER contain @password suffixes or stdin secrets.
  {
    std::lock_guard lock(audit_mutex);
    for (const auto& line : audit_logs) {
      ok &= Expect(line.find("secret123") == std::string::npos,
                   "audit log must strip @password suffix");
    }
  }

  rt.Shutdown();
  return ok;
}

#if defined(__linux__) && !defined(__ANDROID__)
bool TestLinuxRealPtyInteractiveResizeSigintAndLimits() {
  bool ok = true;
  FrameCollector collector;
  std::mutex audit_mutex;
  std::vector<std::string> audit_logs;

  ShellRuntime rt(
      [&](const std::string& id, const char* data, std::size_t size) {
        collector.Push(id, data, size);
        return 0;
      },
      [&](bool, const std::string& msg) {
        std::lock_guard lock(audit_mutex);
        audit_logs.push_back(msg);
      });
  rt.SetHostPolicy(RemoteShellMode::Enabled);

  // 1. Open real /bin/bash PTY.
  OpenRequest open_req{};
  open_req.shell = "bash";
  open_req.term = "xterm-256color";
  open_req.cols = 80;
  open_req.rows = 24;
  open_req.login = false;
  const auto open_wire = EncodeOpen(100, open_req);
  rt.OnHostFrame("peer-pty", open_wire.data(), open_wire.size());

  ok &= Expect(collector.WaitUntil(
                   [](const auto& fs) {
                     for (const auto& f : fs) {
                       if (f.header.session_id == 100 &&
                           f.header.type == FrameType::Opened) {
                         return true;
                       }
                     }
                     return false;
                   },
                   3000),
               "PTY Open must emit Opened frame");

  // Verify Opened arrives before any Stdout frame.
  {
    const auto fs = collector.Snapshot();
    ok &= Expect(!fs.empty() && fs[0].header.type == FrameType::Opened,
                 "Opened frame must arrive strictly before any Stdout frame");
    if (!fs.empty() && fs[0].header.type == FrameType::Opened) {
      FrameView fv{fs[0].header, fs[0].payload.data(), fs[0].payload.size()};
      OpenedResponse resp{};
      ok &= Expect(DecodeOpened(fv, &resp) && resp.pty && resp.pid > 0 &&
                       resp.platform == "linux" && resp.shell == "bash" &&
                       resp.cols == 80 && resp.rows == 24,
                   "Opened metadata mismatch for Linux bash PTY");
    }
  }

  // 2. Interactive command echo + verify stdin secret never enters audit logs.
  {
    const std::string cmd =
        "echo CROSSDECK_PTY_OK_SUPERSECRET_XYZ\n";
    const auto in_wire = EncodeStdin(100, cmd.data(), cmd.size());
    rt.OnHostFrame("peer-pty", in_wire.data(), in_wire.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       return FrameCollector::CollectStreamFrom(
                                  fs, 100, FrameType::Stdout)
                                  .find("CROSSDECK_PTY_OK_SUPERSECRET_XYZ") !=
                              std::string::npos;
                     },
                     5000),
                 "bash PTY must echo interactive command output");
    std::lock_guard lock(audit_mutex);
    for (const auto& line : audit_logs) {
      ok &= Expect(line.find("SUPERSECRET_XYZ") == std::string::npos,
                   "audit log must NEVER contain stdin plaintext");
    }
  }

  // 3. Resize to 120x40 and verify `stty size` reports `40 120`.
  {
    const auto rz_wire = EncodeResize(100, 120, 40);
    rt.OnHostFrame("peer-pty", rz_wire.data(), rz_wire.size());
    const std::string stty_cmd = "echo SIZE=$(stty size)\n";
    const auto in_wire = EncodeStdin(100, stty_cmd.data(), stty_cmd.size());
    rt.OnHostFrame("peer-pty", in_wire.data(), in_wire.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       return FrameCollector::CollectStreamFrom(
                                  fs, 100, FrameType::Stdout)
                                  .find("SIZE=40 120") != std::string::npos;
                     },
                     5000),
                 "resize(120, 40) must cause stty size to return 40 120");
  }

  // 4. Ctrl+C interrupts `sleep 30` promptly without waiting 30 seconds.
  {
    const auto t0 = std::chrono::steady_clock::now();
    const std::string sleep_cmd = "sleep 30\n";
    const auto in1 = EncodeStdin(100, sleep_cmd.data(), sleep_cmd.size());
    rt.OnHostFrame("peer-pty", in1.data(), in1.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // Send raw Ctrl+C (0x03) over Stdin just like a native SSH client in raw mode.
    const char ctrl_c = 0x03;
    const auto in_ctrlc = EncodeStdin(100, &ctrl_c, 1);
    rt.OnHostFrame("peer-pty", in_ctrlc.data(), in_ctrlc.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const std::string after_cmd = "echo AFTER_CTRL_C_READY\n";
    const auto in2 = EncodeStdin(100, after_cmd.data(), after_cmd.size());
    rt.OnHostFrame("peer-pty", in2.data(), in2.size());
    const bool recovered = collector.WaitUntil(
        [](const auto& fs) {
          return FrameCollector::CollectStreamFrom(fs, 100, FrameType::Stdout)
                     .find("AFTER_CTRL_C_READY") != std::string::npos;
        },
        4000);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    ok &= Expect(recovered && elapsed_ms < 5000,
                 "Ctrl+C must interrupt sleep 30 promptly and restore shell prompt");
  }

  // 5. Explicit Signal(SIGINT) also interrupts `sleep 30`.
  {
    const std::string sleep_cmd = "sleep 30\n";
    const auto in1 = EncodeStdin(100, sleep_cmd.data(), sleep_cmd.size());
    rt.OnHostFrame("peer-pty", in1.data(), in1.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    const auto sig_wire = EncodeSignal(100, "SIGINT");
    rt.OnHostFrame("peer-pty", sig_wire.data(), sig_wire.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const std::string after_cmd = "echo AFTER_SIG_FRAME_READY\n";
    const auto in2 = EncodeStdin(100, after_cmd.data(), after_cmd.size());
    rt.OnHostFrame("peer-pty", in2.data(), in2.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       return FrameCollector::CollectStreamFrom(
                                  fs, 100, FrameType::Stdout)
                                  .find("AFTER_SIG_FRAME_READY") !=
                              std::string::npos;
                     },
                     4000),
                 "Signal(SIGINT) must interrupt foreground sleep 30");
  }

  // 6. Session concurrency limit (max 4 per peer; 5th rejected with limit_exceeded).
  {
    for (uint32_t sid = 101; sid <= 103; ++sid) {
      const auto w = EncodeOpen(sid, open_req);
      rt.OnHostFrame("peer-pty", w.data(), w.size());
    }
    ok &= Expect(rt.ActiveSessionCount() == 4,
                 "4 concurrent PTY sessions per peer should be active");
    const auto overflow = EncodeOpen(104, open_req);
    rt.OnHostFrame("peer-pty", overflow.data(), overflow.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       for (const auto& f : fs) {
                         if (f.header.session_id == 104 &&
                             f.header.type == FrameType::Error) {
                           FrameView fv{f.header, f.payload.data(),
                                        f.payload.size()};
                           ErrorEvent err{};
                           return DecodeError(fv, &err) &&
                                  err.code == kErrorLimitExceeded;
                         }
                       }
                       return false;
                     },
                     2000),
                 "5th concurrent shell session must fail with limit_exceeded");
    for (uint32_t sid = 101; sid <= 103; ++sid) {
      const auto cw = EncodeClose(sid, "done");
      rt.OnHostFrame("peer-pty", cw.data(), cw.size());
    }
  }

  // 7. Clean exit emits Exit(exit_code=0).
  {
    const std::string exit_cmd = "exit 0\n";
    const auto in_exit = EncodeStdin(100, exit_cmd.data(), exit_cmd.size());
    rt.OnHostFrame("peer-pty", in_exit.data(), in_exit.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       for (const auto& f : fs) {
                         if (f.header.session_id == 100 &&
                             f.header.type == FrameType::Exit) {
                           FrameView fv{f.header, f.payload.data(),
                                        f.payload.size()};
                           ExitEvent ev{};
                           return DecodeExit(fv, &ev) && ev.exit_code == 0 &&
                                  !ev.timed_out;
                         }
                       }
                       return false;
                     },
                     4000),
                 "exiting bash with 0 must emit Exit(exit_code=0)");
  }

  rt.Shutdown();
  return ok;
}

bool TestLinuxExecSeparatedStreamsAndTimeout() {
  bool ok = true;
  FrameCollector collector;
  ShellRuntime rt([&](const std::string& id, const char* data, std::size_t size) {
    collector.Push(id, data, size);
    return 0;
  });
  rt.SetHostPolicy(RemoteShellMode::Enabled);

  // 1. Separated stdout / stderr and exact exit_code=42.
  {
    ExecRequest req{};
    req.shell = "sh";
    req.command = "printf 'STDOUT_MARKER_123\\n'; printf 'STDERR_MARKER_456\\n' >&2; exit 42";
    const auto w = EncodeExec(200, req);
    rt.OnHostFrame("peer-exec", w.data(), w.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       for (const auto& f : fs) {
                         if (f.header.session_id == 200 &&
                             f.header.type == FrameType::Exit) {
                           return true;
                         }
                       }
                       return false;
                     },
                     5000),
                 "exec command must complete with Exit frame");

    const std::string out = collector.CollectStream(200, FrameType::Stdout);
    const std::string err = collector.CollectStream(200, FrameType::Stderr);
    ok &= Expect(out.find("STDOUT_MARKER_123") != std::string::npos &&
                     out.find("STDERR_MARKER_456") == std::string::npos,
                 "exec stdout must contain only stdout payload");
    ok &= Expect(err.find("STDERR_MARKER_456") != std::string::npos &&
                     err.find("STDOUT_MARKER_123") == std::string::npos,
                 "exec stderr must contain only stderr payload");

    bool saw_opened_first = false;
    bool exit_ok = false;
    const auto fs = collector.Snapshot();
    for (const auto& f : fs) {
      if (f.header.session_id != 200) continue;
      if (!saw_opened_first) {
        saw_opened_first = (f.header.type == FrameType::Opened);
      }
      if (f.header.type == FrameType::Exit) {
        FrameView fv{f.header, f.payload.data(), f.payload.size()};
        ExitEvent ev{};
        if (DecodeExit(fv, &ev) && ev.exit_code == 42 && !ev.timed_out) {
          exit_ok = true;
        }
      }
    }
    ok &= Expect(saw_opened_first, "exec Opened must arrive before output/exit");
    ok &= Expect(exit_ok, "exec exit_code must be exact (42)");
  }

  // 2. Exec timeout kills long-running child cleanly.
  {
    collector.Clear();
    ExecRequest req{};
    req.shell = "sh";
    req.command = "sleep 30";
    req.timeout_sec = 1;
    const auto t0 = std::chrono::steady_clock::now();
    const auto w = EncodeExec(201, req);
    rt.OnHostFrame("peer-exec", w.data(), w.size());
    bool got_timeout_exit = collector.WaitUntil(
        [](const auto& fs) {
          for (const auto& f : fs) {
            if (f.header.session_id == 201 &&
                f.header.type == FrameType::Exit) {
              FrameView fv{f.header, f.payload.data(), f.payload.size()};
              ExitEvent ev{};
              return DecodeExit(fv, &ev) && ev.timed_out && ev.exit_code == 124;
            }
          }
          return false;
        },
        5000);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    ok &= Expect(got_timeout_exit && elapsed_ms < 4500,
                 "exec timeout_sec=1 must kill process and report timed_out=true, exit_code=124");
  }

  rt.Shutdown();
  return ok;
}

bool TestLinuxDisconnectProcessGroupReaping() {
  bool ok = true;
  FrameCollector collector;
  ShellRuntime rt([&](const std::string& id, const char* data, std::size_t size) {
    collector.Push(id, data, size);
    return 0;
  });
  rt.SetHostPolicy(RemoteShellMode::Enabled);

  OpenRequest open_req{};
  open_req.shell = "bash";
  open_req.login = false;
  const auto w = EncodeOpen(300, open_req);
  rt.OnHostFrame("peer-reap", w.data(), w.size());
  ok &= Expect(collector.WaitUntil(
                   [](const auto& fs) {
                     for (const auto& f : fs) {
                       if (f.header.session_id == 300 &&
                           f.header.type == FrameType::Opened) {
                         return true;
                       }
                     }
                     return false;
                   },
                   3000),
               "reap test PTY must open");

  pid_t shell_pid = 0;
  for (const auto& f : collector.Snapshot()) {
    if (f.header.session_id == 300 && f.header.type == FrameType::Opened) {
      FrameView fv{f.header, f.payload.data(), f.payload.size()};
      OpenedResponse resp{};
      if (DecodeOpened(fv, &resp)) shell_pid = static_cast<pid_t>(resp.pid);
    }
  }
  ok &= Expect(shell_pid > 0, "shell pid must be positive");

  // Spawn a child sleep process inside the PTY session and capture its PID.
  const std::string cmd = "sleep 60 & echo GRANDCHILD_PID=$!\n";
  const auto in = EncodeStdin(300, cmd.data(), cmd.size());
  rt.OnHostFrame("peer-reap", in.data(), in.size());

  pid_t child_pid = 0;
  ok &= Expect(collector.WaitUntil(
                   [&](const auto& fs) {
                     const std::string out = FrameCollector::CollectStreamFrom(
                         fs, 300, FrameType::Stdout);
                     const std::string marker = "GRANDCHILD_PID=";
                     std::size_t pos = 0;
                     while ((pos = out.find(marker, pos)) != std::string::npos) {
                       pos += marker.size();
                       if (pos < out.size() && std::isdigit(static_cast<unsigned char>(out[pos]))) {
                         std::size_t end = pos;
                         while (end < out.size() &&
                                std::isdigit(static_cast<unsigned char>(out[end]))) {
                           ++end;
                         }
                         child_pid = static_cast<pid_t>(
                             std::stol(out.substr(pos, end - pos)));
                         return child_pid > 0;
                       }
                     }
                     return false;
                   },
                   5000),
               "must capture grandchild sleep PID from PTY");

  // Disconnect peer and verify entire process group is reaped cleanly.
  rt.RemovePeer("peer-reap", "peer_disconnected");
  ok &= Expect(rt.ActiveSessionCount() == 0,
               "ActiveSessionCount must drop to 0 after peer disconnect");

  auto is_dead = [](pid_t pid) {
    for (int i = 0; i < 40; ++i) {
      if (::kill(pid, 0) != 0 && errno == ESRCH) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
  };
  ok &= Expect(is_dead(shell_pid), "shell PID must be dead after disconnect");
  ok &= Expect(is_dead(child_pid),
               "grandchild sleep PID in process group must be dead after disconnect");

  rt.Shutdown();
  return ok;
}

bool TestBackpressureNoByteLossAndIdleTimeout() {
  bool ok = true;
  FrameCollector collector;
  std::atomic<int> would_block_budget{6};

  ShellRuntime rt([&](const std::string& id, const char* data, std::size_t size) {
    FrameView fv{};
    if (DecodeFrame(data, size, &fv) && fv.header.type == FrameType::Stdout &&
        fv.payload_size > 0) {
      int prev = would_block_budget.load(std::memory_order_relaxed);
      if (prev > 0 &&
          would_block_budget.compare_exchange_strong(prev, prev - 1)) {
        return ShellRuntime::kSendWouldBlock;  // -3 backpressure simulation
      }
    }
    collector.Push(id, data, size);
    return 0;
  });
  rt.SetHostPolicy(RemoteShellMode::Enabled);

  // 1. Multi-chunk stdout under MiniRtcSendWouldBlock (-3) loses zero bytes.
  {
    ExecRequest req{};
    req.shell = "sh";
    req.command = "i=1; while [ $i -le 2000 ]; do echo LINE_$i; i=$((i+1)); done";
    const auto w = EncodeExec(400, req);
    rt.OnHostFrame("peer-bp", w.data(), w.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       for (const auto& f : fs) {
                         if (f.header.session_id == 400 &&
                             f.header.type == FrameType::Exit) {
                           return true;
                         }
                       }
                       return false;
                     },
                     8000),
                 "backpressure exec must finish cleanly");
    const std::string out = collector.CollectStream(400, FrameType::Stdout);
    std::string expected;
    expected.reserve(24000);
    for (int i = 1; i <= 2000; ++i) {
      expected += "LINE_" + std::to_string(i) + "\n";
    }
    ok &= Expect(out == expected && would_block_budget.load() == 0,
                 "MiniRtcSendWouldBlock (-3) backpressure must deliver exact bytes with 0 loss");
  }

  // 2. Idle timeout closes inactive PTY cleanly.
  {
    collector.Clear();
    rt.SetIdleTimeoutSeconds(1);
    OpenRequest open_req{};
    open_req.shell = "bash";
    open_req.login = false;
    const auto w = EncodeOpen(401, open_req);
    rt.OnHostFrame("peer-idle", w.data(), w.size());
    ok &= Expect(collector.WaitUntil(
                     [](const auto& fs) {
                       for (const auto& f : fs) {
                         if (f.header.session_id == 401 &&
                             f.header.type == FrameType::Opened) {
                           return true;
                         }
                       }
                       return false;
                     },
                     3000),
                 "idle timeout test PTY must open");
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    rt.Tick();
    ok &= Expect(rt.ActiveSessionCount() == 0 &&
                     collector.HasFrame(401, FrameType::Error) &&
                     collector.HasFrame(401, FrameType::Close),
                 "idle PTY must be closed with Error+Close on Tick()");
  }

  rt.Shutdown();
  return ok;
}

bool TestConcurrencyDeadlockFreeAndDetachedDestructionSafety() {
  bool ok = true;

  // 1. P0 #2 regression: DetachPeerForCleanup closure executed off-thread AFTER
  //    ShellRuntime has already been destroyed must never UAF.
  {
    FrameCollector collector;
    std::function<void()> detached_cleanup;
    pid_t shell_pid = 0;
    {
      auto rt = std::make_unique<ShellRuntime>(
          [&](const std::string& id, const char* data, std::size_t size) {
            collector.Push(id, data, size);
            return 0;
          });
      rt->SetHostPolicy(RemoteShellMode::Enabled);

      OpenRequest open_req{};
      open_req.shell = "bash";
      open_req.login = false;
      const auto w = EncodeOpen(500, open_req);
      rt->OnHostFrame("peer-detached-uaf", w.data(), w.size());
      ok &= Expect(collector.WaitUntil(
                       [](const auto& fs) {
                         for (const auto& f : fs) {
                           if (f.header.session_id == 500 &&
                               f.header.type == FrameType::Opened) {
                             return true;
                           }
                         }
                         return false;
                       },
                       3000),
                   "detached UAF test PTY must open");
      for (const auto& f : collector.Snapshot()) {
        if (f.header.session_id == 500 && f.header.type == FrameType::Opened) {
          FrameView fv{f.header, f.payload.data(), f.payload.size()};
          OpenedResponse resp{};
          if (DecodeOpened(fv, &resp)) shell_pid = static_cast<pid_t>(resp.pid);
        }
      }
      ok &= Expect(shell_pid > 0, "detached UAF test shell_pid must be positive");

      detached_cleanup =
          rt->DetachPeerForCleanup("peer-detached-uaf", "peer_disconnected");
      ok &= Expect(static_cast<bool>(detached_cleanup),
                   "DetachPeerForCleanup must return cleanup closure");
      // Destroy ShellRuntime BEFORE invoking detached_cleanup!
      rt.reset();
    }

    std::thread cleanup_thread([fn = std::move(detached_cleanup)]() { fn(); });
    cleanup_thread.join();

    bool dead = false;
    for (int i = 0; i < 60; ++i) {
      if (::kill(shell_pid, 0) != 0 && errno == ESRCH) {
        dead = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    ok &= Expect(dead, "detached PTY process must be reaped after runtime destruction");
  }

  // 2. P0 #1 & P0 #3 regression: concurrent Open/Exec slot contention and
  //    duplicate session IDs racing with DisconnectAll/DetachPeerForCleanup must
  //    never self-deadlock on mutex_, race on NativeShellProcess, or leak sessions.
  {
    FrameCollector collector;
    ShellRuntime rt([&](const std::string& id, const char* data, std::size_t size) {
      collector.Push(id, data, size);
      return 0;
    });
    rt.SetHostPolicy(RemoteShellMode::Enabled);
    rt.SetMaxSessionsPerPeer(2);

    std::atomic<bool> stop{false};
    std::thread opener_a([&]() {
      for (uint32_t i = 0; i < 6; ++i) {
        OpenRequest req{};
        req.shell = "sh";
        req.login = false;
        const auto w = EncodeOpen(1 + (i % 3), req);
        rt.OnHostFrame("peer-race", w.data(), w.size());
      }
    });
    std::thread opener_b([&]() {
      for (uint32_t i = 0; i < 6; ++i) {
        ExecRequest req{};
        req.shell = "sh";
        req.command = "echo RACE_OK";
        req.timeout_sec = 5;
        const auto w = EncodeExec(1 + (i % 3), req);
        rt.OnHostFrame("peer-race", w.data(), w.size());
      }
    });
    std::thread closer([&]() {
      std::vector<std::thread> bg;
      while (!stop.load(std::memory_order_acquire)) {
        if (auto fn = rt.DetachPeerForCleanup("peer-race", "peer_disconnected")) {
          bg.emplace_back([f = std::move(fn)]() { f(); });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
      for (auto& t : bg) {
        if (t.joinable()) t.join();
      }
    });

    opener_a.join();
    opener_b.join();
    stop.store(true, std::memory_order_release);
    closer.join();

    rt.DisconnectAll("race_done");
    ok &= Expect(rt.ActiveSessionCount() == 0,
                 "ActiveSessionCount must be 0 after concurrent open/close race");
    rt.Shutdown();
  }

  return ok;
}
#endif  // defined(__linux__) && !defined(__ANDROID__)

}  // namespace

int main() {
  bool ok = true;
  ok &= TestConfigCenterRemoteShellPolicy();
  ok &= TestSecurityPoliciesAndAudit();
#if defined(__linux__) && !defined(__ANDROID__)
  ok &= TestLinuxRealPtyInteractiveResizeSigintAndLimits();
  ok &= TestLinuxExecSeparatedStreamsAndTimeout();
  ok &= TestLinuxDisconnectProcessGroupReaping();
  ok &= TestBackpressureNoByteLossAndIdleTimeout();
  ok &= TestConcurrencyDeadlockFreeAndDetachedDestructionSafety();
#endif
  if (!ok) {
    std::cerr << "remote_shell_test FAILED\n";
    return 1;
  }
  std::cout << "remote_shell_test PASSED\n";
  return 0;
}
