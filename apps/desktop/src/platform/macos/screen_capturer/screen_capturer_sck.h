/*
 * @Author: DI JUNKUN
 * @Date: 2024-10-17
 * Copyright (c) 2024 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SCREEN_CAPTURER_SCK_H_
#define _SCREEN_CAPTURER_SCK_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <remote_app_protocol.h>

#include "screen_capturer.h"

namespace crossdesk {

struct MacRemoteAppWindowState {
  uint64_t window_id = 0;
  uint32_t pid = 0;
  std::string title;
  std::string app_name;
  // Latest SCWindow.frame / CGWindowBounds in macOS global display points.
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  // Latest even-aligned CVPixelBuffer dimensions in pixels.
  int frame_width = 0;
  int frame_height = 0;
  double scale_factor = 1.0;
  bool closed = false;
  bool minimized = false;
  bool active = false;
  bool maximized = false;
  int frame_left = 0;
  int frame_top = 0;
  int frame_bounds_width = 0;
  int frame_bounds_height = 0;
  bool has_popup = false;
};

class ScreenCapturerSckBackend : public ScreenCapturer {
 public:
  virtual int SetTargetWindow(uint64_t window_id) = 0;
  virtual uint64_t TargetWindowId() const = 0;
  virtual bool GetWindowState(MacRemoteAppWindowState* out_state) const = 0;
};

// Enumerates regular macOS application windows (layer == 0, excluding privacy
// covers and system overlays) without requiring Accessibility permission.
std::vector<RemoteAppWindowInfo> EnumerateMacRemoteAppWindows(
    bool exclude_current_process = false);
bool QueryMacRemoteAppWindowInfo(uint64_t window_id,
                                 RemoteAppWindowInfo* out_info);
bool ActivateMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint = 0);
bool RestoreMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint = 0);
bool MaximizeMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint = 0);
bool CloseMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint = 0);
bool GetCurrentMacRemoteAppFrameBounds(int* left, int* top, int* width,
                                       int* height, bool* has_popup);

class ScreenCapturerSck : public ScreenCapturer {
 public:
  ScreenCapturerSck();
  ~ScreenCapturerSck();

 public:
  int Init(const int fps, cb_desktop_data cb) override;
  const char* CaptureMethod() const override { return "ScreenCaptureKit"; }
  void SetCaptureFrameRate(int fps) override;
  void SetPrivacyController(PrivacyController* privacy) override;
  int Destroy() override;
  int Start(bool show_cursor) override;
  int Stop() override;

  int Pause(int monitor_index) override;
  int Resume(int monitor_index) override;

  int SwitchTo(int monitor_index) override;
  int ResetToInitialMonitor() override;

  std::vector<DisplayInfo> GetDisplayInfoList() override;

  bool RefreshIdleDisplays(const std::function<bool(size_t)>& accept) override;
  bool SetHdrPassthroughEnabled(bool enabled) override;
  bool IsHdrPassthroughEnabled() const override;
  bool IsCurrentDisplayHdr() const override;
  bool GetCurrentDisplayHdrMetadata(
      MiniRtcHdrMetadata* out_metadata) const override;

  // RemoteApp single-window capture controls (0 reverts to display capture).
  int SetTargetWindow(uint64_t window_id);
  uint64_t TargetWindowId() const;
  bool GetWindowState(MacRemoteAppWindowState* out_state) const;

  void OnFrame();

 protected:
  void CleanUp();

 private:
  std::unique_ptr<ScreenCapturerSckBackend> CreateScreenCapturerSck();

 private:
  int _fps = 60;
  cb_desktop_data on_data_;
  unsigned char* nv12_frame_ = nullptr;
  bool inited_ = false;
  uint64_t pending_target_window_id_ = 0;
  bool pending_hdr_passthrough_enabled_ = false;

  // thread
  std::thread capture_thread_;
  std::atomic_bool running_{false};

 private:
  std::unique_ptr<ScreenCapturerSckBackend> screen_capturer_sck_impl_;
  PrivacyController* privacy_ = nullptr;
};
}  // namespace crossdesk
#endif
