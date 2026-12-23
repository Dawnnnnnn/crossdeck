/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _REMOTE_APP_RUNTIME_H_
#define _REMOTE_APP_RUNTIME_H_

#include <display_stream_id.h>
#include <remote_action.h>
#include <remote_app_protocol.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "display_info.h"

namespace crossdesk {

class GuiRuntime;
class PeerEventHandler;
class ScreenCapturer;

// Host-side access context evaluated for every incoming RemoteApp request.
struct RemoteAppAccessContext {
  bool host_supported = false;
  bool is_local_system = false;
  bool unattended_host = false;
  bool uses_host_mirror = false;
  bool authorized_controller = false;
  bool no_screen_only = false;
  bool view_only = false;
  bool screen_locked = false;
  bool privacy_remote_paused = false;
  bool privacy_input_blocked = false;
};

struct RemoteAppPolicyDecision {
  bool allowed = false;
  // Send an explicit protocol error only to authenticated controllers;
  // unauthenticated or malformed senders are dropped silently.
  bool should_reply_error = false;
  std::string reason;
};

inline constexpr int kRemoteAppSafeMinWidth = 200;
inline constexpr int kRemoteAppSafeMinHeight = 120;
inline constexpr int kRemoteAppUnfocusedMinFps = 15;
inline constexpr int kRemoteAppUnfocusedMaxFps = 24;

inline constexpr bool IsValidRemoteAppSlot(int slot) {
  return slot >= 0 && slot < kMaxRemoteAppSlots;
}

// Clamps a controller-requested visible window size to safe interactive bounds
// and the containing monitor's work area.
inline bool ClampRemoteAppResizeTarget(int requested_w, int requested_h,
                                       int work_area_w, int work_area_h,
                                       int* out_w, int* out_h) {
  if (!out_w || !out_h || requested_w <= 0 || requested_h <= 0) return false;
  const int max_w = work_area_w > 0
                        ? (std::max)(kRemoteAppSafeMinWidth, work_area_w)
                        : kMaxRemoteAppDimension;
  const int max_h = work_area_h > 0
                        ? (std::max)(kRemoteAppSafeMinHeight, work_area_h)
                        : kMaxRemoteAppDimension;
  *out_w = (std::clamp)(requested_w, kRemoteAppSafeMinWidth, max_w);
  *out_h = (std::clamp)(requested_h, kRemoteAppSafeMinHeight, max_h);
  return true;
}

// Focused RemoteApp slots run at the full target frame rate; unfocused
// secondary slots throttle to 15..24 fps when multiple apps are active.
inline int ComputeRemoteAppSlotTargetFps(int base_fps, bool is_focused_slot,
                                         int active_slot_count) {
  const int clamped_base = (std::clamp)(base_fps, 15, 144);
  if (active_slot_count <= 1 || is_focused_slot) {
    return clamped_base;
  }
  const int reduced = (std::min)(clamped_base / 2, kRemoteAppUnfocusedMaxFps);
  return (std::clamp)(reduced, kRemoteAppUnfocusedMinFps, clamped_base);
}

// Pure policy evaluator for host-side RemoteApp security boundaries.
inline RemoteAppPolicyDecision EvaluateRemoteAppPolicy(
    const RemoteAppAccessContext& context, const RemoteAppMessage& message) {
  if (!context.authorized_controller) {
    return {false, false, "unauthorized_controller"};
  }
  if (context.is_local_system) {
    return {false, true, "local_system_forbidden"};
  }
  if (context.unattended_host) {
    return {false, true, "unattended_host_forbidden"};
  }
  if (context.uses_host_mirror) {
    return {false, true, "host_mirror_unsupported"};
  }
  if (!context.host_supported) {
    return {false, true, "remote_app_unsupported"};
  }
  if (context.no_screen_only) {
    return {false, true, "no_screen_only_forbidden"};
  }
  if (context.view_only) {
    return {false, true, "view_only_forbidden"};
  }
  if (message.version != kRemoteAppProtocolVersion) {
    return {false, true, "unsupported_version"};
  }
  if (!IsValidRemoteAppSlot(message.slot)) {
    return {false, true, "unsupported_slot"};
  }

  // ExitRemoteApp is always safe to process for an authorized interactive
  // controller so capture resources can be released even during lock/privacy.
  if (message.action == RemoteAppAction::ExitRemoteApp) {
    return {true, false, {}};
  }

  if (context.screen_locked) {
    return {false, true, "screen_locked"};
  }
  // Privacy screen sets privacy_input_blocked when blocking host-local
  // physical input; only privacy_remote_paused suspends remote sessions.
  if (context.privacy_remote_paused) {
    return {false, true, "privacy_paused"};
  }

  switch (message.action) {
    case RemoteAppAction::ListWindows:
      return {true, false, {}};
    case RemoteAppAction::SelectWindow:
    case RemoteAppAction::RestoreWindow:
    case RemoteAppAction::MaximizeWindow:
    case RemoteAppAction::FocusWindow:
    case RemoteAppAction::CloseWindow:
      if (message.window_id == 0) {
        return {false, true, "invalid_window_id"};
      }
      return {true, false, {}};
    case RemoteAppAction::ResizeWindow:
      if (message.window_id == 0) {
        return {false, true, "invalid_window_id"};
      }
      if (message.width < kMinRemoteAppResizeWidth ||
          message.width > kMaxRemoteAppDimension ||
          message.height < kMinRemoteAppResizeHeight ||
          message.height > kMaxRemoteAppDimension) {
        return {false, true, "invalid_size"};
      }
      return {true, false, {}};
    case RemoteAppAction::WindowList:
    case RemoteAppAction::WindowState:
    case RemoteAppAction::BeginLocalMove:
    case RemoteAppAction::Invalid:
    default:
      return {false, false, "invalid_action"};
  }
}

// Ensures a requested window ID is non-zero and belongs to the capturable
// application window set (or matches the controller's active window ID).
inline bool ValidateRemoteAppTargetWindowId(
    uint64_t window_id,
    const std::vector<RemoteAppWindowInfo>& allowed_windows,
    uint64_t active_window_id = 0) {
  if (window_id == 0) return false;
  if (active_window_id != 0 && window_id == active_window_id) return true;
  for (const auto& win : allowed_windows) {
    if (win.window_id == window_id && ValidateRemoteAppWindowInfo(win)) {
      return true;
    }
  }
  return false;
}

inline constexpr int kMaxRemoteAppBackendResetRetries = 2;

enum class RemoteAppBackendResetAction {
  None = 0,
  ReportWindowClosed,
  RetryCaptureRebuild,
  ReportCaptureFailed,
};

// Pure decision function separating genuine window closure from transient
// capture backend resets on a still-alive window with bounded rebuild retries.
inline RemoteAppBackendResetAction DecideRemoteAppBackendResetAction(
    bool window_closed, bool backend_reset, int retries_used,
    int max_retries = kMaxRemoteAppBackendResetRetries) {
  if (window_closed) {
    return RemoteAppBackendResetAction::ReportWindowClosed;
  }
  if (!backend_reset) {
    return RemoteAppBackendResetAction::None;
  }
  if (retries_used < max_retries) {
    return RemoteAppBackendResetAction::RetryCaptureRebuild;
  }
  return RemoteAppBackendResetAction::ReportCaptureFailed;
}

// Converts a host virtual-desktop point into normalized [0, 1] coordinates on
// the containing (or nearest) display in |displays|.
inline bool MapScreenPointToDisplayNormalized(
    double screen_x, double screen_y, const std::vector<DisplayInfo>& displays,
    int* out_display, float* out_norm_x, float* out_norm_y) {
  if (!out_display || !out_norm_x || !out_norm_y || displays.empty() ||
      !std::isfinite(screen_x) || !std::isfinite(screen_y)) {
    return false;
  }

  int chosen = -1;
  for (int i = 0; i < static_cast<int>(displays.size()); ++i) {
    const auto& d = displays[static_cast<std::size_t>(i)];
    if (d.width <= 0 || d.height <= 0) continue;
    if (screen_x >= d.left && screen_x < d.right && screen_y >= d.top &&
        screen_y < d.bottom) {
      chosen = i;
      break;
    }
  }

  if (chosen < 0) {
    double best_dist2 = std::numeric_limits<double>::infinity();
    for (int i = 0; i < static_cast<int>(displays.size()); ++i) {
      const auto& d = displays[static_cast<std::size_t>(i)];
      if (d.width <= 0 || d.height <= 0) continue;
      const double cx = std::clamp(screen_x, static_cast<double>(d.left),
                                   static_cast<double>(d.right - 1));
      const double cy = std::clamp(screen_y, static_cast<double>(d.top),
                                   static_cast<double>(d.bottom - 1));
      const double dx = screen_x - cx;
      const double dy = screen_y - cy;
      const double dist2 = dx * dx + dy * dy;
      if (dist2 < best_dist2) {
        best_dist2 = dist2;
        chosen = i;
      }
    }
  }

  if (chosen < 0) return false;
  const auto& display = displays[static_cast<std::size_t>(chosen)];
  const double width = (std::max)(display.width, 1);
  const double height = (std::max)(display.height, 1);
  *out_display = chosen;
  *out_norm_x = static_cast<float>(
      std::clamp((screen_x - display.left) / width, 0.0, 1.0));
  *out_norm_y = static_cast<float>(
      std::clamp((screen_y - display.top) / height, 0.0, 1.0));
  return true;
}

// Published by CursorStateProvider::Sample on Windows/Linux so RemoteApp cursor
// inverse mapping uses exact raw OS coordinates without rounding drift.
void RecordHostCursorScreenPoint(double screen_x, double screen_y, bool valid);

// Inverse-maps a host desktop CursorState into normalized [0, 1] coordinates
// inside a RemoteApp window (via MapScreenCursorToWindow). Uses the recorded
// raw host cursor point when available, or reconstructs screen coordinates from
// |displays| and |state| (e.g. on macOS).
bool MapHostCursorStateToRemoteApp(
    const std::vector<DisplayInfo>& displays,
    const RemoteAppFrameGeometry& geometry, CursorState* state,
    std::optional<std::pair<double, double>> explicit_screen_point =
        std::nullopt);

// Per-slot RemoteApp state exposed to GUI consumers (includes |maximized|).
using RemoteAppSlotState = RemoteAppState;

// Thread-safe controller-side snapshot exposed to the GUI layer.
struct RemoteAppSnapshot {
  bool supported = false;
  int protocol_version = 0;
  bool remote_app_only = false;
  bool multi_app_supported = false;
  int max_slots = 1;
  bool resize_supported = false;
  bool active = false;
  bool any_active = false;
  int focused_slot = 0;
  bool loading = false;
  uint32_t list_request_id = 0;
  uint32_t pending_request_id = 0;
  uint64_t revision = 0;
  std::vector<RemoteAppWindowInfo> windows;
  RemoteAppState state{};
  std::array<RemoteAppState, kMaxRemoteAppSlots> slots{};
  std::string last_error;

