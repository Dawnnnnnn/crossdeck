/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include "runtime/extended_display_runtime.h"

#include <display_stream_id.h>
#include <extended_display_protocol.h>
#include <remote_action.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <shared_mutex>
#include <utility>

#include "common/filesystem_utf8.h"
#include "common/screen_lock.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"
#include "runtime/privacy_session_policy.h"
#include "screen_capturer.h"

#if defined(_WIN32)
#include <nlohmann/json.hpp>
#include "common/private_file.h"
#include "platform/windows/input/absolute_mouse_coordinates.h"
#include "platform/windows/input/windows_input_injector.h"
#include "platform/windows/input/windows_input_marker.h"
#include "platform/windows/screen_capturer/captured_cursor_state.h"
#include "platform/windows/screen_capturer/screen_capturer_dxgi.h"
#include "platform/windows/screen_capturer/screen_capturer_gdi.h"
#include "platform/windows/screen_capturer/wgc_plugin_capturer.h"
#include "platform/windows/service/desktop_transition_policy.h"
#include "platform/windows/service/interactive_desktop.h"
#include "platform/windows/virtual_display/usbmmidd_virtual_display.h"
#include "platform/windows/windows_thread_dpi.h"
#include "platform/windows/winrt_apartment.h"
#endif

namespace crossdesk {
namespace {

#if defined(_WIN32)
constexpr const char* kExtendedDisplayStreamId = "Display1";
constexpr auto kReadinessCacheTtl = std::chrono::seconds(15);
constexpr auto kGeometryPollInterval = std::chrono::milliseconds(250);
constexpr auto kGeometryHintMinInterval = std::chrono::milliseconds(50);
constexpr auto kMouseInjectFailLogInterval = std::chrono::seconds(2);
#endif
constexpr auto kScreenLockPollInterval = std::chrono::milliseconds(250);
constexpr auto kCapturerRebuildCooldown = std::chrono::seconds(2);
constexpr auto kCapturerStallThreshold = std::chrono::seconds(3);

bool IsHostScreenLocked() {
#if defined(_WIN32) || defined(__APPLE__) || \
    (defined(__linux__) && !defined(__OHOS__))
  return QueryScreenLock() == ScreenLockState::locked;
#else
  return false;
#endif
}

int64_t SteadyNowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

#if defined(_WIN32)
std::string NarrowDeviceName(const std::wstring& wide) {
  if (wide.empty()) return {};
  const int needed = WideCharToMultiByte(
      CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
      nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<std::size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                      out.data(), needed, nullptr, nullptr);
  return out;
}

void SetWindowsButtonInput(MOUSEINPUT& input, MouseFlag flag) {
  switch (flag) {
    case MouseFlag::left_down:
      input.dwFlags |= MOUSEEVENTF_LEFTDOWN;
      break;
    case MouseFlag::left_up:
      input.dwFlags |= MOUSEEVENTF_LEFTUP;
      break;
    case MouseFlag::right_down:
      input.dwFlags |= MOUSEEVENTF_RIGHTDOWN;
      break;
    case MouseFlag::right_up:
      input.dwFlags |= MOUSEEVENTF_RIGHTUP;
      break;
    case MouseFlag::middle_down:
      input.dwFlags |= MOUSEEVENTF_MIDDLEDOWN;
      break;
    case MouseFlag::middle_up:
      input.dwFlags |= MOUSEEVENTF_MIDDLEUP;
      break;
    case MouseFlag::back_down:
    case MouseFlag::back_up:
    case MouseFlag::forward_down:
    case MouseFlag::forward_up:
      input.dwFlags |= IsMouseButtonUp(flag) ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
      input.mouseData =
          (flag == MouseFlag::back_down || flag == MouseFlag::back_up)
              ? XBUTTON1
              : XBUTTON2;
      break;
    default:
      break;
  }
}

int FindVirtualDisplayCandidateIndex(const std::vector<DisplayInfo>& candidates,
                                     const std::string& device_name,
                                     HMONITOR monitor, const RECT& bounds) {
  const DisplayRect rect{static_cast<int>(bounds.left),
                         static_cast<int>(bounds.top),
                         static_cast<int>(bounds.right),
                         static_cast<int>(bounds.bottom), false};
  return FindExtendedDisplayCandidateIndex(
      candidates, device_name, static_cast<const void*>(monitor), rect);
}
#endif

}  // namespace

struct ExtendedDisplayRuntime::CaptureShared {
  std::string remote_id;
  std::string expected_stream;
  std::atomic<bool> active{true};
  std::atomic<bool> keyframe_pending{true};
  std::atomic<bool> backend_reset{false};
  std::atomic<bool> geometry_dirty{false};
  std::atomic<int> target_fps{kDefaultExtendedDisplayRefreshRate};
  std::atomic<int64_t> last_frame_ns{0};
  std::atomic<int> last_frame_width{0};
  std::atomic<int> last_frame_height{0};
  bool show_cursor = false;
  bool is_gdi = false;
#if defined(_WIN32)
  std::mutex cursor_state_mutex;
  void* cursor_monitor = nullptr;
  bool cursor_embedded = false;

  void SetCursorMonitor(void* next_monitor) {
    std::lock_guard lock(cursor_state_mutex);
    if (cursor_monitor == next_monitor) return;
    if (cursor_embedded && cursor_monitor != nullptr) {
      SharedCapturedCursorState().UpdateIndependent(false, cursor_monitor);
    }
    cursor_monitor = next_monitor;
    if (cursor_embedded && cursor_monitor != nullptr) {
      SharedCapturedCursorState().UpdateIndependent(true, cursor_monitor);
    }
  }

  void ObserveFrameCursorEmbedded(bool embedded) {
    std::lock_guard lock(cursor_state_mutex);
    if (cursor_monitor == nullptr || cursor_embedded == embedded) return;
    cursor_embedded = embedded;
    SharedCapturedCursorState().UpdateIndependent(cursor_embedded,
                                                  cursor_monitor);
  }

  ~CaptureShared() {
    std::lock_guard lock(cursor_state_mutex);
    if (cursor_embedded && cursor_monitor != nullptr) {
      SharedCapturedCursorState().UpdateIndependent(false, cursor_monitor);
    }
  }
#endif
};

struct ExtendedDisplayRuntime::PlatformHandle {
#if defined(_WIN32)
  ExtendedDisplayHandle handle{};
#endif
};

ExtendedDisplayRuntime::ExtendedDisplayRuntime(GuiRuntime& owner)
    : owner_(owner), platform_(std::make_unique<PlatformHandle>()) {}

ExtendedDisplayRuntime::~ExtendedDisplayRuntime() { Shutdown(); }

bool ExtendedDisplayRuntime::HostPlatformSupportsExtendedDisplay() noexcept {
#if defined(_WIN32)
  return true;
#else
  return false;
#endif
}

void ExtendedDisplayRuntime::Initialize() {
  if (!HostPlatformSupportsExtendedDisplay() || shutting_down_.load()) return;
  bool should_queue = false;
  {
    std::lock_guard lock(mutex_);
    if (!startup_recovery_queued_) {
      startup_recovery_queued_ = true;
      should_queue = true;
    }
  }
  if (should_queue) {
    WorkerJob job{};
    job.type = WorkerJob::Type::CleanupRecovery;
    EnqueueWorkerJob(std::move(job));
  }
}

void ExtendedDisplayRuntime::EnsureWorkerStartedLocked() {
  if (worker_started_ || shutting_down_.load()) return;
  worker_started_ = true;
  worker_ = std::thread([this] { WorkerLoop(); });
}

void ExtendedDisplayRuntime::EnqueueWorkerJob(WorkerJob job) {
  if (shutting_down_.load()) return;
  std::lock_guard lock(worker_mutex_);
  if (shutting_down_.load()) return;
  EnsureWorkerStartedLocked();
  if (worker_queue_.size() >= 16) {
    // Keep Stop / CleanupRecovery jobs intact; drop oldest superseded job.
    for (auto it = worker_queue_.begin(); it != worker_queue_.end(); ++it) {
      if (it->type != WorkerJob::Type::Stop &&
          it->type != WorkerJob::Type::CleanupRecovery) {
        worker_queue_.erase(it);
        break;
      }
    }
  }
  worker_queue_.push_back(std::move(job));
  worker_cv_.notify_one();
}

void ExtendedDisplayRuntime::WorkerLoop() {
#if defined(_WIN32)
  ScopedWinRtApartment apartment;
#endif
  while (true) {
    WorkerJob job{};
    {
      std::unique_lock lock(worker_mutex_);
      worker_cv_.wait(lock, [this] {
        return shutting_down_.load() || !worker_queue_.empty();
      });
      if (shutting_down_.load()) {
        worker_queue_.clear();
        break;
      }
      job = std::move(worker_queue_.front());
      worker_queue_.pop_front();
    }

    switch (job.type) {
      case WorkerJob::Type::CleanupRecovery:
        RunCleanupRecoveryJob();
        break;
      case WorkerJob::Type::Start:
        RunStartJob(job);
        break;
      case WorkerJob::Type::UpdateLayout:
        RunUpdateLayoutJob(job);
        break;
      case WorkerJob::Type::Stop:
        RunStopJob(job);
        break;
      case WorkerJob::Type::InstallDriver:
        RunInstallDriverJob(job);
        break;
      case WorkerJob::Type::RebuildCapturer:
        RunRebuildCapturerJob(job);
        break;
    }
  }
}

void ExtendedDisplayRuntime::Shutdown() {
  const bool first_shutdown = !shutting_down_.exchange(true);
  std::string prev_owner;
  {
    std::lock_guard lock(mutex_);
    ++generation_;
    grace_timer_.Cancel();
    prev_owner = owner_remote_id_;
  }
  {
    std::lock_guard lock(worker_mutex_);
    worker_queue_.clear();
    worker_cv_.notify_all();
  }
  if (worker_.joinable()) {
    worker_.join();
  }

  StopAndDestroyCapturerOutsideLock();
  if (!prev_owner.empty()) {
    ReleaseHostMouseButtons(prev_owner);
  }

#if defined(_WIN32)
  {
    std::lock_guard handle_lock(handle_op_mutex_);
    if (platform_ &&
        (platform_->handle.active || platform_->handle.plugged_count > 0)) {
      std::string release_err;
      ReleaseExtendedUsbmmiddDisplay(&platform_->handle, &release_err);
    }
  }
#endif

  {
    std::lock_guard lock(mutex_);
    owner_remote_id_.clear();
    owner_epoch_ = 0;
    host_state_ = ExtendedDisplayState::idle;
    applied_width_ = 0;
    applied_height_ = 0;
    applied_dpi_percent_ = 0;
    bounds_ = {};
    active_monitor_handle_ = nullptr;
    active_device_name_.clear();
    extended_only_controllers_.clear();
  }
  {
    std::lock_guard lock(client_state_mutex_);
    client_last_active_status_.clear();
  }

  if (first_shutdown && !prev_owner.empty()) {
    SetPrivacyExtendedActive(prev_owner, false);
  }
}

ExtendedDisplayHostCapability ExtendedDisplayRuntime::QueryHostCapability(
    bool force_refresh) const {
  ExtendedDisplayHostCapability caps{};
#if defined(_WIN32)
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(readiness_mutex_);
    if (!force_refresh && cached_caps_valid_ &&
        now - cached_caps_at_ < kReadinessCacheTtl) {
      return cached_caps_;
    }
  }

  const auto readiness = QueryExtendedDisplayHostReadiness();
  caps.supported = readiness.supported;
  caps.package_available = readiness.package_available;
  caps.driver_ready = readiness.driver_installed && readiness.package_available;
  caps.can_provision_now = readiness.can_provision_now;
  caps.requires_elevation =
      readiness.package_available && readiness.driver_installed &&
      !readiness.has_local_privileges && !readiness.helper_available;
  caps.max_count = readiness.max_extended_displays > 0
                       ? readiness.max_extended_displays
                       : kDefaultHostExtendedDisplayMaxCount;

  {
    std::lock_guard lock(readiness_mutex_);
    cached_caps_ = caps;
    cached_caps_at_ = now;
    cached_caps_valid_ = true;
  }
#else
  (void)force_refresh;
  caps.supported = false;
  caps.driver_ready = false;
  caps.package_available = false;
  caps.can_provision_now = false;
  caps.requires_elevation = false;
  caps.max_count = 0;
#endif
  return caps;
}

void ExtendedDisplayRuntime::InvalidateReadinessCache() {
  std::lock_guard lock(readiness_mutex_);
  cached_caps_valid_ = false;
}

