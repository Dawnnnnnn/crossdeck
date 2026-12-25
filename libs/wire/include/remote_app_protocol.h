/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _REMOTE_APP_PROTOCOL_H_
#define _REMOTE_APP_PROTOCOL_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk {

inline constexpr int kRemoteAppProtocolVersion = 1;
inline constexpr char kRemoteAppMessageType[] = "remote_app";

inline constexpr std::size_t kMaxRemoteAppMessageBytes = 128 * 1024;
inline constexpr std::size_t kMaxRemoteAppWindows = 128;
inline constexpr std::size_t kMaxRemoteAppTitleBytes = 256;
inline constexpr std::size_t kMaxRemoteAppNameBytes = 128;
inline constexpr std::size_t kMaxRemoteAppErrorBytes = 128;

inline constexpr int kMinRemoteAppCoord = -32768;
inline constexpr int kMaxRemoteAppCoord = 32768;
inline constexpr int kMaxRemoteAppDimension = 16384;
inline constexpr int kMaxRemoteAppSlot = 15;
inline constexpr int kDefaultRemoteAppMaxSlots = 4;
inline constexpr int kMinRemoteAppResizeWidth = 120;
inline constexpr int kMinRemoteAppResizeHeight = 80;
inline constexpr double kMinRemoteAppExtrapolatedNorm = -2.0;
inline constexpr double kMaxRemoteAppExtrapolatedNorm = 3.0;

struct RemoteAppRect {
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;

  constexpr int right() const { return left + width; }
  constexpr int bottom() const { return top + height; }
  constexpr bool valid() const { return width > 0 && height > 0; }

  constexpr bool operator==(const RemoteAppRect& other) const {
    return left == other.left && top == other.top && width == other.width &&
           height == other.height;
  }
  constexpr bool operator!=(const RemoteAppRect& other) const {
    return !(*this == other);
  }
};

struct RemoteAppWindowInfo {
  uint64_t window_id = 0;
  std::string title;
  std::string app_name;
  uint32_t pid = 0;
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  bool minimized = false;
  bool active = false;
  bool topmost = false;
  bool elevated = false;
  bool maximized = false;

  bool operator==(const RemoteAppWindowInfo& other) const {
    return window_id == other.window_id && title == other.title &&
           app_name == other.app_name && pid == other.pid &&
           left == other.left && top == other.top && width == other.width &&
           height == other.height && minimized == other.minimized &&
           active == other.active && topmost == other.topmost &&
           elevated == other.elevated && maximized == other.maximized;
  }
  bool operator!=(const RemoteAppWindowInfo& other) const {
    return !(*this == other);
  }
};

struct RemoteAppState {
  bool active = false;
  // Reserved for future multi-window RemoteApp slots; Phase 1 uses slot 0.
  int slot = 0;
  uint64_t window_id = 0;
  std::string title;
  std::string app_name;
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  bool closed = false;
  bool minimized = false;
  std::string reason;
  bool maximized = false;
  bool has_popup = false;
  int frame_offset_x = 0;
  int frame_offset_y = 0;

  bool operator==(const RemoteAppState& other) const {
    return active == other.active && slot == other.slot &&
           window_id == other.window_id && title == other.title &&
           app_name == other.app_name && left == other.left &&
           top == other.top && width == other.width && height == other.height &&
           closed == other.closed && minimized == other.minimized &&
           reason == other.reason && maximized == other.maximized &&
           has_popup == other.has_popup &&
           frame_offset_x == other.frame_offset_x &&
           frame_offset_y == other.frame_offset_y;
  }
  bool operator!=(const RemoteAppState& other) const {
    return !(*this == other);
  }
};

enum class RemoteAppAction {
  Invalid = 0,
  ListWindows,
  SelectWindow,
  ExitRemoteApp,
  RestoreWindow,
  FocusWindow,
  CloseWindow,
  WindowList,
  WindowState,
  ResizeWindow,
  MaximizeWindow,
  BeginLocalMove,
};

struct RemoteAppMessage {
  int version = kRemoteAppProtocolVersion;
  RemoteAppAction action = RemoteAppAction::Invalid;
  uint32_t request_id = 0;
  int slot = 0;
  uint64_t window_id = 0;
  int width = 0;
  int height = 0;
  bool exit_all = false;
  std::vector<RemoteAppWindowInfo> windows;
  RemoteAppState state{};
  bool accepted = true;
  std::string error;

  bool operator==(const RemoteAppMessage& other) const {
    return version == other.version && action == other.action &&
           request_id == other.request_id && slot == other.slot &&
           window_id == other.window_id && width == other.width &&
           height == other.height && exit_all == other.exit_all &&
           windows == other.windows && state == other.state &&
           accepted == other.accepted && error == other.error;
  }
  bool operator!=(const RemoteAppMessage& other) const {
    return !(*this == other);
  }
};

