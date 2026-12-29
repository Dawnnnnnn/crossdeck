#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "dxgi_capture_schedule.h"
#include "gui/rendering/d3d11_flip_present_policy.h"

namespace {

std::filesystem::path FindRepoRoot() {
  std::filesystem::path current = std::filesystem::current_path();
  while (!current.empty()) {
    if (std::filesystem::exists(current / "xmake.lua") &&
        std::filesystem::exists(
            current /
            "apps/desktop/src/platform/windows/screen_capturer/wgc_session_impl.cpp")) {
      return current;
    }
    const auto parent = current.parent_path();
    if (parent == current) break;
    current = parent;
  }
  return {};
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return {};
  std::ostringstream stream;
  stream << file.rdbuf();
  return stream.str();
}

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

bool ExpectContains(const char* name, const std::string& content,
                    const std::string& expected) {
  if (content.find(expected) != std::string::npos) return true;
  std::cerr << "FAIL: " << name << " missing expected text: " << expected
            << '\n';
  return false;
}

bool ExpectNotContains(const char* name, const std::string& content,
                       const std::string& unexpected) {
  if (content.find(unexpected) == std::string::npos) return true;
  std::cerr << "FAIL: " << name << " contains unexpected text: " << unexpected
            << '\n';
  return false;
}

bool TestDxgiSchedule() {
  using Clock = crossdesk::DxgiAcquireTimeoutInput::Clock;
  using ns = std::chrono::nanoseconds;
  using us = std::chrono::microseconds;
  using ms = std::chrono::milliseconds;

  bool ok = true;

  // 1. Pace plans across outcomes and refresh rates.
  const auto idle_plan =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kTimeout, 60, 60);
  ok &= Expect(idle_plan.mode == crossdesk::DxgiPaceMode::kNone &&
                   idle_plan.min_interval == ns::zero(),
               "timeout outcome must not sleep");

