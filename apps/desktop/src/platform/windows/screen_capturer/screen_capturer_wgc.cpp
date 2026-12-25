#include "screen_capturer_wgc.h"

#include <Windows.h>
#include <d3d11_4.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <utility>

#include <display_stream_id.h>
#include "bgra_to_nv12_bt709.h"
#include "capture_frame_pacer.h"
#include "capture_timing_guard.h"
#include "cursor_draw.h"
#include "dxgi_capture_schedule.h"
#include "../winrt_apartment.h"
#include "../windows_thread_dpi.h"
#include "captured_cursor_state.h"
#include "display_label.h"
#include "libyuv.h"
#include "rd_log.h"
#include "wgc_window_family.h"
#include "windows_window_picker.h"

namespace crossdesk {

namespace {
BOOL CALLBACK CollectDisplay(HMONITOR monitor, HDC, LPRECT, LPARAM context) {
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  // Discard a partial enumeration while Windows is changing display modes.
  auto& displays = *reinterpret_cast<std::vector<DisplayInfo>*>(context);
  if (!GetMonitorInfoW(monitor, &info)) {
    displays.clear();
    return FALSE;
  }
  const bool primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
  const auto& rect = info.rcMonitor;
  displays.emplace(primary ? displays.begin() : displays.end(), monitor,
                   GetDisplayLabel(info.szDevice), primary,
                   rect.left, rect.top, rect.right, rect.bottom);
  return TRUE;
}

std::vector<DisplayInfo> EnumerateDisplays() {
  ScopedWindowsPhysicalCoordinates coordinates;
  std::vector<DisplayInfo> displays;
  if (!EnumDisplayMonitors(nullptr, nullptr, CollectDisplay,
                           reinterpret_cast<LPARAM>(&displays)))
    displays.clear();
  return displays;
}

// High-resolution frame pacer that wakes immediately when the worker receives
// a control command or shutdown request.
class InterruptibleFramePacer {
 public:
  using Clock = CaptureFramePacer::Clock;

  explicit InterruptibleFramePacer(HANDLE command_event)
      : command_event_(command_event) {
    constexpr DWORD kHighResolution = 0x00000002;
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, kHighResolution,
                                    TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
  }

  ~InterruptibleFramePacer() {
    if (timer_) CloseHandle(timer_);
  }

  InterruptibleFramePacer(const InterruptibleFramePacer&) = delete;
  InterruptibleFramePacer& operator=(const InterruptibleFramePacer&) = delete;

  void Reset() { deadline_ = Clock::time_point{}; }

  void WaitUntil(Clock::time_point target) {
    deadline_ = Clock::time_point{};
    SleepUntil(target);
  }

  void Wait(Clock::time_point frame_started, int fps) {
    const auto now = Clock::now();
    const auto interval = std::chrono::nanoseconds(
        1000000000LL / (std::clamp)(fps > 0 ? fps : 30, 1, 1000));
    if (deadline_ == Clock::time_point{} ||
        frame_started >= deadline_ + interval) {
      deadline_ = frame_started;
    }
    deadline_ += interval;
    if (deadline_ <= now) {
      deadline_ = now;
      return;
    }
    SleepUntil(deadline_);
  }

 private:
  void SleepUntil(Clock::time_point target) {
    const auto now = Clock::now();
    if (target <= now) return;
    LARGE_INTEGER due{};
    const auto ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           target - now)
                           .count() /
                       100;
    due.QuadPart = -(ticks > 0 ? ticks : 1);
    if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
      HANDLE handles[2] = {command_event_, timer_};
      WaitForMultipleObjects(2, handles, FALSE, INFINITE);
      CancelWaitableTimer(timer_);
      return;
    }
    const auto wait_ms = static_cast<DWORD>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            (target - now) + std::chrono::microseconds(999))
            .count());
    WaitForSingleObject(command_event_, wait_ms > 0 ? wait_ms : 1);
  }

  HANDLE command_event_ = nullptr;
  HANDLE timer_ = nullptr;
  Clock::time_point deadline_{};
};
}  // namespace

// Reusable ref-counted CPU NV12 frame pool for WGC software/WARP readback.
// Writes BT.709 Full Range NV12 directly into pooled MiniRtcNativeVideoFrameCpuNv12
// slots to eliminate the extra full-frame memcpy in ScreenCapturerWin and keep
// colorimetry aligned with DXGI GPU zero-copy.
class WgcCpuNv12Pool final
    : public std::enable_shared_from_this<WgcCpuNv12Pool> {
 public:
  static std::shared_ptr<WgcCpuNv12Pool> Create(size_t max_cached_buffers = 4) {
    // Pin wgc_plugin.dll so asynchronously retained descriptors can safely call
    // ReleaseOwner even if ScreenCapturerWgc is torn down during a switch.
    static const bool pinned = [] {
      HMODULE self = nullptr;
      return GetModuleHandleExW(
                 GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                     GET_MODULE_HANDLE_EX_FLAG_PIN,
                 reinterpret_cast<LPCWSTR>(&WgcCpuNv12Pool::Create), &self) !=
             FALSE;
    }();
    (void)pinned;
    return std::shared_ptr<WgcCpuNv12Pool>(
        new WgcCpuNv12Pool(max_cached_buffers));
  }

  WgcCpuNv12Frame* Acquire(uint32_t width, uint32_t height);

  void Clear() {
    std::vector<std::vector<uint8_t>> discarded;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      discarded.swap(free_buffers_);
    }
  }

 private:
  explicit WgcCpuNv12Pool(size_t max_cached_buffers)
      : max_cached_buffers_(max_cached_buffers) {}

  void Recycle(std::vector<uint8_t> storage) {
    if (max_cached_buffers_ == 0 || storage.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (free_buffers_.size() < max_cached_buffers_) {
      free_buffers_.push_back(std::move(storage));
      return;
    }
    auto smallest = std::min_element(
        free_buffers_.begin(), free_buffers_.end(),
        [](const auto& lhs, const auto& rhs) {
          return lhs.capacity() < rhs.capacity();
        });
    if (smallest != free_buffers_.end() &&
        smallest->capacity() < storage.capacity()) {
      *smallest = std::move(storage);
    }
  }

  friend class WgcCpuNv12Frame;

  const size_t max_cached_buffers_;
  std::mutex mutex_;
  std::vector<std::vector<uint8_t>> free_buffers_;
};

class WgcCpuNv12Frame final {
 public:
  uint8_t* YPlane() { return storage_.data(); }
  uint8_t* UvPlane() {
    return storage_.data() + static_cast<size_t>(width_) * height_;
  }
  const MiniRtcNativeVideoFrame* Descriptor() const { return &descriptor_; }
  size_t Size() const { return storage_.size(); }
  uint32_t Width() const { return width_; }
  uint32_t Height() const { return height_; }

  void AddRef() { references_.fetch_add(1, std::memory_order_relaxed); }
  void Release() {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

 private:
  friend class WgcCpuNv12Pool;

  WgcCpuNv12Frame(std::shared_ptr<WgcCpuNv12Pool> pool,
                  std::vector<uint8_t> storage, uint32_t width,
                  uint32_t height)
      : pool_(std::move(pool)),
        storage_(std::move(storage)),
        width_(width),
        height_(height) {
    descriptor_.struct_size = static_cast<uint32_t>(sizeof(descriptor_));
    descriptor_.type = MiniRtcNativeVideoFrameCpuNv12;
    descriptor_.width = width_;
    descriptor_.height = height_;
    descriptor_.payload.cpu_nv12 = {
        storage_.data(),
        storage_.data() + static_cast<size_t>(width_) * height_, width_,
        width_};
    descriptor_.owner = this;
    descriptor_.retain = &RetainOwner;
    descriptor_.release = &ReleaseOwner;
    descriptor_.copy_to_nv12 = &CopyToNv12;
    descriptor_.color_matrix = MiniRtcColorMatrixBt709;
    descriptor_.color_range = MiniRtcColorRangeFull;
    descriptor_.color_transfer = MiniRtcColorTransferSdr;
    descriptor_.bit_depth = MiniRtcVideoBitDepth8;
  }

  ~WgcCpuNv12Frame() {
    if (pool_) {
      pool_->Recycle(std::move(storage_));
    }
  }

  static void RetainOwner(void* owner) {
    static_cast<WgcCpuNv12Frame*>(owner)->AddRef();
  }
  static void ReleaseOwner(void* owner) {
    static_cast<WgcCpuNv12Frame*>(owner)->Release();
  }
  static int CopyToNv12(void* owner, uint8_t* destination,
                        size_t destination_size) {
    auto* frame = static_cast<WgcCpuNv12Frame*>(owner);
    if (!frame || !destination || destination_size < frame->Size()) {
      return -1;
    }
    std::memcpy(destination, frame->storage_.data(), frame->Size());
    return 0;
  }

  std::atomic<uint32_t> references_{1};
  std::shared_ptr<WgcCpuNv12Pool> pool_;
  std::vector<uint8_t> storage_;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  MiniRtcNativeVideoFrame descriptor_{};
};

WgcCpuNv12Frame* WgcCpuNv12Pool::Acquire(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0 || ((width | height) & 1U) != 0 ||
      static_cast<size_t>(width) >
          (std::numeric_limits<size_t>::max)() / height) {
    return nullptr;
  }
  const size_t pixels = static_cast<size_t>(width) * height;
  if (pixels > (std::numeric_limits<size_t>::max)() / 3U * 2U) {
    return nullptr;
  }
  const size_t required_size = pixels * 3U / 2U;

