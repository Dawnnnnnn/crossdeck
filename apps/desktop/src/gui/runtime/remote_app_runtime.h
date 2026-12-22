/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _REMOTE_APP_RUNTIME_H_
#define _REMOTE_APP_RUNTIME_H_

#include <remote_action.h>
#include <remote_app_protocol.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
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
  if (message.slot != 0) {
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
    case RemoteAppAction::FocusWindow:
    case RemoteAppAction::CloseWindow:
      if (message.window_id == 0) {
        return {false, true, "invalid_window_id"};
      }
      return {true, false, {}};
    case RemoteAppAction::WindowList:
    case RemoteAppAction::WindowState:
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
  const double width = std::max(display.width, 1);
  const double height = std::max(display.height, 1);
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

// Thread-safe controller-side snapshot exposed to the GUI layer.
struct RemoteAppSnapshot {
  bool supported = false;
  int protocol_version = 0;
  bool remote_app_only = false;
  bool active = false;
  bool loading = false;
  uint32_t list_request_id = 0;
  uint32_t pending_request_id = 0;
  uint64_t revision = 0;
  std::vector<RemoteAppWindowInfo> windows;
  RemoteAppState state{};
  std::string last_error;
};

// Mutable controller-side state owned by RemoteSession (guarded by
// RemoteSession::remote_app_mutex_).
struct RemoteAppClientState {
  uint32_t next_request_id = 0;
  uint32_t list_request_id = 0;
  uint32_t pending_request_id = 0;
  uint64_t revision = 0;
  bool active = false;
  bool loading = false;
  bool auto_list_requested = false;
  std::vector<RemoteAppWindowInfo> windows;
  RemoteAppState state{};
  std::string last_error;

  void Reset() {
    list_request_id = 0;
    pending_request_id = 0;
    active = false;
    loading = false;
    auto_list_requested = false;
    windows.clear();
    state = {};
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
  bool MapHostPointerEvent(const std::string& remote_id, const Mouse& mouse,
                           const std::vector<DisplayInfo>& displays,
                           int* out_display, float* out_norm_x,
                           float* out_norm_y, bool* out_should_activate);
  void ActivateHostTargetWindow(const std::string& remote_id);
  void ResetDragAnchor(const std::string& remote_id);
  bool RemapCursorStateForController(const std::string& remote_id,
                                     const std::vector<DisplayInfo>& displays,
                                     CursorState* state) const;

  // Controller-side request APIs (thread-safe).
  bool RequestWindowList(const std::string& remote_id);
  bool SelectWindow(const std::string& remote_id, uint64_t window_id);
  bool ExitRemoteApp(const std::string& remote_id);
  bool RestoreWindow(const std::string& remote_id, uint64_t window_id = 0);
  bool FocusWindow(const std::string& remote_id, uint64_t window_id = 0);
  bool CloseWindow(const std::string& remote_id, uint64_t window_id = 0);
  RemoteAppSnapshot GetSnapshot(const std::string& remote_id) const;

  void Shutdown();

 private:
  struct CaptureShared;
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
  void SetControllerDesktopSuppression(const std::string& remote_id,
                                       bool suppress_desktop,
                                       bool remote_app_active,
                                       bool reset_main_slot_to_primary);
  bool StartWindowCapturer(const std::string& remote_id, uint64_t window_id,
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
  std::atomic<bool> shutting_down_{false};
};

}  // namespace crossdesk

#endif  // _REMOTE_APP_RUNTIME_H_