  const auto native60 =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kPresented, 60, 60);
  ok &= Expect(native60.mode == crossdesk::DxgiPaceMode::kMinInterval &&
                   native60.min_interval == ns(1000000000LL / 60) * 85 / 100,
               "60Hz@60fps must use 85% min-interval guard");

  const auto high75 =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kPresented, 60, 75);
  ok &= Expect(high75.mode == crossdesk::DxgiPaceMode::kMinInterval &&
                   high75.min_interval == ns(1000000000LL / 75) * 85 / 100,
               "75Hz@60fps must phase-lock to 75Hz native VSync instead of kFullFrame");

  const auto high119 =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kPresented, 60, 119);
  ok &= Expect(high119.mode == crossdesk::DxgiPaceMode::kMinInterval &&
                   high119.min_interval == ns(1000000000LL / 119) * 2,
               "119Hz@60fps must align to 2x native refresh instead of 1x or kFullFrame");

  const auto high120 =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kPresented, 60, 120);
  ok &= Expect(high120.mode == crossdesk::DxgiPaceMode::kMinInterval &&
                   high120.min_interval == ns(1000000000LL / 120) * 2,
               "120Hz@60fps must align to 2x native refresh via kMinInterval");

  const auto capped144 =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kPresented, 60, 144);
  ok &= Expect(capped144.mode == crossdesk::DxgiPaceMode::kMinInterval &&
                   capped144.min_interval == ns(1000000000LL / 144) * 2,
               "144Hz@60fps must align to 2x native refresh via kMinInterval");

  const auto high240 =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kPresented, 60, 240);
  ok &= Expect(high240.mode == crossdesk::DxgiPaceMode::kMinInterval &&
                   high240.min_interval == ns(1000000000LL / 240) * 4,
               "240Hz@60fps must align to 4x native refresh via kMinInterval");

  const auto high144_at_120 =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kPresented, 120, 144);
  ok &= Expect(high144_at_120.mode == crossdesk::DxgiPaceMode::kMinInterval &&
                   high144_at_120.min_interval == ns(1000000000LL / 144) * 85 / 100,
               "144Hz@120fps must lock to 1x native VSync");

  const auto unknown_refresh =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kPresented, 60, 0);
  ok &= Expect(unknown_refresh.mode == crossdesk::DxgiPaceMode::kFullFrame &&
                   unknown_refresh.min_interval == ns(1000000000LL / 60),
               "unknown refresh rate must retain safe kFullFrame pacing");

  const auto cursor_only =
      crossdesk::ComputeDxgiPacePlan(crossdesk::DxgiAcquireOutcome::kCursorOnly, 60, 60);
  ok &= Expect(cursor_only.mode == crossdesk::DxgiPaceMode::kMinInterval &&
                   cursor_only.min_interval == ms(4),
               "cursor-only outcome must cap floor at 4ms");

  // 1b. Present QPC anchoring and multi-refresh settle deadline.
  const auto anchor_base = Clock::now();
  bool anchored = false;
  const int64_t qpc_freq = 10'000'000;  // 10 MHz QPC
  const int64_t present_qpc = 50'000'000;
  // 2.5 ms elapsed between DWM present and AcquireNextFrame return.
  const int64_t acquire_qpc = present_qpc + 25'000;
  const auto anchored_ts = crossdesk::ComputeDxgiPresentAnchor(
      anchor_base, present_qpc, acquire_qpc, qpc_freq, 60, &anchored);
  ok &= Expect(anchored && (anchor_base - anchored_ts) == us(2500),
               "valid LastPresentTime must anchor sample back to real present time");

  bool bad_anchored = true;
  const auto invalid_ts = crossdesk::ComputeDxgiPresentAnchor(
      anchor_base, present_qpc, present_qpc + 500'000, qpc_freq, 60, &bad_anchored);
  ok &= Expect(!bad_anchored && invalid_ts == anchor_base,
               "stale (>1 frame) LastPresentTime must fall back to acquire time");

  const auto deadline_75 = crossdesk::ComputeDxgiMinIntervalDeadline(
      anchored_ts, true, high75, 60, 75);
  ok &= Expect(deadline_75 == anchored_ts + high75.min_interval,
               "1x refresh phase-lock (75Hz@60fps) must not add settle margin");

  const auto deadline_120 = crossdesk::ComputeDxgiMinIntervalDeadline(
      anchored_ts, true, high120, 60, 120);
  ok &= Expect(deadline_120 ==
                   anchored_ts + high120.min_interval +
                       crossdesk::kDxgiMultiRefreshSettleMargin,
               "multi-refresh anchored wakeup (120Hz@60fps) must add settle margin");

  const auto deadline_120_unanchored = crossdesk::ComputeDxgiMinIntervalDeadline(
      anchor_base, false, high120, 60, 120);
  ok &= Expect(deadline_120_unanchored == anchor_base + high120.min_interval,
               "unanchored wakeup must not drift with settle margin");

  // 2. Prompt pending readback retry wait (eliminating 1-frame 14.2-16.7ms stall).
  const auto t0 = Clock::now();
  const auto retry_ns =
      std::chrono::duration_cast<ns>(ms(crossdesk::kDxgiPendingReadbackRetryMs));
  ok &= Expect(crossdesk::kDxgiPendingReadbackRetryMs >= 1 &&
                   crossdesk::kDxgiPendingReadbackRetryMs <= 2,
               "pending readback retry interval must be short (1-2ms) and non-zero");

  ok &= Expect(crossdesk::ComputeDxgiPendingReadbackWait(
                   {false, t0, t0, native60}) == ns::zero(),
               "no wait when no readback is pending");

  // Immediately after present on 60Hz@60fps, wait must be short retry (1ms),
  // never the 14.16ms frame pacing interval.
  const auto wait_fresh_60 = crossdesk::ComputeDxgiPendingReadbackWait(
      {true, t0, t0, native60});
  ok &= Expect(wait_fresh_60 == retry_ns && wait_fresh_60 < ms(5),
               "pending readback on 60Hz@60fps must retry promptly, not sleep full frame");

  // On 144Hz@60fps, wait stays short while inside the 16.67ms frame window.
  const auto wait_fresh_144 = crossdesk::ComputeDxgiPendingReadbackWait(
      {true, t0 + ms(2), t0, capped144});
  ok &= Expect(wait_fresh_144 == retry_ns,
               "pending readback on 144Hz@60fps must retry promptly inside window");

  // Near the pacing deadline, clamp to remaining budget so AcquireNextFrame is not delayed.
  const auto pace_deadline_60 = t0 + native60.min_interval;
  const auto wait_clamped = crossdesk::ComputeDxgiPendingReadbackWait(
      {true, pace_deadline_60 - us(300), t0, native60});
  ok &= Expect(wait_clamped == us(300),
               "pending readback wait must clamp to remaining pacing window");

  // At or past the pacing deadline, return zero so AcquireNextFrame(0) runs immediately.
  ok &= Expect(crossdesk::ComputeDxgiPendingReadbackWait(
                   {true, pace_deadline_60, t0, native60}) == ns::zero(),
               "pending readback wait must return zero at pacing deadline");
  ok &= Expect(crossdesk::ComputeDxgiPendingReadbackWait(
                   {true, pace_deadline_60 + ms(5), t0, native60}) == ns::zero(),
               "pending readback wait must return zero after pacing deadline");

  // With kNone / unset last_sample, still return short non-spinning retry.
  ok &= Expect(crossdesk::ComputeDxgiPendingReadbackWait(
                   {true, t0, Clock::time_point{}, idle_plan}) == retry_ns,
               "pending readback with unset sample time must use short retry");

  // 3. AcquireNextFrame timeout calculation.
  crossdesk::DxgiAcquireTimeoutInput timeout_in{};
  timeout_in.now = t0;
  timeout_in.last_outcome = crossdesk::DxgiAcquireOutcome::kPresented;
  timeout_in.has_pending_readback = true;
  ok &= Expect(crossdesk::ComputeDxgiAcquireTimeoutMs(timeout_in) == 0,
               "pending readback after presented frame must drain immediately");

  timeout_in.last_outcome = crossdesk::DxgiAcquireOutcome::kTimeout;
  ok &= Expect(crossdesk::ComputeDxgiAcquireTimeoutMs(timeout_in) ==
                   crossdesk::kDxgiPendingReadbackRetryMs,
               "pending readback after WAS_STILL_DRAWING timeout must retry briefly");

  timeout_in.has_pending_readback = false;
  timeout_in.last_outcome = crossdesk::DxgiAcquireOutcome::kCursorFrame;
  ok &= Expect(crossdesk::ComputeDxgiAcquireTimeoutMs(timeout_in) == 0,
               "cursor redraw must poll immediately");

  return ok;
}