void ExtendedDisplayRuntime::OnControllerConnected(const std::string& remote_id,
                                                   uint64_t epoch,
                                                   bool extended_display_only) {
  if (remote_id.empty()) return;
  std::lock_guard lock(mutex_);
  if (extended_display_only) {
    extended_only_controllers_.insert(remote_id);
  } else {
    extended_only_controllers_.erase(remote_id);
  }
  if (owner_remote_id_ == remote_id) {
    owner_epoch_ = epoch;
  }
}

void ExtendedDisplayRuntime::NoteControllerCapabilities(
    const std::string& remote_id, bool extended_display_only) {
  if (remote_id.empty()) return;
  std::lock_guard lock(mutex_);
  if (extended_display_only) {
    extended_only_controllers_.insert(remote_id);
  } else {
    extended_only_controllers_.erase(remote_id);
  }
}

void ExtendedDisplayRuntime::MarkControllerDisconnected(
    const std::string& remote_id) {
  if (remote_id.empty()) return;
  std::lock_guard lock(mutex_);
  extended_only_controllers_.erase(remote_id);
  if (owner_remote_id_ == remote_id && capture_shared_) {
    capture_shared_->active.store(false, std::memory_order_release);
  }
}

void ExtendedDisplayRuntime::OnControllerDisconnected(
    const std::string& remote_id) {
  if (remote_id.empty()) return;
  bool should_stop_capturer = false;
  bool enter_grace = false;
  {
    std::lock_guard lock(mutex_);
    extended_only_controllers_.erase(remote_id);
    if (owner_remote_id_ == remote_id) {
      should_stop_capturer = true;
      if (host_state_ == ExtendedDisplayState::active) {
        grace_timer_.Enter(remote_id, std::chrono::steady_clock::now());
        enter_grace = true;
      } else if (host_state_ == ExtendedDisplayState::provisioning) {
        // Abort in-flight provisioning if owner disconnected before activation.
        ++generation_;
        owner_remote_id_.clear();
        owner_epoch_ = 0;
        host_state_ = ExtendedDisplayState::idle;
        grace_timer_.Cancel();
      }
    }
  }
  if (should_stop_capturer) {
    StopAndDestroyCapturerOutsideLock();
    ReleaseHostMouseButtons(remote_id);
  }
  if (enter_grace) {
    LOG_INFO("Extended display owner disconnected unexpectedly; entering {}s "
             "reconnect grace window",
             static_cast<int>(ExtendedDisplayGraceTimer::kGraceDuration.count()));
  }
}

void ExtendedDisplayRuntime::HandleControllerCommand(
    const std::string& remote_id, PeerEventHandler* source,
    const ExtendedDisplayCommand& raw_cmd) {
  if (remote_id.empty() || source == nullptr || shutting_down_.load()) return;

  const auto events = owner_.ControllerEvents(remote_id);
  const bool authorized = (events.get() == source) &&
                          owner_.IsAuthorizedController(remote_id);
  const bool uses_mirror = owner_.UsesHostMirror(remote_id);

  bool no_screen_only = false;
  uint64_t conn_epoch = 0;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    no_screen_only = owner_.privacy_sessions_.IsNoScreenOnly(remote_id);
    if (const auto it = owner_.controller_connection_epochs_.find(remote_id);
        it != owner_.controller_connection_epochs_.end()) {
      conn_epoch = it->second;
    }
  }

  const bool privacy_active = owner_.privacy_.Engaged() ||
                              owner_.privacy_.Requested() ||
                              owner_.PrivacyDisplaysOff();
  const bool screen_locked = IsHostScreenLocked();

  ExtendedDisplayAccessContext ctx{};
  ctx.host_supported = HostPlatformSupportsExtendedDisplay();
  ctx.authorized_controller = authorized;
  ctx.uses_host_mirror = uses_mirror;
  ctx.no_screen_only = no_screen_only;
  ctx.privacy_active = privacy_active;
  ctx.screen_locked = screen_locked;
  ctx.max_count = kDefaultHostExtendedDisplayMaxCount;
  ctx.requester_id = remote_id;

  bool need_grace_stop = false;
  std::string expired_grace_owner;
  uint64_t expired_grace_gen = 0;
  const bool is_takeover_start =
      (raw_cmd.action == ExtendedDisplayAction::start) &&
      authorized && !uses_mirror && !no_screen_only &&
      !privacy_active && !screen_locked &&
      HostPlatformSupportsExtendedDisplay() &&
      ValidExtendedDisplayCommand(raw_cmd);
  {
    std::lock_guard lock(mutex_);
    const bool grace_expired =
        grace_timer_.IsExpired(std::chrono::steady_clock::now());
    if (grace_expired) {
      expired_grace_owner = grace_timer_.OwnerId();
      grace_timer_.Cancel();
      if (!is_takeover_start &&
          host_state_ != ExtendedDisplayState::idle &&
          host_state_ != ExtendedDisplayState::stopping) {
        host_state_ = ExtendedDisplayState::stopping;
        expired_grace_gen = ++generation_;
        need_grace_stop = true;
      }
    }
    ctx.has_active_owner = !grace_expired && !owner_remote_id_.empty() &&
                           host_state_ != ExtendedDisplayState::idle;
    ctx.active_owner_id = ctx.has_active_owner ? owner_remote_id_ : std::string{};
    ctx.active_count = ctx.has_active_owner ? 1 : 0;
  }
  if (need_grace_stop) {
    LOG_INFO("Extended display reconnect grace period expired during command "
             "handling; scheduling virtual display release");
    WorkerJob stop_job{};
    stop_job.type = WorkerJob::Type::Stop;
    stop_job.remote_id = expired_grace_owner;
    stop_job.generation = expired_grace_gen;
    stop_job.send_reply = false;
    EnqueueWorkerJob(std::move(stop_job));
  }

  const ExtendedDisplayCommand cmd =
      (raw_cmd.action == ExtendedDisplayAction::start ||
       raw_cmd.action == ExtendedDisplayAction::update_layout)
          ? raw_cmd
          : NormalizeExtendedDisplayCommand(raw_cmd);

  const auto decision = EvaluateExtendedDisplayCommandPolicy(ctx, cmd);
  if (!decision.allowed) {
    if (decision.should_reply_error) {
      ExtendedDisplayStatus reply{};
      reply.state = decision.error_state;
      reply.request_id = SanitizeExtendedDisplayRequestId(cmd.request_id);
      reply.reason = decision.reason;
      SendHostStatus(remote_id, reply);
    }
    return;
  }

  const ExtendedDisplayCommand norm_cmd = NormalizeExtendedDisplayCommand(cmd);

  if (norm_cmd.action == ExtendedDisplayAction::query) {
    ExtendedDisplayStatus reply{};
    bool active_or_busy = false;
    {
      std::lock_guard lock(mutex_);
      if (host_state_ == ExtendedDisplayState::active ||
          host_state_ == ExtendedDisplayState::provisioning ||
          host_state_ == ExtendedDisplayState::stopping) {
        reply = BuildCurrentHostStatusLocked(norm_cmd.request_id);
        active_or_busy = true;
      }
    }
    if (!active_or_busy) {
      const auto caps = QueryHostCapability(/*force_refresh=*/true);
      reply.request_id = norm_cmd.request_id;
      if (!caps.supported) {
        reply.state = ExtendedDisplayState::failed;
        reply.reason = kExtendedDisplayReasonUnsupported;
      } else if (!caps.package_available) {
        reply.state = ExtendedDisplayState::driver_missing;
        reply.reason = kExtendedDisplayReasonPackageMissing;
      } else if (!caps.driver_ready) {
        reply.state = ExtendedDisplayState::driver_missing;
        reply.reason = kExtendedDisplayReasonDriverMissing;
      } else if (caps.requires_elevation || !caps.can_provision_now) {
        reply.state = ExtendedDisplayState::requires_elevation;
        reply.reason = kExtendedDisplayReasonRequiresElevation;
      } else {
        reply.state = ExtendedDisplayState::idle;
        reply.reason = kExtendedDisplayReasonOk;
      }
    }
    SendHostStatus(remote_id, reply);
    return;
  }

  if (norm_cmd.action == ExtendedDisplayAction::install_driver) {
    WorkerJob job{};
    job.type = WorkerJob::Type::InstallDriver;
    job.remote_id = remote_id;
    job.epoch = conn_epoch;
    job.cmd = norm_cmd;
    EnqueueWorkerJob(std::move(job));
    return;
  }

  if (norm_cmd.action == ExtendedDisplayAction::stop) {
    uint64_t next_gen = 0;
    bool already_idle = false;
    {
      std::lock_guard lock(mutex_);
      grace_timer_.Cancel();
      if (host_state_ == ExtendedDisplayState::idle && owner_remote_id_.empty()) {
        already_idle = true;
      } else {
        host_state_ = ExtendedDisplayState::stopping;
        next_gen = ++generation_;
      }
    }
    if (already_idle) {
      ExtendedDisplayStatus reply{};
      reply.state = ExtendedDisplayState::idle;
      reply.request_id = norm_cmd.request_id;
      SendHostStatus(remote_id, reply);
      return;
    }
    WorkerJob job{};
    job.type = WorkerJob::Type::Stop;
    job.remote_id = remote_id;
    job.epoch = conn_epoch;
    job.generation = next_gen;
    job.cmd = norm_cmd;
    job.send_reply = true;
    EnqueueWorkerJob(std::move(job));
    return;
  }

  if (norm_cmd.action == ExtendedDisplayAction::start) {
    uint64_t job_gen = 0;
    bool already_provisioning_same = false;
    {
      std::lock_guard lock(mutex_);
      if (host_state_ == ExtendedDisplayState::provisioning &&
          owner_remote_id_ == remote_id) {
        already_provisioning_same = true;
      } else {
        if (host_state_ != ExtendedDisplayState::active ||
            owner_remote_id_ != remote_id) {
          host_state_ = ExtendedDisplayState::provisioning;
        }
        owner_remote_id_ = remote_id;
        owner_epoch_ = conn_epoch;
        extended_only_controllers_.insert(remote_id);
        job_gen = ++generation_;
      }
    }
    if (already_provisioning_same) {
      ExtendedDisplayStatus reply{};
      reply.state = ExtendedDisplayState::provisioning;
      reply.request_id = norm_cmd.request_id;
      reply.reason = kExtendedDisplayReasonBusy;
      SendHostStatus(remote_id, reply);
      return;
    }

    ExtendedDisplayStatus pending{};
    pending.state = ExtendedDisplayState::provisioning;
    pending.request_id = norm_cmd.request_id;
    pending.placement = norm_cmd.placement;
    pending.dpi_percent = norm_cmd.dpi_percent;
    pending.allow_input = norm_cmd.allow_input;
    SendHostStatus(remote_id, pending);

    WorkerJob job{};
    job.type = WorkerJob::Type::Start;
    job.remote_id = remote_id;
    job.epoch = conn_epoch;
    job.generation = job_gen;
    job.cmd = norm_cmd;
    EnqueueWorkerJob(std::move(job));
    return;
  }

  if (norm_cmd.action == ExtendedDisplayAction::update_layout) {
    uint64_t current_gen = 0;
    bool authorized_owner = false;
    {
      std::lock_guard lock(mutex_);
      if (host_state_ == ExtendedDisplayState::active &&
          owner_remote_id_ == remote_id) {
        current_gen = generation_;
        authorized_owner = true;
      }
    }
    if (!authorized_owner) {
      ExtendedDisplayStatus reply{};
      reply.state = ExtendedDisplayState::failed;
      reply.request_id = norm_cmd.request_id;
      reply.reason = kExtendedDisplayReasonSessionUnauthorized;
      SendHostStatus(remote_id, reply);
      return;
    }
    WorkerJob job{};
    job.type = WorkerJob::Type::UpdateLayout;
    job.remote_id = remote_id;
    job.epoch = conn_epoch;
    job.generation = current_gen;
    job.cmd = norm_cmd;
    EnqueueWorkerJob(std::move(job));
  }
}

