/*
 * @Author: DI JUNKUN
 * @Date: 2025-05-07
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SCREEN_CAPTURER_X11_H_
#define _SCREEN_CAPTURER_X11_H_

// forward declarations for X11 types
struct _XDisplay;
typedef struct _XDisplay Display;
typedef unsigned long Window;
struct _XImage;
typedef struct _XImage XImage;

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <remote_app_protocol.h>

#include "screen_capturer.h"

namespace crossdesk {

struct X11EwmhAtoms;

struct X11WindowState {
  uint64_t window_id = 0;
  uint32_t pid = 0;
  std::string title;
  std::string app_name;
  // Visible clipped window bounds in X11 root coordinates.
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  // Actual even-aligned captured frame dimensions.
  int frame_width = 0;
  int frame_height = 0;
  bool closed = false;
  bool minimized = false;
  bool active = false;
  bool maximized = false;
};

class ScreenCapturerX11 : public ScreenCapturer {
 public:
  ScreenCapturerX11();
  ~ScreenCapturerX11();

 public:
  int Init(const int fps, cb_desktop_data cb) override;
  void SetCaptureFrameRate(int fps) override;
  int Destroy() override;
  int Start(bool show_cursor) override;
  int Stop() override;

  int Pause(int monitor_index) override;
  int Resume(int monitor_index) override;

  int SwitchTo(int monitor_index) override;
  int ResetToInitialMonitor() override;

  std::vector<DisplayInfo> GetDisplayInfoList() override;

  using AcceptLayout = std::function<bool(const std::vector<DisplayInfo>&)>;
  bool RefreshDisplays(const AcceptLayout& accept = {}, bool probe_outputs = false);
  static uint64_t DisplayGeneration() { return display_generation_.load(); }
  void SetVideoWanted(bool wanted);
  void SetAllowXWayland(bool allow) { allow_xwayland_ = allow; }

  // RemoteApp single-window capture & X11 EWMH window enumeration/control
  // (no-op / empty on Wayland sessions).
  int SetTargetWindow(uint64_t window_id);
  uint64_t TargetWindowId() const {
    return target_window_id_.load(std::memory_order_acquire);
  }
  bool GetWindowState(X11WindowState* out_state) const;

  static std::vector<RemoteAppWindowInfo> EnumerateWindows(
      bool exclude_current_process = false);
  static bool QueryWindowInfo(uint64_t window_id,
                              RemoteAppWindowInfo* out_info);
  static bool ActivateWindow(uint64_t window_id);
  static bool RestoreWindow(uint64_t window_id);
  static bool MaximizeWindow(uint64_t window_id);
  static bool CloseWindow(uint64_t window_id);

 private:
  void CaptureLoop();
  void Wake();
  void OnFrame();
  bool UpdateTargetWindowRect(uint64_t target_id);
  XImage* ReadImage(int& x11_error);
  void DrawCursor(XImage* image, int x, int y);
  bool ProbeCapture();
  bool ConsumeDisplayEvents();
  bool HandleDisplayEvents();
  void CaptureFailed(const char* reason, int x11_error = 0);

 private:
  Display* display_ = nullptr;
  Window root_ = 0;
  int randr_event_base_ = -1;
  int left_ = 0;
  int top_ = 0;
  int width_ = 0;
  int height_ = 0;
  const int wake_fd_;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> paused_{false};
  std::atomic<bool> video_wanted_{true};
  std::atomic<int> monitor_index_{0};
  int initial_monitor_index_ = 0;
  std::atomic<bool> show_cursor_{true};
  std::atomic<int> fps_{60};
  cb_desktop_data callback_;
  std::vector<DisplayInfo> display_info_list_;
  std::mutex display_info_mutex_;
  int capture_error_count_ = 0;
  bool displays_need_refresh_ = false;
  bool root_fallback_ = false;
  std::chrono::steady_clock::time_point next_display_refresh_{};
  std::chrono::steady_clock::time_point next_recovery_probe_{};
  std::chrono::steady_clock::time_point next_capture_error_log_{};
  bool use_abgr_to_nv12_ = false;
  bool allow_xwayland_ = false;
  inline static std::atomic<uint64_t> display_generation_{0};
  struct SharedImage;
  std::unique_ptr<SharedImage> shared_image_;
  bool shm_available_ = false;
  std::unique_ptr<X11EwmhAtoms> ewmh_atoms_;

  std::vector<uint8_t> nv12_;

  mutable std::mutex window_mutex_;
  std::atomic<uint64_t> target_window_id_{0};
  X11WindowState window_state_{};
  bool window_closed_notified_ = false;
  std::chrono::steady_clock::time_point next_window_meta_poll_{};
};
}  // namespace crossdesk
#endif