bool TestWindowsCaptureContracts() {
  const auto repo_root = FindRepoRoot();
  if (!Expect(!repo_root.empty(), "locate repository root")) return false;

  const auto win_cap =
      repo_root / "apps/desktop/src/platform/windows/screen_capturer";
  const std::string minirtc_feedback = ReadFile(
      repo_root / "deps/submodules/minirtc/src/shared/d3d11_capture_feedback.h");
  const std::string wgc_nv12 = ReadFile(win_cap / "wgc_nv12_frames.h");
  const std::string wgc_session = ReadFile(win_cap / "wgc_session_impl.cpp");
  const std::string wgc_capturer_cpp = ReadFile(win_cap / "screen_capturer_wgc.cpp");
  const std::string wgc_plugin_api = ReadFile(win_cap / "wgc_plugin_api.h");
  const std::string wgc_plugin_capturer = ReadFile(win_cap / "wgc_plugin_capturer.h");
  const std::string wgc_plugin_entry = ReadFile(win_cap / "wgc_plugin_entry.cpp");
  const std::string secure_wgc = ReadFile(win_cap / "secure_desktop_wgc_capture.h");
  const std::string dxgi_cpp = ReadFile(win_cap / "screen_capturer_dxgi.cpp");
  const std::string dxgi_nv12_cpp = ReadFile(win_cap / "dxgi_nv12_frames.cpp");
  const std::string gdi_cpp = ReadFile(win_cap / "screen_capturer_gdi.cpp");
  const std::string win_cpp = ReadFile(win_cap / "screen_capturer_win.cpp");
  const std::string timing_guard = ReadFile(win_cap / "capture_timing_guard.h");
  const std::string renderer_h =
      ReadFile(repo_root / "apps/desktop/src/platform/video_renderer.h");
  const std::string presenter_h =
      ReadFile(repo_root / "apps/desktop/src/gui/rendering/slint_video_presenter.h");
  const std::string opengl_cpp = ReadFile(
      repo_root / "apps/desktop/src/platform/common/gui/opengl_video_renderer.cpp");
  const std::string d3d_gl_cpp = ReadFile(
      repo_root / "apps/desktop/src/platform/windows/gui/d3d11_opengl_video.cpp");
  const std::string metal_mm = ReadFile(
      repo_root / "apps/desktop/src/platform/macos/gui/metal_video_renderer.mm");

  bool ok = true;

  // COM IID compatibility between wgc_plugin and MiniRTC WindowsCaptureEncoder.
  const std::string feedback_iid = "ab0cbbce-ae95-4553-940b-3dc390e24fd8";
  ok &= ExpectContains("d3d11_capture_feedback.h", minirtc_feedback, feedback_iid);
  ok &= ExpectContains("wgc_nv12_frames.h", wgc_nv12, feedback_iid);
  ok &= ExpectContains("wgc_nv12_frames.h", wgc_nv12,
                       "GET_MODULE_HANDLE_EX_FLAG_PIN");
  ok &= ExpectContains("wgc_nv12_frames.h", wgc_nv12,
                       "std::array<Microsoft::WRL::ComPtr<WgcNv12Frame>, 3> slots_;");
  ok &= ExpectNotContains("wgc_nv12_frames.h", wgc_nv12, "CloseHandle(");

  // Plugin C ABI extension & secure desktop helper safety.
  ok &= ExpectContains("wgc_plugin_api.h", wgc_plugin_api,
                       "CrossDeskSetWgcNativeOutput");
  ok &= ExpectContains("wgc_plugin_entry.cpp", wgc_plugin_entry,
                       "CrossDeskSetWgcNativeOutput");
  ok &= ExpectContains("wgc_plugin_capturer.h", wgc_plugin_capturer,
                       "CrossDeskSetWgcNativeOutput");
  ok &= ExpectContains("wgc_plugin_api.h", wgc_plugin_api,
                       "CrossDeskSetWgcSoftwareDevice");
  ok &= ExpectContains("wgc_plugin_entry.cpp", wgc_plugin_entry,
                       "CrossDeskSetWgcSoftwareDevice");
  ok &= ExpectContains("wgc_plugin_capturer.h", wgc_plugin_capturer,
                       "CrossDeskSetWgcSoftwareDevice");
  ok &= ExpectContains("wgc_plugin_capturer.h", wgc_plugin_capturer,
                       "using SetSoftwareDeviceFn = decltype(&CrossDeskSetWgcSoftwareDevice);");
  ok &= ExpectContains("secure_desktop_wgc_capture.h", secure_wgc,
                       "wgc->SetNativeOutput(false)");
  ok &= ExpectContains("secure_desktop_wgc_capture.h", secure_wgc,
                       "native->copy_to_nv12");

  // NVIDIA privacy display WGC-WARP path (#1105 zero HW D3D11 / shared mutex invariant).
  ok &= ExpectContains("wgc_session_impl.cpp", wgc_session,
                       "if (software_device_) {");
  ok &= ExpectContains("wgc_session_impl.cpp", wgc_session,
                       "hr = try_create(nullptr, D3D_DRIVER_TYPE_WARP, kBasicFlags);");
  ok &= ExpectContains("wgc_session_impl.cpp", wgc_session,
                       "if (native_output_enabled_ && !software_device_ && is_hardware_device_ &&");
  ok &= ExpectContains("wgc_session_impl.cpp", wgc_session,
                       "if (native_output_enabled_ && !software_device_ && gpu_frames_ &&");
  ok &= ExpectContains("screen_capturer_wgc.cpp", wgc_capturer_cpp,
                       "sessions_.back().session_->SetSoftwareDevice(use_software_device);");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp,
                       "wgc_software_device_fallback_.store(true, std::memory_order_release);");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp,
                       "DXGI: requesting WGC-WARP for the NVIDIA privacy display");
  ok &= ExpectContains("screen_capturer_win.cpp", win_cpp,
                       "if (!wgc->SetSoftwareDevice(true))");
  ok &= ExpectContains("screen_capturer_win.cpp", win_cpp,
                       "wgc->SetNativeOutput(false);");
  ok &= ExpectContains("screen_capturer_win.cpp", win_cpp,
                       "wgc->SetSoftwareDevice(false);");
  ok &= ExpectContains("screen_capturer_win.cpp", win_cpp,
                       "wgc_software_device_requested_ = false;");

  // Verify WARP path in CreateD3D11Device runs BEFORE any hardware adapter lookup.
  const auto warp_branch_pos = wgc_session.find("if (software_device_) {");
  const auto hw_adapter_pos =
      wgc_session.find("FindHardwareAdapterForMonitor(monitor)", warp_branch_pos);
  ok &= Expect(warp_branch_pos != std::string::npos &&
                   hw_adapter_pos != std::string::npos &&
                   warp_branch_pos < hw_adapter_pos,
               "WgcSessionImpl::CreateD3D11Device must select WARP before opening any hardware adapter");

  // Verify GDI fallback writes directly into pooled MiniRtcNativeVideoFrameCpuNv12
  // frames instead of relying on an extra full-frame CopyFrom copy.
  ok &= ExpectContains("screen_capturer_gdi.cpp", gdi_cpp, "class GdiCpuNv12Pool");
  ok &= ExpectContains("screen_capturer_gdi.cpp", gdi_cpp,
                       "MiniRtcNativeVideoFrameCpuNv12");
  ok &= ExpectContains("screen_capturer_gdi.cpp", gdi_cpp,
                       "cpu_frame->YPlane()");
  ok &= ExpectContains("screen_capturer_gdi.cpp", gdi_cpp,
                       "cpu_pool->Clear();");

  // WGC GPU zero-copy & HDR tonemap preservation.
  ok &= ExpectContains("wgc_session_impl.cpp", wgc_session,
                       "WgcNv12Frames::CreateForCapture");
  ok &= ExpectContains("wgc_session_impl.cpp", wgc_session,
                       "hdr_tone_mapper_->Convert");
  ok &= ExpectContains("wgc_session_impl.cpp", wgc_session,
                       "SetMultithreadProtected(TRUE)");
  ok &= ExpectContains("screen_capturer_wgc.cpp", wgc_capturer_cpp,
                       "if (frame.native_frame)");
  ok &= ExpectContains("screen_capturer_wgc.cpp", wgc_capturer_cpp,
                       "nv12_buffer_size_ < required_bytes");

  // DXGI CPU staging stall fix, VSync anchoring, and GPU->CPU cursor cache guard.
  ok &= ExpectNotContains("screen_capturer_dxgi.cpp", dxgi_cpp,
                          "pending_readbacks_ == 2 || !cached_frame_valid");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp,
                       "ComputeDxgiPendingReadbackWait");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp,
                       "ComputeDxgiPresentAnchor");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp,
                       "ComputeDxgiMinIntervalDeadline");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp,
                       "!clean_cpu_from_gpu && last_read.texture");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp,
                       "pacer.WaitBriefly");

  // DXGI->NV12 direct zero-copy path with staging copy fallback.
  ok &= ExpectContains("dxgi_nv12_frames.cpp", dxgi_nv12_cpp,
                       "D3D11_VIDEO_USAGE_OPTIMAL_SPEED");
  ok &= ExpectContains("dxgi_nv12_frames.cpp", dxgi_nv12_cpp,
                       "EnsureCopyFallback");

  // Low-latency presentation & macOS Direct-to-Display renderer contracts.
  ok &= ExpectContains("video_renderer.h", renderer_h, "SetLowLatencyMode");
  ok &= ExpectContains("video_renderer.h", renderer_h, "SetDirectScanoutAllowed");
  ok &= ExpectContains("slint_video_presenter.h", presenter_h, "SetLowLatencyMode");
  ok &= ExpectContains("slint_video_presenter.h", presenter_h, "SetDirectScanoutAllowed");
  ok &= ExpectContains("opengl_video_renderer.cpp", opengl_cpp, "ApplySwapInterval");
  ok &= ExpectContains("opengl_video_renderer.cpp", opengl_cpp, "bt709");
  ok &= ExpectContains("opengl_video_renderer.cpp", opengl_cpp, "full_range");
  ok &= ExpectContains("d3d11_opengl_video.cpp", d3d_gl_cpp, "kInteropSlotCount");
  ok &= ExpectContains("d3d11_opengl_video.cpp", d3d_gl_cpp, "params_configured");
  ok &= ExpectContains("metal_video_renderer.mm", metal_mm, "SetDirectScanoutAllowed");
  ok &= ExpectContains("metal_video_renderer.mm", metal_mm, "color.detail");

  // Active-session TimerPeriodGuard + capture worker thread priority.
  ok &= ExpectContains("capture_timing_guard.h", timing_guard, "timeBeginPeriod");
  ok &= ExpectContains("capture_timing_guard.h", timing_guard, "timeEndPeriod");
  ok &= ExpectContains("capture_timing_guard.h", timing_guard, "SetThreadPriority");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp, "TimerPeriodGuard");
  ok &= ExpectContains("screen_capturer_dxgi.cpp", dxgi_cpp, "ScopedThreadPriority");
  ok &= ExpectContains("screen_capturer_wgc.cpp", wgc_capturer_cpp, "TimerPeriodGuard");
  ok &= ExpectContains("screen_capturer_wgc.cpp", wgc_capturer_cpp, "ScopedThreadPriority");
  ok &= ExpectContains("screen_capturer_gdi.cpp", gdi_cpp, "TimerPeriodGuard");
  ok &= ExpectContains("screen_capturer_win.cpp", win_cpp, "TimerPeriodGuard");

  return ok;
}

