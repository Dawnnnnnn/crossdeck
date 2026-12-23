/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _EXTENDED_DISPLAY_RUNTIME_H_
#define _EXTENDED_DISPLAY_RUNTIME_H_

#include <extended_display_protocol.h>
#include <remote_action.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "display_info.h"
#include "features/input/input_outcome.h"

namespace crossdesk {

class GuiRuntime;
class PeerEventHandler;
class ScreenCapturer;

// Cached host-side capability snapshot advertised in HostInfo and exposed to UI.
struct ExtendedDisplayHostCapability {
  bool supported = false;
  bool driver_ready = false;
  bool package_available = false;
  bool can_provision_now = false;
  bool requires_elevation = false;
  uint8_t max_count = 0;
};

// Thread-safe controller-side snapshot exposed to desktop UI.
struct ExtendedDisplayClientSnapshot {
  bool session_exists = false;
  bool connected = false;
  bool extended_display_only = false;
  bool host_supported = false;
  bool host_driver_ready = false;
  uint8_t host_max_count = 0;
  bool status_received = false;
  uint64_t revision = 0;
  ExtendedDisplayStatus status{};
  bool has_active_status = false;
  ExtendedDisplayStatus last_active_status{};
  ExtendedDisplayCommand initial_cmd{};
};

// Host-side live layout snapshot used to plan minimal runtime layout updates.
struct ExtendedDisplayLiveLayoutState {
  ExtendedDisplayPlacement placement = ExtendedDisplayPlacement::right;
  int width = 0;
  int height = 0;
  int refresh_rate = kDefaultExtendedDisplayRefreshRate;
  int dpi_percent = 0;
  DisplayRect bounds{};
  bool allow_input = true;
};

struct ExtendedDisplayLayoutUpdatePlan {
  bool need_topology_update = false;
  bool need_dpi_only_update = false;
  bool allow_input_changed = false;
  bool input_disabled = false;
};

// Pure decision helper for RunUpdateLayoutJob:
// - Pure allow_input toggles skip both topology and DPI changes and preserve
//   any custom staggered bounds.
// - Pure dpi_percent changes skip topology rebuild and capturer restart.
// - Mode, placement, or custom-position changes trigger a topology update.
inline ExtendedDisplayLayoutUpdatePlan PlanExtendedDisplayLayoutUpdate(
    const ExtendedDisplayLiveLayoutState& current,
    const ExtendedDisplayCommand& cmd) noexcept {
  ExtendedDisplayLayoutUpdatePlan plan{};
  plan.allow_input_changed = (cmd.allow_input != current.allow_input);
  plan.input_disabled = current.allow_input && !cmd.allow_input;

  const bool mode_changed = (cmd.width != current.width) ||
                            (cmd.height != current.height) ||
                            (cmd.refresh_rate != current.refresh_rate);
  const bool placement_changed = (cmd.placement != current.placement);
  const bool custom_pos_changed =
      cmd.has_custom_position &&
      (!current.bounds.Valid() || cmd.custom_left != current.bounds.left ||
       cmd.custom_top != current.bounds.top);

  plan.need_topology_update =
      mode_changed || placement_changed || custom_pos_changed;
  plan.need_dpi_only_update =
      !plan.need_topology_update &&
      (cmd.dpi_percent > 0 && cmd.dpi_percent != current.dpi_percent);
  return plan;
}

// Pure controller-side update_layout baseline builder that preserves the host's
// latest live resolution, refresh rate, DPI, placement, allow_input, and
// dragged custom (left, top) coordinates unless the caller overrides them.
inline ExtendedDisplayCommand BuildExtendedDisplayUpdateLayoutCommand(
    const ExtendedDisplayStatus& base_status, bool has_base_status,
    const ExtendedDisplayCommand& initial_cmd) {
  ExtendedDisplayCommand cmd{};
  cmd.action = ExtendedDisplayAction::update_layout;
  if (has_base_status && base_status.applied_width > 0 &&
      base_status.applied_height > 0) {
    cmd.placement = base_status.placement;
    cmd.width = base_status.applied_width;
    cmd.height = base_status.applied_height;
    cmd.refresh_rate = base_status.refresh_rate > 0
                           ? base_status.refresh_rate
                           : (initial_cmd.refresh_rate > 0
                                  ? initial_cmd.refresh_rate
                                  : kDefaultExtendedDisplayRefreshRate);
    cmd.dpi_percent =
        base_status.dpi_percent > 0
            ? NormalizeExtendedDisplayDpiPercent(base_status.dpi_percent)
            : NormalizeExtendedDisplayDpiPercent(initial_cmd.dpi_percent);
    cmd.allow_input = base_status.allow_input;
    if (base_status.right > base_status.left &&
        base_status.bottom > base_status.top &&
        ValidExtendedDisplayCustomCoord(base_status.left) &&
        ValidExtendedDisplayCustomCoord(base_status.top)) {
      cmd.has_custom_position = true;
      cmd.custom_left = base_status.left;
      cmd.custom_top = base_status.top;
    }
  } else {
    cmd.placement = initial_cmd.placement;
    cmd.width = initial_cmd.width;
    cmd.height = initial_cmd.height;
    cmd.refresh_rate = initial_cmd.refresh_rate;
    cmd.dpi_percent = initial_cmd.dpi_percent;
    cmd.allow_input = initial_cmd.allow_input;
    cmd.has_custom_position = initial_cmd.has_custom_position;
    cmd.custom_left = initial_cmd.custom_left;
    cmd.custom_top = initial_cmd.custom_top;
  }
  return NormalizeExtendedDisplayCommand(cmd);
}

// Strips the Windows GDI device namespace prefix ("\\.\") so raw device names
// like "\\.\DISPLAY2" match capturer labels like "DISPLAY2".
inline std::string_view StripExtendedDisplayDevicePrefix(
    std::string_view name) noexcept {
  constexpr std::string_view kWinDevicePrefix = "\\\\.\\";
  if (name.size() >= kWinDevicePrefix.size() &&
      name.substr(0, kWinDevicePrefix.size()) == kWinDevicePrefix) {
    name.remove_prefix(kWinDevicePrefix.size());
  }
  return name;
}

inline bool ExtendedDisplayDeviceNamesMatch(std::string_view a,
                                            std::string_view b) noexcept {
  const std::string_view na = StripExtendedDisplayDevicePrefix(a);
  const std::string_view nb = StripExtendedDisplayDevicePrefix(b);
  if (na.empty() || na.size() != nb.size()) return false;
  for (std::size_t i = 0; i < na.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(na[i]);
    const unsigned char cb = static_cast<unsigned char>(nb[i]);
    const unsigned char la =
        (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32) : ca;
    const unsigned char lb =
        (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32) : cb;
    if (la != lb) return false;
  }
  return true;
}

// Matches an active virtual display against capturer DisplayInfo candidates by:
// 1. normalized device name (case-insensitive, ignoring optional "\\.\" prefix)
// 2. OS monitor handle pointer
// 3. exact physical desktop bounds
inline int FindExtendedDisplayCandidateIndex(
    const std::vector<DisplayInfo>& candidates, std::string_view device_name,
    const void* monitor, const DisplayRect& bounds) noexcept {
  if (!StripExtendedDisplayDevicePrefix(device_name).empty()) {
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      if (ExtendedDisplayDeviceNamesMatch(candidates[i].name, device_name)) {
        return static_cast<int>(i);
      }
    }
  }
  if (monitor != nullptr) {
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      if (candidates[i].handle == monitor) {
        return static_cast<int>(i);
      }
    }
  }
  if (bounds.Valid()) {
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      const auto& d = candidates[i];
      if (d.left == bounds.left && d.top == bounds.top &&
          d.right == bounds.right && d.bottom == bounds.bottom) {
        return static_cast<int>(i);
      }
    }
  }
  return -1;
}