void ExtendedDisplayRuntime::HandleHostStatus(
    const std::string& remote_id, const ExtendedDisplayStatus& status) {
  if (remote_id.empty() || !ValidExtendedDisplayStatus(status)) return;
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return;

  {
    std::lock_guard lock(props->extended_display_mutex_);
    props->extended_display_status_ = status;
    props->extended_display_status_received_ = true;
    ++props->extended_display_status_revision_;
  }
  {
    std::lock_guard lock(client_state_mutex_);
    if (status.state == ExtendedDisplayState::active) {
      client_last_active_status_[remote_id] = status;
    } else if (status.state == ExtendedDisplayState::idle ||
               status.state == ExtendedDisplayState::driver_missing ||
               status.state == ExtendedDisplayState::requires_elevation ||
               (status.state == ExtendedDisplayState::failed &&
                status.applied_width == 0 && status.applied_height == 0)) {
      client_last_active_status_.erase(remote_id);
    }
  }
  if (props->extended_display_only_.load()) {
    if (const auto mouse_control = ResolveClientExtendedDisplayMouseControl(
            status, props->view_only_.load());
        mouse_control.has_value()) {
      props->control_mouse_ = *mouse_control;
      props->enable_mouse_control_ = *mouse_control;
    } else if (status.state == ExtendedDisplayState::idle &&
               status.reason.empty()) {
      props->host_extended_display_driver_ready_.store(
          true, std::memory_order_relaxed);
    } else if (status.state == ExtendedDisplayState::driver_missing) {
      props->host_extended_display_driver_ready_.store(
          false, std::memory_order_relaxed);
    }
  }
  LOG_INFO("Extended display status: remote={} state={} placement={} "
           "{}x{}@{} dpi={}% bounds=[{},{},{},{}] allow_input={} reason={}",
           remote_id, ExtendedDisplayStateName(status.state),
           ExtendedDisplayPlacementName(status.placement), status.applied_width,
           status.applied_height, status.refresh_rate, status.dpi_percent,
           status.left, status.top, status.right, status.bottom,
           status.allow_input, status.reason);
  NotifyClientStatus(remote_id, status);
}

void ExtendedDisplayRuntime::TickHost() {
  if (!HostPlatformSupportsExtendedDisplay() || shutting_down_.load()) return;
  Initialize();

  const auto now = std::chrono::steady_clock::now();
  bool has_display = false;
  bool grace_expired = false;
  bool need_capturer_rebuild = false;
  bool prefer_gdi_fallback = false;
#if defined(_WIN32)
  bool should_poll_geometry = false;
#endif
  std::string active_owner;
  uint64_t active_epoch = 0;
  uint64_t active_gen = 0;
  int active_fps = kDefaultExtendedDisplayRefreshRate;

  {
    std::lock_guard lock(mutex_);
    has_display = (host_state_ != ExtendedDisplayState::idle &&
                   host_state_ != ExtendedDisplayState::stopping) ||
                  grace_timer_.Active();
    if (grace_timer_.IsExpired(now)) {
      grace_expired = true;
      active_owner = grace_timer_.OwnerId();
      grace_timer_.Cancel();
      host_state_ = ExtendedDisplayState::stopping;
      active_gen = ++generation_;
    } else if (host_state_ == ExtendedDisplayState::active &&
               !grace_timer_.Active()) {
#if defined(_WIN32)
      const bool frame_dirty =
          capture_shared_ &&
          capture_shared_->geometry_dirty.exchange(false,
                                                   std::memory_order_acq_rel);
      const bool pending_reset =
          capture_shared_ &&
          capture_shared_->backend_reset.load(std::memory_order_acquire);
      const bool global_geom_hint =
          owner_.display_geometry_changed_.load(std::memory_order_relaxed) &&
          (last_geometry_poll_at_ == std::chrono::steady_clock::time_point{} ||
           now - last_geometry_poll_at_ >= kGeometryHintMinInterval);
      const bool interval_due =
          last_geometry_poll_at_ == std::chrono::steady_clock::time_point{} ||
          now - last_geometry_poll_at_ >= kGeometryPollInterval;
      should_poll_geometry =
          frame_dirty || pending_reset || global_geom_hint || interval_due;
#endif
    }
  }

  if (has_display) {
    const bool privacy_active = owner_.privacy_.Engaged() ||
                                owner_.privacy_.Requested() ||
                                owner_.PrivacyDisplaysOff();
    if (privacy_active) {
      ForceReleaseForPrivacyOrLock(kExtendedDisplayReasonPrivacyActive);
      return;
    }
    if (last_lock_poll_at_ == std::chrono::steady_clock::time_point{} ||
        now - last_lock_poll_at_ >= kScreenLockPollInterval) {
      last_lock_poll_at_ = now;
      if (IsHostScreenLocked()) {
        ForceReleaseForPrivacyOrLock(kExtendedDisplayReasonSessionUnauthorized);
        return;
      }
    }
  }

  if (grace_expired) {
    LOG_INFO("Extended display reconnect grace period expired; releasing "
             "virtual display");
    WorkerJob job{};
    job.type = WorkerJob::Type::Stop;
    job.remote_id = active_owner;
    job.generation = active_gen;
    job.send_reply = false;
    EnqueueWorkerJob(std::move(job));
    return;
  }

#if defined(_WIN32)
  if (should_poll_geometry) {
    last_geometry_poll_at_ = now;
    ExtendedDisplayStatus push_status{};
    bool should_push_status = false;
    std::string push_owner;
    {
      std::unique_lock handle_lock(handle_op_mutex_, std::try_to_lock);
      if (handle_lock.owns_lock()) {
        uint64_t polled_gen = 0;
        bool can_poll = false;
        {
          std::lock_guard lock(mutex_);
          can_poll = !shutting_down_.load() &&
                     host_state_ == ExtendedDisplayState::active &&
                     !grace_timer_.Active() && platform_ &&
                     platform_->handle.active;
          polled_gen = generation_;
        }
        if (can_poll) {
          const auto refreshed = RefreshExtendedDisplayGeometry(
              &platform_->handle, /*query_dpi=*/true);
          if (refreshed.ok && refreshed.changed) {
            std::shared_ptr<CaptureShared> shared_copy;
            void* next_cursor_monitor = nullptr;
            {
              std::lock_guard lock(mutex_);
              if (!shutting_down_.load() && generation_ == polled_gen &&
                  host_state_ == ExtendedDisplayState::active &&
                  !grace_timer_.Active()) {
                placement_ = refreshed.placement;
                applied_width_ = refreshed.applied_width;
                applied_height_ = refreshed.applied_height;
                applied_refresh_rate_ = refreshed.applied_refresh_rate;
                applied_dpi_percent_ = refreshed.applied_dpi_percent;
                bounds_ = DisplayRect{static_cast<int>(refreshed.bounds.left),
                                      static_cast<int>(refreshed.bounds.top),
                                      static_cast<int>(refreshed.bounds.right),
                                      static_cast<int>(refreshed.bounds.bottom),
                                      false};
                active_monitor_handle_ = static_cast<void*>(refreshed.monitor);
                active_device_name_ = NarrowDeviceName(refreshed.device_name);
                push_owner = owner_remote_id_;
                push_status = BuildCurrentHostStatusLocked("");
                should_push_status = !push_owner.empty();
                shared_copy = capture_shared_;
                next_cursor_monitor =
                    (shared_copy && !shared_copy->show_cursor)
                        ? active_monitor_handle_
                        : nullptr;
                if (refreshed.monitor_or_mode_changed) {
                  need_capturer_rebuild = true;
                  prefer_gdi_fallback = false;
                  last_capturer_rebuild_at_ = now;
                  active_owner = owner_remote_id_;
                  active_epoch = owner_epoch_;
                  active_gen = generation_;
                  active_fps = applied_refresh_rate_;
                  if (shared_copy) {
                    shared_copy->backend_reset.store(
                        false, std::memory_order_release);
                  }
                }
              }
            }
            if (shared_copy && refreshed.monitor_or_mode_changed) {
              shared_copy->SetCursorMonitor(next_cursor_monitor);
            }
            LOG_INFO(
                "Extended display geometry refreshed: mode_or_mon={} "
                "bounds_chg={} dpi_chg={} place_chg={} {}x{}@{} dpi={}% "
                "bounds=[{},{},{},{}] placement={}",
                refreshed.monitor_or_mode_changed, refreshed.bounds_changed,
                refreshed.dpi_changed, refreshed.placement_changed,
                refreshed.applied_width, refreshed.applied_height,
                refreshed.applied_refresh_rate, refreshed.applied_dpi_percent,
                refreshed.bounds.left, refreshed.bounds.top,
                refreshed.bounds.right, refreshed.bounds.bottom,
                ExtendedDisplayPlacementName(refreshed.placement));
          }
        }
      }
    }
    if (should_push_status) {
      SendHostStatus(push_owner, push_status);
    }
  }
#endif

  if (!need_capturer_rebuild) {
    std::lock_guard lock(mutex_);
    if (host_state_ == ExtendedDisplayState::active && !grace_timer_.Active() &&
        capture_shared_) {
      const bool reset = capture_shared_->backend_reset.exchange(
          false, std::memory_order_acq_rel);
      const int64_t last_ns =
          capture_shared_->last_frame_ns.load(std::memory_order_relaxed);
      const bool stalled =
          !capture_shared_->is_gdi && last_ns > 0 &&
          (SteadyNowNs() - last_ns) >=
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  kCapturerStallThreshold)
                  .count();
      if ((reset || stalled) &&
          (last_capturer_rebuild_at_ ==
               std::chrono::steady_clock::time_point{} ||
           now - last_capturer_rebuild_at_ >= kCapturerRebuildCooldown)) {
        need_capturer_rebuild = true;
        prefer_gdi_fallback = stalled && !reset;
        last_capturer_rebuild_at_ = now;
        active_owner = owner_remote_id_;
        active_epoch = owner_epoch_;
        active_gen = generation_;
        active_fps = applied_refresh_rate_;
      }
    }
  }

  if (need_capturer_rebuild && !active_owner.empty()) {
    WorkerJob job{};
    job.type = WorkerJob::Type::RebuildCapturer;
    job.remote_id = active_owner;
    job.epoch = active_epoch;
    job.generation = active_gen;
    job.cmd.refresh_rate = active_fps;
    job.prefer_gdi_fallback = prefer_gdi_fallback;
    EnqueueWorkerJob(std::move(job));
  }
}

void ExtendedDisplayRuntime::ForceReleaseForPrivacyOrLock(const char* reason) {
  std::string notify_owner;
  uint64_t next_gen = 0;
  bool had_display = false;
  {
    std::lock_guard lock(mutex_);
    if (host_state_ == ExtendedDisplayState::stopping &&
        !grace_timer_.Active()) {
      return;
    }
    had_display = (host_state_ != ExtendedDisplayState::idle) ||
                  grace_timer_.Active() || !owner_remote_id_.empty();
    if (!had_display) return;
    notify_owner = owner_remote_id_;
    grace_timer_.Cancel();
    host_state_ = ExtendedDisplayState::stopping;
    next_gen = ++generation_;
  }
  LOG_INFO("Force-releasing extended display due to privacy/lock, reason={}",
           reason ? reason : "");
  StopAndDestroyCapturerOutsideLock();
  if (!notify_owner.empty()) {
    ReleaseHostMouseButtons(notify_owner);
  }
  WorkerJob job{};
  job.type = WorkerJob::Type::Stop;
  job.remote_id = notify_owner;
  job.generation = next_gen;
  job.send_reply = !notify_owner.empty();
  job.reason = reason ? reason : "";
  EnqueueWorkerJob(std::move(job));
}

bool ExtendedDisplayRuntime::SuppressesDesktopVideo(
    const std::string& remote_id) const {
  if (remote_id.empty()) return false;
  std::lock_guard lock(mutex_);
  if (extended_only_controllers_.count(remote_id) > 0) return true;
  return owner_remote_id_ == remote_id &&
         host_state_ != ExtendedDisplayState::idle;
}

bool ExtendedDisplayRuntime::HasActiveHostSession(
    const std::string& remote_id) const {
  if (remote_id.empty()) return false;
  std::lock_guard lock(mutex_);
  return host_state_ == ExtendedDisplayState::active &&
         !grace_timer_.Active() && owner_remote_id_ == remote_id &&
         bounds_.Valid();
}

bool ExtendedDisplayRuntime::HasAnyActiveHostSession() const {
  std::lock_guard lock(mutex_);
  return host_state_ == ExtendedDisplayState::active && !grace_timer_.Active() &&
         !owner_remote_id_.empty();
}

bool ExtendedDisplayRuntime::HasAnyHostDisplay() const {
  std::lock_guard lock(mutex_);
  return host_state_ != ExtendedDisplayState::idle || grace_timer_.Active();
}

bool ExtendedDisplayRuntime::HostSessionAllowsInput(
    const std::string& remote_id) const {
  if (remote_id.empty()) return false;
  std::lock_guard lock(mutex_);
  return host_state_ == ExtendedDisplayState::active &&
         !grace_timer_.Active() && owner_remote_id_ == remote_id &&
         allow_input_ && bounds_.Valid();
}

