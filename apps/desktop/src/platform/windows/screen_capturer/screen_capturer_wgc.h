#ifndef _SCREEN_CAPTURER_WGC_H_
#define _SCREEN_CAPTURER_WGC_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "screen_capturer.h"
#include "wgc_session.h"
#include "wgc_plugin_api.h"
#include "wgc_session_impl.h"

namespace crossdesk {

class WgcCpuNv12Frame;
class WgcCpuNv12Pool;

struct WgcFrameBoundsMetadata {
  bool valid = false;
  int32_t left = 0;
  int32_t top = 0;
  int32_t width = 0;
  int32_t height = 0;
  bool has_popup = false;
};

inline thread_local WgcFrameBoundsMetadata current_wgc_frame_bounds{};

class ScopedWgcFrameBounds {
 public:
  explicit ScopedWgcFrameBounds(WgcFrameBoundsMetadata bounds)
      : previous_(current_wgc_frame_bounds) {
    current_wgc_frame_bounds = bounds;
  }
  ~ScopedWgcFrameBounds() { current_wgc_frame_bounds = previous_; }
  ScopedWgcFrameBounds(const ScopedWgcFrameBounds&) = delete;
  ScopedWgcFrameBounds& operator=(const ScopedWgcFrameBounds&) = delete;

 private:
  WgcFrameBoundsMetadata previous_;
};

class ScreenCapturerWgc : public ScreenCapturer,
                          public WgcSession::wgc_session_observer {
 public:
  ScreenCapturerWgc(CrossDeskWgcReadFrameRate read_rate = nullptr,
                    const void* context = nullptr, HWND target_hwnd = nullptr);
  ~ScreenCapturerWgc();

 public:
  bool IsWgcSupported();

  int Init(const int fps, cb_desktop_data cb) override;
  int Destroy() override;
  int Start(bool show_cursor) override;
  int Stop() override;
  int SetCursorCapture(bool enabled);
  int SetTargetWindow(HWND hwnd);
  bool GetWindowState(CrossDeskWgcWindowState* out_state) const;
  void SetPointerRefresh(bool enabled) {
    if (refresh_pointer_.exchange(enabled) != enabled) FrameAvailable();
  }
  void SetNativeOutput(bool enabled);
  void SetSoftwareDevice(bool enabled);
  bool SetTrueColor444Enabled(bool enabled) override;
  bool IsTrueColor444Enabled() const override;
  bool SupportsTrueColor444Capture() const override;
  bool SetHdrPassthroughEnabled(bool enabled) override;
  bool IsHdrPassthroughEnabled() const override;
  bool IsCurrentDisplayHdr() const override;
  bool GetCurrentDisplayHdrMetadata(
      MiniRtcHdrMetadata* out_metadata) const override;
  bool ConsumeLatestDirtyRects(std::vector<CaptureDirtyRect>& out);

  int Pause(int monitor_index) override;
  int Resume(int monitor_index) override;

  std::vector<DisplayInfo> GetDisplayInfoList() override {
    std::lock_guard lock(displays_mutex_);
    return display_info_list_;
  }

  int SwitchTo(int monitor_index) override;
  int ResetToInitialMonitor() override;

  void OnFrame(const WgcSession::wgc_session_frame& frame, int id) override;
  void FrameAvailable() override {
    if (frame_event_ && *frame_event_) SetEvent(frame_event_->get());
  }
  void RepeatFrame(int id,
                   const MiniRtcNativeVideoFrame* native_frame = nullptr) override;
  void OnWindowClosed(int id) override;

 protected:
  void CleanUp();
  int RebuildSessions(int preferred_monitor_index);
  int StartSessions(bool show_cursor);

 private:
  struct WorkerTask {
    std::function<void()> fn;
    std::mutex mutex;
    std::condition_variable cv;
    bool executed = false;
    bool done = false;
  };

  bool EnsureMtaWorkerStartedLocked(std::unique_lock<std::mutex>& lock);
  bool RunOnMta(std::function<void()> fn);
  void StopMtaWorker();
  void WorkerThreadMain();
  bool DrainWorkerTasksOnWorker();
  bool HasPendingWorkerWork() const {
    return worker_work_pending_.load(std::memory_order_acquire);
  }

  bool IsWgcSupportedOnWorker();
  int InitOnWorker(const int fps, cb_desktop_data cb);
  int StartOnWorker(bool show_cursor);
  int StopOnWorker();
  int SetCursorCaptureOnWorker(bool enabled);
  int SetTargetWindowOnWorker(HWND hwnd);
  void SetNativeOutputOnWorker(bool enabled);
  void SetSoftwareDeviceOnWorker(bool enabled, bool changed);
  void SetTrueColor444OnWorker(bool enabled);
  void SetHdrPassthroughOnWorker(bool enabled);
  int PauseOnWorker(int monitor_index);
  int ResumeOnWorker(int monitor_index);
  int SwitchToOnWorker(int monitor_index);
  int ResetToInitialMonitorOnWorker();
  void CleanUpOnWorker();
  int RebuildSessionsOnWorker(int preferred_monitor_index);
  int StartSessionsOnWorker(bool show_cursor);

  void RefreshDisplayBounds(bool resized);
  void RefreshWindowState(
      bool force_bounds_query, int frame_width = -1, int frame_height = -1,
      const WgcFrameBoundsMetadata* frame_bounds = nullptr);
  std::chrono::steady_clock::time_point next_display_check_{};
  std::mutex displays_mutex_;
  std::vector<DisplayInfo> display_info_list_;
  int monitor_index_ = 0;
  int initial_monitor_index_ = 0;
  bool window_mode_ = false;
  HWND target_hwnd_ = nullptr;
  bool last_show_cursor_ = false;
  std::atomic_bool window_closed_{false};
  mutable std::mutex window_state_mutex_;
  CrossDeskWgcWindowState window_state_{};

 private:
  class WgcSessionInfo {
   public:
    std::unique_ptr<WgcSession> session_;
    bool inited_ = false;
    bool running_ = false;
    bool paused_ = false;
  };

  std::vector<WgcSessionInfo> sessions_;

  std::atomic_bool running_{false};
  std::atomic_bool refresh_pointer_{false};
  std::atomic_bool native_output_enabled_{true};
  std::atomic_bool software_device_enabled_{false};
  std::atomic_bool true_color_444_enabled_{false};
  std::atomic_bool hdr_passthrough_enabled_{false};
  std::atomic_bool inited_{false};

  // Persistent MTA worker owning all WinRT/WGC creation, sampling, and teardown
  // so callers on STA GUI threads never cross COM/WinRT apartment boundaries.
  std::mutex worker_mutex_;
  std::condition_variable worker_startup_cv_;
  std::thread worker_thread_;
  std::thread::id worker_thread_id_{};
  std::deque<std::shared_ptr<WorkerTask>> worker_tasks_;
  HANDLE command_event_ = nullptr;
  bool worker_launching_ = false;
  bool worker_started_ = false;
  bool worker_mta_ready_ = false;
  bool worker_stop_requested_ = false;
  bool worker_exited_ = false;
  std::atomic_bool worker_work_pending_{false};
  bool sampling_reset_requested_ = false;

  int fps_ = 60;
  CrossDeskWgcReadFrameRate read_rate_;
  const void* rate_context_;
  std::shared_ptr<winrt::handle> frame_event_ =
      std::make_shared<winrt::handle>(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  int cached_monitor_ = -1;
  bool cached_cursor_embedded_ = false;
  bool cached_frame_is_native_ = false;
  WgcFrameBoundsMetadata cached_frame_bounds_{};

  cb_desktop_data on_data_ = nullptr;

  unsigned char* nv12_frame_ = nullptr;
  unsigned char* nv12_frame_scaled_ = nullptr;
  size_t nv12_buffer_size_ = 0;
  int nv12_width_ = 0;
  int nv12_height_ = 0;

  std::shared_ptr<WgcCpuNv12Pool> cpu_nv12_pool_;
  WgcCpuNv12Frame* cached_cpu_frame_ = nullptr;

  std::mutex frame_mutex_;
  mutable std::mutex dirty_rects_mutex_;
  std::vector<CaptureDirtyRect> latest_dirty_rects_;
};
}  // namespace crossdesk
#endif