  std::vector<uint8_t> storage;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto best = free_buffers_.end();
    for (auto it = free_buffers_.begin(); it != free_buffers_.end(); ++it) {
      if (it->capacity() < required_size) continue;
      if (best == free_buffers_.end() || it->capacity() < best->capacity()) {
        best = it;
      }
    }
    if (best == free_buffers_.end() && !free_buffers_.empty()) {
      best = std::max_element(
          free_buffers_.begin(), free_buffers_.end(),
          [](const auto& lhs, const auto& rhs) {
            return lhs.capacity() < rhs.capacity();
          });
    }
    if (best != free_buffers_.end()) {
      storage = std::move(*best);
      free_buffers_.erase(best);
    }
  }

  try {
    storage.resize(required_size);
    return new WgcCpuNv12Frame(shared_from_this(), std::move(storage), width,
                               height);
  } catch (...) {
    return nullptr;
  }
}

ScreenCapturerWgc::ScreenCapturerWgc(CrossDeskWgcReadFrameRate read_rate,
                                     const void* context, HWND target_hwnd)
    : window_mode_(target_hwnd != nullptr),
      target_hwnd_(target_hwnd),
      read_rate_(read_rate),
      rate_context_(context),
      cpu_nv12_pool_(WgcCpuNv12Pool::Create()) {
  window_state_.struct_size = static_cast<uint32_t>(sizeof(window_state_));
  if (target_hwnd_) {
    window_state_.hwnd =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target_hwnd_));
  }
}

bool ScreenCapturerWgc::EnsureMtaWorkerStartedLocked(
    std::unique_lock<std::mutex>& lock) {
  if (worker_stop_requested_ || worker_exited_) {
    return false;
  }
  if (worker_started_) {
    return worker_mta_ready_;
  }
  if (worker_launching_) {
    worker_startup_cv_.wait(
        lock, [this] { return worker_started_ || !worker_launching_; });
    return worker_started_ && worker_mta_ready_ && !worker_stop_requested_ &&
           !worker_exited_;
  }

  if (!command_event_) {
    command_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!command_event_) {
      LOG_ERROR("WGC: failed to create MTA worker command event, err={}",
                GetLastError());
      return false;
    }
  }

  worker_launching_ = true;
  try {
    worker_thread_ = std::thread(&ScreenCapturerWgc::WorkerThreadMain, this);
    worker_thread_id_ = worker_thread_.get_id();
  } catch (const std::exception& error) {
    worker_launching_ = false;
    worker_startup_cv_.notify_all();
    LOG_ERROR("WGC: failed to spawn MTA worker thread: {}", error.what());
    return false;
  } catch (...) {
    worker_launching_ = false;
    worker_startup_cv_.notify_all();
    LOG_ERROR("WGC: failed to spawn MTA worker thread");
    return false;
  }

  worker_startup_cv_.wait(
      lock, [this] { return worker_started_ || !worker_launching_; });
  return worker_started_ && worker_mta_ready_ && !worker_stop_requested_ &&
         !worker_exited_;
}

bool ScreenCapturerWgc::RunOnMta(std::function<void()> fn) {
  if (!fn) return true;
  std::shared_ptr<WorkerTask> task;
  {
    std::unique_lock<std::mutex> lock(worker_mutex_);
    if (worker_started_ && std::this_thread::get_id() == worker_thread_id_) {
      lock.unlock();
      fn();
      return true;
    }
    if (!EnsureMtaWorkerStartedLocked(lock)) {
      return false;
    }
    if (worker_stop_requested_ || worker_exited_) {
      return false;
    }
    task = std::make_shared<WorkerTask>();
    task->fn = std::move(fn);
    worker_tasks_.push_back(task);
    worker_work_pending_.store(true, std::memory_order_release);
    SetEvent(command_event_);
  }

  std::unique_lock<std::mutex> task_lock(task->mutex);
  task->cv.wait(task_lock, [&task] { return task->done; });
  return task->executed;
}

void ScreenCapturerWgc::StopMtaWorker() {
  std::thread thread_to_join;
  bool run_local_cleanup = false;
  {
    std::unique_lock<std::mutex> lock(worker_mutex_);
    if (worker_launching_) {
      worker_startup_cv_.wait(
          lock, [this] { return worker_started_ || !worker_launching_; });
    }
    running_.store(false, std::memory_order_release);
    worker_stop_requested_ = true;
    worker_work_pending_.store(true, std::memory_order_release);
    if (command_event_) {
      SetEvent(command_event_);
    }
    if (worker_thread_.joinable()) {
      if (std::this_thread::get_id() != worker_thread_id_) {
        thread_to_join = std::move(worker_thread_);
      }
    } else {
      run_local_cleanup = true;
    }
  }

  FrameAvailable();
  if (thread_to_join.joinable()) {
    thread_to_join.join();
  } else if (run_local_cleanup) {
    CleanUpOnWorker();
  }

  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    worker_thread_id_ = std::thread::id{};
    if (command_event_) {
      CloseHandle(command_event_);
      command_event_ = nullptr;
    }
  }
}

bool ScreenCapturerWgc::DrainWorkerTasksOnWorker() {
  for (;;) {
    std::shared_ptr<WorkerTask> task;
    bool stop_now = false;
    {
      std::lock_guard<std::mutex> lock(worker_mutex_);
      if (!worker_tasks_.empty()) {
        task = std::move(worker_tasks_.front());
        worker_tasks_.pop_front();
      } else {
        stop_now = worker_stop_requested_;
        if (!stop_now) {
          worker_work_pending_.store(false, std::memory_order_release);
          if (command_event_) {
            ResetEvent(command_event_);
          }
        }
      }
    }
    if (!task) {
      return stop_now;
    }

    bool ok = false;
    try {
      if (task->fn) {
        task->fn();
      }
      ok = true;
    } catch (const winrt::hresult_error& error) {
      LOG_ERROR("WGC: unhandled WinRT error in MTA task, hr=0x{:08X}",
                static_cast<uint32_t>(error.code().value));
    } catch (const std::exception& error) {
      LOG_ERROR("WGC: unhandled exception in MTA task: {}", error.what());
    } catch (...) {
      LOG_ERROR("WGC: unhandled unknown exception in MTA task");
    }

    // Release lambda captures before waking the caller so caller-owned stack
    // references cannot outlive task->fn destruction.
    task->fn = nullptr;
    {
      std::lock_guard<std::mutex> task_lock(task->mutex);
      task->executed = ok;
      task->done = true;
      task->cv.notify_all();
    }
  }
}