bool ExtendedDisplayRuntime::AnyHostSessionAllowsInput() const {
  std::lock_guard lock(mutex_);
  return host_state_ == ExtendedDisplayState::active &&
         !grace_timer_.Active() && !owner_remote_id_.empty() && allow_input_ &&
         bounds_.Valid();
}

bool ExtendedDisplayRuntime::GetActiveHostDisplayBounds(
    const std::string& remote_id, DisplayRect* out_bounds) const {
  if (remote_id.empty() || out_bounds == nullptr) return false;
  std::lock_guard lock(mutex_);
  if (host_state_ != ExtendedDisplayState::active || grace_timer_.Active() ||
      owner_remote_id_ != remote_id || !bounds_.Valid()) {
    return false;
  }
  *out_bounds = bounds_;
  return true;
}

bool ExtendedDisplayRuntime::GetActiveHostDisplayInfo(
    const std::string& remote_id, DisplayInfo* out_display) const {
  if (remote_id.empty() || out_display == nullptr) return false;
  std::lock_guard lock(mutex_);
  if (host_state_ != ExtendedDisplayState::active || grace_timer_.Active() ||
      owner_remote_id_ != remote_id || !bounds_.Valid()) {
    return false;
  }
  void* handle_ptr = active_monitor_handle_;
  std::string name =
      active_device_name_.empty() ? "ExtendedDisplay" : active_device_name_;
  *out_display = DisplayInfo(handle_ptr, std::move(name), false, bounds_.left,
                             bounds_.top, bounds_.right, bounds_.bottom);
  return true;
}

bool ExtendedDisplayRuntime::RemapHostCursor(const std::string& remote_id,
                                             double abs_x, double abs_y,
                                             float* norm_x, float* norm_y,
                                             bool* in_bounds) const {
  if (norm_x == nullptr || norm_y == nullptr || in_bounds == nullptr) {
    return false;
  }
  DisplayRect bounds{};
  if (!GetActiveHostDisplayBounds(remote_id, &bounds)) {
    return false;
  }
  return MapHostCursorToExtendedDisplay(bounds.left, bounds.top, bounds.right,
                                        bounds.bottom, abs_x, abs_y, norm_x,
                                        norm_y, in_bounds);
}

bool ExtendedDisplayRuntime::RemapCursorStateForController(
    const std::string& remote_id, const std::vector<DisplayInfo>& displays,
    CursorState* state) const {
  if (state == nullptr || remote_id.empty()) return false;
  if (!SuppressesDesktopVideo(remote_id)) return false;

  DisplayRect bounds{};
  if (!GetActiveHostDisplayBounds(remote_id, &bounds)) {
    state->display_id = 0;
    state->position_valid = false;
    state->visual_offset_x = 0.0f;
    state->visual_offset_y = 0.0f;
    return true;
  }

  double abs_x = 0.0;
  double abs_y = 0.0;
  bool have_point = false;
#if defined(_WIN32)
  {
    ScopedWindowsPhysicalCoordinates physical;
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (GetCursorInfo(&ci) != FALSE) {
      abs_x = static_cast<double>(ci.ptScreenPos.x);
      abs_y = static_cast<double>(ci.ptScreenPos.y);
      have_point = true;
    } else {
      POINT pt{};
      if (GetCursorPos(&pt) != FALSE) {
        abs_x = static_cast<double>(pt.x);
        abs_y = static_cast<double>(pt.y);
        have_point = true;
      }
    }
  }
#endif
  if (!have_point && state->position_valid && state->display_id >= 0 &&
      static_cast<std::size_t>(state->display_id) < displays.size()) {
    const auto& d = displays[static_cast<std::size_t>(state->display_id)];
    if (d.width > 0 && d.height > 0) {
      abs_x = static_cast<double>(d.left) +
              static_cast<double>(state->x) * static_cast<double>(d.width);
      abs_y = static_cast<double>(d.top) +
              static_cast<double>(state->y) * static_cast<double>(d.height);
      have_point = std::isfinite(abs_x) && std::isfinite(abs_y);
    }
  }

  float nx = 0.0f;
  float ny = 0.0f;
  bool inside = false;
  if (!have_point ||
      !MapHostCursorToExtendedDisplay(bounds.left, bounds.top, bounds.right,
                                      bounds.bottom, abs_x, abs_y, &nx, &ny,
                                      &inside)) {
    state->display_id = 0;
    state->position_valid = false;
    state->visual_offset_x = 0.0f;
    state->visual_offset_y = 0.0f;
    return true;
  }

  state->display_id = 0;
  state->position_valid = inside;
  state->x = nx;
  state->y = ny;
  state->visual_offset_x = 0.0f;
  state->visual_offset_y = 0.0f;
  return true;
}

InputOutcome ExtendedDisplayRuntime::InjectHostMouse(
    const std::string& remote_id, const RemoteAction& action) {
  if (action.type != ControlType::mouse) return InputOutcome::ignored;
  DisplayRect bounds{};
  bool allowed = false;
  {
    std::lock_guard lock(mutex_);
    if (host_state_ == ExtendedDisplayState::active && !grace_timer_.Active() &&
        owner_remote_id_ == remote_id && bounds_.Valid()) {
      allowed = allow_input_;
      bounds = bounds_;
    }
  }
  if (!allowed || !bounds.Valid()) return InputOutcome::ignored;

#if defined(_WIN32)
  const auto& mouse = action.m;
  if (!std::isfinite(mouse.x) || !std::isfinite(mouse.y)) {
    return InputOutcome::failed;
  }

  INPUT ip{};
  ip.type = INPUT_MOUSE;
  POINT target{};
  if (mouse.relative) {
    if (!std::isfinite(mouse.dx) || !std::isfinite(mouse.dy)) {
      return InputOutcome::failed;
    }
    if (mouse.flag == MouseFlag::move) {
      ip.mi.dx = static_cast<LONG>(std::lround(std::clamp(
          mouse.dx, -kMaxRelativeMouseDelta, kMaxRelativeMouseDelta)));
      ip.mi.dy = static_cast<LONG>(std::lround(std::clamp(
          mouse.dy, -kMaxRelativeMouseDelta, kMaxRelativeMouseDelta)));
      if (ip.mi.dx == 0 && ip.mi.dy == 0) return InputOutcome::applied;
      ip.mi.dwFlags = MOUSEEVENTF_MOVE;
    }
  } else {
    int px = 0;
    int py = 0;
    if (!MapExtendedDisplayPointerToVirtualDesktop(
            bounds.left, bounds.top, bounds.right, bounds.bottom, mouse.x,
            mouse.y, &px, &py)) {
      return InputOutcome::failed;
    }
    target.x = px;
    target.y = py;
  }

  const int button = MouseButtonIndex(mouse.flag);
  if (button >= 0) {
    SetWindowsButtonInput(ip.mi, mouse.flag);
  } else if (mouse.flag == MouseFlag::wheel_vertical ||
             mouse.flag == MouseFlag::wheel_horizontal) {
    ip.mi.dwFlags |= mouse.flag == MouseFlag::wheel_vertical
                         ? MOUSEEVENTF_WHEEL
                         : MOUSEEVENTF_HWHEEL;
    ip.mi.mouseData = mouse.wheel_delta != 0
                          ? static_cast<DWORD>(mouse.wheel_delta)
                          : static_cast<DWORD>(mouse.s) * WHEEL_DELTA;
  } else if (mouse.flag != MouseFlag::move) {
    return InputOutcome::failed;
  }

  ScopedWindowsPhysicalCoordinates physical_coordinates;
  if (!mouse.relative) {
    const int origin_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int origin_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vwidth = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vheight = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vwidth <= 0 || vheight <= 0) return InputOutcome::failed;
    ip.mi.dx = NormalizeAbsoluteMouseCoordinate(target.x, origin_x, vwidth);
    ip.mi.dy = NormalizeAbsoluteMouseCoordinate(target.y, origin_y, vheight);
    ip.mi.dwFlags |=
        MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
  }
  ip.mi.dwExtraInfo = kInjectedMouseInputMarker;

  const bool has_target =
      mouse.flag != MouseFlag::move &&
      (mouse.relative ? GetPhysicalCursorPos(&target) != FALSE : true);

  bool attempted_user_input = false;
  DWORD last_user_error = ERROR_SUCCESS;
  std::string service_response;
  const bool delivered = DispatchDesktopInput(
      [&] {
        return ShouldTryUserDesktopInput(owner_.windows_consent_ui_.load(),
                                         owner_.local_service_available_.load(),
                                         WindowsInputKind::mouse,
                                         has_target ? &target : nullptr);
      },
      [&] {
        attempted_user_input = true;
        SetLastError(ERROR_SUCCESS);
        const bool sent = SendInputOnUserDesktop(ip) == 1;
        const DWORD error = GetLastError();
        last_user_error = error;
        const bool service_available = owner_.local_service_available_.load();
        const bool blocked =
            !sent &&
            (error == ERROR_ACCESS_DENIED || error == ERROR_GEN_FAILURE ||
             error == ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION ||
             (error == ERROR_SUCCESS && service_available));
        return DesktopInputResult{
            sent, IsDesktopTransitionInputError(error) || blocked, blocked};
      },
      [&]() -> DesktopInputResult {
        const int sx = mouse.relative ? static_cast<int>(ip.mi.dx)
                                      : static_cast<int>(target.x);
        const int sy = mouse.relative ? static_cast<int>(ip.mi.dy)
                                      : static_cast<int>(target.y);
        service_response =
            owner_.devices_.SendServiceMouseCommand(sx, sy, mouse);
        const auto json =
            nlohmann::json::parse(service_response, nullptr, false);
        const bool sent = json.is_object() && json.value("ok", false);
        const std::string err =
            json.is_object() ? json.value("error", "") : "";
        if (!attempted_user_input &&
            ((mouse.relative && err == "unknown_command") ||
             (IsSideButton(mouse.flag) && err == "invalid_mouse_flag")) &&
            PreferUserDesktopInput(IsCurrentSessionUserDesktopActive(),
                                   owner_.windows_consent_ui_.load())) {
          return {SendInputOnUserDesktop(ip) == 1};
        }
        return {sent, IsDesktopInputSetupPending(err)};
      });

  if (!delivered) {
    const auto now = std::chrono::steady_clock::now();
    bool should_log = false;
    {
      std::lock_guard lock(mutex_);
      if (last_mouse_inject_fail_log_at_ ==
              std::chrono::steady_clock::time_point{} ||
          now - last_mouse_inject_fail_log_at_ >= kMouseInjectFailLogInterval) {
        last_mouse_inject_fail_log_at_ = now;
        should_log = true;
      }
    }
    if (should_log) {
      LOG_WARN("Extended display mouse injection failed: flag={} rel={} "
               "target=({},{}) bounds=[{},{},{},{}] user_err={} "
               "service_avail={} service_resp={}",
               static_cast<int>(mouse.flag), mouse.relative, target.x, target.y,
               bounds.left, bounds.top, bounds.right, bounds.bottom,
               last_user_error, owner_.local_service_available_.load(),
               service_response);
    }
  }

  if (delivered && button >= 0) {
    const unsigned bit = 1u << static_cast<unsigned>(button);
    if (IsMouseButtonUp(mouse.flag)) {
      host_pressed_mouse_buttons_.fetch_and(~bit, std::memory_order_relaxed);
    } else {
      host_pressed_mouse_buttons_.fetch_or(bit, std::memory_order_relaxed);
    }
  }
  return delivered ? InputOutcome::applied : InputOutcome::failed;
#else
  (void)remote_id;
  (void)action;
  return InputOutcome::ignored;
#endif
}

bool ExtendedDisplayRuntime::ReleaseHostMouseButtons(
    const std::string& remote_id, unsigned mask) {
  (void)remote_id;
  mask &= kAllMouseButtons;
  const unsigned pressed =
      host_pressed_mouse_buttons_.load(std::memory_order_relaxed) & mask;
  if (pressed == 0) return true;
#if defined(_WIN32)
  INPUT input{};
  input.type = INPUT_MOUSE;
  input.mi.dwExtraInfo = kInjectedMouseInputMarker;
  bool all_ok = true;
  for (unsigned i = 0; i < kMouseButtonCount; ++i) {
    const unsigned bit = 1u << i;
    if ((pressed & bit) == 0) continue;
    input.mi.dwFlags = 0;
    input.mi.mouseData = 0;
    SetWindowsButtonInput(input.mi, kMouseButtonUps[i]);
    if (SendInputOnUserDesktop(input) == 1) {
      host_pressed_mouse_buttons_.fetch_and(~bit, std::memory_order_relaxed);
    } else {
      all_ok = false;
    }
  }
  return all_ok;
#else
  host_pressed_mouse_buttons_.fetch_and(~mask, std::memory_order_relaxed);
  return true;
#endif
}