  RemoteAppSnapshot() {
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      slots[static_cast<std::size_t>(i)].slot = i;
    }
  }

  int FindActiveSlotForWindow(uint64_t window_id) const {
    if (window_id == 0) return -1;
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      const auto& s = slots[static_cast<std::size_t>(i)];
      if (s.active && !s.closed && s.window_id == window_id) return i;
    }
    return -1;
  }

  int FirstFreeSecondarySlot() const {
    const int limit =
        multi_app_supported ? (std::clamp)(max_slots, 1, kMaxRemoteAppSlots) : 1;
    for (int i = 1; i < limit; ++i) {
      if (!slots[static_cast<std::size_t>(i)].active) return i;
    }
    return -1;
  }
};

// Mutable controller-side state owned by RemoteSession (guarded by
// RemoteSession::remote_app_mutex_).
struct RemoteAppClientState {
  uint32_t next_request_id = 0;
  uint32_t list_request_id = 0;
  uint32_t pending_request_id = 0;
  uint64_t revision = 0;
  bool multi_app_supported = false;
  int max_slots = 1;
  bool resize_supported = false;
  bool active = false;
  int focused_slot = 0;
  bool loading = false;
  bool auto_list_requested = false;
  std::vector<RemoteAppWindowInfo> windows;
  RemoteAppState state{};
  std::array<RemoteAppState, kMaxRemoteAppSlots> slots{};
  std::string last_error;

