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

constexpr const char* kExtendedDisplayStreamId = "Display1";
constexpr auto kReadinessCacheTtl = std::chrono::seconds(15);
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
                                     HMONITOR monitor, const RECT& bounds) {
  if (monitor != nullptr) {
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      if (candidates[i].handle == static_cast<void*>(monitor)) {
        return static_cast<int>(i);
      }
    }
  }
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const auto& d = candidates[i];
    if (d.left == bounds.left && d.top == bounds.top &&
        d.right == bounds.right && d.bottom == bounds.bottom) {
      return static_cast<int>(i);
    }
  }
  return -1;
}
#endif

}  // namespace

struct ExtendedDisplayRuntime::CaptureShared {
  std::string remote_id;
  std::string expected_stream;
  std::atomic<bool> active{true};
  std::atomic<bool> keyframe_pending{true};
  std::atomic<bool> backend_reset{false};
  std::atomic<int> target_fps{kDefaultExtendedDisplayRefreshRate};
  std::atomic<int64_t> last_frame_ns{0};
  bool show_cursor = false;
  bool is_gdi = false;
#if defined(_WIN32)
  void* cursor_monitor = nullptr;
  bool cursor_embedded = false;
  ~CaptureShared() {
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

struct ExtendedDisplayRuntime::WorkerJob {
  enum class Type {
    CleanupRecovery,
    Start,
    UpdateLayout,
    Stop,
    InstallDriver,
    RebuildCapturer,
  };
  Type type = Type::Stop;
  std::string remote_id;
  uint64_t epoch = 0;
  uint64_t generation = 0;
  ExtendedDisplayCommand cmd{};
  bool send_reply = true;
  bool prefer_gdi_fallback = false;
  std::string reason;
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
  if (platform_ &&
      (platform_->handle.active || platform_->handle.plugged_count > 0)) {
    std::string release_err;
    ReleaseExtendedUsbmmiddDisplay(&platform_->handle, &release_err);
  }
#endif

  {
    std::lock_guard lock(mutex_);
    owner_remote_id_.clear();
    owner_epoch_ = 0;
    host_state_ = ExtendedDisplayState::idle;
    applied_width_ = 0;
    applied_height_ = 0;
    bounds_ = {};
    active_monitor_handle_ = nullptr;
    active_device_name_.clear();
    extended_only_controllers_.clear();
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

  {
    std::lock_guard lock(mutex_);
    const bool grace_expired =
        grace_timer_.IsExpired(std::chrono::steady_clock::now());
    if (grace_expired) {
      grace_timer_.Cancel();
    }
    ctx.has_active_owner = !grace_expired && !owner_remote_id_.empty() &&
                           host_state_ != ExtendedDisplayState::idle;
    ctx.active_owner_id = ctx.has_active_owner ? owner_remote_id_ : std::string{};
    ctx.active_count = ctx.has_active_owner ? 1 : 0;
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
  if (props->extended_display_only_.load()) {
    if (status.state == ExtendedDisplayState::active) {
      const bool allow = !props->view_only_.load() && status.allow_input;
      props->control_mouse_ = allow;
      props->enable_mouse_control_ = allow;
    } else if (status.state == ExtendedDisplayState::idle &&
               status.reason.empty()) {
      props->host_extended_display_driver_ready_.store(
          true, std::memory_order_relaxed);
    } else if (status.state == ExtendedDisplayState::driver_missing) {
      props->host_extended_display_driver_ready_.store(
          false, std::memory_order_relaxed);
    }
  }
  LOG_INFO("Extended display status: remote={} state={} placement={} {}x{}@{} "
           "bounds=[{},{},{},{}] allow_input={} reason={}",
           remote_id, ExtendedDisplayStateName(status.state),
           ExtendedDisplayPlacementName(status.placement), status.applied_width,
           status.applied_height, status.refresh_rate, status.left, status.top,
           status.right, status.bottom, status.allow_input, status.reason);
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
  std::string active_owner;
  uint64_t active_epoch = 0;
  uint64_t active_gen = 0;
  int active_fps = kDefaultExtendedDisplayRefreshRate;

  {
    std::lock_guard lock(mutex_);
    has_display = (host_state_ != ExtendedDisplayState::idle) ||
                  grace_timer_.Active();
    if (grace_timer_.IsExpired(now)) {
      grace_expired = true;
      active_owner = grace_timer_.OwnerId();
      grace_timer_.Cancel();
      host_state_ = ExtendedDisplayState::stopping;
      active_gen = ++generation_;
    } else if (host_state_ == ExtendedDisplayState::active &&
               !grace_timer_.Active() && capture_shared_) {
      const bool reset =
          capture_shared_->backend_reset.exchange(false, std::memory_order_acq_rel);
      const int64_t last_ns =
          capture_shared_->last_frame_ns.load(std::memory_order_relaxed);
      const bool stalled =
          !capture_shared_->is_gdi && last_ns > 0 &&
          (SteadyNowNs() - last_ns) >=
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  kCapturerStallThreshold)
                  .count();
      if ((reset || stalled) &&
          (last_capturer_rebuild_at_ == std::chrono::steady_clock::time_point{} ||
           now - last_capturer_rebuild_at_ >= kCapturerRebuildCooldown)) {
        need_capturer_rebuild = true;
        prefer_gdi_fallback = stalled;
        last_capturer_rebuild_at_ = now;
        active_owner = owner_remote_id_;
        active_epoch = owner_epoch_;
        active_gen = generation_;
        active_fps = applied_refresh_rate_;
      }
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

  const bool delivered = DispatchDesktopInput(
      [&] {
        return ShouldTryUserDesktopInput(owner_.windows_consent_ui_.load(),
                                         owner_.local_service_available_.load(),
                                         WindowsInputKind::mouse,
                                         has_target ? &target : nullptr);
      },
      [&] {
        SetLastError(ERROR_SUCCESS);
        const bool sent = SendInputOnUserDesktop(ip) == 1;
        const DWORD error = GetLastError();
        const bool blocked =
            error == ERROR_ACCESS_DENIED || error == ERROR_GEN_FAILURE ||
            error == ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION;
        return DesktopInputResult{
            sent, IsDesktopTransitionInputError(error) || blocked, blocked};
      },
      [&]() -> DesktopInputResult {
        const int sx = mouse.relative ? static_cast<int>(ip.mi.dx)
                                      : static_cast<int>(target.x);
        const int sy = mouse.relative ? static_cast<int>(ip.mi.dy)
                                      : static_cast<int>(target.y);
        const std::string response =
            owner_.devices_.SendServiceMouseCommand(sx, sy, mouse);
        const auto json = nlohmann::json::parse(response, nullptr, false);
        const bool sent = json.is_object() && json.value("ok", false);
        const std::string err =
            json.is_object() ? json.value("error", "") : "";
        return {sent, IsDesktopInputSetupPending(err)};
      });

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
  {
    std::lock_guard lock(mutex_);
    if (shutting_down_.load() || generation_ != expected_generation ||
        !platform_ || !platform_->handle.active) {
      return false;
    }
    monitor = platform_->handle.monitor;
    bounds = platform_->handle.bounds;
  }

  const int clamped_fps = NormalizeExtendedDisplayRefreshRate(target_fps);

  auto try_backend = [&](std::unique_ptr<ScreenCapturer> backend,
                         const char* method_name, bool is_gdi) -> bool {
    if (!backend) return false;
    auto shared = std::make_shared<CaptureShared>();
    shared->remote_id = remote_id;
    shared->target_fps.store(clamped_fps, std::memory_order_relaxed);
    shared->show_cursor = show_cursor;
    shared->is_gdi = is_gdi;
    shared->cursor_monitor = show_cursor ? nullptr : static_cast<void*>(monitor);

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

      if (shared->cursor_monitor != nullptr &&
          shared->cursor_embedded != current_capture_frame.cursor_embedded) {
        shared->cursor_embedded = current_capture_frame.cursor_embedded;
        SharedCapturedCursorState().UpdateIndependent(shared->cursor_embedded,
                                                      shared->cursor_monitor);
      }

      MiniRtcVideoFrame frame{};
      frame.data = reinterpret_cast<const char*>(data);
      frame.size = size;
      frame.width = width;
      frame.height = height;
      frame.native_frame = native;
      const bool need_keyframe =
          shared->keyframe_pending.exchange(false, std::memory_order_acq_rel);
      owner_.WithController(
          shared->remote_id,
          [&](MiniRtcPeerPtr* peer, const std::string& wire) {
            if (need_keyframe) {
              MiniRtcRequestVideoKeyFrame(peer, kExtendedDisplayStreamId);
            }
            frame.captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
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
    const int idx = FindVirtualDisplayCandidateIndex(candidates, monitor, bounds);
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
      if (try_backend(std::make_unique<ScreenCapturerDxgi>(nullptr), "DXGI",
                      false)) {
        return true;
      }
      if (attempt < 2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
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
  ExtendedDisplayPlacement current_placement = ExtendedDisplayPlacement::right;
  int current_w = 0;
  int current_h = 0;
  int current_hz = kDefaultExtendedDisplayRefreshRate;
  {
    std::lock_guard lock(mutex_);
    if (shutting_down_.load() || generation_ != job.generation) return;
    if (platform_ && platform_->handle.active &&
        (grace_timer_.TryClaimReconnect(job.remote_id, now) ||
         owner_remote_id_ == job.remote_id)) {
      reusing_mounted = true;
      current_placement = placement_;
      current_w = applied_width_;
      current_h = applied_height_;
      current_hz = applied_refresh_rate_;
    }
  }

  if (reusing_mounted) {
    const bool layout_changed =
        (job.cmd.placement != current_placement) ||
        (job.cmd.width != current_w) || (job.cmd.height != current_h) ||
        (job.cmd.refresh_rate != current_hz);
    if (layout_changed) {
      std::string err;
      if (!UpdateExtendedUsbmmiddLayout(
              &platform_->handle, job.cmd.placement, job.cmd.width,
              job.cmd.height, job.cmd.refresh_rate, &err)) {
        ExtendedDisplayStatus fail{};
        fail.state = ExtendedDisplayState::failed;
        fail.request_id = job.cmd.request_id;
        fail.reason = err.empty() ? kExtendedDisplayReasonTopologyFailed : err;
        SendHostStatus(job.remote_id, fail);
        return;
      }
    }
    ExtendedDisplayStatus ready{};
    {
      std::lock_guard lock(mutex_);
      if (shutting_down_.load() || generation_ != job.generation) return;
      owner_remote_id_ = job.remote_id;
      owner_epoch_ = job.epoch;
      host_state_ = ExtendedDisplayState::active;
      placement_ = platform_->handle.placement;
      applied_width_ = platform_->handle.applied_width;
      applied_height_ = platform_->handle.applied_height;
      applied_refresh_rate_ = platform_->handle.applied_refresh_rate;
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
    SendHostStatus(job.remote_id, ready);
    return;
  }

  // If a previous owner's virtual display is still mounted (e.g. expired grace
  // window), cleanly tear it down before provisioning a fresh display.
  if (platform_ &&
      (platform_->handle.active || platform_->handle.plugged_count > 0)) {
    std::string prev_owner;
    {
      std::lock_guard lock(mutex_);
      prev_owner = grace_timer_.OwnerId();
      grace_timer_.Cancel();
    }
    StopAndDestroyCapturerOutsideLock();
    std::string release_err;
    ReleaseExtendedUsbmmiddDisplay(&platform_->handle, &release_err);
    if (!prev_owner.empty()) SetPrivacyExtendedActive(prev_owner, false);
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
  {
    std::lock_guard lock(mutex_);
    if (generation_ != job.generation || owner_remote_id_ != job.remote_id) {
      still_valid = false;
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

  ExtendedDisplayStatus ready{};
  {
    std::lock_guard lock(mutex_);
    platform_->handle = std::move(outcome.handle);
    host_state_ = ExtendedDisplayState::active;
    placement_ = platform_->handle.placement;
    applied_width_ = platform_->handle.applied_width;
    applied_height_ = platform_->handle.applied_height;
    applied_refresh_rate_ = platform_->handle.applied_refresh_rate;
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
            peer, wire.data(), wire.size(), MiniRtcVideoQualityHigh, live_fps,
            MiniRtcVideoDegradationPreferenceMaintainResolution);
      });

  const bool show_cursor = PrivacySessionPolicy::IsWebController(job.remote_id);
  if (!StartCapturerForCurrentHandle(job.remote_id, ready.refresh_rate,
                                     show_cursor, job.generation)) {
    std::string rollback_err;
    ReleaseExtendedUsbmmiddDisplay(&platform_->handle, &rollback_err);
    SetPrivacyExtendedActive(job.remote_id, false);
    {
      std::lock_guard lock(mutex_);
      if (generation_ == job.generation) {
        host_state_ = ExtendedDisplayState::idle;
        owner_remote_id_.clear();
        owner_epoch_ = 0;
        applied_width_ = 0;
        applied_height_ = 0;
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
  bool need_topology_update = false;
  bool input_disabled = false;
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
    input_disabled = allow_input_ && !job.cmd.allow_input;
    allow_input_ = job.cmd.allow_input;
    old_monitor = platform_->handle.monitor;
    old_w = applied_width_;
    old_h = applied_height_;
    old_hz = applied_refresh_rate_;
    need_topology_update = (job.cmd.placement != placement_) ||
                           (job.cmd.width != applied_width_) ||
                           (job.cmd.height != applied_height_) ||
                           (job.cmd.refresh_rate != applied_refresh_rate_);
  }

  if (input_disabled) {
    ReleaseHostMouseButtons(job.remote_id);
  }

  if (need_topology_update) {
    std::string err;
    if (!UpdateExtendedUsbmmiddLayout(
            &platform_->handle, job.cmd.placement, job.cmd.width,
            job.cmd.height, job.cmd.refresh_rate, &err)) {
      ExtendedDisplayStatus fail{};
      fail.state = ExtendedDisplayState::failed;
      fail.request_id = job.cmd.request_id;
      fail.reason = err.empty() ? kExtendedDisplayReasonTopologyFailed : err;
      SendHostStatus(job.remote_id, fail);
      return;
    }
  }

  ExtendedDisplayStatus updated{};
  bool need_restart_capturer = false;
  {
    std::lock_guard lock(mutex_);
    if (shutting_down_.load() || generation_ != job.generation ||
        host_state_ != ExtendedDisplayState::active ||
        owner_remote_id_ != job.remote_id) {
      return;
    }
    placement_ = platform_->handle.placement;
    applied_width_ = platform_->handle.applied_width;
    applied_height_ = platform_->handle.applied_height;
    applied_refresh_rate_ = platform_->handle.applied_refresh_rate;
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
    updated = BuildCurrentHostStatusLocked(job.cmd.request_id);
  }

  if (need_restart_capturer) {
    const int live_fps =
        MapExtendedDisplayRefreshToLiveVideoFps(updated.refresh_rate);
    owner_.WithController(
        job.remote_id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
          return MiniRtcUpdateVideoSettings(
              peer, wire.data(), wire.size(), MiniRtcVideoQualityHigh,
              live_fps,
              MiniRtcVideoDegradationPreferenceMaintainResolution);
        });
    const bool show_cursor = PrivacySessionPolicy::IsWebController(job.remote_id);
    StartCapturerForCurrentHandle(job.remote_id, updated.refresh_rate,
                                  show_cursor, job.generation);
  }

  SendHostStatus(job.remote_id, updated);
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
  if (platform_ &&
      (platform_->handle.active || platform_->handle.plugged_count > 0)) {
    released = ReleaseExtendedUsbmmiddDisplay(&platform_->handle, &release_err);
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
  {
    std::lock_guard lock(mutex_);
    if (shutting_down_.load() || generation_ != job.generation ||
        host_state_ != ExtendedDisplayState::active ||
        owner_remote_id_ != job.remote_id || grace_timer_.Active()) {
      return;
    }
  }
  const bool show_cursor = PrivacySessionPolicy::IsWebController(job.remote_id);
  StartCapturerForCurrentHandle(job.remote_id, job.cmd.refresh_rate, show_cursor,
                                job.generation, job.prefer_gdi_fallback);
#else
  (void)job;
#endif
}

bool ExtendedDisplayRuntime::SendCommand(const std::string& remote_id,
                                         ExtendedDisplayCommand cmd) {
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || !props->peer_ || props->closing_.load() ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return false;
  }
  if (cmd.request_id.empty()) {
    std::lock_guard lock(props->extended_display_mutex_);
    const uint64_t seq = ++props->extended_display_next_request_seq_;
    cmd.request_id = "ext-" + std::to_string(seq);
  }
  cmd = NormalizeExtendedDisplayCommand(cmd);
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
    std::lock_guard lock(props->extended_display_mutex_);
    props->extended_display_status_.state = ExtendedDisplayState::provisioning;
    props->extended_display_status_.request_id = cmd.request_id;
    props->extended_display_status_.placement = cmd.placement;
    props->extended_display_status_.allow_input = cmd.allow_input;
    props->extended_display_status_.reason.clear();
    ++props->extended_display_status_revision_;
  } else if (cmd.action == ExtendedDisplayAction::stop) {
    std::lock_guard lock(props->extended_display_mutex_);
    props->extended_display_status_.state = ExtendedDisplayState::stopping;
    props->extended_display_status_.request_id = cmd.request_id;
    ++props->extended_display_status_revision_;
  }
  return true;
}

bool ExtendedDisplayRuntime::UpdateLayout(const std::string& remote_id,
                                          ExtendedDisplayPlacement placement,
                                          int width, int height,
                                          int refresh_rate, bool allow_input,
                                          int dpi_percent) {
  ExtendedDisplayCommand cmd{};
  cmd.action = ExtendedDisplayAction::update_layout;
  cmd.placement = placement;
  cmd.width = width;
  cmd.height = height;
  cmd.refresh_rate = refresh_rate;
  cmd.dpi_percent = dpi_percent;
  cmd.allow_input = allow_input;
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

ExtendedDisplayClientSnapshot ExtendedDisplayRuntime::GetClientSnapshot(
    const std::string& remote_id) const {
  ExtendedDisplayClientSnapshot snap{};
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return snap;
  snap.session_exists = true;
  snap.connected =
      props->connection_established_ &&
      props->connection_status_.load() == MiniRtcConnectionConnected;
  snap.extended_display_only = props->extended_display_only_.load();
  snap.host_supported = props->host_supports_extended_display_.load();
  snap.host_driver_ready = props->host_extended_display_driver_ready_.load();
  snap.host_max_count = props->host_extended_display_max_count_.load();
  {
    std::lock_guard lock(props->extended_display_mutex_);
    snap.status_received = props->extended_display_status_received_;
    snap.revision = props->extended_display_status_revision_;
    snap.status = props->extended_display_status_;
  }
  return snap;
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