void ExtendedDisplayRuntime::SendHostStatus(
    const std::string& remote_id, const ExtendedDisplayStatus& status) {
  if (remote_id.empty()) return;
  RemoteAction reply{};
  reply.type = ControlType::extended_display_status;
  reply.extended_display_st = status;
  const std::string payload = reply.to_json();
  if (payload.empty()) return;
  const int ret = owner_.SendControllerData(
      remote_id, payload.data(), payload.size(),
      owner_.control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Extended display status send failed: remote={} state={} ret={}",
             remote_id, ExtendedDisplayStateName(status.state), ret);
  }
}

void ExtendedDisplayRuntime::SetPrivacyExtendedActive(
    const std::string& owner_id, bool active) {
  if (owner_id.empty()) return;
  std::unique_lock lock(owner_.connection_status_mutex_);
  owner_.privacy_sessions_.SetExtendedDisplayActive(owner_id, active);
}

ExtendedDisplayStatus ExtendedDisplayRuntime::BuildCurrentHostStatusLocked(
    const std::string& request_id) const {
  ExtendedDisplayStatus status{};
  status.state = host_state_;
  status.request_id = request_id;
  status.placement = placement_;
  status.applied_width = applied_width_;
  status.applied_height = applied_height_;
  status.refresh_rate = applied_refresh_rate_;
  status.dpi_percent = applied_dpi_percent_;
  status.left = bounds_.left;
  status.top = bounds_.top;
  status.right = bounds_.right;
  status.bottom = bounds_.bottom;
  status.allow_input = allow_input_;
  status.reason = kExtendedDisplayReasonOk;
  return status;
}

void ExtendedDisplayRuntime::DestroyCapturerPair(
    std::unique_ptr<ScreenCapturer> capturer,
    std::shared_ptr<CaptureShared> shared) {
  if (shared) {
    shared->active.store(false, std::memory_order_release);
  }
  if (capturer) {
    capturer->Stop();
    capturer->Destroy();
    capturer.reset();
  }
}

void ExtendedDisplayRuntime::StopAndDestroyCapturerOutsideLock() {
  std::unique_ptr<ScreenCapturer> old_capturer;
  std::shared_ptr<CaptureShared> old_shared;
  {
    std::lock_guard lock(mutex_);
    old_capturer = std::move(capturer_);
    old_shared = std::move(capture_shared_);
  }
  DestroyCapturerPair(std::move(old_capturer), std::move(old_shared));
}