// Computes whether a received ExtendedDisplayStatus should update controller
// mouse/keyboard control flags. Only authoritative active statuses update
// control_mouse_; transient provisioning/failed/driver states never lock input.
inline std::optional<bool> ResolveClientExtendedDisplayMouseControl(
    const ExtendedDisplayStatus& status, bool view_only) noexcept {
  if (status.state != ExtendedDisplayState::active) {
    return std::nullopt;
  }
  return !view_only && status.allow_input;
}

// Host-side access context evaluated for incoming extended_display_command.
struct ExtendedDisplayAccessContext {
  bool host_supported = false;
  bool authorized_controller = false;
  bool uses_host_mirror = false;
  bool no_screen_only = false;
  bool privacy_active = false;
  bool screen_locked = false;
  bool has_active_owner = false;
  std::string active_owner_id;
  uint8_t active_count = 0;
  uint8_t max_count = kDefaultHostExtendedDisplayMaxCount;
  std::string requester_id;
};

struct ExtendedDisplayPolicyDecision {
  bool allowed = false;
  bool should_reply_error = false;
  ExtendedDisplayState error_state = ExtendedDisplayState::failed;
  std::string reason;
};

// Pure policy evaluator for host-side extended-display command authorization.
inline ExtendedDisplayPolicyDecision EvaluateExtendedDisplayCommandPolicy(
    const ExtendedDisplayAccessContext& ctx,
    const ExtendedDisplayCommand& cmd) {
  if (!ctx.authorized_controller || ctx.uses_host_mirror) {
    return {false, false, ExtendedDisplayState::failed,
            kExtendedDisplayReasonSessionUnauthorized};
  }
  if (!ctx.host_supported) {
    return {false, true, ExtendedDisplayState::failed,
            kExtendedDisplayReasonUnsupported};
  }
  if (ctx.no_screen_only) {
    return {false, true, ExtendedDisplayState::failed,
            kExtendedDisplayReasonSessionUnauthorized};
  }

  switch (cmd.action) {
    case ExtendedDisplayAction::query:
      return {true, false, ExtendedDisplayState::idle, {}};
    case ExtendedDisplayAction::stop:
      if (ctx.has_active_owner && ctx.active_owner_id != ctx.requester_id) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonSessionUnauthorized};
      }
      return {true, false, ExtendedDisplayState::idle, {}};
    case ExtendedDisplayAction::install_driver:
      if (ctx.screen_locked) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonSessionUnauthorized};
      }
      if (ctx.privacy_active) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonPrivacyActive};
      }
      return {true, false, ExtendedDisplayState::idle, {}};
    case ExtendedDisplayAction::start:
      if (!ValidExtendedDisplayCommand(cmd)) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonInvalidParams};
      }
      if (ctx.privacy_active) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonPrivacyActive};
      }
      if (ctx.screen_locked) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonSessionUnauthorized};
      }
      if (ctx.has_active_owner && ctx.active_owner_id != ctx.requester_id &&
          ctx.active_count >= ctx.max_count) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonLimitReached};
      }
      return {true, false, ExtendedDisplayState::idle, {}};
    case ExtendedDisplayAction::update_layout:
      if (!ValidExtendedDisplayCommand(cmd)) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonInvalidParams};
      }
      if (ctx.privacy_active) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonPrivacyActive};
      }
      if (ctx.screen_locked) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonSessionUnauthorized};
      }
      if (!ctx.has_active_owner || ctx.active_owner_id != ctx.requester_id) {
        return {false, true, ExtendedDisplayState::failed,
                kExtendedDisplayReasonSessionUnauthorized};
      }
      return {true, false, ExtendedDisplayState::idle, {}};
  }
  return {false, true, ExtendedDisplayState::failed,
          kExtendedDisplayReasonInvalidParams};
}