const char* RemoteAppActionName(RemoteAppAction action);
RemoteAppAction ParseRemoteAppAction(std::string_view name);

// Fast pre-filter before parsing a control_data payload as a RemoteApp message.
bool IsRemoteAppJsonPayload(std::string_view payload);

// Truncates UTF-8 text cleanly at a codepoint boundary, strips NUL / control
// bytes, and replaces invalid UTF-8 sequences so wire JSON serialization never
// fails on arbitrary OS window titles.
std::string SanitizeRemoteAppText(std::string_view text, std::size_t max_bytes);

bool ValidateRemoteAppWindowInfo(const RemoteAppWindowInfo& info);
bool ValidateRemoteAppState(const RemoteAppState& state);
bool ValidateRemoteAppMessage(const RemoteAppMessage& message);

// Encodes a validated RemoteAppMessage as JSON for kControlStream.
// Returns an empty string if any field violates protocol bounds.
std::string EncodeRemoteAppMessage(const RemoteAppMessage& message);

// Parses and validates a RemoteApp JSON message from kControlStream with
// bounded size and JSON nesting depth protection.
bool DecodeRemoteAppMessage(std::string_view json_text,
                            RemoteAppMessage* output);

RemoteAppMessage MakeListWindowsRequest(uint32_t request_id = 0, int slot = 0);
RemoteAppMessage MakeSelectWindowRequest(uint64_t window_id,
                                         uint32_t request_id = 0, int slot = 0);
RemoteAppMessage MakeExitRemoteAppRequest(uint32_t request_id = 0,
                                          int slot = 0,
                                          bool exit_all = false);
RemoteAppMessage MakeRestoreWindowRequest(uint64_t window_id,
                                          uint32_t request_id = 0,
                                          int slot = 0);
RemoteAppMessage MakeMaximizeWindowRequest(uint64_t window_id,
                                           uint32_t request_id = 0,
                                           int slot = 0);
RemoteAppMessage MakeBeginLocalMoveEvent(uint64_t window_id,
                                         uint32_t request_id = 0,
                                         int slot = 0);
RemoteAppMessage MakeFocusWindowRequest(uint64_t window_id,
                                        uint32_t request_id = 0, int slot = 0);
RemoteAppMessage MakeCloseWindowRequest(uint64_t window_id,
                                        uint32_t request_id = 0, int slot = 0);
RemoteAppMessage MakeResizeWindowRequest(uint64_t window_id, int width,
                                         int height, uint32_t request_id = 0,
                                         int slot = 0);
RemoteAppMessage MakeWindowListResponse(std::vector<RemoteAppWindowInfo> windows,
                                        uint32_t request_id = 0, int slot = 0,
                                        bool accepted = true,
                                        std::string error = {});
RemoteAppMessage MakeWindowStateEvent(const RemoteAppState& state,
                                      uint32_t request_id = 0,
                                      bool accepted = true,
                                      std::string error = {});

// Describes the relationship between an encoded single-window video frame and
// its host virtual-desktop coordinates.
struct RemoteAppFrameGeometry {
  // Authoritative window rectangle in host virtual-desktop coordinates
  // (physical pixels on Windows/X11; global display points on macOS).
  RemoteAppRect window_bounds{};
  // Optional raw captured surface dimensions in pixels before even-alignment
  // floor cropping (0 derives from effective window_bounds * scale_factor).
  int captured_width = 0;
  int captured_height = 0;
  // Actual encoded NV12 video frame dimensions in pixels (even-aligned;
  // 0 treats the frame as spanning the full effective window_bounds).
  int encoded_width = 0;
  int encoded_height = 0;
  // Captured pixels per host coordinate unit (1.0 on Windows/X11; backing scale
  // factor such as 2.0 on macOS Retina displays).
  double scale_factor = 1.0;
  // Optional invisible border inset (e.g. GetWindowRect vs
  // DWMWA_EXTENDED_FRAME_BOUNDS on Windows) trimmed from window_bounds.
  int border_left = 0;
  int border_top = 0;
  int border_right = 0;
  int border_bottom = 0;
};

struct RemoteAppScreenPoint {
  // Continuous host virtual-desktop coordinate (exact inverse of cursor
  // normalization).
  double x = 0.0;
  double y = 0.0;
  // Inclusive integer host coordinate clamped inside the effective frame rect.
  int pixel_x = 0;
  int pixel_y = 0;
};

struct RemoteAppCursorMapping {
  bool inside = false;
  float x = 0.5f;
  float y = 0.5f;
};

// Resolves Windows DWM invisible border compensation by reconciling
// GetWindowRect (window_rect) and DWMWA_EXTENDED_FRAME_BOUNDS (extended_bounds)
// against the actual encoded video dimensions.
RemoteAppFrameGeometry MakeRemoteAppFrameGeometryWithDwm(
    const RemoteAppRect& window_rect, const RemoteAppRect& extended_bounds,
    int encoded_width = 0, int encoded_height = 0, double scale_factor = 1.0);