bool ExtendedDisplayRuntime::StartCapturerForCurrentHandle(
    const std::string& remote_id, int target_fps, bool show_cursor,
    uint64_t expected_generation, bool skip_dxgi) {
#if defined(_WIN32)
  HMONITOR monitor = nullptr;
  RECT bounds{0, 0, 0, 0};
  std::string device_name;
  int clamped_fps = NormalizeExtendedDisplayRefreshRate(target_fps);

  auto refresh_handle_for_capture = [&]() -> bool {
    ExtendedDisplayStatus changed_status{};
    bool push_changed_status = false;
    {
      std::lock_guard handle_lock(handle_op_mutex_);
      {
        std::lock_guard lock(mutex_);
        if (shutting_down_.load() || generation_ != expected_generation ||
            !platform_ || !platform_->handle.active) {
          return false;
        }
      }
      const auto refreshed = RefreshExtendedDisplayGeometry(
          &platform_->handle, /*query_dpi=*/true);
      {
        std::lock_guard lock(mutex_);
        if (shutting_down_.load() || generation_ != expected_generation ||
            !platform_ || !platform_->handle.active) {
          return false;
        }
        if (refreshed.ok && refreshed.changed) {
          placement_ = refreshed.placement;
          applied_width_ = refreshed.applied_width;
          applied_height_ = refreshed.applied_height;
          applied_refresh_rate_ = refreshed.applied_refresh_rate;
          applied_dpi_percent_ = refreshed.applied_dpi_percent;
          bounds_ = DisplayRect{static_cast<int>(refreshed.bounds.left),
                                static_cast<int>(refreshed.bounds.top),
                                static_cast<int>(refreshed.bounds.right),
                                static_cast<int>(refreshed.bounds.bottom),
                                false};
          active_monitor_handle_ = static_cast<void*>(refreshed.monitor);
          active_device_name_ = NarrowDeviceName(refreshed.device_name);
          if (host_state_ == ExtendedDisplayState::active &&
              owner_remote_id_ == remote_id) {
            changed_status = BuildCurrentHostStatusLocked("");
            push_changed_status = true;
          }
        }
        monitor = platform_->handle.monitor;
        bounds = platform_->handle.bounds;
        device_name = NarrowDeviceName(platform_->handle.device_name);
        if (platform_->handle.applied_refresh_rate > 0) {
          clamped_fps = NormalizeExtendedDisplayRefreshRate(
              platform_->handle.applied_refresh_rate);
        }
      }
    }
    if (push_changed_status) {
      SendHostStatus(remote_id, changed_status);
    }
    return true;
  };

  if (!refresh_handle_for_capture()) {
    return false;
  }

  auto try_backend = [&](std::unique_ptr<ScreenCapturer> backend,
                         const char* method_name, bool is_gdi) -> bool {
    if (!backend) return false;
    auto shared = std::make_shared<CaptureShared>();
    shared->remote_id = remote_id;
    shared->target_fps.store(clamped_fps, std::memory_order_relaxed);
    shared->show_cursor = show_cursor;
    shared->is_gdi = is_gdi;
    shared->SetCursorMonitor(show_cursor ? nullptr
                                         : static_cast<void*>(monitor));

    const auto on_frame = [this, shared](
                              unsigned char* data, int size, int width,
                              int height, const char* source,
                              const MiniRtcNativeVideoFrame* native) {
      if (!shared->active.load(std::memory_order_acquire) ||
          shutting_down_.load(std::memory_order_relaxed)) {
        return;
      }
      if (size == ScreenCapturer::kBackendReset) {
        shared->backend_reset.store(true, std::memory_order_release);
        return;
      }
      if (width <= 0 || height <= 0 ||
          (native == nullptr && (data == nullptr || size <= 0))) {
        return;
      }
      if (source != nullptr && !shared->expected_stream.empty() &&
          shared->expected_stream != source) {
        return;
      }
      shared->last_frame_ns.store(SteadyNowNs(), std::memory_order_relaxed);
      const int prev_w =
          shared->last_frame_width.exchange(width, std::memory_order_relaxed);
      const int prev_h =
          shared->last_frame_height.exchange(height, std::memory_order_relaxed);
      if (prev_w > 0 && prev_h > 0 && (prev_w != width || prev_h != height)) {
        shared->geometry_dirty.store(true, std::memory_order_release);
      }

      shared->ObserveFrameCursorEmbedded(current_capture_frame.cursor_embedded);

      MiniRtcVideoFrame frame{};
      frame.data = reinterpret_cast<const char*>(data);
      frame.size = size > 0 ? static_cast<size_t>(size) : 0;
      frame.width = static_cast<uint32_t>(width);
      frame.height = static_cast<uint32_t>(height);
      frame.native_frame = native;
      const bool need_keyframe =
          shared->keyframe_pending.exchange(false, std::memory_order_acq_rel);
      owner_.WithController(
          shared->remote_id,
          [&](MiniRtcPeerPtr* peer, const std::string& wire) {
            if (need_keyframe) {
              MiniRtcRequestVideoKeyFrame(peer, kExtendedDisplayStreamId);
            }
            const int64_t captured_ts = MiniRtcGetSystemTimeMicros(peer);
            frame.captured_timestamp =
                captured_ts > 0 ? static_cast<uint64_t>(captured_ts) : 0;
            return PeerSendVideoFrameToPeer(peer, &frame,
                                            kExtendedDisplayStreamId,
                                            wire.data(), wire.size());
          });
    };

    if (backend->Init(clamped_fps, on_frame) != 0) {
      backend->Destroy();
      return false;
    }
    const auto candidates = backend->GetDisplayInfoList();
    const int idx = FindVirtualDisplayCandidateIndex(candidates, device_name,
                                                     monitor, bounds);
    if (idx < 0) {
      backend->Destroy();
      return false;
    }
    shared->expected_stream = MakeDisplayStreamId(static_cast<std::size_t>(idx));
    shared->last_frame_ns.store(SteadyNowNs(), std::memory_order_relaxed);
    if (backend->SwitchTo(idx) != 0 || backend->Start(show_cursor) != 0) {
      backend->Destroy();
      return false;
    }

    std::unique_ptr<ScreenCapturer> previous_capturer;
    std::shared_ptr<CaptureShared> previous_shared;
    bool committed = false;
    {
      std::lock_guard lock(mutex_);
      if (!shutting_down_.load() && generation_ == expected_generation &&
          host_state_ == ExtendedDisplayState::active &&
          owner_remote_id_ == remote_id) {
        previous_capturer = std::move(capturer_);
        previous_shared = std::move(capture_shared_);
        capturer_ = std::move(backend);
        capture_shared_ = std::move(shared);
        committed = true;
      }
    }
    DestroyCapturerPair(std::move(previous_capturer), std::move(previous_shared));
    if (!committed) {
      DestroyCapturerPair(std::move(backend), std::move(shared));
      return false;
    }
    LOG_INFO("Extended display capturer started: method={} remote={} fps={} "
             "show_cursor={}",
             method_name, remote_id, clamped_fps, show_cursor);
    return true;
  };

  // Allow DXGI/DWM a brief settle window to enumerate a freshly plugged IDD.
  if (!skip_dxgi) {
    for (int attempt = 0; attempt < 3; ++attempt) {
      if (shutting_down_.load()) return false;
      if (attempt > 0 && !refresh_handle_for_capture()) {
        return false;
      }
      if (try_backend(std::make_unique<ScreenCapturerDxgi>(nullptr), "DXGI",
                      false)) {
        return true;
      }
      if (attempt < 2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
  }
  if (!refresh_handle_for_capture()) {
    return false;
  }
  if (try_backend(WgcPluginCapturer::Create(nullptr), "WGC", false)) {
    return true;
  }
  LOG_WARN("Extended display falling back to GDI capturer for remote={}",
           remote_id);
  return try_backend(std::make_unique<ScreenCapturerGdi>(nullptr), "GDI", true);
#else
  (void)remote_id;
  (void)target_fps;
  (void)show_cursor;
  (void)expected_generation;
  (void)skip_dxgi;
  return false;
#endif
}

void ExtendedDisplayRuntime::RunCleanupRecoveryJob() {
#if defined(_WIN32)
  const auto recovery_io = MakePrivateFileExtendedRecoveryIo();
  std::filesystem::path cache_recovery;
  if (!owner_.cache_path_.empty()) {
    cache_recovery =
        PathFromUtf8(owner_.cache_path_) / "extended_display_recovery.json";
  }
  const auto res = CleanupStaleExtendedDisplayRecovery(
      cache_recovery, recovery_io, /*allow_helper_pipe=*/true);
  if (res.cleaned) {
    LOG_INFO("Startup check cleaned stale extended virtual display");
  } else if (res.found_record && !res.owner_still_alive && !res.error.empty()) {
    LOG_WARN("Startup stale extended display cleanup failed: {}", res.error);
  }
  // Also inspect the default %LOCALAPPDATA% path if portable cache differs.
  const auto default_path = DefaultExtendedDisplayRecoveryPath();
  if (!cache_recovery.empty() && !default_path.empty() &&
      cache_recovery != default_path) {
    CleanupStaleExtendedDisplayRecovery(default_path, recovery_io,
                                        /*allow_helper_pipe=*/true);
  }
#endif
}

void ExtendedDisplayRuntime::RunStartJob(const WorkerJob& job) {
#if defined(_WIN32)
  const auto now = std::chrono::steady_clock::now();
  bool reusing_mounted = false;
  bool need_reprovision = false;
  bool reuse_input_disabled = false;
  bool reuse_failed = false;
  std::string reuse_err;
  {
    std::lock_guard handle_lock(handle_op_mutex_);
    bool prev_allow_input = false;
    {
      std::lock_guard lock(mutex_);
      if (shutting_down_.load() || generation_ != job.generation) return;
      if (platform_ && platform_->handle.active &&
          (grace_timer_.TryClaimReconnect(job.remote_id, now) ||
           owner_remote_id_ == job.remote_id)) {
        reusing_mounted = true;
        prev_allow_input = allow_input_;
      }
    }

    if (reusing_mounted) {
      RefreshExtendedDisplayGeometry(&platform_->handle, /*query_dpi=*/true);
      ExtendedDisplayLiveLayoutState live{};
      live.placement = platform_->handle.placement;
      live.width = platform_->handle.applied_width;
      live.height = platform_->handle.applied_height;
      live.refresh_rate = platform_->handle.applied_refresh_rate;
      live.dpi_percent = platform_->handle.applied_dpi_percent;
      live.bounds = DisplayRect{static_cast<int>(platform_->handle.bounds.left),
                                static_cast<int>(platform_->handle.bounds.top),
                                static_cast<int>(platform_->handle.bounds.right),
                                static_cast<int>(platform_->handle.bounds.bottom),
                                false};
      live.allow_input = prev_allow_input;
      const auto plan = PlanExtendedDisplayLayoutUpdate(live, job.cmd);
      reuse_input_disabled = plan.input_disabled;
      if (plan.need_topology_update &&
          (job.cmd.width != live.width || job.cmd.height != live.height) &&
          !UsbmmiddDeviceSupportsMode(platform_->handle.device_name,
                                      job.cmd.width, job.cmd.height)) {
        // usbmmidd reads custom registry modes only on monitor plug arrival;
        // tear down and freshly provision so non-standard target resolutions
        // (e.g. 3456x2234 or 2056x1328) are registered into the driver table.
        LOG_INFO("Extended display target mode {}x{} not in mounted usbmmidd "
                 "mode table (current {}x{}); reprovisioning virtual display",
                 job.cmd.width, job.cmd.height, live.width, live.height);
        reusing_mounted = false;
        need_reprovision = true;
        reuse_input_disabled = prev_allow_input;
      } else if (plan.need_topology_update) {
        if (!UpdateExtendedUsbmmiddLayout(
                &platform_->handle, job.cmd.placement, job.cmd.width,
                job.cmd.height, job.cmd.refresh_rate, &reuse_err,
                job.cmd.dpi_percent, job.cmd.has_custom_position,
                job.cmd.custom_left, job.cmd.custom_top)) {
          reuse_failed = true;
        }
      } else if (plan.need_dpi_only_update) {
        bool dpi_applied = false;
        std::string dpi_err;
        const int live_dpi = ApplyExtendedDisplayDpiPercent(
            platform_->handle.device_name, job.cmd.dpi_percent, &dpi_applied,
            &dpi_err);
        if (live_dpi > 0) {
          platform_->handle.applied_dpi_percent = live_dpi;
        }
        RefreshExtendedDisplayGeometry(&platform_->handle, /*query_dpi=*/false);
      }
    }
  }

  if (need_reprovision) {
    if (reuse_input_disabled) {
      ReleaseHostMouseButtons(job.remote_id);
      owner_.keyboard_.ReleaseRemotePressedKeys(
          job.remote_id, "extended_display_reprovision");
    }
    std::lock_guard lock(mutex_);
    if (shutting_down_.load() || generation_ != job.generation) return;
    host_state_ = ExtendedDisplayState::provisioning;
    applied_width_ = 0;
    applied_height_ = 0;
    applied_dpi_percent_ = 0;
    bounds_ = {};
    active_monitor_handle_ = nullptr;
    active_device_name_.clear();
  }

  if (reuse_failed) {
    ExtendedDisplayStatus fail{};
    fail.state = ExtendedDisplayState::failed;
    fail.request_id = job.cmd.request_id;
    fail.reason =
        reuse_err.empty() ? kExtendedDisplayReasonTopologyFailed : reuse_err;
    SendHostStatus(job.remote_id, fail);
    return;
  }

  if (reusing_mounted) {
    if (reuse_input_disabled) {
      ReleaseHostMouseButtons(job.remote_id);
      owner_.keyboard_.ReleaseRemotePressedKeys(
          job.remote_id, "extended_display_input_disabled");
    }
    ExtendedDisplayStatus ready{};
    {
      std::lock_guard handle_lock(handle_op_mutex_);
      std::lock_guard lock(mutex_);
      if (shutting_down_.load() || generation_ != job.generation) return;
      owner_remote_id_ = job.remote_id;
      owner_epoch_ = job.epoch;
      host_state_ = ExtendedDisplayState::active;
      placement_ = platform_->handle.placement;
      applied_width_ = platform_->handle.applied_width;
      applied_height_ = platform_->handle.applied_height;
      applied_refresh_rate_ = platform_->handle.applied_refresh_rate;
      applied_dpi_percent_ = platform_->handle.applied_dpi_percent;
      bounds_ = DisplayRect{static_cast<int>(platform_->handle.bounds.left),
                            static_cast<int>(platform_->handle.bounds.top),
                            static_cast<int>(platform_->handle.bounds.right),
                            static_cast<int>(platform_->handle.bounds.bottom),
                            false};
      active_monitor_handle_ = static_cast<void*>(platform_->handle.monitor);
      active_device_name_ = NarrowDeviceName(platform_->handle.device_name);
      allow_input_ = job.cmd.allow_input;
      ready = BuildCurrentHostStatusLocked(job.cmd.request_id);
    }
    SetPrivacyExtendedActive(job.remote_id, true);
    const int live_fps =
        MapExtendedDisplayRefreshToLiveVideoFps(ready.refresh_rate);
    owner_.WithController(
        job.remote_id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
          return MiniRtcUpdateVideoSettings(
              peer, wire.data(), wire.size(), MiniRtcVideoQualityHigh,
              live_fps,
              MiniRtcVideoDegradationPreferenceMaintainResolution);
        });
    const bool show_cursor = PrivacySessionPolicy::IsWebController(job.remote_id);
    if (!StartCapturerForCurrentHandle(job.remote_id, ready.refresh_rate,
                                       show_cursor, job.generation)) {
      ExtendedDisplayStatus fail{};
      fail.state = ExtendedDisplayState::failed;
      fail.request_id = job.cmd.request_id;
      fail.reason = kExtendedDisplayReasonProvisionFailed;
      SendHostStatus(job.remote_id, fail);
      return;
    }
    {
      std::lock_guard lock(mutex_);
      if (shutting_down_.load() || generation_ != job.generation) return;
      ready = BuildCurrentHostStatusLocked(job.cmd.request_id);
    }
    SendHostStatus(job.remote_id, ready);
    return;
  }

  // If a previous owner's virtual display is still mounted (e.g. expired grace
  // window), cleanly tear it down before provisioning a fresh display.
  {
    std::string prev_owner;
    bool had_previous = false;
    {
      std::lock_guard handle_lock(handle_op_mutex_);
      if (platform_ &&
          (platform_->handle.active || platform_->handle.plugged_count > 0)) {
        had_previous = true;
      }
    }
    if (had_previous) {
      {
        std::lock_guard lock(mutex_);
        prev_owner = grace_timer_.OwnerId();
        if (prev_owner.empty() && need_reprovision) {
          prev_owner = job.remote_id;
        }
        grace_timer_.Cancel();
      }
      StopAndDestroyCapturerOutsideLock();
      {
        std::lock_guard handle_lock(handle_op_mutex_);
        if (platform_ &&
            (platform_->handle.active || platform_->handle.plugged_count > 0)) {
          std::string release_err;
          if (!ReleaseExtendedUsbmmiddDisplay(&platform_->handle,
                                              &release_err)) {
            LOG_WARN("Extended display previous mount release failed before "
                     "fresh provision: {}",
                     release_err);
          }
        }
      }
      if (!prev_owner.empty()) {
        SetPrivacyExtendedActive(prev_owner, false);
      }
    }
  }

  // Re-check privacy & lock right before plugging virtual hardware.
  if (shutting_down_.load() || owner_.privacy_.Engaged() ||
      owner_.privacy_.Requested() || owner_.PrivacyDisplaysOff() ||
      IsHostScreenLocked()) {
    const char* reason = IsHostScreenLocked()
                             ? kExtendedDisplayReasonSessionUnauthorized
                             : kExtendedDisplayReasonPrivacyActive;
    {
      std::lock_guard lock(mutex_);
      if (generation_ == job.generation) {
        host_state_ = ExtendedDisplayState::idle;
        owner_remote_id_.clear();
      }
    }
    ExtendedDisplayStatus fail{};
    fail.state = ExtendedDisplayState::failed;
    fail.request_id = job.cmd.request_id;
    fail.reason = reason;
    SendHostStatus(job.remote_id, fail);
    return;
  }

  ExtendedDisplayProvisionRequest req{};
  req.placement = job.cmd.placement;
  req.width = job.cmd.width;
  req.height = job.cmd.height;
  req.refresh_rate = job.cmd.refresh_rate;
  req.dpi_percent = job.cmd.dpi_percent;
  req.has_custom_position = job.cmd.has_custom_position;
  req.custom_left = job.cmd.custom_left;
  req.custom_top = job.cmd.custom_top;
  req.allow_driver_install = false;
  req.recovery_io = MakePrivateFileExtendedRecoveryIo();
  if (!owner_.cache_path_.empty()) {
    req.recovery_file_path =
        PathFromUtf8(owner_.cache_path_) / "extended_display_recovery.json";
  }

  ExtendedDisplayProvisionOutcome outcome =
      ProvisionExtendedUsbmmiddDisplay(req);
  if (!outcome.ok) {
    InvalidateReadinessCache();
    {
      std::lock_guard lock(mutex_);
      if (generation_ == job.generation) {
        host_state_ = ExtendedDisplayState::idle;
        owner_remote_id_.clear();
        owner_epoch_ = 0;
      }
    }
    ExtendedDisplayStatus fail{};
    fail.state = outcome.failure_state;
    fail.request_id = job.cmd.request_id;
    fail.reason = outcome.reason.empty() ? kExtendedDisplayReasonProvisionFailed
                                         : outcome.reason;
    SendHostStatus(job.remote_id, fail);
    return;
  }

  // Validate that the request was not superseded, cancelled, disconnected,
  // locked, or preempted by privacy screen while provisioning ran.
  bool still_valid = !shutting_down_.load() &&
                     owner_.IsAuthorizedController(job.remote_id) &&
                     !owner_.privacy_.Engaged() &&
                     !owner_.privacy_.Requested() &&
                     !owner_.PrivacyDisplaysOff() && !IsHostScreenLocked();
  ExtendedDisplayStatus ready{};
  if (still_valid) {
    std::lock_guard handle_lock(handle_op_mutex_);
    std::lock_guard lock(mutex_);
    if (generation_ != job.generation || owner_remote_id_ != job.remote_id) {
      still_valid = false;
    } else {
      platform_->handle = std::move(outcome.handle);
      host_state_ = ExtendedDisplayState::active;
      placement_ = platform_->handle.placement;
      applied_width_ = platform_->handle.applied_width;
      applied_height_ = platform_->handle.applied_height;
      applied_refresh_rate_ = platform_->handle.applied_refresh_rate;
      applied_dpi_percent_ = platform_->handle.applied_dpi_percent;
      bounds_ = DisplayRect{static_cast<int>(platform_->handle.bounds.left),
                            static_cast<int>(platform_->handle.bounds.top),
                            static_cast<int>(platform_->handle.bounds.right),
                            static_cast<int>(platform_->handle.bounds.bottom),
                            false};
      active_monitor_handle_ = static_cast<void*>(platform_->handle.monitor);
      active_device_name_ = NarrowDeviceName(platform_->handle.device_name);
      allow_input_ = job.cmd.allow_input;
      ready = BuildCurrentHostStatusLocked(job.cmd.request_id);
    }
  }
  if (!still_valid) {
    std::string rollback_err;
    ReleaseExtendedUsbmmiddDisplay(&outcome.handle, &rollback_err);
    {
      std::lock_guard lock(mutex_);
      if (generation_ == job.generation) {
        host_state_ = ExtendedDisplayState::idle;
        owner_remote_id_.clear();
        owner_epoch_ = 0;
      }
    }
    return;
  }

  SetPrivacyExtendedActive(job.remote_id, true);

  const int live_fps =
      MapExtendedDisplayRefreshToLiveVideoFps(ready.refresh_rate);
  owner_.WithController(
      job.remote_id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
        return MiniRtcUpdateVideoSettings(
            peer, wire.data(), wire.size(), MiniRtcVideoQualityHigh, live_fps,
            MiniRtcVideoDegradationPreferenceMaintainResolution);
      });

  const bool show_cursor = PrivacySessionPolicy::IsWebController(job.remote_id);
  if (!StartCapturerForCurrentHandle(job.remote_id, ready.refresh_rate,
                                     show_cursor, job.generation)) {
    {
      std::lock_guard handle_lock(handle_op_mutex_);
      std::string rollback_err;
      ReleaseExtendedUsbmmiddDisplay(&platform_->handle, &rollback_err);
    }
    SetPrivacyExtendedActive(job.remote_id, false);
    {
      std::lock_guard lock(mutex_);
      if (generation_ == job.generation) {
        host_state_ = ExtendedDisplayState::idle;
        owner_remote_id_.clear();
        owner_epoch_ = 0;
        applied_width_ = 0;
        applied_height_ = 0;
        applied_dpi_percent_ = 0;
        bounds_ = {};
        active_monitor_handle_ = nullptr;
        active_device_name_.clear();
      }
    }
    ExtendedDisplayStatus fail{};
    fail.state = ExtendedDisplayState::failed;
    fail.request_id = job.cmd.request_id;
    fail.reason = kExtendedDisplayReasonProvisionFailed;
    SendHostStatus(job.remote_id, fail);
    return;
  }

  {
    std::lock_guard lock(mutex_);
    if (shutting_down_.load() || generation_ != job.generation) return;
    ready = BuildCurrentHostStatusLocked(job.cmd.request_id);
  }
  SendHostStatus(job.remote_id, ready);
#else
  ExtendedDisplayStatus fail{};
  fail.state = ExtendedDisplayState::failed;
  fail.request_id = job.cmd.request_id;
  fail.reason = kExtendedDisplayReasonUnsupported;
  SendHostStatus(job.remote_id, fail);
#endif
}