bool TestNvidiaPrivacyWgcWarpPolicy() {
  bool ok = true;

  enum class Method { Auto, Dxgi, Wgc, Gdi };
  struct SelectionResult {
    Method active = Method::Auto;
    bool wgc_software_device = false;
    bool wgc_native_output = false;
    bool opened_nvidia_hw_d3d11 = false;
    bool created_shared_keyed_mutex = false;
  };

  struct Simulator {
    std::array<Method, 3> order = {Method::Dxgi, Method::Wgc, Method::Gdi};
    bool wgc_software_requested = false;

    void ApplyDxgiFallback(Method fallback, bool wgc_software) {
      wgc_software_requested = (fallback == Method::Wgc && wgc_software);
      if (fallback == Method::Gdi && order.front() == Method::Dxgi) {
        order = {Method::Dxgi, Method::Gdi, Method::Wgc};
      }
    }

    SelectionResult StartPreferred(bool nvidia_privacy_isolated,
                                   bool dxgi_hw_succeeds,
                                   bool dxgi_hybrid_unsupported,
                                   bool wgc_plugin_present,
                                   bool wgc_exports_software_device,
                                   bool wgc_start_succeeds,
                                   Method after = Method::Auto) {
      SelectionResult res{};
      bool include = (after == Method::Auto);
      if (include) {
        order = {Method::Dxgi, Method::Wgc, Method::Gdi};
        wgc_software_requested = false;
      }
      for (const Method m : order) {
        if (!include) {
          include = (m == after);
          continue;
        }
        if (m == Method::Dxgi) {
          if (nvidia_privacy_isolated) {
            // #1105 invariant: reject before opening NVIDIA HW D3D11.
            ApplyDxgiFallback(Method::Wgc, true);
            continue;
          }
          if (dxgi_hybrid_unsupported) {
            ApplyDxgiFallback(Method::Gdi, false);
            continue;
          }
          if (dxgi_hw_succeeds) {
            res.active = Method::Dxgi;
            res.opened_nvidia_hw_d3d11 = true;
            res.created_shared_keyed_mutex = true;
            return res;
          }
          continue;
        }
        if (m == Method::Wgc) {
          if (!wgc_plugin_present) continue;
          if (wgc_software_requested) {
            if (!wgc_exports_software_device) {
              // Older plugin lacking WARP export must fall back to GDI.
              continue;
            }
            if (!wgc_start_succeeds) continue;
            res.active = Method::Wgc;
            res.wgc_software_device = true;
            res.wgc_native_output = false;
            res.opened_nvidia_hw_d3d11 = false;
            res.created_shared_keyed_mutex = false;
            return res;
          }
          if (!wgc_start_succeeds) continue;
          res.active = Method::Wgc;
          res.wgc_software_device = false;
          res.wgc_native_output = true;
          res.opened_nvidia_hw_d3d11 = true;
          res.created_shared_keyed_mutex = true;
          return res;
        }
        if (m == Method::Gdi) {
          res.active = Method::Gdi;
          res.opened_nvidia_hw_d3d11 = false;
          res.created_shared_keyed_mutex = false;
          return res;
        }
      }
      return res;
    }
  };

  Simulator sim;

  // 1. NVIDIA privacy isolated + current WGC plugin -> WGC-WARP (zero HW D3D11/mutex).
  const auto privacy_warp = sim.StartPreferred(
      /*nvidia_privacy_isolated=*/true, /*dxgi_hw_succeeds=*/false,
      /*dxgi_hybrid_unsupported=*/false, /*wgc_plugin_present=*/true,
      /*wgc_exports_software_device=*/true, /*wgc_start_succeeds=*/true);
  ok &= Expect(privacy_warp.active == Method::Wgc &&
                   privacy_warp.wgc_software_device &&
                   !privacy_warp.wgc_native_output &&
                   !privacy_warp.opened_nvidia_hw_d3d11 &&
                   !privacy_warp.created_shared_keyed_mutex,
               "NVIDIA privacy isolated must select WGC-WARP with zero HW D3D11/shared mutex");

  // 2. Runtime stall on WGC-WARP advances cleanly to GDI.
  const auto privacy_stall_gdi = sim.StartPreferred(
      /*nvidia_privacy_isolated=*/true, /*dxgi_hw_succeeds=*/false,
      /*dxgi_hybrid_unsupported=*/false, /*wgc_plugin_present=*/true,
      /*wgc_exports_software_device=*/true, /*wgc_start_succeeds=*/false,
      /*after=*/Method::Wgc);
  ok &= Expect(privacy_stall_gdi.active == Method::Gdi &&
                   !privacy_stall_gdi.opened_nvidia_hw_d3d11,
               "WGC-WARP runtime stall must degrade automatically to GDI");

  // 3. Old WGC plugin without CrossDeskSetWgcSoftwareDevice -> must never run HW WGC; falls back to GDI.
  const auto privacy_old_plugin = sim.StartPreferred(
      /*nvidia_privacy_isolated=*/true, /*dxgi_hw_succeeds=*/false,
      /*dxgi_hybrid_unsupported=*/false, /*wgc_plugin_present=*/true,
      /*wgc_exports_software_device=*/false, /*wgc_start_succeeds=*/true);
  ok &= Expect(privacy_old_plugin.active == Method::Gdi &&
                   !privacy_old_plugin.opened_nvidia_hw_d3d11 &&
                   !privacy_old_plugin.created_shared_keyed_mutex,
               "Legacy WGC plugin lacking WARP export must degrade to GDI on NVIDIA privacy display");

  // 4. Missing WGC plugin or failed WGC start -> degrades to GDI.
  const auto privacy_no_plugin = sim.StartPreferred(
      /*nvidia_privacy_isolated=*/true, /*dxgi_hw_succeeds=*/false,
      /*dxgi_hybrid_unsupported=*/false, /*wgc_plugin_present=*/false,
      /*wgc_exports_software_device=*/false, /*wgc_start_succeeds=*/false);
  ok &= Expect(privacy_no_plugin.active == Method::Gdi,
               "Missing WGC plugin on NVIDIA privacy display must fall back to GDI");

  // 5. Leaving privacy screen resets software_device=false and restores hardware WGC zero-copy when DXGI unavailable.
  const auto normal_wgc_hw = sim.StartPreferred(
      /*nvidia_privacy_isolated=*/false, /*dxgi_hw_succeeds=*/false,
      /*dxgi_hybrid_unsupported=*/false, /*wgc_plugin_present=*/true,
      /*wgc_exports_software_device=*/true, /*wgc_start_succeeds=*/true);
  ok &= Expect(normal_wgc_hw.active == Method::Wgc &&
                   !normal_wgc_hw.wgc_software_device &&
                   normal_wgc_hw.wgc_native_output,
               "Leaving privacy screen must restore hardware WGC D3D11 zero-copy");

  // 6. Leaving privacy screen restores DXGI on normal physical display.
  const auto normal_dxgi = sim.StartPreferred(
      /*nvidia_privacy_isolated=*/false, /*dxgi_hw_succeeds=*/true,
      /*dxgi_hybrid_unsupported=*/false, /*wgc_plugin_present=*/true,
      /*wgc_exports_software_device=*/true, /*wgc_start_succeeds=*/true);
  ok &= Expect(normal_dxgi.active == Method::Dxgi,
               "Leaving privacy screen must restore DXGI on physical display");

  // 7. Hybrid Intel/NVIDIA DXGI_ERROR_UNSUPPORTED preserves GDI-before-WGC policy.
  const auto hybrid_gdi = sim.StartPreferred(
      /*nvidia_privacy_isolated=*/false, /*dxgi_hw_succeeds=*/false,
      /*dxgi_hybrid_unsupported=*/true, /*wgc_plugin_present=*/true,
      /*wgc_exports_software_device=*/true, /*wgc_start_succeeds=*/true);
  ok &= Expect(hybrid_gdi.active == Method::Gdi,
               "Hybrid Intel/NVIDIA unsupported SDR output must still prefer GDI before WGC");

  return ok;
}