void ScreenCapturerWgc::WorkerThreadMain() {
  ScopedWinRtApartment apartment;
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    worker_thread_id_ = std::this_thread::get_id();
    worker_mta_ready_ = apartment.ready();
    worker_started_ = true;
    worker_launching_ = false;
    if (!worker_mta_ready_) {
      worker_exited_ = true;
      worker_startup_cv_.notify_all();
      return;
    }
    worker_startup_cv_.notify_all();
  }

  InterruptibleFramePacer pacer(command_event_);
  std::optional<TimerPeriodGuard> timer_period;
  std::optional<ScopedThreadPriority> thread_priority;
  std::chrono::steady_clock::time_point next_repeat{};
  std::chrono::steady_clock::time_point next_poll{};
  CURSORINFO previous{sizeof(CURSORINFO)};
  bool was_sampling = false;

  const auto enter_idle = [&]() {
    if (was_sampling) {
      was_sampling = false;
      pacer.Reset();
      next_repeat = {};
      next_poll = {};
      previous = {sizeof(CURSORINFO)};
      thread_priority.reset();
      timer_period.reset();
    }
  };

  for (;;) {
    if (DrainWorkerTasksOnWorker()) {
      break;
    }

    const bool should_sample =
        running_.load(std::memory_order_acquire) &&
        !(window_mode_ && window_closed_.load(std::memory_order_acquire));

    if (!should_sample) {
      enter_idle();
      WaitForSingleObject(command_event_, INFINITE);
      continue;
    }

    if (!was_sampling || sampling_reset_requested_) {
      sampling_reset_requested_ = false;
      pacer.Reset();
      next_repeat = {};
      next_poll = {};
      previous = {sizeof(CURSORINFO)};
      if (!was_sampling) {
        timer_period.emplace();
        thread_priority.emplace(THREAD_PRIORITY_ABOVE_NORMAL);
        was_sampling = true;
      }
    }

    const DWORD max_idle_wait_ms = window_mode_
        ? DWORD{250}
        : static_cast<DWORD>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  ScreenCapturer::kIdleRefreshInterval)
                  .count());

    if (!refresh_pointer_.load(std::memory_order_relaxed)) {
      HANDLE wait_handles[2] = {command_event_, frame_event_->get()};
      std::chrono::steady_clock::time_point earliest_wake = next_repeat;
      if (next_poll != std::chrono::steady_clock::time_point{} &&
          (earliest_wake == std::chrono::steady_clock::time_point{} ||
           next_poll < earliest_wake)) {
        earliest_wake = next_poll;
      }
      if (earliest_wake == std::chrono::steady_clock::time_point{}) {
        const DWORD wait_ret = WaitForMultipleObjects(
            2, wait_handles, FALSE,
            window_mode_ ? max_idle_wait_ms : INFINITE);
        if (wait_ret == WAIT_OBJECT_0) {
          continue;
        }
      } else {
        const auto now = std::chrono::steady_clock::now();
        if (now < earliest_wake) {
          const auto remaining = earliest_wake - now;
          const auto wait_ms = static_cast<DWORD>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  remaining + std::chrono::microseconds(999))
                  .count());
          const DWORD wait_ret = WaitForMultipleObjects(
              2, wait_handles, FALSE,
              (std::clamp)(wait_ms, DWORD{1}, max_idle_wait_ms));
          if (wait_ret == WAIT_OBJECT_0) {
            continue;
          }
        }
      }
    }

    if (HasPendingWorkerWork()) {
      continue;
    }

    if (!running_.load(std::memory_order_acquire) ||
        (window_mode_ && window_closed_.load(std::memory_order_acquire))) {
      continue;
    }

    const auto started = CaptureFramePacer::Clock::now();
    const int fps = (std::clamp)(
        read_rate_ ? read_rate_(rate_context_) : fps_, 1, 1000);
    bool pointer_changed = false;
    if (refresh_pointer_.load(std::memory_order_relaxed)) {
      CURSORINFO cursor{sizeof(CURSORINFO)};
      if (GetCursorInfo(&cursor)) {
        pointer_changed = CursorImageChanged(previous, cursor);
        previous = cursor;
      }
    } else {
      previous = {sizeof(CURSORINFO)};
    }
    next_repeat = {};
    next_poll = {};
    bool delivered_frame = false;
    bool delivered_cursor_frame = false;
    int active_refresh_hz = 0;
    for (const auto& session : sessions_) {
      if (!session.session_) continue;
      const auto sample = session.session_->Sample(fps, pointer_changed);
      if (sample.next_repeat != std::chrono::steady_clock::time_point{} &&
          (next_repeat == std::chrono::steady_clock::time_point{} ||
           sample.next_repeat < next_repeat)) {
        next_repeat = sample.next_repeat;
      }
      if (sample.next_poll != std::chrono::steady_clock::time_point{} &&
          (next_poll == std::chrono::steady_clock::time_point{} ||
           sample.next_poll < next_poll)) {
        next_poll = sample.next_poll;
      }
      if (sample.delivered_frame) {
        delivered_frame = true;
        active_refresh_hz =
            (std::max)(active_refresh_hz, sample.display_refresh_hz);
      } else if (sample.delivered_cursor_frame) {
        delivered_cursor_frame = true;
      }
    }
    if (window_mode_) {
      RefreshWindowState(false);
      if (window_closed_.load(std::memory_order_acquire)) {
        continue;
      }
      if (target_hwnd_ && IsIconic(target_hwnd_)) {
        std::lock_guard<std::mutex> frame_lock(frame_mutex_);
        cached_monitor_ = -1;
        cached_frame_is_native_ = false;
        cached_frame_bounds_ = {};
        if (cached_cpu_frame_) {
          cached_cpu_frame_->Release();
          cached_cpu_frame_ = nullptr;
        }
      }
    }
    if (HasPendingWorkerWork()) {
      continue;
    }
    const DxgiAcquireOutcome outcome =
        delivered_frame
            ? DxgiAcquireOutcome::kPresented
            : (delivered_cursor_frame ? DxgiAcquireOutcome::kCursorFrame
                                      : DxgiAcquireOutcome::kTimeout);
    const auto pace_plan =
        ComputeDxgiPacePlan(outcome, fps, active_refresh_hz);
    if (pace_plan.mode == DxgiPaceMode::kFullFrame) {
      pacer.Wait(started, fps);
    } else if (pace_plan.mode == DxgiPaceMode::kMinInterval) {
      pacer.WaitUntil(started + pace_plan.min_interval);
    } else {
      // Do not sleep a full frame after idle timeouts or non-producing wakes,
      // so desktop motion wakes capture immediately without beat delay.
      pacer.Reset();
      if (refresh_pointer_.load(std::memory_order_relaxed)) {
        const DWORD poll_ms =
            static_cast<DWORD>((std::clamp)(1000 / (fps * 2), 1, 4));
        HANDLE wait_handles[2] = {command_event_, frame_event_->get()};
        WaitForMultipleObjects(2, wait_handles, FALSE, poll_ms);
      }
    }
  }

  enter_idle();
  // Release all WinRT/WGC sessions on this MTA thread before
  // ~ScopedWinRtApartment() calls RoUninitialize().
  CleanUpOnWorker();

  std::deque<std::shared_ptr<WorkerTask>> leftover;
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    worker_exited_ = true;
    leftover.swap(worker_tasks_);
  }
  for (auto& task : leftover) {
    task->fn = nullptr;
    std::lock_guard<std::mutex> task_lock(task->mutex);
    task->executed = false;
    task->done = true;
    task->cv.notify_all();
  }
}

int ScreenCapturerWgc::SetTargetWindow(HWND hwnd) {
  int ret = -1;
  if (!RunOnMta([this, hwnd, &ret]() { ret = SetTargetWindowOnWorker(hwnd); })) {
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::SetTargetWindowOnWorker(HWND hwnd) {
  if (hwnd != nullptr && (IsCurrentProcessLocalSystem() || !IsWindow(hwnd))) {
    LOG_WARN("WGC: refusing invalid or LocalSystem target window");
    return -1;
  }

  const bool was_running = running_.load(std::memory_order_acquire);
  const bool was_inited = inited_.load(std::memory_order_acquire);
  const bool show_cursor = last_show_cursor_;

  CleanUpOnWorker();
  window_closed_.store(false, std::memory_order_release);
  {
    std::lock_guard lock(window_state_mutex_);
    window_mode_ = (hwnd != nullptr);
    target_hwnd_ = hwnd;
    window_state_ = {};
    window_state_.struct_size = static_cast<uint32_t>(sizeof(window_state_));
    window_state_.hwnd =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target_hwnd_));
  }

  if (was_inited) {
    const int ret = RebuildSessionsOnWorker(0);
    if (ret != 0) return ret;
  }
  if (was_running) {
    return StartOnWorker(show_cursor);
  }
  return 0;
}