// Pure host-cursor -> normalized extended-display coordinate remapper.
// Correctly handles negative virtual-desktop coordinates (left/top placements).
// Returns false only for invalid display bounds or non-finite input.
// When the cursor lies outside the extended display, sets *out_in_bounds=false
// and returns true so the caller can hide the secondary display cursor.
inline bool MapHostCursorToExtendedDisplay(int left, int top, int right,
                                           int bottom, double abs_x,
                                           double abs_y, float* out_norm_x,
                                           float* out_norm_y,
                                           bool* out_in_bounds) noexcept {
  if (out_norm_x == nullptr || out_norm_y == nullptr ||
      out_in_bounds == nullptr) {
    return false;
  }
  *out_norm_x = 0.0f;
  *out_norm_y = 0.0f;
  *out_in_bounds = false;
  if (right <= left || bottom <= top || !std::isfinite(abs_x) ||
      !std::isfinite(abs_y)) {
    return false;
  }
  const double d_left = static_cast<double>(left);
  const double d_top = static_cast<double>(top);
  const double d_right = static_cast<double>(right);
  const double d_bottom = static_cast<double>(bottom);
  if (abs_x < d_left || abs_x >= d_right || abs_y < d_top ||
      abs_y >= d_bottom) {
    return true;
  }
  const double width = d_right - d_left;
  const double height = d_bottom - d_top;
  const double nx = (std::max)(0.0, (std::min)(1.0, (abs_x - d_left) / width));
  const double ny = (std::max)(0.0, (std::min)(1.0, (abs_y - d_top) / height));
  *out_norm_x = static_cast<float>(nx);
  *out_norm_y = static_cast<float>(ny);
  *out_in_bounds = true;
  return true;
}