  RemoteAppClientState() {
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      slots[static_cast<std::size_t>(i)].slot = i;
    }
  }

  void Reset() {
    list_request_id = 0;
    pending_request_id = 0;
    multi_app_supported = false;
    max_slots = 1;
    resize_supported = false;
    active = false;
    focused_slot = 0;
    loading = false;
    auto_list_requested = false;
    windows.clear();
    state = {};
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      slots[static_cast<std::size_t>(i)] = {};
      slots[static_cast<std::size_t>(i)].slot = i;
    }
    last_error.clear();
    ++revision;
  }
};

// Coordinates both host-side single-window RemoteApp capture/input/state
// routing (isolated per controller) and controller-side protocol actions.
class RemoteAppRuntime {
 public:
  explicit RemoteAppRuntime(GuiRuntime& owner);
  ~RemoteAppRuntime();

  RemoteAppRuntime(const RemoteAppRuntime&) = delete;
  RemoteAppRuntime& operator=(const RemoteAppRuntime&) = delete;

  // True when this host process is permitted and able to serve RemoteApp.
  static bool HostPlatformSupportsRemoteApp(bool unattended_host);

  // Host lifecycle notifications.
  void OnControllerConnected(const std::string& remote_id, uint64_t epoch,
                             bool remote_app_only);
  void NoteControllerCapabilities(const std::string& remote_id,
                                  bool remote_app_only,
                                  bool view_only = false);
  // Safe to invoke while holding GuiRuntime::connection_status_mutex_.
  void MarkControllerDisconnected(const std::string& remote_id);
  // Tears down and destroys the controller's capturer outside any runtime lock.
  void OnControllerDisconnected(const std::string& remote_id);