bool ScreenCapturerWgc::GetWindowState(
    CrossDeskWgcWindowState* out_state) const {
  if (!out_state) return false;
  const uint32_t caller_size = out_state->struct_size;
  constexpr uint32_t kMinBaseSize = static_cast<uint32_t>(
      offsetof(CrossDeskWgcWindowState, active) +
      sizeof(CrossDeskWgcWindowState::active));
  constexpr uint32_t kMinMaximizedSize = static_cast<uint32_t>(
      offsetof(CrossDeskWgcWindowState, maximized) + sizeof(bool));
  constexpr uint32_t kMinFrameBoundsSize = static_cast<uint32_t>(
      offsetof(CrossDeskWgcWindowState, has_popup) + sizeof(bool));
  if (caller_size != 0 && caller_size < kMinBaseSize) return false;

  HWND hwnd = nullptr;
  CrossDeskWgcWindowState snapshot{};
  {
    std::lock_guard lock(window_state_mutex_);
    if (!window_mode_ || !target_hwnd_) return false;
    hwnd = target_hwnd_;
    snapshot = window_state_;
  }

  const bool alive = IsWindow(hwnd) != FALSE;
  const bool closed =
      window_closed_.load(std::memory_order_acquire) || !alive;
  const bool iconic = !closed && (IsIconic(hwnd) != FALSE);
  const bool maximized = !closed && !iconic && (IsZoomed(hwnd) != FALSE);
  const HWND fg = GetForegroundWindow();
  const bool active =
      !closed && !iconic &&
      (fg == hwnd ||
       (snapshot.has_popup && fg != nullptr &&
        IsWindowInOwnerChainWin32(fg, hwnd)));

  if (!closed && !iconic) {
    RemoteAppRect ext{};
    RemoteAppRect raw{};
    if (QueryWindowsWindowBounds(hwnd, &ext, &raw)) {
      snapshot.left = ext.left;
      snapshot.top = ext.top;
      snapshot.width = ext.width;
      snapshot.height = ext.height;
      snapshot.raw_left = raw.left;
      snapshot.raw_top = raw.top;
      snapshot.raw_width = raw.width;
      snapshot.raw_height = raw.height;
    }
  }
  const bool write_maximized = caller_size >= kMinMaximizedSize;
  const bool write_frame_bounds = caller_size >= kMinFrameBoundsSize;
  if (write_frame_bounds) {
    out_state->struct_size = static_cast<uint32_t>(sizeof(CrossDeskWgcWindowState));
  } else if (write_maximized) {
    out_state->struct_size = kMinMaximizedSize;
  } else {
    out_state->struct_size = caller_size != 0 ? caller_size : kMinBaseSize;
  }
  out_state->hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
  out_state->left = snapshot.left;
  out_state->top = snapshot.top;
  out_state->width = snapshot.width;
  out_state->height = snapshot.height;
  out_state->raw_left = snapshot.raw_left;
  out_state->raw_top = snapshot.raw_top;
  out_state->raw_width = snapshot.raw_width;
  out_state->raw_height = snapshot.raw_height;
  out_state->frame_width = snapshot.frame_width;
  out_state->frame_height = snapshot.frame_height;
  out_state->closed = closed;
  out_state->minimized = iconic;
  out_state->active = active;
  if (write_maximized) {
    out_state->maximized = maximized;
  }
  if (write_frame_bounds) {
    if (!closed && !iconic && snapshot.has_popup &&
        snapshot.frame_bounds_width > 0 && snapshot.frame_bounds_height > 0) {
      out_state->frame_left = snapshot.frame_left;
      out_state->frame_top = snapshot.frame_top;
      out_state->frame_bounds_width = snapshot.frame_bounds_width;
      out_state->frame_bounds_height = snapshot.frame_bounds_height;
      out_state->has_popup = true;
    } else if (!closed && !iconic && snapshot.width > 0 &&
               snapshot.height > 0) {
      out_state->frame_left = snapshot.left;
      out_state->frame_top = snapshot.top;
      out_state->frame_bounds_width = snapshot.width;
      out_state->frame_bounds_height = snapshot.height;
      out_state->has_popup = false;
    } else {
      out_state->frame_left = 0;
      out_state->frame_top = 0;
      out_state->frame_bounds_width = 0;
      out_state->frame_bounds_height = 0;
      out_state->has_popup = false;
    }
  }
  return true;
}

void ScreenCapturerWgc::RefreshWindowState(
    bool force_bounds_query, int frame_width, int frame_height,
    const WgcFrameBoundsMetadata* frame_bounds) {
  if (!window_mode_ || !target_hwnd_) return;
  const auto now = std::chrono::steady_clock::now();
  const bool has_frame_update =
      frame_width >= 0 || frame_height >= 0 || frame_bounds != nullptr;
  if (!force_bounds_query && !has_frame_update && now < next_display_check_) {
    return;
  }
  if (force_bounds_query || now >= next_display_check_) {
    next_display_check_ = now + std::chrono::milliseconds(100);
  }

  const HWND hwnd = target_hwnd_;
  const bool alive = IsWindow(hwnd) != FALSE;
  const bool closed =
      window_closed_.load(std::memory_order_acquire) || !alive;
  const bool iconic = !closed && (IsIconic(hwnd) != FALSE);
  const bool maximized = !closed && !iconic && (IsZoomed(hwnd) != FALSE);
  const HWND fg = GetForegroundWindow();
  const bool active =
      !closed && !iconic &&
      (fg == hwnd ||
       (frame_bounds != nullptr && frame_bounds->has_popup && fg != nullptr &&
        IsWindowInOwnerChainWin32(fg, hwnd)));

  RemoteAppRect ext{};
  RemoteAppRect raw{};
  const bool have_bounds =
      !closed && !iconic && QueryWindowsWindowBounds(hwnd, &ext, &raw);

  {
    std::lock_guard lock(window_state_mutex_);
    window_state_.struct_size = static_cast<uint32_t>(sizeof(window_state_));
    window_state_.hwnd =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    window_state_.closed = closed;
    window_state_.minimized = iconic;
    window_state_.active = active;
    window_state_.maximized = maximized;
    if (have_bounds) {
      window_state_.left = ext.left;
      window_state_.top = ext.top;
      window_state_.width = ext.width;
      window_state_.height = ext.height;
      window_state_.raw_left = raw.left;
      window_state_.raw_top = raw.top;
      window_state_.raw_width = raw.width;
      window_state_.raw_height = raw.height;
    }
    if (frame_width >= 0) window_state_.frame_width = frame_width;
    if (frame_height >= 0) window_state_.frame_height = frame_height;
    if (closed || iconic) {
      window_state_.frame_left = 0;
      window_state_.frame_top = 0;
      window_state_.frame_bounds_width = 0;
      window_state_.frame_bounds_height = 0;
      window_state_.has_popup = false;
    } else if (frame_bounds != nullptr && frame_bounds->valid &&
               frame_bounds->width > 0 && frame_bounds->height > 0) {
      window_state_.frame_left = frame_bounds->left;
      window_state_.frame_top = frame_bounds->top;
      window_state_.frame_bounds_width = frame_bounds->width;
      window_state_.frame_bounds_height = frame_bounds->height;
      window_state_.has_popup = frame_bounds->has_popup;
    } else if (!window_state_.has_popup && have_bounds) {
      window_state_.frame_left = ext.left;
      window_state_.frame_top = ext.top;
      window_state_.frame_bounds_width = ext.width;
      window_state_.frame_bounds_height = ext.height;
    }
  }

  if (have_bounds) {
    std::lock_guard lock(displays_mutex_);
    if (!display_info_list_.empty()) {
      display_info_list_[0].left = ext.left;
      display_info_list_[0].top = ext.top;
      display_info_list_[0].right = ext.right();
      display_info_list_[0].bottom = ext.bottom();
      display_info_list_[0].width = ext.width;
      display_info_list_[0].height = ext.height;
    }
  }
}

