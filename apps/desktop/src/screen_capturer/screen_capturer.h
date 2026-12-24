/*
 * @Author: DI JUNKUN
 * @Date: 2023-12-15
 * Copyright (c) 2023 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SCREEN_CAPTURER_H_
#define _SCREEN_CAPTURER_H_

#include <chrono>
#include <functional>
#include <string>

#include "display_info.h"
#include "minirtc.h"

namespace crossdesk {

class PrivacyController;

class ScreenCapturer {
 public:
  // HarmonyOS AVScreenCapture supports capture rates up to 60 FPS.
#ifdef __OHOS__
  static constexpr bool kSupportsHighFrameRate = false;
#else
  static constexpr bool kSupportsHighFrameRate = true;
#endif
  // Control-only notification. The next frame starts a new capture sequence.
  static constexpr int kBackendReset = -1;
  // Display geometry/availability changed; keep the session and privacy intent.
  static constexpr int kDisplayTopologyChanged = -2;
  // Offer the last change once after a 15 fps viewer's sampling interval.
  static constexpr auto kFinalFrameRefreshDelay = std::chrono::milliseconds(67);
  // Give joining or recovering viewers another copy of a still desktop.
  static constexpr auto kIdleRefreshInterval = std::chrono::seconds(1);
  // |stream_id| is a logical MiniRTC stream ID (DisplayN), not a platform
  // display name or physical handle. |native_frame| is borrowed for the
  // duration of the callback; retain its owner before using it asynchronously.
  typedef std::function<void(unsigned char* data, int size, int width,
                             int height, const char* stream_id,
                             const MiniRtcNativeVideoFrame* native_frame)>
      cb_desktop_data;

 public:
  virtual ~ScreenCapturer() {}

 public:
  virtual int Init(const int fps, cb_desktop_data cb) = 0;
  virtual void SetPrivacyController(PrivacyController*) {}
  virtual int Destroy() = 0;
  virtual int Start(bool show_cursor) = 0;
  virtual int Stop() = 0;
  virtual int Pause(int monitor_index) = 0;
  virtual int Resume(int monitor_index) = 0;

  virtual std::vector<DisplayInfo> GetDisplayInfoList() = 0;
  virtual int SwitchTo(int monitor_index) = 0;
  virtual int ResetToInitialMonitor() = 0;
  // Append virtual methods to preserve existing WGC plugin vtable slots.
  // Backends without index reporting retain the default primary index.
  virtual int GetCurrentMonitorIndex() const { return 0; }
  // Called on the UI thread. Publish a settled topology only if the host can
  // admit its stream count for the next connection.
  virtual bool RefreshIdleDisplays(const std::function<bool(size_t)>&) { return false; }
  virtual void SetCaptureFrameRate(int fps) {}
  // Name with static lifetime for the active capture backend, or empty if unknown.
  virtual const char* CaptureMethod() const { return ""; }
  // Enable/query true-color 4:4:4 GPU zero-copy capture (e.g. DXGI AYUV).
  // Backends without 4:4:4 support return false and stay on 4:2:0 NV12.
  virtual bool SetTrueColor444Enabled(bool enabled) {
    (void)enabled;
    return false;
  }
  virtual bool IsTrueColor444Enabled() const { return false; }
  // Bind/release an on-demand adaptive virtual display on the logical stream
  // slot without triggering headless physical-return recovery.
  virtual bool BindAdaptiveVirtualDisplay(const std::string& display_name,
                                          int slot = 0) {
    (void)display_name;
    (void)slot;
    return false;
  }
  virtual void ClearAdaptiveVirtualDisplay() {}
  // Enable/query 10-bit HDR GPU zero-copy passthrough (e.g. DXGI FP16 -> P010).
  // Backends without HDR passthrough support return false and keep SDR output.
  virtual bool SetHdrPassthroughEnabled(bool enabled) {
    (void)enabled;
    return false;
  }
  virtual bool IsHdrPassthroughEnabled() const { return false; }
  // Query whether the currently selected capture display is actively in HDR
  // mode (e.g. Windows DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020).
  virtual bool IsCurrentDisplayHdr() const { return false; }
  // Populate static HDR10 metadata for the currently selected display when HDR
  // is active. Returns false when SDR or unavailable.
  virtual bool GetCurrentDisplayHdrMetadata(
      MiniRtcHdrMetadata* out_metadata) const {
    (void)out_metadata;
    return false;
  }
  // Query whether the currently active capture backend can deliver genuine
  // 4:4:4 frames (e.g. Windows DXGI GPU AYUV) without upsampling 4:2:0.
  // Appended at the end to preserve existing WGC plugin vtable slots.
  virtual bool SupportsTrueColor444Capture() const { return false; }
};
}  // namespace crossdesk
#endif