  // Inbound control-stream dispatch.
  void HandleControllerMessage(const std::string& remote_id,
                               PeerEventHandler* source,
                               std::string_view payload);
  void HandleHostMessage(const std::string& remote_id,
                         std::string_view payload);

  // Periodic host tick (runs on the GUI/device thread).
  void TickHost();

  // Host video/input/cursor integration queries.
  bool SuppressesDesktopVideo(const std::string& remote_id) const;
  bool HasActiveHostSession(const std::string& remote_id) const;
  bool HasActiveHostSlot(const std::string& remote_id, int slot) const;
  bool MapHostPointerEvent(const std::string& remote_id, const Mouse& mouse,
                           const std::vector<DisplayInfo>& displays,
                           int* out_display, float* out_norm_x,
                           float* out_norm_y, bool* out_should_activate,
                           int remote_app_slot = -1,
                           bool* out_intercepted_local_move = nullptr,
                           bool* out_release_host_left_button = nullptr);
  void ActivateHostTargetWindow(const std::string& remote_id, int slot = -1);
  void ResetDragAnchor(const std::string& remote_id, int slot = -1);
  bool RemapCursorStateForController(const std::string& remote_id,
                                     const std::vector<DisplayInfo>& displays,
                                     CursorState* state,
                                     int* out_remote_app_slot = nullptr) const;