// Pure controller normalized [0, 1] -> host virtual-desktop pixel mapper.
// Handles negative virtual-desktop coordinates (left < 0 or top < 0) and
// clamps the upper edge to (right - 1, bottom - 1) so input never bleeds onto
// an adjacent monitor.
inline bool MapExtendedDisplayPointerToVirtualDesktop(
    int left, int top, int right, int bottom, float norm_x, float norm_y,
    int* out_pixel_x, int* out_pixel_y) noexcept {
  if (out_pixel_x == nullptr || out_pixel_y == nullptr) return false;
  if (right <= left || bottom <= top || !std::isfinite(norm_x) ||
      !std::isfinite(norm_y)) {
    return false;
  }
  const int width = right - left;
  const int height = bottom - top;
  const float cx = (std::max)(0.0f, (std::min)(1.0f, norm_x));
  const float cy = (std::max)(0.0f, (std::min)(1.0f, norm_y));
  const int ox = (std::min)(static_cast<int>(cx * static_cast<float>(width)),
                            width - 1);
  const int oy = (std::min)(static_cast<int>(cy * static_cast<float>(height)),
                            height - 1);
  *out_pixel_x = left + ox;
  *out_pixel_y = top + oy;
  return true;
}

inline int MapExtendedDisplayRefreshToLiveVideoFps(int refresh_rate) noexcept {
  if (refresh_rate <= 30) return 30;
  if (refresh_rate <= 60) return 60;
  if (refresh_rate <= 120) return 120;
  return 144;
}

// Pure 10-second unexpected-disconnect grace period state machine.
class ExtendedDisplayGraceTimer {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr auto kGraceDuration = std::chrono::seconds(10);

  void Enter(std::string owner_id, Clock::time_point now = Clock::now(),
             std::chrono::seconds duration = kGraceDuration) {
    active_ = !owner_id.empty();
    owner_id_ = std::move(owner_id);
    deadline_ = now + duration;
  }

  void Cancel() {
    active_ = false;
    owner_id_.clear();
    deadline_ = {};
  }

  bool Active() const noexcept { return active_; }
  const std::string& OwnerId() const noexcept { return owner_id_; }

  bool IsExpired(Clock::time_point now = Clock::now()) const noexcept {
    return active_ && now >= deadline_;
  }

  bool TryClaimReconnect(const std::string& remote_id,
                         Clock::time_point now = Clock::now()) {
    if (!active_ || remote_id.empty() || owner_id_ != remote_id ||
        now >= deadline_) {
      return false;
    }
    Cancel();
    return true;
  }

 private:
  bool active_ = false;
  std::string owner_id_;
  Clock::time_point deadline_{};
};

// Coordinates both host-side virtual extended display provisioning/capture/
// input/cursor routing and controller-side extended-display commands/status.
class ExtendedDisplayRuntime {
 public:
  using StatusCallback =
      std::function<void(const std::string&, const ExtendedDisplayStatus&)>;

  explicit ExtendedDisplayRuntime(GuiRuntime& owner);
  ~ExtendedDisplayRuntime();

  ExtendedDisplayRuntime(const ExtendedDisplayRuntime&) = delete;
  ExtendedDisplayRuntime& operator=(const ExtendedDisplayRuntime&) = delete;