void ExtendedDisplayRuntime::RunUpdateLayoutJob(const WorkerJob& job) {
#if defined(_WIN32)
  ExtendedDisplayStatus reply{};
  bool need_restart_capturer = false;
  bool input_disabled = false;
  bool aborted = false;

  {
    std::lock_guard handle_lock(handle_op_mutex_);
    {
      std::lock_guard lock(mutex_);
      if (shutting_down_.load() || generation_ != job.generation ||
          host_state_ != ExtendedDisplayState::active ||
          owner_remote_id_ != job.remote_id || !platform_ ||
          !platform_->handle.active) {
        return;
      }
    }

    // Refresh OS geometry first so allow_input-only or DPI-only updates compare
    // against any local Windows Display Settings changes and never overwrite
    // the user's dragged position.
    RefreshExtendedDisplayGeometry(&platform_->handle, /*query_dpi=*/true);

    ExtendedDisplayLiveLayoutState current{};
    HMONITOR old_monitor = nullptr;
    int old_w = 0;
    int old_h = 0;
    int old_hz = kDefaultExtendedDisplayRefreshRate;
    {
      std::lock_guard lock(mutex_);
      if (shutting_down_.load() || generation_ != job.generation ||
          host_state_ != ExtendedDisplayState::active ||
          owner_remote_id_ != job.remote_id || !platform_ ||
          !platform_->handle.active) {
        return;
      }
      placement_ = platform_->handle.placement;
      applied_width_ = platform_->handle.applied_width;
      applied_height_ = platform_->handle.applied_height;
      applied_refresh_rate_ = platform_->handle.applied_refresh_rate;
      applied_dpi_percent_ = platform_->handle.applied_dpi_percent;
      bounds_ = DisplayRect{static_cast<int>(platform_->handle.bounds.left),
                            static_cast<int>(platform_->handle.bounds.top),
                            static_cast<int>(platform_->handle.bounds.right),
                            static_cast<int>(platform_->handle.bounds.bottom),
                            false};
      active_monitor_handle_ = static_cast<void*>(platform_->handle.monitor);
      active_device_name_ = NarrowDeviceName(platform_->handle.device_name);

      current.placement = placement_;
      current.width = applied_width_;
      current.height = applied_height_;
      current.refresh_rate = applied_refresh_rate_;
      current.dpi_percent = applied_dpi_percent_;
      current.bounds = bounds_;
      current.allow_input = allow_input_;

      old_monitor = platform_->handle.monitor;
      old_w = applied_width_;
      old_h = applied_height_;
      old_hz = applied_refresh_rate_;

      allow_input_ = job.cmd.allow_input;
    }

    const auto plan = PlanExtendedDisplayLayoutUpdate(current, job.cmd);
    input_disabled = plan.input_disabled;

    std::string topology_err;
    bool topology_failed = false;
    if (plan.need_topology_update) {
      if (!UpdateExtendedUsbmmiddLayout(
              &platform_->handle, job.cmd.placement, job.cmd.width,
              job.cmd.height, job.cmd.refresh_rate, &topology_err,
              job.cmd.dpi_percent, job.cmd.has_custom_position,
              job.cmd.custom_left, job.cmd.custom_top)) {
        topology_failed = true;
      }
    } else if (plan.need_dpi_only_update) {
      bool dpi_applied = false;
      std::string dpi_err;
      const int live_dpi = ApplyExtendedDisplayDpiPercent(
          platform_->handle.device_name, job.cmd.dpi_percent, &dpi_applied,
          &dpi_err);
      if (live_dpi > 0) {
        platform_->handle.applied_dpi_percent = live_dpi;
      }
      RefreshExtendedDisplayGeometry(&platform_->handle, /*query_dpi=*/false);
    }

    if (topology_failed) {
      const auto live_after_fail = RefreshExtendedDisplayGeometry(
          &platform_->handle, /*query_dpi=*/true);
      std::lock_guard lock(mutex_);
      if (shutting_down_.load() || generation_ != job.generation ||
          host_state_ != ExtendedDisplayState::active ||
          owner_remote_id_ != job.remote_id) {
        aborted = true;
      } else if (live_after_fail.ok) {
        // The virtual display is still active; report the real live geometry
        // with the failure reason instead of tearing down or locking input.
        placement_ = platform_->handle.placement;
        applied_width_ = platform_->handle.applied_width;
        applied_height_ = platform_->handle.applied_height;
        applied_refresh_rate_ = platform_->handle.applied_refresh_rate;
        applied_dpi_percent_ = platform_->handle.applied_dpi_percent;
        bounds_ = DisplayRect{static_cast<int>(platform_->handle.bounds.left),
                              static_cast<int>(platform_->handle.bounds.top),
                              static_cast<int>(platform_->handle.bounds.right),
                              static_cast<int>(platform_->handle.bounds.bottom),
                              false};
        active_monitor_handle_ = static_cast<void*>(platform_->handle.monitor);
        active_device_name_ = NarrowDeviceName(platform_->handle.device_name);
        need_restart_capturer = (platform_->handle.monitor != old_monitor) ||
                                (applied_width_ != old_w) ||
                                (applied_height_ != old_h) ||
                                (applied_refresh_rate_ != old_hz) || !capturer_;
        reply = BuildCurrentHostStatusLocked(job.cmd.request_id);
        reply.reason = topology_err.empty()
                           ? kExtendedDisplayReasonTopologyFailed
                           : topology_err;
      } else {
        reply = BuildCurrentHostStatusLocked(job.cmd.request_id);
        reply.state = ExtendedDisplayState::failed;
        reply.reason = topology_err.empty()
                           ? kExtendedDisplayReasonTopologyFailed
                           : topology_err;
      }
    } else {
      std::lock_guard lock(mutex_);
      if (shutting_down_.load() || generation_ != job.generation ||
          host_state_ != ExtendedDisplayState::active ||
          owner_remote_id_ != job.remote_id) {
        aborted = true;
      } else {
        placement_ = platform_->handle.placement;
        applied_width_ = platform_->handle.applied_width;
        applied_height_ = platform_->handle.applied_height;
        applied_refresh_rate_ = platform_->handle.applied_refresh_rate;
        applied_dpi_percent_ = platform_->handle.applied_dpi_percent;
        bounds_ = DisplayRect{static_cast<int>(platform_->handle.bounds.left),
                              static_cast<int>(platform_->handle.bounds.top),
                              static_cast<int>(platform_->handle.bounds.right),
                              static_cast<int>(platform_->handle.bounds.bottom),
                              false};
        active_monitor_handle_ = static_cast<void*>(platform_->handle.monitor);
        active_device_name_ = NarrowDeviceName(platform_->handle.device_name);
        need_restart_capturer = (platform_->handle.monitor != old_monitor) ||
                                (applied_width_ != old_w) ||
                                (applied_height_ != old_h) ||
                                (applied_refresh_rate_ != old_hz) || !capturer_;
        reply = BuildCurrentHostStatusLocked(job.cmd.request_id);
      }
    }
  }

  if (input_disabled) {
    ReleaseHostMouseButtons(job.remote_id);
    owner_.keyboard_.ReleaseRemotePressedKeys(
        job.remote_id, "extended_display_input_disabled");
  }
  if (aborted) return;

  if (need_restart_capturer) {
    const int live_fps =
        MapExtendedDisplayRefreshToLiveVideoFps(reply.refresh_rate);
    owner_.WithController(
        job.remote_id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
          return MiniRtcUpdateVideoSettings(
              peer, wire.data(), wire.size(), MiniRtcVideoQualityHigh,
              live_fps,
              MiniRtcVideoDegradationPreferenceMaintainResolution);
        });
    const bool show_cursor = PrivacySessionPolicy::IsWebController(job.remote_id);
    StartCapturerForCurrentHandle(job.remote_id, reply.refresh_rate,
                                  show_cursor, job.generation);
    if (reply.state == ExtendedDisplayState::active) {
      const std::string saved_reason = reply.reason;
      std::lock_guard lock(mutex_);
      if (!shutting_down_.load() && generation_ == job.generation &&
          host_state_ == ExtendedDisplayState::active &&
          owner_remote_id_ == job.remote_id) {
        reply = BuildCurrentHostStatusLocked(job.cmd.request_id);
        reply.reason = saved_reason;
      }
    }
  }

  SendHostStatus(job.remote_id, reply);
#else
  ExtendedDisplayStatus fail{};
  fail.state = ExtendedDisplayState::failed;
  fail.request_id = job.cmd.request_id;
  fail.reason = kExtendedDisplayReasonUnsupported;
  SendHostStatus(job.remote_id, fail);
#endif
}

void ExtendedDisplayRuntime::RunStopJob(const WorkerJob& job) {
  StopAndDestroyCapturerOutsideLock();
  if (!job.remote_id.empty()) {
    ReleaseHostMouseButtons(job.remote_id);
  }

  std::string release_err;
  bool released = true;
#if defined(_WIN32)
  {
    std::lock_guard handle_lock(handle_op_mutex_);
    if (platform_ &&
        (platform_->handle.active || platform_->handle.plugged_count > 0)) {
      released =
          ReleaseExtendedUsbmmiddDisplay(&platform_->handle, &release_err);
    }
  }
#endif

  std::string prev_owner;
  {
    std::lock_guard lock(mutex_);
    if (generation_ == job.generation) {
      prev_owner = owner_remote_id_;
      owner_remote_id_.clear();
      owner_epoch_ = 0;
      host_state_ = ExtendedDisplayState::idle;
      applied_width_ = 0;
      applied_height_ = 0;
      applied_dpi_percent_ = 0;
      bounds_ = {};
      active_monitor_handle_ = nullptr;
      active_device_name_.clear();
      grace_timer_.Cancel();
    }
  }
  if (!prev_owner.empty()) {
    SetPrivacyExtendedActive(prev_owner, false);
  }
  if (!job.remote_id.empty() && job.remote_id != prev_owner) {
    SetPrivacyExtendedActive(job.remote_id, false);
  }

  if (job.send_reply && !job.remote_id.empty() && !shutting_down_.load()) {
    ExtendedDisplayStatus reply{};
    if (!job.reason.empty()) {
      reply.state = ExtendedDisplayState::failed;
      reply.reason = job.reason;
    } else if (!released) {
      reply.state = ExtendedDisplayState::failed;
      reply.reason =
          release_err.empty() ? kExtendedDisplayReasonReleaseFailed : release_err;
    } else {
      reply.state = ExtendedDisplayState::idle;
      reply.reason = kExtendedDisplayReasonOk;
    }
    reply.request_id = job.cmd.request_id;
    SendHostStatus(job.remote_id, reply);
  }
}