  // Controller-side capability & request APIs (thread-safe).
  using BeginLocalMoveCallback = std::function<void(
      const std::string& remote_id, int slot, uint64_t window_id)>;
  void SetBeginLocalMoveCallback(BeginLocalMoveCallback callback);
  void NoteHostCapabilities(const std::string& remote_id,
                            bool multi_app_supported, int max_slots,
                            bool resize_supported);
  bool RequestWindowList(const std::string& remote_id);
  bool SelectWindow(const std::string& remote_id, uint64_t window_id,
                    int slot = 0);
  bool ExitRemoteApp(const std::string& remote_id, int slot = 0,
                     bool exit_all = false);
  bool RestoreWindow(const std::string& remote_id, uint64_t window_id = 0,
                     int slot = 0);
  bool MaximizeWindow(const std::string& remote_id, uint64_t window_id = 0,
                      int slot = 0);
  bool FocusWindow(const std::string& remote_id, uint64_t window_id = 0,
                   int slot = 0);
  bool CloseWindow(const std::string& remote_id, uint64_t window_id = 0,
                   int slot = 0);
  bool ResizeWindow(const std::string& remote_id, uint64_t window_id,
                    int width, int height, int slot = 0);
  RemoteAppSnapshot GetSnapshot(const std::string& remote_id) const;

  void Shutdown();

 private:
  struct CaptureShared;
  struct SlotSession;
  struct HostSession;
  struct PendingCommand {
    std::string remote_id;
    std::weak_ptr<PeerEventHandler> source;
    uint64_t connection_epoch = 0;
    RemoteAppMessage message;
  };

  static constexpr std::size_t kMaxPendingCommands = 32;

  RemoteAppAccessContext BuildAccessContext(const std::string& remote_id,
                                            PeerEventHandler* source,
                                            bool view_only);
  void SendHostReply(const std::string& remote_id,
                     const RemoteAppMessage& reply);
  void ExecuteHostCommand(const PendingCommand& command);
  void ExecuteListWindows(const std::string& remote_id,
                          const RemoteAppMessage& request);
  void ExecuteSelectWindow(const std::string& remote_id, uint64_t epoch,
                           const RemoteAppMessage& request);
  void ExecuteExitRemoteApp(const std::string& remote_id,
                            const RemoteAppMessage& request);
  void ExecuteWindowControl(const std::string& remote_id,
                            const RemoteAppMessage& request);
  void ExecuteResizeWindow(const std::string& remote_id,
                           const RemoteAppMessage& request);
  void UpdateSessionSlotFrameRates(const std::string& remote_id,
                                   const std::shared_ptr<HostSession>& session);
  void SetControllerDesktopSuppression(const std::string& remote_id,
                                       bool suppress_desktop,
                                       bool remote_app_active,
                                       bool reset_main_slot_to_primary);
  bool StartWindowCapturer(const std::string& remote_id, int slot,
                           uint64_t window_id,
                           const RemoteAppFrameGeometry& initial_geometry,
                           int target_fps, bool show_cursor,
                           std::unique_ptr<ScreenCapturer>* out_capturer,
                           std::shared_ptr<CaptureShared>* out_shared);
  void DestroyCapturerOutsideLock(std::unique_ptr<ScreenCapturer> capturer,
                                  std::shared_ptr<CaptureShared> shared);
  bool SendClientRequest(const std::string& remote_id,
                         RemoteAppMessage message, bool is_list_request);

  GuiRuntime& owner_;
  mutable std::mutex mutex_;
  std::unordered_map<std::string, std::shared_ptr<HostSession>> host_sessions_;
  std::vector<std::shared_ptr<HostSession>> retired_sessions_;
  std::deque<PendingCommand> pending_commands_;
  mutable std::mutex begin_local_move_mutex_;
  BeginLocalMoveCallback begin_local_move_callback_;
  std::atomic<bool> shutting_down_{false};
};

}  // namespace crossdesk

#endif  // _REMOTE_APP_RUNTIME_H_