// Resolves effective host origin and the exact mapped width/height covered by
// the encoded frame, compensating for DWM invisible borders and floor-even
// 1-pixel cropping without distorting scaled frames.
bool ResolveRemoteAppEffectiveRect(const RemoteAppFrameGeometry& geometry,
                                   double* out_left, double* out_top,
                                   double* out_mapped_width,
                                   double* out_mapped_height);

// Maps normalized window-frame coordinates to host virtual-desktop
// coordinates. By default (allow_extrapolation == false), coordinates are
// clamped to [0, 1] inside the effective window rect. When
// allow_extrapolation == true, coordinates are bounded to
// [kMinRemoteAppExtrapolatedNorm, kMaxRemoteAppExtrapolatedNorm] and clamped to
// virtual_desktop_bounds when valid (or [kMinRemoteAppCoord, kMaxRemoteAppCoord]).
bool MapWindowNormalizedToScreen(
    float norm_x, float norm_y, const RemoteAppFrameGeometry& geometry,
    RemoteAppScreenPoint* out_screen, bool allow_extrapolation = false,
    const RemoteAppRect* virtual_desktop_bounds = nullptr);

// Inverse-maps a host screen cursor coordinate into normalized [0, 1] window
// coordinates and reports whether the cursor is inside the encoded window area.
bool MapScreenCursorToWindow(double screen_x, double screen_y,
                             const RemoteAppFrameGeometry& geometry,
                             RemoteAppCursorMapping* out_cursor);

// Anti-oscillation anchor state machine for dragging a remote window's title
// bar or borders. While any mouse button is held, pointer coordinates map
// against the window geometry latched on button-down instead of chasing live
// window origin updates, preventing positive-feedback jitter.
class RemoteAppDragAnchor {
 public:
  bool OnButtonDown(uint32_t button_bit, float norm_x, float norm_y,
                    const RemoteAppFrameGeometry& current_geometry,
                    RemoteAppScreenPoint* out_screen,
                    bool allow_extrapolation = false,
                    const RemoteAppRect* virtual_desktop_bounds = nullptr);

  bool OnMove(float norm_x, float norm_y,
              const RemoteAppFrameGeometry& current_geometry,
              RemoteAppScreenPoint* out_screen,
              bool allow_extrapolation = false,
              const RemoteAppRect* virtual_desktop_bounds = nullptr) const;

  bool OnButtonUp(uint32_t button_bit, float norm_x, float norm_y,
                  const RemoteAppFrameGeometry& current_geometry,
                  RemoteAppScreenPoint* out_screen,
                  bool allow_extrapolation = false,
                  const RemoteAppRect* virtual_desktop_bounds = nullptr);

  void Reset();

  bool IsAnchored() const { return anchored_; }
  uint32_t PressedButtonsMask() const { return pressed_buttons_; }
  const RemoteAppFrameGeometry& AnchorGeometry() const {
    return anchor_geometry_;
  }

 private:
  bool anchored_ = false;
  uint32_t pressed_buttons_ = 0;
  RemoteAppFrameGeometry anchor_geometry_{};
};

inline constexpr int64_t kRemoteAppPopupResizeCooldownMs = 500;

// Returns true when controller-side local window resize feedback (ResizeWindow)
// must be suppressed because a remote popup/menu/dialog is open or exited
// within the post-popup cooldown window.
inline constexpr bool ShouldSuppressRemoteAppLocalResize(
    bool has_popup, bool has_popup_exit_time, int64_t ms_since_popup_exit,
    int64_t cooldown_ms = kRemoteAppPopupResizeCooldownMs) {
  if (has_popup) return true;
  if (has_popup_exit_time && ms_since_popup_exit < cooldown_ms) return true;
  return false;
}

struct RemoteAppAnchoredPositionResult {
  int pos_x = 0;
  int pos_y = 0;
  int applied_delta_x = 0;
  int applied_delta_y = 0;
  int next_anchor_shift_x = 0;
  int next_anchor_shift_y = 0;
};

// Computes the updated controller window top-left position (in desktop units)
// when RemoteApp frame_offset_x/y changes, reverse-translating by
// (-delta_offset / effective_scale) * desktop_scale and clamping within
// |work_area| so the remote main window stays anchored in place while popups
// expand left/up and collapse back symmetrically.
RemoteAppAnchoredPositionResult ComputeRemoteAppAnchoredPosition(
    double current_pos_x, double current_pos_y, int prev_offset_x,
    int prev_offset_y, int next_offset_x, int next_offset_y,
    int prev_anchor_shift_x, int prev_anchor_shift_y, double effective_scale,
    double desktop_scale, const RemoteAppRect& work_area,
    double outer_width_desktop, double outer_height_desktop);

}  // namespace crossdesk

#endif  // _REMOTE_APP_PROTOCOL_H_