  // Host lifecycle.
  static bool HostPlatformSupportsExtendedDisplay() noexcept;
  void Initialize();
  void TickHost();
  void Shutdown();

  // Lightweight cached host readiness probe for HostInfo.
  ExtendedDisplayHostCapability QueryHostCapability(
      bool force_refresh = false) const;
  void InvalidateReadinessCache();

  // Host connection notifications.
  void OnControllerConnected(const std::string& remote_id, uint64_t epoch,
                             bool extended_display_only);
  void NoteControllerCapabilities(const std::string& remote_id,
                                  bool extended_display_only);
  // Safe to invoke while holding GuiRuntime::connection_status_mutex_.
  void MarkControllerDisconnected(const std::string& remote_id);
  // Must be called outside connection_status_mutex_.
  void OnControllerDisconnected(const std::string& remote_id);

  // Inbound wire message dispatch.
  void HandleControllerCommand(const std::string& remote_id,
                               PeerEventHandler* source,
                               const ExtendedDisplayCommand& cmd);
  void HandleHostStatus(const std::string& remote_id,
                        const ExtendedDisplayStatus& status);

  // Host video/input/cursor integration queries.
  bool SuppressesDesktopVideo(const std::string& remote_id) const;
  bool HasActiveHostSession(const std::string& remote_id) const;
  bool HasAnyActiveHostSession() const;
  // True while provisioning, active, or in the 10-second disconnect grace
  // window (i.e. whenever a virtual display is or may be mounted).
  bool HasAnyHostDisplay() const;
  bool HostSessionAllowsInput(const std::string& remote_id) const;
  bool AnyHostSessionAllowsInput() const;
  bool GetActiveHostDisplayBounds(const std::string& remote_id,
                                  DisplayRect* out_bounds) const;
  bool GetActiveHostDisplayInfo(const std::string& remote_id,
                                DisplayInfo* out_display) const;

  // Remaps host absolute virtual-desktop cursor coordinates into normalized
  // [0, 1] coordinates of |remote_id|'s active extended display.
  // Returns true if |remote_id| owns an active extended display (with
  // *in_bounds indicating whether the cursor is currently inside that display).
  bool RemapHostCursor(const std::string& remote_id, double abs_x,
                       double abs_y, float* norm_x, float* norm_y,
                       bool* in_bounds) const;

  // Integration hook called by GuiRuntime::RemapCursorStateForController.
  bool RemapCursorStateForController(const std::string& remote_id,
                                     const std::vector<DisplayInfo>& displays,
                                     CursorState* state) const;

  // Immediately stops capture and tears down any mounted extended display
  // (e.g. when privacy screen activates or the host session locks).
  void ForceReleaseForPrivacyOrLock(const char* reason);

  // Host-side mouse injection onto the active virtual extended display.
  InputOutcome InjectHostMouse(const std::string& remote_id,
                               const RemoteAction& action);
  bool ReleaseHostMouseButtons(const std::string& remote_id,
                               unsigned mask = kAllMouseButtons);

  // Controller-side APIs exposed to UI layer.
  bool SendCommand(const std::string& remote_id, ExtendedDisplayCommand cmd);
  bool UpdateLayout(const std::string& remote_id,
                    ExtendedDisplayPlacement placement, int width, int height,
                    int refresh_rate, bool allow_input, int dpi_percent = 0,
                    bool has_custom_position = false, int custom_left = 0,
                    int custom_top = 0);
  bool SetAllowInput(const std::string& remote_id, bool allow_input);
  bool SetPlacement(const std::string& remote_id,
                    ExtendedDisplayPlacement placement,
                    bool clear_custom_position = true);
  bool SetDpiPercent(const std::string& remote_id, int dpi_percent);
  bool SetCustomPosition(const std::string& remote_id, int custom_left,
                         int custom_top);
  bool RequestDriverInstall(const std::string& remote_id);
  bool Stop(const std::string& remote_id);
  bool GetCurrentStatus(const std::string& remote_id,
                        ExtendedDisplayStatus* out_status) const;
  ExtendedDisplayClientSnapshot GetClientSnapshot(
      const std::string& remote_id) const;
  void ClearClientSessionState(const std::string& remote_id);
  void SetStatusCallback(StatusCallback cb);
  void NotifyClientStatus(const std::string& remote_id,
                          const ExtendedDisplayStatus& status);