void ExtendedDisplayRuntime::RunInstallDriverJob(const WorkerJob& job) {
#if defined(_WIN32)
  const auto result = EnsureUsbmmiddDriverInstalled();
  InvalidateReadinessCache();

  ExtendedDisplayStatus reply{};
  reply.request_id = job.cmd.request_id;
  if (result.ok) {
    reply.state = ExtendedDisplayState::idle;
    reply.reason = kExtendedDisplayReasonOk;
    SendHostStatus(job.remote_id, reply);
    owner_.RefreshHostCapabilities();
    return;
  }
  if (result.requires_elevation) {
    reply.state = ExtendedDisplayState::requires_elevation;
    reply.reason = kExtendedDisplayReasonRequiresElevation;
  } else if (result.package_missing) {
    reply.state = ExtendedDisplayState::driver_missing;
    reply.reason = kExtendedDisplayReasonPackageMissing;
  } else if (result.reboot_required) {
    reply.state = ExtendedDisplayState::failed;
    reply.reason = kExtendedDisplayReasonRebootRequired;
  } else {
    reply.state = ExtendedDisplayState::failed;
    reply.reason =
        result.error.empty() ? kExtendedDisplayReasonDriverMissing : result.error;
  }
  SendHostStatus(job.remote_id, reply);
#else
  ExtendedDisplayStatus reply{};
  reply.state = ExtendedDisplayState::failed;
  reply.request_id = job.cmd.request_id;
  reply.reason = kExtendedDisplayReasonUnsupported;
  SendHostStatus(job.remote_id, reply);
#endif
}

void ExtendedDisplayRuntime::RunRebuildCapturerJob(const WorkerJob& job) {
#if defined(_WIN32)
  int live_hz = job.cmd.refresh_rate;
  {
    std::lock_guard lock(mutex_);
    if (shutting_down_.load() || generation_ != job.generation ||
        host_state_ != ExtendedDisplayState::active ||
        owner_remote_id_ != job.remote_id || grace_timer_.Active()) {
      return;
    }
    if (applied_refresh_rate_ > 0) {
      live_hz = applied_refresh_rate_;
    }
  }
  const int live_fps = MapExtendedDisplayRefreshToLiveVideoFps(live_hz);
  owner_.WithController(
      job.remote_id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
        return MiniRtcUpdateVideoSettings(
            peer, wire.data(), wire.size(), MiniRtcVideoQualityHigh, live_fps,
            MiniRtcVideoDegradationPreferenceMaintainResolution);
      });
  const bool show_cursor = PrivacySessionPolicy::IsWebController(job.remote_id);
  StartCapturerForCurrentHandle(job.remote_id, live_hz, show_cursor,
                                job.generation, job.prefer_gdi_fallback);
#else
  (void)job;
#endif
}

bool ExtendedDisplayRuntime::BuildClientBaseUpdateCommand(
    const std::string& remote_id, ExtendedDisplayCommand* out_cmd) const {
  if (out_cmd == nullptr) return false;
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return false;

  ExtendedDisplayStatus live_status{};
  bool has_live_status = false;
  ExtendedDisplayCommand initial_cmd{};
  {
    std::lock_guard lock(props->extended_display_mutex_);
    initial_cmd = props->extended_display_initial_cmd_;
    if (props->extended_display_status_received_ &&
        props->extended_display_status_.applied_width > 0 &&
        props->extended_display_status_.applied_height > 0) {
      live_status = props->extended_display_status_;
      has_live_status = true;
    }
  }
  if (!has_live_status) {
    std::lock_guard lock(client_state_mutex_);
    if (const auto it = client_last_active_status_.find(remote_id);
        it != client_last_active_status_.end() &&
        it->second.applied_width > 0 && it->second.applied_height > 0) {
      live_status = it->second;
      has_live_status = true;
    }
  }

  *out_cmd = BuildExtendedDisplayUpdateLayoutCommand(
      live_status, has_live_status, initial_cmd);
  if (props->view_only_.load()) {
    out_cmd->allow_input = false;
  }
  return true;
}

bool ExtendedDisplayRuntime::SendCommand(const std::string& remote_id,
                                         ExtendedDisplayCommand cmd) {
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || !props->peer_ || props->closing_.load() ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return false;
  }
  if ((cmd.action == ExtendedDisplayAction::start ||
       cmd.action == ExtendedDisplayAction::update_layout) &&
      props->view_only_.load()) {
    cmd.allow_input = false;
  }
  if (cmd.request_id.empty()) {
    std::lock_guard lock(props->extended_display_mutex_);
    const uint64_t seq = ++props->extended_display_next_request_seq_;
    cmd.request_id = "ext-" + std::to_string(seq);
  }
  cmd = NormalizeExtendedDisplayCommand(cmd);
  if (cmd.action == ExtendedDisplayAction::start ||
      cmd.action == ExtendedDisplayAction::update_layout) {
    std::string host_version;
    {
      std::lock_guard lock(props->remote_update_mutex_);
      host_version = props->remote_update_current_version_;
    }
    if (IsLegacyExtendedDisplayResolutionHostVersion(host_version)) {
      int clamped_w = cmd.width;
      int clamped_h = cmd.height;
      if (ClampExtendedDisplayResolutionForLegacyHost(
              cmd.width, cmd.height, &clamped_w, &clamped_h)) {
        LOG_INFO("Extended display host version '{}' < 1.7.13-35; clamping "
                 "requested {}x{} to legacy host ceiling {}x{}",
                 host_version, cmd.width, cmd.height, clamped_w, clamped_h);
        cmd.width = clamped_w;
        cmd.height = clamped_h;
      }
    }
  }
  RemoteAction action{};
  action.type = ControlType::extended_display_command;
  action.extended_display_cmd = cmd;
  const std::string payload = action.to_json();
  if (payload.empty()) return false;
  const int ret = MiniRtcSendReliableDataFrame(
      props->peer_, payload.data(), payload.size(),
      props->control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Extended display command send failed: remote={} action={} ret={}",
             remote_id, ExtendedDisplayActionName(cmd.action), ret);
    return false;
  }
  if (cmd.action == ExtendedDisplayAction::start) {
    {
      std::lock_guard lock(props->extended_display_mutex_);
      props->extended_display_initial_cmd_ = cmd;
      props->extended_display_initial_cmd_.request_id.clear();
      props->extended_display_status_.state = ExtendedDisplayState::provisioning;
      props->extended_display_status_.request_id = cmd.request_id;
      props->extended_display_status_.placement = cmd.placement;
      props->extended_display_status_.dpi_percent = cmd.dpi_percent;
      props->extended_display_status_.allow_input = cmd.allow_input;
      props->extended_display_status_.reason.clear();
      ++props->extended_display_status_revision_;
    }
    if (props->extended_display_only_.load()) {
      const bool allow = !props->view_only_.load() && cmd.allow_input;
      props->control_mouse_ = allow;
      props->enable_mouse_control_ = allow;
    }
  } else if (cmd.action == ExtendedDisplayAction::stop) {
    std::lock_guard lock(props->extended_display_mutex_);
    props->extended_display_status_.state = ExtendedDisplayState::stopping;
    props->extended_display_status_.request_id = cmd.request_id;
    ++props->extended_display_status_revision_;
  }
  return true;
}

bool ExtendedDisplayRuntime::UpdateLayout(
    const std::string& remote_id, ExtendedDisplayPlacement placement, int width,
    int height, int refresh_rate, bool allow_input, int dpi_percent,
    bool has_custom_position, int custom_left, int custom_top) {
  ExtendedDisplayCommand cmd{};
  cmd.action = ExtendedDisplayAction::update_layout;
  cmd.placement = placement;
  cmd.width = width;
  cmd.height = height;
  cmd.refresh_rate = refresh_rate;
  cmd.dpi_percent = dpi_percent;
  cmd.allow_input = allow_input;
  cmd.has_custom_position = has_custom_position;
  cmd.custom_left = custom_left;
  cmd.custom_top = custom_top;
  return SendCommand(remote_id, std::move(cmd));
}

bool ExtendedDisplayRuntime::SetAllowInput(const std::string& remote_id,
                                           bool allow_input) {
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return false;
  ExtendedDisplayCommand cmd{};
  if (!BuildClientBaseUpdateCommand(remote_id, &cmd)) return false;
  const bool effective_allow = !props->view_only_.load() && allow_input;
  cmd.allow_input = effective_allow;
  if (!SendCommand(remote_id, std::move(cmd))) return false;
  if (props->extended_display_only_.load()) {
    props->control_mouse_ = effective_allow;
    props->enable_mouse_control_ = effective_allow;
  }
  return true;
}

bool ExtendedDisplayRuntime::SetPlacement(const std::string& remote_id,
                                          ExtendedDisplayPlacement placement,
                                          bool clear_custom_position) {
  ExtendedDisplayCommand cmd{};
  if (!BuildClientBaseUpdateCommand(remote_id, &cmd)) return false;
  cmd.placement = placement;
  if (clear_custom_position) {
    cmd.has_custom_position = false;
    cmd.custom_left = 0;
    cmd.custom_top = 0;
  }
  return SendCommand(remote_id, std::move(cmd));
}

bool ExtendedDisplayRuntime::SetDpiPercent(const std::string& remote_id,
                                           int dpi_percent) {
  ExtendedDisplayCommand cmd{};
  if (!BuildClientBaseUpdateCommand(remote_id, &cmd)) return false;
  cmd.dpi_percent = NormalizeExtendedDisplayDpiPercent(dpi_percent);
  return SendCommand(remote_id, std::move(cmd));
}

bool ExtendedDisplayRuntime::SetCustomPosition(const std::string& remote_id,
                                               int custom_left,
                                               int custom_top) {
  ExtendedDisplayCommand cmd{};
  if (!BuildClientBaseUpdateCommand(remote_id, &cmd)) return false;
  cmd.has_custom_position = true;
  cmd.custom_left = ClampExtendedDisplayCustomCoord(custom_left);
  cmd.custom_top = ClampExtendedDisplayCustomCoord(custom_top);
  return SendCommand(remote_id, std::move(cmd));
}

bool ExtendedDisplayRuntime::RequestDriverInstall(
    const std::string& remote_id) {
  ExtendedDisplayCommand cmd{};
  cmd.action = ExtendedDisplayAction::install_driver;
  return SendCommand(remote_id, std::move(cmd));
}

bool ExtendedDisplayRuntime::Stop(const std::string& remote_id) {
  ExtendedDisplayCommand cmd{};
  cmd.action = ExtendedDisplayAction::stop;
  return SendCommand(remote_id, std::move(cmd));
}

bool ExtendedDisplayRuntime::GetCurrentStatus(
    const std::string& remote_id, ExtendedDisplayStatus* out_status) const {
  if (out_status == nullptr) return false;
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return false;
  std::lock_guard lock(props->extended_display_mutex_);
  if (!props->extended_display_status_received_) return false;
  *out_status = props->extended_display_status_;
  return true;
}

ExtendedDisplayClientSnapshot ExtendedDisplayRuntime::GetClientSnapshot(
    const std::string& remote_id) const {
  ExtendedDisplayClientSnapshot snap{};
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return snap;
  snap.session_exists = true;
  snap.connected =
      props->connection_established_.load(std::memory_order_acquire) &&
      props->connection_status_.load(std::memory_order_acquire) ==
          MiniRtcConnectionConnected;
  snap.extended_display_only = props->extended_display_only_.load();
  snap.host_supported = props->host_supports_extended_display_.load();
  snap.host_driver_ready = props->host_extended_display_driver_ready_.load();
  snap.host_max_count = props->host_extended_display_max_count_.load();
  {
    std::lock_guard lock(props->extended_display_mutex_);
    snap.status_received = props->extended_display_status_received_;
    snap.revision = props->extended_display_status_revision_;
    snap.status = props->extended_display_status_;
    snap.initial_cmd = props->extended_display_initial_cmd_;
  }
  {
    std::lock_guard lock(client_state_mutex_);
    if (const auto it = client_last_active_status_.find(remote_id);
        it != client_last_active_status_.end()) {
      snap.has_active_status = true;
      snap.last_active_status = it->second;
    }
  }
  return snap;
}

void ExtendedDisplayRuntime::ClearClientSessionState(
    const std::string& remote_id) {
  if (remote_id.empty()) return;
  std::lock_guard lock(client_state_mutex_);
  client_last_active_status_.erase(remote_id);
}

void ExtendedDisplayRuntime::SetStatusCallback(StatusCallback cb) {
  std::lock_guard lock(callback_mutex_);
  status_callback_ = std::move(cb);
}

void ExtendedDisplayRuntime::NotifyClientStatus(
    const std::string& remote_id, const ExtendedDisplayStatus& status) {
  StatusCallback cb;
  {
    std::lock_guard lock(callback_mutex_);
    cb = status_callback_;
  }
  if (cb) {
    cb(remote_id, status);
  }
  if (auto props = owner_.FindRemoteSession(remote_id);
      props && !props->closing_.load()) {
    owner_.NotifyVideoFrameReady(*props);
  }
}

}  // namespace crossdesk
