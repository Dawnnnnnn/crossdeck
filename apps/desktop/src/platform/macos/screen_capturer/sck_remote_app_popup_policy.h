/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _SCK_REMOTE_APP_POPUP_POLICY_H_
#define _SCK_REMOTE_APP_POPUP_POLICY_H_

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crossdesk {

// Pure C++ decision policies for macOS RemoteApp associated popup/menu/sheet/
// OpenPanel detection, union bounding box & SCStreamConfiguration.sourceRect
// computation, 150ms exit debounce cooldown, and anti-focus-stealing window
// activation. Kept free of Objective-C/CoreGraphics types for cross-platform
// unit testing.

inline constexpr std::size_t kMaxMacTrackedPopups = 8;
inline constexpr double kMinMacPopupDimensionPoints = 8.0;
inline constexpr double kMacPopupProximityMarginPoints = 64.0;
inline constexpr double kMacMenuBarStripHeightPoints = 44.0;
inline constexpr int kMacRemoteAppMaxCaptureDimension = 4096;
inline constexpr int kMacRemoteAppMaxCapturePixels = 3840 * 2160;
inline constexpr auto kMacRemoteAppPopupExitDebounce =
    std::chrono::milliseconds(150);

// Standard macOS CGWindowLevel values.
inline constexpr int kMacWindowLayerNormal = 0;
inline constexpr int kMacWindowLayerFloating = 3;
inline constexpr int kMacWindowLayerModalPanel = 8;
inline constexpr int kMacWindowLayerHelpOrDock = 20;
inline constexpr int kMacWindowLayerMainMenu = 24;
inline constexpr int kMacWindowLayerStatus = 25;
inline constexpr int kMacWindowLayerPopUpMenu = 101;
inline constexpr int kMacWindowLayerScreenSaver = 1000;

struct MacPointRect {
  double left = 0.0;
  double top = 0.0;
  double width = 0.0;
  double height = 0.0;

  constexpr double right() const { return left + width; }
  constexpr double bottom() const { return top + height; }
  bool valid() const {
    return std::isfinite(left) && std::isfinite(top) &&
           std::isfinite(width) && std::isfinite(height) && width > 0.0 &&
           height > 0.0;
  }
};

struct MacIntRect {
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;

  constexpr int right() const { return left + width; }
  constexpr int bottom() const { return top + height; }
  constexpr bool valid() const { return width > 0 && height > 0; }

  constexpr bool operator==(const MacIntRect& other) const {
    return left == other.left && top == other.top && width == other.width &&
           height == other.height;
  }
  constexpr bool operator!=(const MacIntRect& other) const {
    return !(*this == other);
  }
};

namespace detail {

inline std::string ToLowerAscii(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (char ch : input) {
    out.push_back(static_cast<char>(
        std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

inline bool StartsWithIgnoreCaseAscii(std::string_view text,
                                      std::string_view prefix) {
  if (text.size() < prefix.size()) return false;
  return EqualsIgnoreCaseAscii(text.substr(0, prefix.size()), prefix);
}

inline int ClampPointCoord(double value) {
  constexpr double kMinCoord = -32768.0;
  constexpr double kMaxCoord = 32768.0;
  if (!std::isfinite(value)) return 0;
  const double clamped = std::clamp(value, kMinCoord, kMaxCoord);
  return static_cast<int>(std::llround(clamped));
}

inline int ClampPointDimension(double value) {
  constexpr double kMaxDim = 16384.0;
  if (!std::isfinite(value) || value <= 0.0) return 0;
  const double clamped = std::clamp(value, 0.0, kMaxDim);
  return static_cast<int>(std::llround(clamped));
}

}  // namespace detail

inline bool IsExcludedMacOverlayBundleOrApp(std::string_view bundle_id,
                                            std::string_view app_name) {
  if (!bundle_id.empty()) {
    if (bundle_id == "com.apple.dock" ||
        bundle_id == "com.apple.WindowManager" ||
        bundle_id == "com.apple.controlcenter" ||
        bundle_id == "com.apple.notificationcenterui" ||
        bundle_id == "com.apple.Spotlight" ||
        bundle_id == "com.apple.systemuiserver") {
      return true;
    }
  }
  if (!app_name.empty()) {
    if (app_name == "Window Server" || app_name == "Dock" ||
        app_name == "SystemUIServer" || app_name == "Control Center" ||
        app_name == "Notification Center" || app_name == "Spotlight") {
      return true;
    }
  }
  return false;
}

inline bool IsMacOpenAndSavePanelService(std::string_view bundle_id,
                                         std::string_view app_name) {
  constexpr std::string_view kXpcBundle =
      "com.apple.appkit.xpc.openandsavepanelservice";
  constexpr std::string_view kXpcBundlePrefix =
      "com.apple.appkit.xpc.openandsavepanelservice.";
  if (!bundle_id.empty()) {
    if (detail::EqualsIgnoreCaseAscii(bundle_id, kXpcBundle) ||
        detail::StartsWithIgnoreCaseAscii(bundle_id, kXpcBundlePrefix)) {
      return true;
    }
  }
  if (!app_name.empty()) {
    const std::string lower = detail::ToLowerAscii(app_name);
    if (lower.find("openandsavepanelservice") != std::string::npos) {
      return true;
    }
  }
  return false;
}

inline bool IsMacPopupAxRoleOrSubrole(std::string_view role,
                                      std::string_view subrole) {
  if (role == "AXSheet" || role == "AXPopover" || role == "AXMenu" ||
      role == "AXMenuItem" || role == "AXMenuBarItem") {
    return true;
  }
  if (subrole == "AXDialog" || subrole == "AXSystemDialog" ||
      subrole == "AXFloatingWindow" || subrole == "AXSheet") {
    return true;
  }
  return false;
}

inline bool IsMacMenuTrackingAxRole(std::string_view role) {
  return role == "AXMenu" || role == "AXMenuItem" || role == "AXMenuBarItem";
}

inline bool MacRectsIntersect(const MacPointRect& a, const MacPointRect& b) {
  if (!a.valid() || !b.valid()) return false;
  return a.left < b.right() && a.right() > b.left && a.top < b.bottom() &&
         a.bottom() > b.top;
}

inline bool MacRectsIntersectInflated(const MacPointRect& a,
                                      const MacPointRect& b, double margin) {
  if (!a.valid() || !b.valid()) return false;
  const double pad = margin > 0.0 ? margin : 0.0;
  MacPointRect inflated{a.left - pad, a.top - pad, a.width + 2.0 * pad,
                        a.height + 2.0 * pad};
  return MacRectsIntersect(inflated, b);
}

inline bool IsMacMenuBarStripRect(const MacPointRect& rect,
                                  const MacPointRect& display_frame) {
  if (!rect.valid() || !display_frame.valid()) return false;
  return rect.top <= display_frame.top + 2.0 &&
         rect.bottom() <= display_frame.top + kMacMenuBarStripHeightPoints &&
         rect.height <= kMacMenuBarStripHeightPoints;
}

struct MacSckWindowCandidate {
  uint64_t window_id = 0;
  uint32_t pid = 0;
  int window_layer = 0;
  bool on_screen = false;
  double alpha = 1.0;
  MacPointRect frame{};
  std::string title;
  std::string bundle_id;
  std::string app_name;
  bool is_privacy_excluded = false;
  bool is_system_overlay = false;
  bool is_modal_or_panel_hint = false;
};

struct MacRemoteAppPopupEvalInput {
  uint64_t target_window_id = 0;
  uint32_t target_pid = 0;
  MacPointRect target_frame{};
  MacPointRect display_frame{};
  bool target_app_is_frontmost = false;
  uint32_t frontmost_pid = 0;
  bool target_has_active_panel_hint = false;
  std::vector<MacSckWindowCandidate> candidates;
};

struct MacRemoteAppPopupEvalResult {
  std::vector<MacSckWindowCandidate> popups;
  std::vector<uint64_t> sorted_popup_ids;
};

inline bool IsMacAssociatedPopupCandidate(
    const MacSckWindowCandidate& candidate,
    const MacRemoteAppPopupEvalInput& input) {
  if (candidate.window_id == 0 ||
      candidate.window_id == input.target_window_id) {
    return false;
  }
  if (candidate.is_privacy_excluded || candidate.is_system_overlay ||
      IsExcludedMacOverlayBundleOrApp(candidate.bundle_id,
                                      candidate.app_name)) {
    return false;
  }
  if (!candidate.on_screen || !(candidate.alpha > 0.01) ||
      !candidate.frame.valid()) {
    return false;
  }
  if (candidate.frame.width < kMinMacPopupDimensionPoints ||
      candidate.frame.height < kMinMacPopupDimensionPoints) {
    return false;
  }
  if (candidate.window_layer < kMacWindowLayerNormal ||
      candidate.window_layer >= kMacWindowLayerScreenSaver) {
    return false;
  }
  if (candidate.window_layer == kMacWindowLayerMainMenu ||
      candidate.window_layer == kMacWindowLayerStatus ||
      candidate.window_layer == kMacWindowLayerHelpOrDock) {
    return false;
  }
  if (input.display_frame.valid()) {
    if (!MacRectsIntersect(candidate.frame, input.display_frame)) {
      return false;
    }
    if (IsMacMenuBarStripRect(candidate.frame, input.display_frame)) {
      return false;
    }
  }

  const bool near_target =
      input.target_frame.valid() &&
      MacRectsIntersectInflated(input.target_frame, candidate.frame,
                                kMacPopupProximityMarginPoints);

  // Cross-process macOS XPC Open/Save file chooser service.
  if (candidate.pid != input.target_pid) {
    if (!IsMacOpenAndSavePanelService(candidate.bundle_id,
                                      candidate.app_name)) {
      return false;
    }
    if (input.target_app_is_frontmost || input.target_has_active_panel_hint) {
      return true;
    }
    if (input.frontmost_pid != 0 && input.frontmost_pid == candidate.pid &&
        near_target) {
      return true;
    }
    return false;
  }

  if (input.target_pid == 0) return false;

  // Same-PID elevated windows (menus, popovers, alerts, sheets, panels).
  if (candidate.window_layer > kMacWindowLayerNormal) {
    if (candidate.window_layer == kMacWindowLayerModalPanel) {
      return true;
    }
    return input.target_app_is_frontmost || near_target ||
           candidate.is_modal_or_panel_hint;
  }

  // Same-PID windowLayer == 0: strictly exclude regular independent document
  // windows (non-empty title without modal/panel confirmation) for zero
  // privacy leakage.
  if (candidate.is_modal_or_panel_hint) {
    return input.target_app_is_frontmost || near_target;
  }
  if (candidate.title.empty()) {
    // Reject full-display transparent/backdrop helper windows.
    if (input.display_frame.valid() &&
        candidate.frame.width >= input.display_frame.width - 2.0 &&
        candidate.frame.height >= input.display_frame.height - 2.0) {
      return false;
    }
    return near_target;
  }
  return false;
}

inline MacRemoteAppPopupEvalResult EvaluateMacRemoteAppPopups(
    const MacRemoteAppPopupEvalInput& input) {
  MacRemoteAppPopupEvalResult result{};
  if (input.target_pid == 0) {
    return result;
  }
  for (const auto& candidate : input.candidates) {
    if (!IsMacAssociatedPopupCandidate(candidate, input)) continue;
    const bool duplicate =
        std::any_of(result.popups.begin(), result.popups.end(),
                    [&](const MacSckWindowCandidate& existing) {
                      return existing.window_id == candidate.window_id;
                    });
    if (duplicate) continue;
    result.popups.push_back(candidate);
    result.sorted_popup_ids.push_back(candidate.window_id);
    if (result.popups.size() >= kMaxMacTrackedPopups) break;
  }
  std::sort(result.sorted_popup_ids.begin(), result.sorted_popup_ids.end());
  result.sorted_popup_ids.erase(
      std::unique(result.sorted_popup_ids.begin(),
                  result.sorted_popup_ids.end()),
      result.sorted_popup_ids.end());
  return result;
}

inline MacIntRect RoundMacPointRect(const MacPointRect& rect) {
  if (!rect.valid()) return {};
  return {detail::ClampPointCoord(rect.left), detail::ClampPointCoord(rect.top),
          detail::ClampPointDimension(rect.width),
          detail::ClampPointDimension(rect.height)};
}

inline MacIntRect ClampMacRectToDisplay(const MacPointRect& rect,
                                        const MacPointRect& display_frame) {
  if (!rect.valid()) return {};
  double left = std::floor(rect.left);
  double top = std::floor(rect.top);
  double right = std::ceil(rect.right());
  double bottom = std::ceil(rect.bottom());
  if (display_frame.valid()) {
    const double disp_left = std::ceil(display_frame.left);
    const double disp_top = std::ceil(display_frame.top);
    const double disp_right = std::floor(display_frame.right());
    const double disp_bottom = std::floor(display_frame.bottom());
    if (disp_right > disp_left && disp_bottom > disp_top) {
      left = std::clamp(left, disp_left, disp_right);
      right = std::clamp(right, disp_left, disp_right);
      top = std::clamp(top, disp_top, disp_bottom);
      bottom = std::clamp(bottom, disp_top, disp_bottom);
    }
  }
  if (right <= left || bottom <= top) return {};
  return {detail::ClampPointCoord(left), detail::ClampPointCoord(top),
          detail::ClampPointDimension(right - left),
          detail::ClampPointDimension(bottom - top)};
}

inline MacIntRect ComputeMacPopupUnionBounds(
    const MacPointRect& target_frame,
    const std::vector<MacSckWindowCandidate>& popups,
    const MacPointRect& display_frame) {
  if (!target_frame.valid()) return {};
  double min_left = target_frame.left;
  double min_top = target_frame.top;
  double max_right = target_frame.right();
  double max_bottom = target_frame.bottom();
  for (const auto& popup : popups) {
    if (!popup.frame.valid()) continue;
    min_left = std::min(min_left, popup.frame.left);
    min_top = std::min(min_top, popup.frame.top);
    max_right = std::max(max_right, popup.frame.right());
    max_bottom = std::max(max_bottom, popup.frame.bottom());
  }
  const MacPointRect union_rect{min_left, min_top, max_right - min_left,
                                max_bottom - min_top};
  return ClampMacRectToDisplay(union_rect, display_frame);
}

// Converts a clamped global display-points bounding box into an
// SCStreamConfiguration.sourceRect relative to SCDisplay.frame's origin.
inline MacPointRect ComputeSckSourceRect(const MacIntRect& global_frame_bounds,
                                         const MacPointRect& display_frame) {
  if (!global_frame_bounds.valid() || !display_frame.valid()) return {};
  const double rel_left = std::clamp(
      static_cast<double>(global_frame_bounds.left) - display_frame.left, 0.0,
      display_frame.width);
  const double rel_top = std::clamp(
      static_cast<double>(global_frame_bounds.top) - display_frame.top, 0.0,
      display_frame.height);
  const double max_w = std::max(0.0, display_frame.width - rel_left);
  const double max_h = std::max(0.0, display_frame.height - rel_top);
  const double rel_w =
      std::min(static_cast<double>(global_frame_bounds.width), max_w);
  const double rel_h =
      std::min(static_cast<double>(global_frame_bounds.height), max_h);
  if (rel_w <= 0.0 || rel_h <= 0.0) return {};
  return {rel_left, rel_top, rel_w, rel_h};
}

// Computes even-aligned output pixel dimensions for SCStreamConfiguration from
// a display-point rect and backingScaleFactor, preserving aspect ratio while
// capping each axis at <= max_dimension (4096) and total pixels <= max_pixels.
inline std::pair<int, int> ComputeMacPopupCapturePixelSize(
    double width_pt, double height_pt, double backing_scale_factor,
    int max_dimension = kMacRemoteAppMaxCaptureDimension,
    int max_pixels = kMacRemoteAppMaxCapturePixels) {
  if (!std::isfinite(width_pt) || !std::isfinite(height_pt) ||
      !std::isfinite(backing_scale_factor) || width_pt <= 0.0 ||
      height_pt <= 0.0 || backing_scale_factor <= 0.0 || max_dimension < 2 ||
      max_pixels < 4) {
    return {0, 0};
  }
  const int floored_w =
      static_cast<int>(std::floor(width_pt * backing_scale_factor)) & ~1;
  const int floored_h =
      static_cast<int>(std::floor(height_pt * backing_scale_factor)) & ~1;
  if (floored_w < 2 || floored_h < 2) return {0, 0};

  const int capped_dim = std::min(max_dimension, max_pixels / 2);
  double scale = std::min({1.0, static_cast<double>(capped_dim) / floored_w,
                           static_cast<double>(capped_dim) / floored_h});
  const double total_pixels =
      static_cast<double>(floored_w) * static_cast<double>(floored_h);
  if (total_pixels > static_cast<double>(max_pixels)) {
    scale = std::min(
        scale, std::sqrt(static_cast<double>(max_pixels) / total_pixels));
  }
  const int out_w =
      std::max(2, static_cast<int>(std::floor(floored_w * scale)) & ~1);
  const int out_h =
      std::max(2, static_cast<int>(std::floor(floored_h * scale)) & ~1);
  return {out_w, out_h};
}

struct MacRemoteAppPopupDecision {
  bool popup_active = false;
  bool in_exit_cooldown = false;
  MacIntRect frame_bounds{};
  std::vector<uint64_t> popup_window_ids;
};

// Tracks RemoteApp popup visibility with a 150ms exit debounce cooldown so
// switching between adjacent menus (e.g. File -> Edit) never thrashes SCStream
// between desktopIndependentWindow and display+includingWindows modes.
class MacRemoteAppPopupTracker {
 public:
  using TimePoint = std::chrono::steady_clock::time_point;

  void Reset() {
    popup_mode_active_ = false;
    exit_cooldown_active_ = false;
    popups_disappeared_at_ = {};
    held_frame_bounds_ = {};
    active_popup_ids_.clear();
  }

  MacRemoteAppPopupDecision Update(
      TimePoint now, const MacPointRect& target_frame,
      const MacPointRect& display_frame,
      const std::vector<MacSckWindowCandidate>& popups) {
    MacRemoteAppPopupDecision decision{};
    if (!popups.empty()) {
      popup_mode_active_ = true;
      exit_cooldown_active_ = false;
      popups_disappeared_at_ = {};
      held_frame_bounds_ =
          ComputeMacPopupUnionBounds(target_frame, popups, display_frame);
      active_popup_ids_.clear();
      active_popup_ids_.reserve(popups.size());
      for (const auto& popup : popups) {
        active_popup_ids_.push_back(popup.window_id);
      }
      std::sort(active_popup_ids_.begin(), active_popup_ids_.end());
      active_popup_ids_.erase(
          std::unique(active_popup_ids_.begin(), active_popup_ids_.end()),
          active_popup_ids_.end());
      decision.popup_active = held_frame_bounds_.valid();
      decision.in_exit_cooldown = false;
      decision.frame_bounds = decision.popup_active
                                  ? held_frame_bounds_
                                  : RoundMacPointRect(target_frame);
      decision.popup_window_ids = active_popup_ids_;
      return decision;
    }

    if (popup_mode_active_) {
      if (!exit_cooldown_active_) {
        exit_cooldown_active_ = true;
        popups_disappeared_at_ = now;
      }
      if (now < popups_disappeared_at_ ||
          (now - popups_disappeared_at_) < kMacRemoteAppPopupExitDebounce) {
        // Keep the previous popup canvas (expanded if the target moved) during
        // the short exit debounce window.
        MacPointRect merged = target_frame;
        if (held_frame_bounds_.valid()) {
          const MacPointRect held_pt{
              static_cast<double>(held_frame_bounds_.left),
              static_cast<double>(held_frame_bounds_.top),
              static_cast<double>(held_frame_bounds_.width),
              static_cast<double>(held_frame_bounds_.height)};
          if (target_frame.valid()) {
            const double min_l = std::min(held_pt.left, target_frame.left);
            const double min_t = std::min(held_pt.top, target_frame.top);
            const double max_r =
                std::max(held_pt.right(), target_frame.right());
            const double max_b =
                std::max(held_pt.bottom(), target_frame.bottom());
            merged = {min_l, min_t, max_r - min_l, max_b - min_t};
          } else {
            merged = held_pt;
          }
        }
        held_frame_bounds_ = ClampMacRectToDisplay(merged, display_frame);
        decision.popup_active = held_frame_bounds_.valid();
        decision.in_exit_cooldown = decision.popup_active;
        decision.frame_bounds = decision.popup_active
                                    ? held_frame_bounds_
                                    : RoundMacPointRect(target_frame);
        decision.popup_window_ids.clear();
        return decision;
      }
      Reset();
    }

    decision.popup_active = false;
    decision.in_exit_cooldown = false;
    decision.frame_bounds = RoundMacPointRect(target_frame);
    return decision;
  }

  bool IsPopupActive() const { return popup_mode_active_; }
  bool IsInExitCooldown() const { return exit_cooldown_active_; }

 private:
  bool popup_mode_active_ = false;
  bool exit_cooldown_active_ = false;
  TimePoint popups_disappeared_at_{};
  MacIntRect held_frame_bounds_{};
  std::vector<uint64_t> active_popup_ids_;
};

struct MacActivatePolicyInput {
  bool target_app_is_frontmost = false;
  bool has_associated_popup = false;
  bool in_menu_tracking = false;
  bool target_window_minimized = false;
};

struct MacActivateDecision {
  bool call_activate_app = true;
  bool perform_ax_raise = true;
};

// Decides whether ActivateMacRemoteAppWindow should activate the app and/or
// issue kAXRaiseAction on the main window. Never raises the main window above
// an active Sheet/Alert/Popover/OpenPanel or dismisses a tracked menu.
inline MacActivateDecision EvaluateMacActivateWindowPolicy(
    const MacActivatePolicyInput& in) {
  MacActivateDecision decision{};
  if (in.target_window_minimized) {
    decision.call_activate_app = true;
    decision.perform_ax_raise = true;
    return decision;
  }
  if (in.target_app_is_frontmost &&
      (in.has_associated_popup || in.in_menu_tracking)) {
    decision.call_activate_app = false;
    decision.perform_ax_raise = false;
    return decision;
  }
  decision.call_activate_app = true;
  decision.perform_ax_raise = !(in.has_associated_popup || in.in_menu_tracking);
  return decision;
}

}  // namespace crossdesk

#endif  // _SCK_REMOTE_APP_POPUP_POLICY_H_
