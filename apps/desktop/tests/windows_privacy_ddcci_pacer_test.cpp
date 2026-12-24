#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#define CROSSDESK_SESSION_DEVICE_PACER_ONLY 1
#define CROSSDESK_PRIVACY_DDCCI_POLICY_ONLY 1
#include "features/devices/session_device_manager.h"
#include "platform/windows/privacy/privacy_ddcci_win.h"
#include "platform/windows/privacy/privacy_uiaccess_policy.h"
#include "platform/windows/screen_capturer/bgra_to_nv12_bt709.h"

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

std::filesystem::path FindRepoRoot() {
  std::filesystem::path current = std::filesystem::current_path();
  while (!current.empty()) {
    if (std::filesystem::exists(current / "xmake.lua") &&
        std::filesystem::exists(
            current /
            "apps/desktop/src/platform/windows/privacy/privacy_ddcci_win.h")) {
      return current;
    }
    const auto parent = current.parent_path();
    if (parent == current) break;
    current = parent;
  }
  return {};
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

bool TestAnchoredFramePacerAntiSawtooth() {
  using Clock = std::chrono::steady_clock;
  using ns = std::chrono::nanoseconds;
  using us = std::chrono::microseconds;
  using ms = std::chrono::milliseconds;

  bool ok = true;
  const auto base = Clock::now();
  const auto interval_60 = ns(1'000'000'000LL) / 60;

  // 1. Exact reproduction of the 60->30fps sawtooth lock: 60Hz VSync frames
  //    whose WGC-WARP/GDI readback latency alternates between 10ms and 7ms
  //    (3ms jitter), and also 11ms / 7ms (4ms jitter).
  for (int jitter_ms : {3, 4}) {
    Clock::time_point deadline{};
    int sent = 0;
    for (int i = 0; i < 120; ++i) {
      const auto vsync = base + interval_60 * i;
      const auto proc = ms((i % 2 == 0) ? (7 + jitter_ms) : 7);
      if (crossdesk::AdvanceCapturedFrameDeadline(deadline, vsync + proc, 60)) {
        ++sent;
      }
    }
    ok &= Expect(sent == 120,
                 "60Hz stream with 3-4ms readback jitter must deliver 120/120 "
                 "frames without 30fps sawtooth drops");
  }

  // 2. Sudden 7ms negative phase step on frame 0 -> at most 1 drop, then locks
  //    cleanly at 60fps instead of alternating 30fps.
  {
    Clock::time_point deadline{};
    int sent = 0;
    for (int i = 0; i < 60; ++i) {
      const auto vsync = base + interval_60 * i;
      const auto proc = (i == 0) ? ms(14) : ms(7);
      if (crossdesk::AdvanceCapturedFrameDeadline(deadline, vsync + proc, 60)) {
        ++sent;
      }
    }
    ok &= Expect(sent >= 59,
                 "initial 7ms latency outlier must drop at most 1 frame and "
                 "stay locked at 60fps");
  }

  // 3. Unthrottled 120Hz producer targeting 60fps -> exact 60/120 delivered.
  {
    Clock::time_point deadline{};
    const auto interval_120 = ns(1'000'000'000LL) / 120;
    int sent = 0;
    for (int i = 0; i < 120; ++i) {
      if (crossdesk::AdvanceCapturedFrameDeadline(deadline,
                                                  base + interval_120 * i, 60)) {
        ++sent;
      }
    }
    ok &= Expect(sent == 60,
                 "120Hz input rate-limited to 60fps must deliver exact 60fps");
  }

  // 4. Unthrottled 144Hz producer targeting 60fps -> exact 60/144 delivered.
  {
    Clock::time_point deadline{};
    const auto interval_144 = ns(1'000'000'000LL) / 144;
    int sent = 0;
    for (int i = 0; i < 144; ++i) {
      if (crossdesk::AdvanceCapturedFrameDeadline(deadline,
                                                  base + interval_144 * i, 60)) {
        ++sent;
      }
    }
    ok &= Expect(sent == 60,
                 "144Hz input rate-limited to 60fps must deliver exact 60fps");
  }

  // 5. High-refresh 120fps / 144fps / 240fps targets with bounded jitter.
  for (int target_fps : {120, 144, 240}) {
    Clock::time_point deadline{};
    const auto interval = ns(1'000'000'000LL) / target_fps;
    const auto jitter = interval / 6;  // < interval / 4 tolerance
    int sent = 0;
    for (int i = 0; i < target_fps; ++i) {
      const auto t = base + interval * i + ((i % 2 == 0) ? jitter : ns::zero());
      if (crossdesk::AdvanceCapturedFrameDeadline(deadline, t, target_fps)) {
        ++sent;
      }
    }
    ok &= Expect(sent == target_fps,
                 "high-refresh target with <interval/4 jitter must deliver all frames");
  }

  // 6. Full-interval stall re-anchors to now + interval so immediate bursts
  //    after resume cannot flood the encoder.
  {
    Clock::time_point deadline{};
    ok &= Expect(crossdesk::AdvanceCapturedFrameDeadline(deadline, base, 60),
                 "first frame must pass");
    const auto after_stall = base + ms(500);
    ok &= Expect(
        crossdesk::AdvanceCapturedFrameDeadline(deadline, after_stall, 60),
        "first frame after 500ms stall must pass");
    ok &= Expect(
        !crossdesk::AdvanceCapturedFrameDeadline(deadline, after_stall + ms(2),
                                                 60),
        "immediate burst 2ms after stall resume must be rate-dropped");
    ok &= Expect(
        crossdesk::AdvanceCapturedFrameDeadline(
            deadline, after_stall + interval_60 - us(1500), 60),
        "next frame within tolerance after stall resume must pass");
  }

  // 7. Non-positive fps clamps safely to 1fps without division by zero.
  {
    Clock::time_point deadline{};
    ok &= Expect(crossdesk::AdvanceCapturedFrameDeadline(deadline, base, 0),
                 "fps=0 first frame must pass safely");
    ok &= Expect(
        !crossdesk::AdvanceCapturedFrameDeadline(deadline, base + ms(500), 0),
        "fps=0 must clamp to 1fps and drop 500ms early frame");
    ok &= Expect(
        crossdesk::AdvanceCapturedFrameDeadline(deadline, base + ms(1000), 0),
        "fps=0 must admit frame at 1000ms");
  }

  return ok;
}

bool TestDdcPanelFilteringAndEligibility() {
  using namespace crossdesk;
  bool ok = true;

  // Embedded panel classification.
  ok &= Expect(IsEmbeddedDisplayOutputTechnology(kDdcOutputTechInternal),
               "INTERNAL must be classified as embedded");
  ok &= Expect(
      IsEmbeddedDisplayOutputTechnology(kDdcOutputTechDisplayPortEmbedded),
      "DISPLAYPORT_EMBEDDED must be classified as embedded");
  ok &= Expect(IsEmbeddedDisplayOutputTechnology(kDdcOutputTechLvds),
               "LVDS must be classified as embedded");
  ok &= Expect(IsEmbeddedDisplayOutputTechnology(kDdcOutputTechUdiEmbedded),
               "UDI_EMBEDDED must be classified as embedded");
  ok &= Expect(!IsEmbeddedDisplayOutputTechnology(kDdcOutputTechHdmi),
               "HDMI must not be classified as embedded");
  ok &= Expect(
      !IsEmbeddedDisplayOutputTechnology(kDdcOutputTechDisplayPortExternal),
      "external DisplayPort must not be classified as embedded");

  // 1. Two external physical monitors both supporting VCP 0xD6 + 1 usbmmidd.
  {
    std::vector<DdcMonitorCandidate> monitors{
        {"\\\\.\\DISPLAY1", kDdcOutputTechDisplayPortExternal, false, false,
         true, true, true, kDdcPowerOn},
        {"\\\\.\\DISPLAY2", kDdcOutputTechHdmi, false, false, true, true, true,
         kDdcPowerOn},
        {"\\\\.\\DISPLAY3", kDdcOutputTechIndirectVirtual, true, false, true,
         false, false, 0},
    };
    const auto decision = EvaluateDdcEligibility(monitors);
    ok &= Expect(decision.eligible && decision.active_physical_monitors == 2 &&
                     decision.skipped_virtual_monitors == 1,
                 "all external physical monitors supporting VCP 0xD6 must be "
                 "eligible while skipping virtual screens");
  }

  // 2. Laptop internal panel (even if driver falsely claims VCP 0xD6) -> reject.
  {
    std::vector<DdcMonitorCandidate> monitors{
        {"\\\\.\\DISPLAY1", kDdcOutputTechDisplayPortEmbedded, false, false,
         true, true, true, kDdcPowerOn},
        {"\\\\.\\DISPLAY2", kDdcOutputTechHdmi, false, false, true, true, true,
         kDdcPowerOn},
    };
    const auto decision = EvaluateDdcEligibility(monitors);
    ok &= Expect(!decision.eligible &&
                     decision.reason.find("Embedded/internal") !=
                         std::string::npos,
                 "laptop with embedded panel must be rejected for DDC/CI");
  }

  // 3. Cloned output containing an embedded panel -> reject.
  {
    std::vector<DdcMonitorCandidate> monitors{
        {"\\\\.\\DISPLAY1", kDdcOutputTechHdmi, false, /*has_embedded=*/true,
         true, true, true, kDdcPowerOn},
    };
    const auto decision = EvaluateDdcEligibility(monitors);
    ok &= Expect(!decision.eligible,
                 "cloned source containing embedded panel must be rejected");
  }

  // 4. External monitor/TV without VCP 0xD6 support -> reject.
  {
    std::vector<DdcMonitorCandidate> monitors{
        {"\\\\.\\DISPLAY1", kDdcOutputTechDisplayPortExternal, false, false,
         true, true, true, kDdcPowerOn},
        {"\\\\.\\DISPLAY2", kDdcOutputTechHdmi, false, false, true, true, false,
         0},
    };
    const auto decision = EvaluateDdcEligibility(monitors);
    ok &= Expect(!decision.eligible &&
                     decision.reason.find("0xD6") != std::string::npos,
                 "any physical monitor lacking VCP 0xD6 must reject DDC/CI");
  }

  // 5. Headless system (only virtual displays or empty list) -> reject.
  {
    std::vector<DdcMonitorCandidate> headless_virtual{
        {"\\\\.\\DISPLAY1", kDdcOutputTechIndirectVirtual, true, false, true,
         false, false, 0},
    };
    const auto d1 = EvaluateDdcEligibility(headless_virtual);
    const auto d2 = EvaluateDdcEligibility({});
    ok &= Expect(!d1.eligible && d1.active_physical_monitors == 0 &&
                     d1.skipped_virtual_monitors == 1 && !d2.eligible,
                 "headless host with 0 active physical monitors must reject DDC/CI");
  }

  // 6. Missing topology info -> reject conservatively.
  {
    std::vector<DdcMonitorCandidate> unknown_topo{
        {"\\\\.\\DISPLAY1", 0, false, false, /*has_topology_info=*/false, true,
         true, kDdcPowerOn},
    };
    const auto d = EvaluateDdcEligibility(unknown_topo);
    ok &= Expect(!d.eligible,
                 "missing QueryDisplayConfig topology must reject DDC/CI");
  }

  return ok;
}

bool TestDdcPowerStateMachineRollbackAndRestore() {
  using namespace crossdesk;
  bool ok = true;

  struct Call {
    int handle;
    uint8_t vcp;
    uint32_t value;
  };

  // 1. Success with 0x05 on monitor 1 and 0x04 Standby fallback on monitor 2,
  //    followed by idempotent PowerOnAll (0x01).
  {
    DdcPowerStateMachine<int> sm;
    std::vector<Call> calls;
    std::string error;
    const bool off_ok = sm.PowerOffAll(
        {{10, kDdcPowerOn}, {20, kDdcPowerOn}},
        [&](int h, uint8_t vcp, uint32_t val) {
          calls.push_back({h, vcp, val});
          if (h == 20 && val == kDdcPowerOff) return false;
          return true;
        },
        &error);
    ok &= Expect(off_ok && sm.active() && sm.powered_off().size() == 2 &&
                     sm.powered_off()[0].applied_off_value == kDdcPowerOff &&
                     sm.powered_off()[1].applied_off_value == kDdcPowerStandby,
                 "DDC state machine must fall back from 0x05 to 0x04 per monitor");

    calls.clear();
    const bool on_ok = sm.PowerOnAll([&](int h, uint8_t vcp, uint32_t val) {
      calls.push_back({h, vcp, val});
      return true;
    });
    ok &= Expect(on_ok && !sm.active() && calls.size() == 2 &&
                     calls[0].handle == 20 && calls[0].vcp == kDdcVcpPowerMode &&
                     calls[0].value == kDdcPowerOn && calls[1].handle == 10 &&
                     calls[1].value == kDdcPowerOn,
                 "PowerOnAll must restore VCP 0xD6 = 0x01 in reverse order");

    // Second PowerOnAll is an idempotent no-op.
    calls.clear();
    ok &= Expect(sm.PowerOnAll([&](int h, uint8_t vcp, uint32_t val) {
                   calls.push_back({h, vcp, val});
                   return true;
                 }) && calls.empty(),
                 "repeated PowerOnAll must be an idempotent no-op");
  }

  // 2. Partial failure on monitor 2 (both 0x05 and 0x04 fail) must immediately
  //    roll back monitor 0 and monitor 1 with 0x01.
  {
    DdcPowerStateMachine<int> sm;
    std::vector<Call> calls;
    std::string error;
    const bool off_ok = sm.PowerOffAll(
        {{1, kDdcPowerOn}, {2, kDdcPowerOn}, {3, kDdcPowerOn}},
        [&](int h, uint8_t vcp, uint32_t val) {
          calls.push_back({h, vcp, val});
          if (h == 3 && (val == kDdcPowerOff || val == kDdcPowerStandby)) {
            return false;
          }
          return true;
        },
        &error);
    ok &= Expect(!off_ok && !sm.active() && sm.powered_off().empty() &&
                     !error.empty(),
                 "partial power-off failure must return false and clear active state");
    // Expected sequence: (1,0x05), (2,0x05), (3,0x05), (3,0x04), rollback (2,0x01), (1,0x01).
    ok &= Expect(calls.size() == 6 && calls[4].handle == 2 &&
                     calls[4].value == kDdcPowerOn && calls[5].handle == 1 &&
                     calls[5].value == kDdcPowerOn,
                 "partial failure must roll back already-off monitors with 0x01");
  }

  // 3. Empty target list rejected cleanly.
  {
    DdcPowerStateMachine<int> sm;
    std::string error;
    ok &= Expect(!sm.PowerOffAll({}, [](int, uint8_t, uint32_t) { return true; },
                                 &error) &&
                     !sm.active(),
                 "empty monitor list must fail PowerOffAll cleanly");
  }

  return ok;
}

bool TestInjectionFreeOverlayTierPolicy() {
  using namespace crossdesk;
  bool ok = true;

  PrivacyTierCapabilities caps{};
  caps.uiaccess_available = true;
  caps.local_topmost_available = true;
  const auto sel1 = SelectPrivacyOverlayTier(caps);
  ok &= Expect(sel1.supported && sel1.tier == PrivacyOverlayTier::uiaccess_zbid2,
               "UIAccess must remain preferred Tier 1");

  caps.uiaccess_available = false;
  caps.uiaccess_reason = "service stopped";
  const auto sel2 = SelectPrivacyOverlayTier(caps);
  ok &= Expect(sel2.supported && sel2.tier == PrivacyOverlayTier::local_topmost &&
                   ExpectedWindowBandForTier(sel2.tier) == kPrivacyBandDesktop,
               "fallback without service must select injection-free local_topmost");

  const auto act = ActivatePrivacyOverlayWithFallback(
      [](std::string& err) {
        err = "service unreachable";
        return false;
      },
      [](std::string&) { return true; });
  ok &= Expect(act.active_tier == PrivacyOverlayTier::local_topmost &&
                   act.fell_back && act.uiaccess_error == "service unreachable",
               "runtime fallback must transition cleanly from UIAccess to local_topmost");

  return ok;
}

bool TestBgraToNv12Bt709FullAccuracyAndSimdParity() {
  bool ok = true;

  // 1. Bit-exact parity between SSE2+tail and pure scalar across diverse widths
  //    and non-trivial row strides (covering 0, 2, 4, 6 tail pixels).
  for (int width : {2, 6, 8, 10, 14, 16, 18, 64, 130}) {
    const int height = 10;
    const int src_stride = width * 4 + 12;
    const int y_stride = width + 4;
    const int uv_stride = width + 8;

    std::vector<uint8_t> bgra(static_cast<size_t>(src_stride) * height);
    uint32_t seed = 0x12345678u + static_cast<uint32_t>(width) * 97u;
    for (auto& byte : bgra) {
      seed = seed * 1664525u + 1013904223u;
      byte = static_cast<uint8_t>(seed >> 24);
    }

    std::vector<uint8_t> y_simd(static_cast<size_t>(y_stride) * height, 0xCC);
    std::vector<uint8_t> uv_simd(static_cast<size_t>(uv_stride) * (height / 2),
                                 0xCC);
    std::vector<uint8_t> y_ref(static_cast<size_t>(y_stride) * height, 0xCC);
    std::vector<uint8_t> uv_ref(static_cast<size_t>(uv_stride) * (height / 2),
                                0xCC);

    ok &= Expect(
        crossdesk::ConvertBgraToNv12Bt709Full(
            bgra.data(), src_stride, y_simd.data(), y_stride, uv_simd.data(),
            uv_stride, width, height) == 0,
        "ConvertBgraToNv12Bt709Full must succeed");
    ok &= Expect(
        crossdesk::ConvertBgraToNv12Bt709FullScalar(
            bgra.data(), src_stride, y_ref.data(), y_stride, uv_ref.data(),
            uv_stride, width, height) == 0,
        "ConvertBgraToNv12Bt709FullScalar must succeed");
    ok &= Expect(y_simd == y_ref && uv_simd == uv_ref,
                 "SSE2 and scalar BT.709 Full NV12 outputs must match bit-for-bit");
  }

  // 2. Neutral gray ramp: exact Y == g and neutral UV == (128, 128).
  {
    std::array<uint8_t, 16> block{};
    std::array<uint8_t, 4> y_out{};
    std::array<uint8_t, 2> uv_out{};
    for (int g = 0; g <= 255; ++g) {
      for (size_t i = 0; i < 4; ++i) {
        block[i * 4 + 0] = static_cast<uint8_t>(g);
        block[i * 4 + 1] = static_cast<uint8_t>(g);
        block[i * 4 + 2] = static_cast<uint8_t>(g);
        block[i * 4 + 3] = 255u;
      }
      crossdesk::ConvertBgraToNv12Bt709Full(block.data(), 8, y_out.data(), 2,
                                            uv_out.data(), 2, 2, 2);
      ok &= Expect(y_out[0] == g && uv_out[0] == 128 && uv_out[1] == 128,
                   "BT.709 Full converter must preserve exact neutral gray luma "
                   "and exact neutral chroma (128, 128)");
    }
  }

  // 3. Full RGB cube closed-loop roundtrip against BT.709 Full inverse matrix.
  {
    double max_err = 0.0;
    double sum_err = 0.0;
    size_t samples = 0;
    std::array<uint8_t, 16> block{};
    std::array<uint8_t, 4> y_out{};
    std::array<uint8_t, 2> uv_out{};
    for (int r = 0; r <= 255; r += 15) {
      for (int g = 0; g <= 255; g += 15) {
        for (int b = 0; b <= 255; b += 15) {
          for (size_t i = 0; i < 4; ++i) {
            block[i * 4 + 0] = static_cast<uint8_t>(b);
            block[i * 4 + 1] = static_cast<uint8_t>(g);
            block[i * 4 + 2] = static_cast<uint8_t>(r);
            block[i * 4 + 3] = 255u;
          }
          crossdesk::ConvertBgraToNv12Bt709Full(block.data(), 8, y_out.data(),
                                                2, uv_out.data(), 2, 2, 2);
          const double y = y_out[0] / 255.0;
          const double u = (uv_out[0] - 128.0) / 255.0;
          const double v = (uv_out[1] - 128.0) / 255.0;
          const double dr = std::clamp(y + 1.5748 * v, 0.0, 1.0);
          const double dg =
              std::clamp(y - 0.187324 * u - 0.468124 * v, 0.0, 1.0);
          const double db = std::clamp(y + 1.8556 * u, 0.0, 1.0);
          const double err = std::max({std::abs(dr - r / 255.0),
                                       std::abs(dg - g / 255.0),
                                       std::abs(db - b / 255.0)});
          max_err = std::max(max_err, err);
          sum_err += err;
          ++samples;
        }
      }
    }
    const double mean_err = sum_err / static_cast<double>(samples);
    ok &= Expect(mean_err < 1.0 / 255.0 && max_err < 2.0 / 255.0,
                 "BT.709 Full converter RGB cube roundtrip error must match HLSL");
  }

  return ok;
}

bool TestWindowsPrivacyAndCaptureContracts() {
  bool ok = true;
  const auto root = FindRepoRoot();
  if (!Expect(!root.empty(), "locate repository root")) return false;

  const auto priv_dir = root / "apps/desktop/src/platform/windows/privacy";
  const auto cap_dir = root / "apps/desktop/src/platform/windows/screen_capturer";

  const std::string ddcci_h = ReadFile(priv_dir / "privacy_ddcci_win.h");
  const std::string backend_cpp = ReadFile(priv_dir / "privacy_backend_win.cpp");
  const std::string band_guard_cpp = ReadFile(priv_dir / "privacy_band_guard.cpp");
  const std::string band_dll_cpp = ReadFile(priv_dir / "band_module/main.cpp");
  const std::string display_off_cpp = ReadFile(priv_dir / "privacy_display_off.cpp");
  const std::string wgc_cpp = ReadFile(cap_dir / "screen_capturer_wgc.cpp");
  const std::string wgc_impl_cpp = ReadFile(cap_dir / "wgc_session_impl.cpp");
  const std::string gdi_cpp = ReadFile(cap_dir / "screen_capturer_gdi.cpp");
  const std::string dxgi_cpp = ReadFile(cap_dir / "screen_capturer_dxgi.cpp");
  const std::string sdm_cpp =
      ReadFile(root / "apps/desktop/src/gui/features/devices/session_device_manager.cpp");

  // 1. DDC/CI dynamic dxva2.dll loading, zero static link, no auto* WINAPI ptr.
  ok &= Expect(ddcci_h.find("LoadLibraryW(L\"dxva2.dll\")") != std::string::npos,
               "privacy_ddcci_win.h must load dxva2.dll dynamically");
  ok &= Expect(ddcci_h.find("dxva2.lib") == std::string::npos,
               "privacy_ddcci_win.h must never statically link dxva2.lib");
  ok &= Expect(ddcci_h.find("GetNumberOfPhysicalMonitorsFromHMONITOR") !=
                   std::string::npos &&
                   ddcci_h.find("GetPhysicalMonitorsFromHMONITOR") !=
                       std::string::npos &&
                   ddcci_h.find("DestroyPhysicalMonitors") != std::string::npos &&
                   ddcci_h.find("GetVCPFeatureAndVCPFeatureReply") !=
                       std::string::npos &&
                   ddcci_h.find("SetVCPFeature") != std::string::npos &&
                   ddcci_h.find("inline void DiscardDdcLog(const Args&...)") !=
                       std::string::npos &&
                   ddcci_h.find("SetEvent(hw_state_event_);") !=
                       std::string::npos,
               "privacy_ddcci_win.h must resolve all 5 dxva2 DDC/CI APIs, use "
               "variadic template DiscardDdcLog, and explicitly SetEvent on hw_state_event_");

  // 2. Zero RuntimeBroker copy / QueueUserAPC / process injection anywhere.
  for (const auto& [name, src] :
       std::array<std::pair<const char*, const std::string*>, 3>{
           {{"privacy_backend_win.cpp", &backend_cpp},
            {"privacy_band_guard.cpp", &band_guard_cpp},
            {"band_module/main.cpp", &band_dll_cpp}}}) {
    (void)name;
    ok &= Expect(src->find("RuntimeBroker") == std::string::npos,
                 "Windows privacy code must not copy or spawn RuntimeBroker");
    ok &= Expect(src->find("QueueUserAPC") == std::string::npos,
                 "Windows privacy code must not call QueueUserAPC");
    ok &= Expect(src->find("VirtualAllocEx") == std::string::npos &&
                     src->find("WriteProcessMemory") == std::string::npos,
                 "Windows privacy code must not perform remote memory injection");
  }

  // 3. No persistent CCD database mutation (SDC_SAVE_TO_DATABASE removed).
  ok &= Expect(display_off_cpp.find("SDC_APPLY | SDC_SAVE_TO_DATABASE") ==
                   std::string::npos,
               "privacy_display_off.cpp must never call SDC_SAVE_TO_DATABASE");
  ok &= Expect(display_off_cpp.find("dmDisplayFrequency") != std::string::npos,
               "privacy_display_off.cpp must query and validate dmDisplayFrequency");

  // 4. WGC 3-slot pool, refresh logging, CpuNv12 pool & BT.709 Full tagging.
  ok &= Expect(wgc_impl_cpp.find("CreateFreeThreaded(d3d11_direct_device_, CapturePixelFormat(),\n                                 3, current_size)") !=
                   std::string::npos &&
                   wgc_impl_cpp.find("Recreate(d3d11_direct_device_, CapturePixelFormat(),\n                                3, frame_size)") !=
                       std::string::npos &&
                   wgc_impl_cpp.find("refresh_hz={}") != std::string::npos,
               "wgc_session_impl.cpp must use 3-slot frame pool and log display_refresh_hz_");
  ok &= Expect(wgc_cpp.find("class WgcCpuNv12Pool") != std::string::npos &&
                   wgc_cpp.find("ConvertBgraToNv12Bt709Full") != std::string::npos &&
                   wgc_cpp.find("MiniRtcColorMatrixBt709") != std::string::npos &&
                   wgc_cpp.find("MiniRtcColorRangeFull") != std::string::npos,
               "screen_capturer_wgc.cpp must pool BT.709 Full CpuNv12 frames");
  ok &= Expect(gdi_cpp.find("ConvertBgraToNv12Bt709Full") != std::string::npos &&
                   gdi_cpp.find("MiniRtcColorMatrixBt709") != std::string::npos &&
                   gdi_cpp.find("MiniRtcColorRangeFull") != std::string::npos,
               "screen_capturer_gdi.cpp must emit BT.709 Full CpuNv12 frames");

  // 5. Dual-GPU isolated privacy display requests WGC-WARP before GDI.
  ok &= Expect(dxgi_cpp.find("unsupported isolated virtual output on Intel/NVIDIA system") !=
                   std::string::npos,
               "screen_capturer_dxgi.cpp must route isolated dual-GPU DXGI_ERROR_UNSUPPORTED to WGC-WARP");

  // 6. SessionDeviceManager delegates to anchored fixed-phase pacer.
  ok &= Expect(sdm_cpp.find("AdvanceCapturedFrameDeadline(next_frame_deadline_, now, fps)") !=
                   std::string::npos,
               "session_device_manager.cpp must use AdvanceCapturedFrameDeadline");

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestAnchoredFramePacerAntiSawtooth();
  ok &= TestDdcPanelFilteringAndEligibility();
  ok &= TestDdcPowerStateMachineRollbackAndRestore();
  ok &= TestInjectionFreeOverlayTierPolicy();
  ok &= TestBgraToNv12Bt709FullAccuracyAndSimdParity();
  ok &= TestWindowsPrivacyAndCaptureContracts();
  if (!ok) return 1;
  std::cout << "PASS: Windows privacy DDC/CI, zero-injection overlay, BT.709 "
               "CpuNv12, and anchored frame pacer tests\n";
  return 0;
}