 private:
  struct CaptureShared;
  struct PlatformHandle;
  struct WorkerJob {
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

  void EnsureWorkerStartedLocked();
  void EnqueueWorkerJob(WorkerJob job);
  void WorkerLoop();
  void RunStartJob(const WorkerJob& job);
  void RunUpdateLayoutJob(const WorkerJob& job);
  void RunStopJob(const WorkerJob& job);
  void RunInstallDriverJob(const WorkerJob& job);
  void RunRebuildCapturerJob(const WorkerJob& job);
  void RunCleanupRecoveryJob();

  void SendHostStatus(const std::string& remote_id,
                      const ExtendedDisplayStatus& status);
  void SetPrivacyExtendedActive(const std::string& owner_id, bool active);
  bool StartCapturerForCurrentHandle(const std::string& remote_id,
                                     int target_fps, bool show_cursor,
                                     uint64_t expected_generation,
                                     bool skip_dxgi = false);
  void StopAndDestroyCapturerOutsideLock();
  void DestroyCapturerPair(std::unique_ptr<ScreenCapturer> capturer,
                           std::shared_ptr<CaptureShared> shared);
  ExtendedDisplayStatus BuildCurrentHostStatusLocked(
      const std::string& request_id) const;
  bool BuildClientBaseUpdateCommand(const std::string& remote_id,
                                    ExtendedDisplayCommand* out_cmd) const;

  GuiRuntime& owner_;
  mutable std::mutex mutex_;
#if defined(_WIN32)
  // Serializes all platform_->handle mutations and OS geometry queries outside
  // mutex_. Lock order: handle_op_mutex_ before mutex_.
  std::mutex handle_op_mutex_;
#endif
  std::unique_ptr<PlatformHandle> platform_;
  std::unordered_set<std::string> extended_only_controllers_;
  std::string owner_remote_id_;
  uint64_t owner_epoch_ = 0;
  uint64_t generation_ = 0;
  ExtendedDisplayState host_state_ = ExtendedDisplayState::idle;
  ExtendedDisplayPlacement placement_ = ExtendedDisplayPlacement::right;
  int applied_width_ = 0;
  int applied_height_ = 0;
  int applied_refresh_rate_ = kDefaultExtendedDisplayRefreshRate;
  int applied_dpi_percent_ = 0;
  DisplayRect bounds_{};
  void* active_monitor_handle_ = nullptr;
  std::string active_device_name_;
  bool allow_input_ = true;
  bool startup_recovery_queued_ = false;
  ExtendedDisplayGraceTimer grace_timer_;

  std::unique_ptr<ScreenCapturer> capturer_;
  std::shared_ptr<CaptureShared> capture_shared_;
  std::chrono::steady_clock::time_point last_capturer_rebuild_at_{};
  std::chrono::steady_clock::time_point last_lock_poll_at_{};
#if defined(_WIN32)
  std::chrono::steady_clock::time_point last_geometry_poll_at_{};
  std::chrono::steady_clock::time_point last_mouse_inject_fail_log_at_{};
#endif

  mutable std::mutex client_state_mutex_;
  std::unordered_map<std::string, ExtendedDisplayStatus>
      client_last_active_status_;

  mutable std::mutex readiness_mutex_;
  mutable ExtendedDisplayHostCapability cached_caps_{};
  mutable std::chrono::steady_clock::time_point cached_caps_at_{};
  mutable bool cached_caps_valid_ = false;

  std::mutex worker_mutex_;
  std::condition_variable worker_cv_;
  std::deque<WorkerJob> worker_queue_;
  std::thread worker_;
  bool worker_started_ = false;
  std::atomic<bool> shutting_down_{false};

  std::atomic<unsigned> host_pressed_mouse_buttons_{0};
  mutable std::mutex callback_mutex_;
  StatusCallback status_callback_;
};

}  // namespace crossdesk

#endif  // _EXTENDED_DISPLAY_RUNTIME_H_