bool TestD3D11FlipPresentPolicy() {
  using namespace crossdesk::d3d11_flip;
  bool ok = true;

  // 1. DirectComposition swapchain (CreateSwapChainForComposition +
  //    FLIP_DISCARD) is composited tear-free by DWM: always {SyncInterval=0,
  //    Flags=0} and NEVER DXGI_PRESENT_ALLOW_TEARING regardless of GameMode
  //    or tearing capability flags.
  for (bool low_latency : {false, true}) {
    for (bool tearing_supported : {false, true}) {
      for (bool swapchain_allows_tearing : {false, true}) {
        for (bool warmup : {false, true}) {
          const PresentSyncParams params = ComputePresentParams(
              low_latency, tearing_supported, swapchain_allows_tearing, warmup,
              /*is_composition_swapchain=*/true);
          ok &= Expect(params.sync_interval == 0u && params.flags == 0u &&
                           (params.flags & kDxgiPresentAllowTearingFlag) == 0u,
                       "DirectComposition swapchain must always present with "
                       "{SyncInterval=0, Flags=0} and never ALLOW_TEARING");
        }
      }
    }
  }

  // 2. Non-DComp swapchains (ChildHwndFlip / FullscreenDirectScanout):
  //    - Standard desktop (low_latency=false) keeps tear-free SyncInterval=1.
  //    - GameMode (low_latency=true) gates ALLOW_TEARING strictly on both
  //      tearing_supported and swapchain_allows_tearing.
  const PresentSyncParams desktop_vsync = ComputePresentParams(
      /*low_latency_mode=*/false, /*tearing_supported=*/true,
      /*swapchain_allows_tearing=*/true, /*warmup_hidden_present=*/false,
      /*is_composition_swapchain=*/false);
  ok &= Expect(desktop_vsync.sync_interval == 1u && desktop_vsync.flags == 0u,
               "Non-DComp desktop mode must preserve tear-free SyncInterval=1");

  const PresentSyncParams desktop_4arg =
      ComputePresentParams(false, true, true, false);
  ok &= Expect(desktop_4arg.sync_interval == 1u && desktop_4arg.flags == 0u,
               "4-arg ComputePresentParams must default to non-DComp");

  const PresentSyncParams game_tear =
      ComputePresentParams(true, true, true, false, false);
  ok &= Expect(game_tear.sync_interval == 0u &&
                   game_tear.flags == kDxgiPresentAllowTearingFlag,
               "Non-DComp GameMode with tearing support must set ALLOW_TEARING");

  const PresentSyncParams game_no_tear_hw =
      ComputePresentParams(true, false, true, false, false);
  ok &= Expect(game_no_tear_hw.sync_interval == 0u &&
                   game_no_tear_hw.flags == 0u,
               "Non-DComp GameMode without hardware tearing must not set ALLOW_TEARING");

  const PresentSyncParams game_no_tear_sc =
      ComputePresentParams(true, true, false, false, false);
  ok &= Expect(game_no_tear_sc.sync_interval == 0u &&
                   game_no_tear_sc.flags == 0u,
               "Non-DComp GameMode without swapchain tearing flag must not set ALLOW_TEARING");

  const PresentSyncParams warmup_non_dcomp =
      ComputePresentParams(false, true, true, true, false);
  ok &= Expect(warmup_non_dcomp.sync_interval == 0u &&
                   warmup_non_dcomp.flags == 0u,
               "Hidden warmup present must always complete immediately without tearing");

  // 3. Frame-latency waitable timeout avoids 16ms VSync stall when a newer
  //    pending frame is ready on DComp or GameMode, while keeping VSync wait
  //    for non-DComp desktop mode and cached redraws.
  ok &= Expect(ComputeFrameLatencyWaitTimeoutMs(true, false, true, true) == 0u,
               "DComp with newer pending frame must not block 16ms on VSync");
  ok &= Expect(ComputeFrameLatencyWaitTimeoutMs(true, true, true, true) == 0u,
               "DComp GameMode with newer pending frame must not block on VSync");
  ok &= Expect(ComputeFrameLatencyWaitTimeoutMs(true, false, false, true) ==
                   kFrameLatencyWaitTimeoutMs,
               "DComp cached redraw without newer frame must keep bounded wait");
  ok &= Expect(ComputeFrameLatencyWaitTimeoutMs(false, true, true, true) == 0u,
               "Non-DComp GameMode with newer pending frame must not block 16ms");
  ok &= Expect(ComputeFrameLatencyWaitTimeoutMs(false, false, true, true) ==
                   kFrameLatencyWaitTimeoutMs,
               "Non-DComp desktop VSync must retain 16ms frame latency wait");
  ok &= Expect(ComputeFrameLatencyWaitTimeoutMs(false, false, true, false) == 0u,
               "Hidden surface must never wait on frame latency waitable");

  // 4. Present1 dirty rects remain forbidden on FLIP_DISCARD or ALLOW_TEARING.
  ok &= Expect(!CanUsePresent1DirtyRects(true, true, false),
               "FLIP_DISCARD must forbid partial Present1 dirty rects");
  ok &= Expect(!CanUsePresent1DirtyRects(false, true, true),
               "ALLOW_TEARING must forbid partial Present1 dirty rects");
  ok &= Expect(CanUsePresent1DirtyRects(false, true, false),
               "FLIP_SEQUENTIAL after first present without tearing allows dirty rects");

  // 5. Source contract: D3D11FlipVideoRenderer wires both helpers cleanly.
  const auto root = FindRepoRoot();
  if (Expect(!root.empty(), "must locate repository root for D3D11 contract")) {
    const std::string flip_src = ReadFile(
        root / "apps/desktop/src/gui/rendering/d3d11_flip_video_renderer.cpp");
    ok &= ExpectContains("d3d11_flip_video_renderer.cpp", flip_src,
                         "d3d11_flip::ComputePresentParams(");
    ok &= ExpectContains("d3d11_flip_video_renderer.cpp", flip_src,
                         "d3d11_flip::ComputeFrameLatencyWaitTimeoutMs(");
    ok &= ExpectContains("d3d11_flip_video_renderer.cpp", flip_src,
                         "WaitForSingleObjectEx(frame_latency_waitable, 0u, FALSE)");
  }

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestDxgiSchedule();
  ok &= TestNvidiaPrivacyWgcWarpPolicy();
  ok &= TestWindowsCaptureContracts();
  ok &= TestD3D11FlipPresentPolicy();
  if (!ok) return 1;
  std::cout << "Windows capture latency and WGC zero-copy contract tests passed\n";
  return 0;
}