int ScreenCapturerWgc::SetCursorCapture(bool enabled) {
  int ret = -1;
  if (!RunOnMta(
          [this, enabled, &ret]() { ret = SetCursorCaptureOnWorker(enabled); })) {
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::SetCursorCaptureOnWorker(bool enabled) {
  last_show_cursor_ = enabled;
  int result = 0;
  for (auto& session : sessions_) {
    if (!session.inited_ || !session.running_ || !session.session_) continue;
    const int ret = session.session_->Start(enabled);
    if (ret != 0) result = ret;
  }
  return result;
}

void ScreenCapturerWgc::SetNativeOutput(bool enabled) {
  native_output_enabled_.store(enabled, std::memory_order_relaxed);
  RunOnMta([this, enabled]() { SetNativeOutputOnWorker(enabled); });
}

void ScreenCapturerWgc::SetNativeOutputOnWorker(bool enabled) {
  const bool effective =
      enabled && !software_device_enabled_.load(std::memory_order_acquire);
  for (auto& session : sessions_) {
    if (session.session_) session.session_->SetNativeOutput(effective);
  }
}

void ScreenCapturerWgc::SetSoftwareDevice(bool enabled) {
  const bool previous =
      software_device_enabled_.exchange(enabled, std::memory_order_acq_rel);
  if (previous == enabled && !inited_.load(std::memory_order_acquire)) {
    return;
  }
  const bool changed = previous != enabled;
  RunOnMta([this, enabled, changed]() {
    SetSoftwareDeviceOnWorker(enabled, changed);
  });
}

void ScreenCapturerWgc::SetSoftwareDeviceOnWorker(bool enabled, bool changed) {
  const bool was_inited = inited_.load(std::memory_order_acquire);
  const bool was_running = running_.load(std::memory_order_acquire);
  const bool show_cursor = last_show_cursor_;
  const bool effective_native =
      !enabled && native_output_enabled_.load(std::memory_order_relaxed);
  for (auto& session : sessions_) {
    if (session.session_) {
      session.session_->SetSoftwareDevice(enabled);
      session.session_->SetNativeOutput(effective_native);
    }
  }
  if (changed && was_inited && !sessions_.empty()) {
    if (RebuildSessionsOnWorker(monitor_index_) == 0 && was_running) {
      StartOnWorker(show_cursor);
    }
  }
}

bool ScreenCapturerWgc::SetTrueColor444Enabled(bool enabled) {
  if (enabled && software_device_enabled_.load(std::memory_order_acquire)) {
    true_color_444_enabled_.store(false, std::memory_order_release);
    return false;
  }
  true_color_444_enabled_.store(enabled, std::memory_order_release);
  RunOnMta([this, enabled]() { SetTrueColor444OnWorker(enabled); });
  return true;
}

void ScreenCapturerWgc::SetTrueColor444OnWorker(bool enabled) {
  for (auto& session : sessions_) {
    if (session.session_) session.session_->SetTrueColor444Enabled(enabled);
  }
}

bool ScreenCapturerWgc::IsTrueColor444Enabled() const {
  return true_color_444_enabled_.load(std::memory_order_acquire) &&
         SupportsTrueColor444Capture();
}

bool ScreenCapturerWgc::SupportsTrueColor444Capture() const {
  if (software_device_enabled_.load(std::memory_order_acquire) ||
      !native_output_enabled_.load(std::memory_order_relaxed)) {
    return false;
  }
  if (!inited_.load(std::memory_order_acquire)) return true;
  bool supported = false;
  if (!const_cast<ScreenCapturerWgc*>(this)->RunOnMta([this, &supported]() {
        if (monitor_index_ >= 0 &&
            monitor_index_ < static_cast<int>(sessions_.size()) &&
            sessions_[monitor_index_].session_) {
          supported = sessions_[monitor_index_].session_->SupportsTrueColor444();
        }
      })) {
    return false;
  }
  return supported;
}

bool ScreenCapturerWgc::SetHdrPassthroughEnabled(bool enabled) {
  hdr_passthrough_enabled_.store(enabled, std::memory_order_release);
  RunOnMta([this, enabled]() { SetHdrPassthroughOnWorker(enabled); });
  return true;
}

void ScreenCapturerWgc::SetHdrPassthroughOnWorker(bool enabled) {
  for (auto& session : sessions_) {
    if (session.session_) session.session_->SetHdrPassthroughEnabled(enabled);
  }
}

bool ScreenCapturerWgc::IsHdrPassthroughEnabled() const {
  return hdr_passthrough_enabled_.load(std::memory_order_acquire);
}

bool ScreenCapturerWgc::IsCurrentDisplayHdr() const {
  if (window_mode_) return false;
  bool is_hdr = false;
  if (!const_cast<ScreenCapturerWgc*>(this)->RunOnMta([this, &is_hdr]() {
        if (monitor_index_ >= 0 &&
            monitor_index_ < static_cast<int>(sessions_.size()) &&
            sessions_[monitor_index_].session_) {
          is_hdr = sessions_[monitor_index_].session_->IsCurrentDisplayHdr();
        }
      })) {
    return false;
  }
  return is_hdr;
}

bool ScreenCapturerWgc::GetCurrentDisplayHdrMetadata(
    MiniRtcHdrMetadata* out_metadata) const {
  if (!out_metadata) return false;
  *out_metadata = {};
  if (window_mode_) return false;
  bool ok = false;
  if (!const_cast<ScreenCapturerWgc*>(this)->RunOnMta(
          [this, out_metadata, &ok]() {
            if (monitor_index_ >= 0 &&
                monitor_index_ < static_cast<int>(sessions_.size()) &&
                sessions_[monitor_index_].session_) {
              ok = sessions_[monitor_index_]
                       .session_->GetCurrentDisplayHdrMetadata(out_metadata);
            }
          })) {
    return false;
  }
  return ok;
}

bool ScreenCapturerWgc::ConsumeLatestDirtyRects(
    std::vector<CaptureDirtyRect>& out) {
  out.clear();
  std::lock_guard<std::mutex> lock(dirty_rects_mutex_);
  if (latest_dirty_rects_.empty()) return false;
  out.swap(latest_dirty_rects_);
  return true;
}

ScreenCapturerWgc::~ScreenCapturerWgc() {
  StopMtaWorker();

  if (cached_cpu_frame_) {
    cached_cpu_frame_->Release();
    cached_cpu_frame_ = nullptr;
  }
  if (cpu_nv12_pool_) cpu_nv12_pool_->Clear();

  if (nv12_frame_) {
    delete[] nv12_frame_;
    nv12_frame_ = nullptr;
    nv12_buffer_size_ = 0;
    nv12_width_ = 0;
    nv12_height_ = 0;
  }

  if (nv12_frame_scaled_) {
    delete[] nv12_frame_scaled_;
    nv12_frame_scaled_ = nullptr;
  }
}

bool ScreenCapturerWgc::IsWgcSupported() {
  bool supported = false;
  if (!RunOnMta([this, &supported]() { supported = IsWgcSupportedOnWorker(); })) {
    return false;
  }
  return supported;
}

bool ScreenCapturerWgc::IsWgcSupportedOnWorker() {
  try {
    /* no contract for IGraphicsCaptureItemInterop, verify 10.0.18362.0 */
    return winrt::Windows::Foundation::Metadata::ApiInformation::
        IsApiContractPresent(L"Windows.Foundation.UniversalApiContract", 8);
  } catch (const winrt::hresult_error&) {
    return false;
  } catch (...) {
    return false;
  }
}

int ScreenCapturerWgc::Init(const int fps, cb_desktop_data cb) {
  int ret = -1;
  auto callback = std::move(cb);
  if (!RunOnMta([this, fps, &callback, &ret]() {
        ret = InitOnWorker(fps, std::move(callback));
      })) {
    LOG_ERROR("WGC: MTA worker unavailable during Init");
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::InitOnWorker(const int fps, cb_desktop_data cb) {
  if (inited_.load(std::memory_order_acquire)) return 0;

  fps_ = fps;
  on_data_ = std::move(cb);

  if (!IsWgcSupportedOnWorker()) {
    LOG_ERROR("WGC not supported");
    return 2;
  }

  return RebuildSessionsOnWorker(monitor_index_);
}

int ScreenCapturerWgc::RebuildSessions(int preferred_monitor_index) {
  int ret = -1;
  if (!RunOnMta([this, preferred_monitor_index, &ret]() {
        ret = RebuildSessionsOnWorker(preferred_monitor_index);
      })) {
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::RebuildSessionsOnWorker(int preferred_monitor_index) {
  CleanUpOnWorker();

  if (!IsWgcSupportedOnWorker()) {
    LOG_ERROR("WGC not supported");
    return 2;
  }

  if (window_mode_) {
    if (IsCurrentProcessLocalSystem() || !target_hwnd_ ||
        !IsWindow(target_hwnd_)) {
      LOG_ERROR("WGC: target window unavailable for RemoteApp capture");
      window_closed_.store(true, std::memory_order_release);
      RefreshWindowState(true, 0, 0);
      return -1;
    }

    window_closed_.store(false, std::memory_order_release);
    sessions_.push_back(
        {std::make_unique<WgcSessionImpl>(0, frame_event_), false, false, false});
    sessions_.back().session_->RegisterObserver(this);
    const bool use_software_device =
        software_device_enabled_.load(std::memory_order_acquire);
    sessions_.back().session_->SetSoftwareDevice(use_software_device);
    sessions_.back().session_->SetNativeOutput(
        !use_software_device &&
        native_output_enabled_.load(std::memory_order_relaxed));
    sessions_.back().session_->SetTrueColor444Enabled(
        !use_software_device &&
        true_color_444_enabled_.load(std::memory_order_acquire));
    sessions_.back().session_->SetHdrPassthroughEnabled(
        !use_software_device &&
        hdr_passthrough_enabled_.load(std::memory_order_acquire));
    const int error = sessions_.back().session_->Initialize(target_hwnd_);
    if (error != 0) {
      LOG_ERROR("WGC: initialize window session failed, ret={}", error);
      CleanUpOnWorker();
      return error;
    }
    sessions_[0].inited_ = true;

    RemoteAppRect ext{};
    QueryWindowsWindowBounds(target_hwnd_, &ext);
    std::vector<DisplayInfo> window_display;
    window_display.emplace_back(target_hwnd_, "RemoteApp Window", true,
                                ext.left, ext.top, ext.right(), ext.bottom());
    {
      std::lock_guard lock(displays_mutex_);
      display_info_list_ = std::move(window_display);
    }
    monitor_index_ = 0;
    initial_monitor_index_ = 0;
    RefreshWindowState(true, 0, 0);
    inited_.store(true, std::memory_order_release);
    return 0;
  }

  auto displays = EnumerateDisplays();
  if (displays.empty()) {
    LOG_ERROR("No display found");
    return -1;
  }

  if (preferred_monitor_index < 0 ||
      preferred_monitor_index >= static_cast<int>(displays.size())) {
    preferred_monitor_index = 0;
  }
  monitor_index_ = preferred_monitor_index;

  int error = 0;
  for (int i = 0; i < static_cast<int>(displays.size()); i++) {
    const auto& display = displays[i];
    LOG_INFO(
        "index: {}, display name: {}, is primary: {}, bounds: ({}, {}) - "
        "({}, {})",
        i, display.name, (display.is_primary ? "yes" : "no"), display.left,
        display.top, display.right, display.bottom);

    sessions_.push_back(
        {std::make_unique<WgcSessionImpl>(i, frame_event_), false, false, false});
    sessions_.back().session_->RegisterObserver(this);
    const bool use_software_device =
        software_device_enabled_.load(std::memory_order_acquire);
    sessions_.back().session_->SetSoftwareDevice(use_software_device);
    sessions_.back().session_->SetNativeOutput(
        !use_software_device &&
        native_output_enabled_.load(std::memory_order_relaxed));
    sessions_.back().session_->SetTrueColor444Enabled(
        !use_software_device &&
        true_color_444_enabled_.load(std::memory_order_acquire));
    sessions_.back().session_->SetHdrPassthroughEnabled(
        !use_software_device &&
        hdr_passthrough_enabled_.load(std::memory_order_acquire));
    error = sessions_.back().session_->Initialize((HMONITOR)display.handle);
    if (error != 0) {
      LOG_ERROR("WGC: initialize session {} failed, ret={}", i, error);
      CleanUpOnWorker();
      return error;
    }
    sessions_[i].inited_ = true;
  }

  LOG_INFO("Default on monitor {}:{}", monitor_index_,
           displays[monitor_index_].name);

  if (initial_monitor_index_ < 0 ||
      initial_monitor_index_ >= static_cast<int>(displays.size())) {
    initial_monitor_index_ = monitor_index_;
  }
  {
    std::lock_guard lock(displays_mutex_);
    display_info_list_ = std::move(displays);
  }
  inited_.store(true, std::memory_order_release);
  return 0;
}

void ScreenCapturerWgc::RefreshDisplayBounds(bool resized) {
  if (window_mode_) {
    RefreshWindowState(resized);
    return;
  }
  // A frame-pool resize does not rebuild the capture sessions. Also check for
  // changes to the origin, hot-plugged monitors, or another monitor while the
  // active image is static.
  const auto now = std::chrono::steady_clock::now();
  if (!resized && now < next_display_check_) return;
  next_display_check_ = now + std::chrono::milliseconds(500);
  const auto current = EnumerateDisplays();
  if (current.empty()) return;

  bool changed = false;
  std::vector<DisplayInfo> added_displays;
  int old_monitor_index = monitor_index_;
  int new_monitor_index = monitor_index_;
  {
    std::lock_guard lock(displays_mutex_);
    // Each WGC session keeps its original DisplayN even if Windows reorders
    // monitors or replaces their handles during a mode change.
    for (auto& slot : display_info_list_) {
      const auto found = std::find_if(current.begin(), current.end(),
          [&](const DisplayInfo& display) { return display.name == slot.name; });
      const DisplayInfo next = found != current.end() ? *found
          : DisplayInfo(nullptr, slot.name, false, 0, 0, 0, 0);
      if (slot == next) continue;
      slot = next;
      changed = true;
    }

    // Detect hot-plugged monitors not present in the previous display set.
    for (const auto& display : current) {
      const bool exists = std::any_of(
          display_info_list_.begin(), display_info_list_.end(),
          [&](const DisplayInfo& slot) { return slot.name == display.name; });
      if (!exists) {
        added_displays.push_back(display);
      }
    }

    if (!added_displays.empty()) {
      changed = true;
    }
  }

  // Provision standby WGC sessions for hot-plugged monitors without disrupting
  // the currently streaming session, and append them to display_info_list_.
  if (!added_displays.empty()) {
    const bool use_software_device =
        software_device_enabled_.load(std::memory_order_acquire);
    const bool use_native_output =
        !use_software_device &&
        native_output_enabled_.load(std::memory_order_relaxed);
    const bool is_running = running_.load(std::memory_order_acquire);

    for (const auto& display : added_displays) {
      const int new_id = static_cast<int>(sessions_.size());
      auto session = std::make_unique<WgcSessionImpl>(new_id, frame_event_);
      session->RegisterObserver(this);
      session->SetSoftwareDevice(use_software_device);
      session->SetNativeOutput(use_native_output);
      session->SetTrueColor444Enabled(
          !use_software_device &&
          true_color_444_enabled_.load(std::memory_order_acquire));
      session->SetHdrPassthroughEnabled(
          !use_software_device &&
          hdr_passthrough_enabled_.load(std::memory_order_acquire));
      const int init_ret =
          session->Initialize(static_cast<HMONITOR>(display.handle));
      if (init_ret != 0) {
        LOG_WARN("WGC: hot-plugged monitor '{}' init failed, ret={}",
                 display.name, init_ret);
        continue;
      }
      WgcSessionInfo info{std::move(session), true, false, false};
      if (is_running) {
        if (info.session_->Start(last_show_cursor_) == 0) {
          info.running_ = true;
          info.session_->Pause();
          info.paused_ = true;
        }
      }
      sessions_.push_back(std::move(info));
      {
        std::lock_guard lock(displays_mutex_);
        display_info_list_.push_back(display);
      }
    }
  }

  {
    std::lock_guard lock(displays_mutex_);
    // Synchronize monitor_index_ if the active slot disappeared or went out of range.
    const bool active_valid =
        monitor_index_ >= 0 &&
        monitor_index_ < static_cast<int>(display_info_list_.size()) &&
        display_info_list_[monitor_index_].handle != nullptr;
    if (!active_valid) {
      for (int i = 0; i < static_cast<int>(display_info_list_.size()); ++i) {
        if (display_info_list_[i].handle != nullptr &&
            i < static_cast<int>(sessions_.size())) {
          new_monitor_index = i;
          break;
        }
      }
      if (new_monitor_index != monitor_index_) {
        monitor_index_ = new_monitor_index;
        changed = true;
      }
    }

    if (changed && cached_monitor_ >= 0) {
      if (cached_monitor_ >= static_cast<int>(display_info_list_.size()) ||
          display_info_list_[cached_monitor_].handle == nullptr ||
          cached_monitor_ != monitor_index_) {
        cached_monitor_ = -1;
        cached_frame_is_native_ = false;
      } else {
        // A repeat may detect the resize before the new frame pool delivers.
        const auto& display = display_info_list_[cached_monitor_];
        if ((display.width & ~1) != nv12_width_ ||
            (display.height & ~1) != nv12_height_) {
          cached_monitor_ = -1;
          cached_frame_is_native_ = false;
        }
      }
    }
  }

  if (new_monitor_index != old_monitor_index) {
    if (old_monitor_index >= 0 &&
        old_monitor_index < static_cast<int>(sessions_.size())) {
      PauseOnWorker(old_monitor_index);
    }
    if (new_monitor_index >= 0 &&
        new_monitor_index < static_cast<int>(sessions_.size())) {
      ResumeOnWorker(new_monitor_index);
    }
  }

  // The wrapper reads GetDisplayInfoList synchronously in this callback.
  if (changed) on_data_(nullptr, kDisplayTopologyChanged, 0, 0, "", nullptr);
}

int ScreenCapturerWgc::Destroy() {
  CleanUp();
  return 0;
}

int ScreenCapturerWgc::Start(bool show_cursor) {
  int ret = -1;
  if (!RunOnMta([this, show_cursor, &ret]() { ret = StartOnWorker(show_cursor); })) {
    LOG_ERROR("WGC: MTA worker unavailable during Start");
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::StartOnWorker(bool show_cursor) {
  last_show_cursor_ = show_cursor;
  if (window_mode_ &&
      (window_closed_.load(std::memory_order_acquire) || !target_hwnd_ ||
       !IsWindow(target_hwnd_))) {
    LOG_WARN("WGC: cannot start capture for closed window");
    return -1;
  }

  if (running_.load(std::memory_order_acquire)) {
    LOG_ERROR("Screen capturer already running");
    return 0;
  }

  if (!inited_.load(std::memory_order_acquire)) {
    const int ret = RebuildSessionsOnWorker(monitor_index_);
    if (ret != 0) {
      LOG_ERROR("Screen capturer not inited");
      return ret;
    }
  }

  int ret = StartSessionsOnWorker(show_cursor);
  if (ret == 0) {
    return 0;
  }

  if (window_mode_ && (!target_hwnd_ || !IsWindow(target_hwnd_))) {
    window_closed_.store(true, std::memory_order_release);
    RefreshWindowState(true, 0, 0);
    return ret;
  }

  LOG_WARN("WGC: start failed, rebuilding sessions");
  ret = RebuildSessionsOnWorker(monitor_index_);
  if (ret != 0) {
    return ret;
  }
  return StartSessionsOnWorker(show_cursor);
}

int ScreenCapturerWgc::StartSessions(bool show_cursor) {
  int ret = -1;
  if (!RunOnMta(
          [this, show_cursor, &ret]() { ret = StartSessionsOnWorker(show_cursor); })) {
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::StartSessionsOnWorker(bool show_cursor) {
  if (!frame_event_ || !*frame_event_) return -1;
  bool any_started = false;
  bool active_started = false;
  int last_error = 0;
  int active_monitor = monitor_index_;
  if (active_monitor < 0 ||
      active_monitor >= static_cast<int>(sessions_.size())) {
    active_monitor = 0;
    monitor_index_ = 0;
  }
  for (int i = 0; i < static_cast<int>(sessions_.size()); i++) {
    if (!sessions_[i].inited_ || !sessions_[i].session_) {
      LOG_ERROR("Session {} not inited", i);
      continue;
    }

    if (sessions_[i].running_) {
      LOG_ERROR("Session {} is already running", i);
    } else {
      int ret = sessions_[i].session_->Start(show_cursor);
      if (ret != 0) {
        LOG_ERROR("Session {} start failed, ret={}", i, ret);
        last_error = ret;
        continue;
      }

      if (i != active_monitor) {
        sessions_[i].session_->Pause();
        sessions_[i].paused_ = true;
      } else {
        sessions_[i].session_->Resume();
        sessions_[i].paused_ = false;
      }
      sessions_[i].running_ = true;
      any_started = true;
      if (i == active_monitor) {
        active_started = true;
      }
    }
  }

  if (!active_started) {
    LOG_ERROR("WGC: active session did not start successfully");
    StopOnWorker();
    return last_error != 0 ? last_error : -1;
  }
  if (!any_started) {
    LOG_ERROR("WGC: no session started successfully");
    StopOnWorker();
    return last_error != 0 ? last_error : -1;
  }
  sampling_reset_requested_ = true;
  running_.store(true, std::memory_order_release);
  return 0;
}

int ScreenCapturerWgc::Pause(int monitor_index) {
  int ret = -1;
  if (!RunOnMta(
          [this, monitor_index, &ret]() { ret = PauseOnWorker(monitor_index); })) {
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::PauseOnWorker(int monitor_index) {
  if (monitor_index >= static_cast<int>(sessions_.size()) || monitor_index < 0) {
    LOG_ERROR("Invalid session index: {}", monitor_index);
    return -1;
  }

  if (!sessions_[monitor_index].paused_ && sessions_[monitor_index].session_) {
    sessions_[monitor_index].session_->Pause();
    sessions_[monitor_index].paused_ = true;
    {
      std::lock_guard<std::mutex> lock(frame_mutex_);
      if (cached_monitor_ == monitor_index) {
        cached_monitor_ = -1;
        cached_frame_is_native_ = false;
        cached_frame_bounds_ = {};
      }
    }
    LOG_INFO("Pausing session {}", monitor_index);
  }
  return 0;
}

int ScreenCapturerWgc::Resume(int monitor_index) {
  int ret = -1;
  if (!RunOnMta(
          [this, monitor_index, &ret]() { ret = ResumeOnWorker(monitor_index); })) {
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::ResumeOnWorker(int monitor_index) {
  if (monitor_index >= static_cast<int>(sessions_.size()) || monitor_index < 0) {
    LOG_ERROR("Invalid session index: {}", monitor_index);
    return -1;
  }

  if (sessions_[monitor_index].paused_ && sessions_[monitor_index].session_) {
    sessions_[monitor_index].session_->Resume();
    sessions_[monitor_index].paused_ = false;
    LOG_INFO("Resuming session {}", monitor_index);
  }
  return 0;
}

int ScreenCapturerWgc::Stop() {
  running_.store(false, std::memory_order_release);
  FrameAvailable();
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    if (!worker_started_ && !worker_launching_) {
      return 0;
    }
  }
  RunOnMta([this]() { StopOnWorker(); });
  return 0;
}

int ScreenCapturerWgc::StopOnWorker() {
  running_.store(false, std::memory_order_release);
  sampling_reset_requested_ = true;
  if (frame_event_ && *frame_event_) {
    ResetEvent(frame_event_->get());
  }

  {
    std::lock_guard<std::mutex> lock(dirty_rects_mutex_);
    latest_dirty_rects_.clear();
  }
  {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    cached_monitor_ = -1;
    cached_frame_is_native_ = false;
    cached_frame_bounds_ = {};
  }

  for (auto& session : sessions_) {
    if (session.session_) {
      session.session_->Stop();
    }
    session.running_ = false;
  }

  {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    cached_monitor_ = -1;
    cached_frame_is_native_ = false;
    cached_frame_bounds_ = {};
    if (cached_cpu_frame_) {
      cached_cpu_frame_->Release();
      cached_cpu_frame_ = nullptr;
    }
    if (nv12_frame_) {
      delete[] nv12_frame_;
      nv12_frame_ = nullptr;
      nv12_buffer_size_ = 0;
      nv12_width_ = 0;
      nv12_height_ = 0;
    }
    if (nv12_frame_scaled_) {
      delete[] nv12_frame_scaled_;
      nv12_frame_scaled_ = nullptr;
    }
  }

  return 0;
}

int ScreenCapturerWgc::SwitchTo(int monitor_index) {
  int ret = -1;
  if (!RunOnMta(
          [this, monitor_index, &ret]() { ret = SwitchToOnWorker(monitor_index); })) {
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::SwitchToOnWorker(int monitor_index) {
  const auto displays = GetDisplayInfoList();
  if (monitor_index < 0 || monitor_index >= static_cast<int>(displays.size()) ||
      monitor_index >= static_cast<int>(sessions_.size())) {
    LOG_ERROR("Invalid monitor index: {}", monitor_index);
    return -1;
  }
  if (monitor_index_ == monitor_index) {
    LOG_INFO("Already on monitor {}:{}", monitor_index_ + 1,
             displays[monitor_index_].name);
    return 0;
  }

  if (!sessions_[monitor_index].inited_) {
    LOG_ERROR("Monitor {} not inited", monitor_index);
    return -1;
  }

  PauseOnWorker(monitor_index_);

  monitor_index_ = monitor_index;
  LOG_INFO("Switching to monitor {}:{}", monitor_index_,
           displays[monitor_index_].name);

  ResumeOnWorker(monitor_index);

  return 0;
}

int ScreenCapturerWgc::ResetToInitialMonitor() {
  int ret = -1;
  if (!RunOnMta([this, &ret]() { ret = ResetToInitialMonitorOnWorker(); })) {
    return -1;
  }
  return ret;
}

int ScreenCapturerWgc::ResetToInitialMonitorOnWorker() {
  const auto displays = GetDisplayInfoList();
  if (initial_monitor_index_ < 0 ||
      initial_monitor_index_ >= static_cast<int>(displays.size()) ||
      initial_monitor_index_ >= static_cast<int>(sessions_.size())) {
    return -1;
  }
  if (monitor_index_ == initial_monitor_index_) {
    return 0;
  }
  const bool is_running = running_.load(std::memory_order_acquire);
  if (is_running) {
    PauseOnWorker(monitor_index_);
  }
  monitor_index_ = initial_monitor_index_;
  LOG_INFO("Reset to initial monitor {}:{}", monitor_index_,
           displays[monitor_index_].name);
  if (is_running) {
    ResumeOnWorker(monitor_index_);
  }
  return 0;
}
void ScreenCapturerWgc::OnFrame(const WgcSession::wgc_session_frame& frame,
                                int id) {
  if (!frame.data && !frame.native_frame && frame.width == 0 &&
      frame.height == 0) {
    if (on_data_) on_data_(nullptr, ScreenCapturer::kBackendReset, 0, 0, "", nullptr);
    return;
  }
  if (!running_ || !on_data_) {
    return;
  }

  std::lock_guard<std::mutex> lock(frame_mutex_);
  cached_monitor_ = -1;
  cached_frame_is_native_ = false;
  if (cached_cpu_frame_) {
    cached_cpu_frame_->Release();
    cached_cpu_frame_ = nullptr;
  }

  if (on_data_) {
    if (id < 0 || id >= static_cast<int>(sessions_.size())) {
      LOG_ERROR("WGC OnFrame invalid display index: {}", id);
      return;
    }

    if (sessions_[id].session_) {
      std::vector<CaptureDirtyRect> dirty_rects;
      if (sessions_[id].session_->ConsumeLatestDirtyRects(dirty_rects)) {
        std::lock_guard<std::mutex> dirty_lock(dirty_rects_mutex_);
        latest_dirty_rects_ = std::move(dirty_rects);
      }
    }

    const auto build_frame_bounds = [&]() -> WgcFrameBoundsMetadata {
      WgcFrameBoundsMetadata bounds{};
      if (!window_mode_) return bounds;
      if (frame.has_frame_bounds && frame.frame_bounds_width > 0 &&
          frame.frame_bounds_height > 0) {
        bounds.valid = true;
        bounds.left = frame.frame_left;
        bounds.top = frame.frame_top;
        bounds.width = frame.frame_bounds_width;
        bounds.height = frame.frame_bounds_height;
        bounds.has_popup = frame.has_popup;
        return bounds;
      }
      std::lock_guard<std::mutex> state_lock(window_state_mutex_);
      if (window_state_.width > 0 && window_state_.height > 0) {
        bounds.valid = true;
        bounds.left = window_state_.left;
        bounds.top = window_state_.top;
        bounds.width = window_state_.width;
        bounds.height = window_state_.height;
        bounds.has_popup = false;
      }
      return bounds;
    };

    if (frame.native_frame) {
      const auto* native = frame.native_frame;
      if (native->width == 0 || native->height == 0 ||
          ((native->width | native->height) & 1u) != 0 ||
          native->width > 16384u || native->height > 16384u) {
        LOG_ERROR("WGC OnFrame received invalid native frame size: {}x{}",
                  native->width, native->height);
        return;
      }
      const int even_width = static_cast<int>(native->width);
      const int even_height = static_cast<int>(native->height);
      const bool resized =
          nv12_width_ != even_width || nv12_height_ != even_height;
      WgcFrameBoundsMetadata frame_bounds = build_frame_bounds();
      if (window_mode_) {
        RefreshWindowState(resized, even_width, even_height,
                           frame_bounds.valid ? &frame_bounds : nullptr);
        if (!frame_bounds.valid) frame_bounds = build_frame_bounds();
      } else {
        RefreshDisplayBounds(resized);
      }
      nv12_width_ = even_width;
      nv12_height_ = even_height;
      const int nv12_size = even_width * even_height * 3 / 2;
      const std::string stream_id = MakeDisplayStreamId(id);
      cached_monitor_ = id;
      cached_cursor_embedded_ = frame.cursor_captured;
      cached_frame_is_native_ = true;
      cached_frame_bounds_ = frame_bounds;
      CapturedFrameScope frame_scope({frame.cursor_captured});
      ScopedWgcFrameBounds bounds_scope(frame_bounds);
      on_data_(nullptr, nv12_size, even_width, even_height, stream_id.c_str(),
               native);
      return;
    }

    if (!frame.data || frame.row_pitch == 0) {
      LOG_ERROR("WGC OnFrame received invalid frame: data={}, row_pitch={}",
                (void*)frame.data, frame.row_pitch);
      return;
    }

    // calculate the maximum width that can be contained in one row according to
    // row_pitch (BGRA: 4 bytes per pixel), and take the minimum with logical
    // width to avoid out-of-bounds access.
    unsigned int max_width_by_pitch = frame.row_pitch / 4u;
    int logical_width = static_cast<int>(
        frame.width < max_width_by_pitch ? frame.width : max_width_by_pitch);

    // libyuv::ARGBToNV12 requires even width/height
    int even_width = logical_width & ~1;
    int even_height = static_cast<int>(frame.height) & ~1;

    if (even_width <= 0 || even_height <= 0) {
      LOG_ERROR(
          "WGC OnFrame invalid frame size after adjust: width={} "
          "(frame.width={}, max_by_pitch={}), height={}",
          logical_width, frame.width, max_width_by_pitch, frame.height);
      return;
    }

    const bool resized = nv12_width_ != even_width || nv12_height_ != even_height;
    WgcFrameBoundsMetadata frame_bounds = build_frame_bounds();
    if (window_mode_) {
      RefreshWindowState(resized, even_width, even_height,
                         frame_bounds.valid ? &frame_bounds : nullptr);
      if (!frame_bounds.valid) frame_bounds = build_frame_bounds();
    } else {
      RefreshDisplayBounds(resized);
    }
    const int nv12_size = even_width * even_height * 3 / 2;
    const size_t required_bytes = static_cast<size_t>(nv12_size);
    nv12_width_ = even_width;
    nv12_height_ = even_height;

    WgcCpuNv12Frame* cpu_frame =
        cpu_nv12_pool_
            ? cpu_nv12_pool_->Acquire(static_cast<uint32_t>(even_width),
                                      static_cast<uint32_t>(even_height))
            : nullptr;
    if (cpu_frame) {
      if (ConvertBgraToNv12Bt709Full(
              frame.data, static_cast<int>(frame.row_pitch),
              cpu_frame->YPlane(), even_width, cpu_frame->UvPlane(), even_width,
              even_width, even_height) != 0) {
        cpu_frame->Release();
        return;
      }
      const std::string stream_id = MakeDisplayStreamId(id);
      cached_monitor_ = id;
      cached_cursor_embedded_ = frame.cursor_captured;
      cached_frame_is_native_ = false;
      cached_cpu_frame_ = cpu_frame;
      cached_frame_bounds_ = frame_bounds;
      CapturedFrameScope frame_scope({frame.cursor_captured});
      ScopedWgcFrameBounds bounds_scope(frame_bounds);
      on_data_(nullptr, nv12_size, even_width, even_height, stream_id.c_str(),
               cpu_frame->Descriptor());
      return;
    }

    if (!nv12_frame_ || nv12_buffer_size_ < required_bytes) {
      auto* buffer = new unsigned char[required_bytes];
      delete[] nv12_frame_;
      nv12_frame_ = buffer;
      nv12_buffer_size_ = required_bytes;
    }

    if (libyuv::ARGBToNV12(frame.data, static_cast<int>(frame.row_pitch),
                           nv12_frame_, even_width,
                           nv12_frame_ + even_width * even_height, even_width,
                           even_width, even_height) != 0) return;

    const std::string stream_id = MakeDisplayStreamId(id);
    cached_monitor_ = id;
    cached_cursor_embedded_ = frame.cursor_captured;
    cached_frame_is_native_ = false;
    cached_frame_bounds_ = frame_bounds;
    CapturedFrameScope frame_scope({frame.cursor_captured});
    ScopedWgcFrameBounds bounds_scope(frame_bounds);
    on_data_(nv12_frame_, nv12_size, even_width, even_height,
             stream_id.c_str(), nullptr);
  }
}

void ScreenCapturerWgc::RepeatFrame(
    int id, const MiniRtcNativeVideoFrame* native_frame) {
  std::lock_guard lock(frame_mutex_);
  if (!running_ || !on_data_) return;
  RefreshDisplayBounds(false);
  if (cached_monitor_ < 0 || cached_monitor_ != id) return;
  const auto stream_id = MakeDisplayStreamId(id);
  if (native_frame &&
      static_cast<int>(native_frame->width) == nv12_width_ &&
      static_cast<int>(native_frame->height) == nv12_height_) {
    CapturedFrameScope frame_scope({cached_cursor_embedded_, true});
    ScopedWgcFrameBounds bounds_scope(cached_frame_bounds_);
    on_data_(nullptr, nv12_width_ * nv12_height_ * 3 / 2, nv12_width_,
             nv12_height_, stream_id.c_str(), native_frame);
    return;
  }
  if (!cached_frame_is_native_ && cached_cpu_frame_ &&
      static_cast<int>(cached_cpu_frame_->Width()) == nv12_width_ &&
      static_cast<int>(cached_cpu_frame_->Height()) == nv12_height_) {
    CapturedFrameScope frame_scope({cached_cursor_embedded_, true});
    ScopedWgcFrameBounds bounds_scope(cached_frame_bounds_);
    on_data_(nullptr, nv12_width_ * nv12_height_ * 3 / 2, nv12_width_,
             nv12_height_, stream_id.c_str(), cached_cpu_frame_->Descriptor());
    return;
  }
  if (!cached_frame_is_native_ && nv12_frame_ && nv12_width_ > 0 &&
      nv12_height_ > 0) {
    CapturedFrameScope frame_scope({cached_cursor_embedded_, true});
    ScopedWgcFrameBounds bounds_scope(cached_frame_bounds_);
    on_data_(nv12_frame_, nv12_width_ * nv12_height_ * 3 / 2, nv12_width_,
             nv12_height_, stream_id.c_str(), nullptr);
  }
}

void ScreenCapturerWgc::OnWindowClosed(int id) {
  (void)id;
  const bool first_close =
      !window_closed_.exchange(true, std::memory_order_acq_rel);
  {
    std::lock_guard lock(window_state_mutex_);
    window_state_.closed = true;
    window_state_.minimized = false;
    window_state_.active = false;
    window_state_.maximized = false;
    window_state_.frame_left = 0;
    window_state_.frame_top = 0;
    window_state_.frame_bounds_width = 0;
    window_state_.frame_bounds_height = 0;
    window_state_.has_popup = false;
  }
  {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    cached_frame_bounds_ = {};
  }
  FrameAvailable();
  if (first_close && on_data_) {
    on_data_(nullptr, ScreenCapturer::kBackendReset, 0, 0, "", nullptr);
  }
}

void ScreenCapturerWgc::CleanUp() {
  running_.store(false, std::memory_order_release);
  FrameAvailable();
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    if (!worker_started_ && !worker_launching_) {
      CleanUpOnWorker();
      return;
    }
  }
  RunOnMta([this]() { CleanUpOnWorker(); });
}

void ScreenCapturerWgc::CleanUpOnWorker() {
  StopOnWorker();
  sessions_.clear();
  {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    cached_monitor_ = -1;
    cached_frame_is_native_ = false;
    cached_frame_bounds_ = {};
    if (cached_cpu_frame_) {
      cached_cpu_frame_->Release();
      cached_cpu_frame_ = nullptr;
    }
  }
  if (cpu_nv12_pool_) cpu_nv12_pool_->Clear();
  {
    std::lock_guard lock(displays_mutex_);
    display_info_list_.clear();
  }
  inited_.store(false, std::memory_order_release);
}
}  // namespace crossdesk
