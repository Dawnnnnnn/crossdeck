/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _WGC_WINDOW_FAMILY_H_
#define _WGC_WINDOW_FAMILY_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_WIN32) && !defined(CROSSDESK_WGC_WINDOW_FAMILY_POLICY_ONLY)
#include <Windows.h>
#include <dwmapi.h>

#include "../windows_thread_dpi.h"

#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011u
#endif

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800u
#endif

#ifndef GUI_INMENUMODE
#define GUI_INMENUMODE 0x00000004u
#endif

#ifndef GUI_POPUPMENUMODE
#define GUI_POPUPMENUMODE 0x00000010u
#endif
#endif

namespace crossdesk {

inline constexpr std::size_t kMaxTrackedPopups = 8;
inline constexpr std::size_t kMaxOwnerChainDepth = 8;
inline constexpr int32_t kMaxCompositeCanvasDim = 4096;
inline constexpr int32_t kXamlPopupInflatePx = 32;
inline constexpr int32_t kGenericPopupInflatePx = 16;
inline constexpr int32_t kMinWindowDimPx = 2;
inline constexpr int32_t kOffscreenSentinelCoord = -20000;
inline constexpr int32_t kOffscreenMaxCoord = 32000;
inline constexpr int64_t kPopupExitCooldownMs = 150;

// Platform-independent mirrors of Win32 style constants for policy evaluation
// and cross-platform unit testing.
inline constexpr uint32_t kWgcStylePopup = 0x80000000u;
inline constexpr uint32_t kWgcStyleChild = 0x40000000u;
inline constexpr uint32_t kWgcStyleDisabled = 0x08000000u;
inline constexpr uint32_t kWgcExStyleAppWindow = 0x00040000u;
inline constexpr uint32_t kWgcExStyleToolWindow = 0x00000080u;
inline constexpr uint32_t kWgcExStyleLayered = 0x00080000u;
inline constexpr uint32_t kWgcDisplayAffinityExclude = 0x00000011u;

namespace detail {

constexpr int32_t WgcMinI32(int32_t a, int32_t b) { return a < b ? a : b; }
constexpr int32_t WgcMaxI32(int32_t a, int32_t b) { return a > b ? a : b; }
constexpr int64_t WgcMinI64(int64_t a, int64_t b) { return a < b ? a : b; }
constexpr int64_t WgcMaxI64(int64_t a, int64_t b) { return a > b ? a : b; }

constexpr int32_t WgcClampI32(int32_t value, int32_t lo, int32_t hi) {
  return value < lo ? lo : (value > hi ? hi : value);
}

constexpr int64_t WgcAbsI64(int64_t value) { return value < 0 ? -value : value; }

inline bool WgcStartsWith(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.substr(0, prefix.size()) == prefix;
}

inline bool WgcContains(std::string_view text, std::string_view needle) {
  return text.find(needle) != std::string_view::npos;
}

}  // namespace detail

struct WgcPixelRect {
  int32_t left = 0;
  int32_t top = 0;
  int32_t width = 0;
  int32_t height = 0;

  constexpr int64_t right64() const {
    return static_cast<int64_t>(left) + static_cast<int64_t>(width);
  }
  constexpr int64_t bottom64() const {
    return static_cast<int64_t>(top) + static_cast<int64_t>(height);
  }
  constexpr int32_t right() const {
    return static_cast<int32_t>(right64());
  }
  constexpr int32_t bottom() const {
    return static_cast<int32_t>(bottom64());
  }
  constexpr bool valid() const { return width > 0 && height > 0; }

  constexpr bool operator==(const WgcPixelRect& other) const {
    return left == other.left && top == other.top && width == other.width &&
           height == other.height;
  }
  constexpr bool operator!=(const WgcPixelRect& other) const {
    return !(*this == other);
  }
};

struct WgcWindowCandidate {
  uint64_t hwnd = 0;
  uint64_t owner_hwnd = 0;
  // Optional pre-resolved GW_OWNER ancestor chain (up to kMaxOwnerChainDepth)
  // so hidden intermediate owner windows in Win32/COM chains are preserved.
  std::array<uint64_t, kMaxOwnerChainDepth> owner_chain{};
  uint8_t owner_chain_len = 0;
  uint32_t pid = 0;
  uint32_t tid = 0;
  uint32_t style = 0;
  uint32_t ex_style = 0;
  bool visible = false;
  bool iconic = false;
  bool enabled = true;
  bool cloaked = false;
  bool layered_zero_alpha = false;
  uint32_t display_affinity = 0;
  std::string class_name;
  WgcPixelRect ext_rect{};
  WgcPixelRect raw_rect{};
};

struct WgcMainWindowContext {
  uint64_t hwnd = 0;
  uint32_t pid = 0;
  uint32_t tid = 0;
  bool enabled = true;
  bool in_menu_mode = false;
  uint64_t foreground_hwnd = 0;
  WgcPixelRect ext_rect{};
  WgcPixelRect raw_rect{};
  WgcPixelRect virtual_desktop{};
};

inline bool WgcRectsIntersect(const WgcPixelRect& a, const WgcPixelRect& b) {
  if (!a.valid() || !b.valid()) return false;
  return a.left < b.right64() && b.left < a.right64() && a.top < b.bottom64() &&
         b.top < a.bottom64();
}

inline WgcPixelRect WgcInflateRect(const WgcPixelRect& rect, int32_t margin) {
  if (!rect.valid()) return {};
  const int64_t m = static_cast<int64_t>(margin);
  const int64_t left = static_cast<int64_t>(rect.left) - m;
  const int64_t top = static_cast<int64_t>(rect.top) - m;
  const int64_t right = rect.right64() + m;
  const int64_t bottom = rect.bottom64() + m;
  if (right <= left || bottom <= top) return {};
  WgcPixelRect out{};
  out.left = static_cast<int32_t>(left);
  out.top = static_cast<int32_t>(top);
  out.width = static_cast<int32_t>(right - left);
  out.height = static_cast<int32_t>(bottom - top);
  return out;
}

inline bool WgcRectsIntersectInflated(const WgcPixelRect& a,
                                      const WgcPixelRect& b, int32_t margin) {
  if (!a.valid() || !b.valid()) return false;
  return WgcRectsIntersect(a, WgcInflateRect(b, margin));
}

inline WgcPixelRect WgcUnionRect(const WgcPixelRect& a, const WgcPixelRect& b) {
  if (!a.valid()) return b;
  if (!b.valid()) return a;
  const int64_t left =
      detail::WgcMinI64(static_cast<int64_t>(a.left),
                        static_cast<int64_t>(b.left));
  const int64_t top =
      detail::WgcMinI64(static_cast<int64_t>(a.top),
                        static_cast<int64_t>(b.top));
  const int64_t right = detail::WgcMaxI64(a.right64(), b.right64());
  const int64_t bottom = detail::WgcMaxI64(a.bottom64(), b.bottom64());
  if (right <= left || bottom <= top) return {};
  return {static_cast<int32_t>(left), static_cast<int32_t>(top),
          static_cast<int32_t>(right - left),
          static_cast<int32_t>(bottom - top)};
}

inline WgcPixelRect WgcIntersectRect(const WgcPixelRect& a,
                                     const WgcPixelRect& b) {
  if (!a.valid() || !b.valid()) return {};
  const int64_t left =
      detail::WgcMaxI64(static_cast<int64_t>(a.left),
                        static_cast<int64_t>(b.left));
  const int64_t top =
      detail::WgcMaxI64(static_cast<int64_t>(a.top),
                        static_cast<int64_t>(b.top));
  const int64_t right = detail::WgcMinI64(a.right64(), b.right64());
  const int64_t bottom = detail::WgcMinI64(a.bottom64(), b.bottom64());
  if (right <= left || bottom <= top) return {};
  return {static_cast<int32_t>(left), static_cast<int32_t>(top),
          static_cast<int32_t>(right - left),
          static_cast<int32_t>(bottom - top)};
}

inline bool IsWgcFamilyExcludedClassName(std::string_view class_name) {
  if (class_name.empty()) return true;
  if (detail::WgcStartsWith(class_name, "CrossDeck.")) return true;
  if (class_name == "Progman" || class_name == "WorkerW" ||
      class_name == "Shell_TrayWnd" ||
      class_name == "Shell_SecondaryTrayWnd" ||
      class_name == "ApplicationManager_ImmersiveShellWindow" ||
      class_name == "ForegroundStaging" ||
      class_name == "MultitaskingViewFrame" ||
      class_name == "Shell_InputSwitchTopLevelWindow" ||
      class_name == "Windows.UI.Core.CoreWindow" ||
      class_name == "SysShadow" ||
      class_name == "ApplicationFrameInputSinkWindow" ||
      class_name == "Windows.UI.Input.InputSite.WindowClass") {
    return true;
  }
  if (detail::WgcContains(class_name, "InputSite") ||
      detail::WgcContains(class_name, "SysShadow")) {
    return true;
  }
  return false;
}

inline bool IsClassicWin32MenuClass(std::string_view class_name) {
  return class_name == "#32768" || class_name == "ComboLBox";
}

inline bool IsXamlPopupClass(std::string_view class_name) {
  return class_name == "Xaml_WindowedPopupClass" || class_name == "PopupHost";
}

inline bool IsStandardDialogClass(std::string_view class_name) {
  return class_name == "#32770";
}

inline bool PrefersPrintWindowCaptureClass(std::string_view class_name) {
  return class_name == "#32768" || class_name == "ComboLBox" ||
         class_name == "tooltips_class32";
}

inline bool IsIndependentSecondMainWindow(const WgcMainWindowContext& main,
                                          const WgcWindowCandidate& candidate) {
  const bool is_dialog = IsStandardDialogClass(candidate.class_name);
  const bool is_popup = (candidate.style & kWgcStylePopup) != 0;
  const bool is_app_window = (candidate.ex_style & kWgcExStyleAppWindow) != 0;
  return !is_dialog && !is_popup && is_app_window && main.enabled;
}

inline bool PassesHardPopupFilter(const WgcMainWindowContext& main,
                                  const WgcWindowCandidate& candidate) {
  if (candidate.hwnd == 0 || candidate.hwnd == main.hwnd) return false;
  if (!candidate.visible || candidate.iconic) return false;
  if ((candidate.style & kWgcStyleChild) != 0) return false;
  if (candidate.cloaked) return false;
  if (candidate.layered_zero_alpha) return false;
  if (candidate.display_affinity == kWgcDisplayAffinityExclude) return false;
  if (IsWgcFamilyExcludedClassName(candidate.class_name)) return false;

  if (candidate.ext_rect.width < kMinWindowDimPx ||
      candidate.ext_rect.height < kMinWindowDimPx) {
    return false;
  }
  if (candidate.ext_rect.right64() <= kOffscreenSentinelCoord ||
      candidate.ext_rect.bottom64() <= kOffscreenSentinelCoord ||
      candidate.ext_rect.left >= kOffscreenMaxCoord ||
      candidate.ext_rect.top >= kOffscreenMaxCoord) {
    return false;
  }
  if (main.virtual_desktop.valid() &&
      !WgcRectsIntersect(candidate.ext_rect, main.virtual_desktop)) {
    return false;
  }
  return true;
}

inline bool OwnerChainContainsTarget(
    const WgcWindowCandidate& candidate,
    const std::unordered_set<uint64_t>& targets,
    const std::unordered_map<uint64_t, uint64_t>& owner_lookup) {
  if (candidate.owner_chain_len > 0) {
    const std::size_t count =
        candidate.owner_chain_len < kMaxOwnerChainDepth
            ? static_cast<std::size_t>(candidate.owner_chain_len)
            : kMaxOwnerChainDepth;
    for (std::size_t i = 0; i < count; ++i) {
      const uint64_t ancestor = candidate.owner_chain[i];
      if (ancestor == 0) break;
      if (targets.find(ancestor) != targets.end()) return true;
    }
    return false;
  }

  uint64_t current = candidate.owner_hwnd;
  std::array<uint64_t, kMaxOwnerChainDepth> visited{};
  std::size_t visited_count = 0;
  for (std::size_t depth = 0; depth < kMaxOwnerChainDepth && current != 0;
       ++depth) {
    if (current == candidate.hwnd) break;
    bool seen = false;
    for (std::size_t i = 0; i < visited_count; ++i) {
      if (visited[i] == current) {
        seen = true;
        break;
      }
    }
    if (seen) break;
    visited[visited_count++] = current;
    if (targets.find(current) != targets.end()) return true;
    const auto it = owner_lookup.find(current);
    if (it == owner_lookup.end()) break;
    current = it->second;
  }
  return false;
}

// Selects visible associated popup/menu/dialog windows belonging to |main| from
// a top-to-bottom Z-order candidate list (EnumWindows order). Returns up to
// |max_popups| windows in strict bottom-to-top Z-order (painter's order).
inline std::vector<WgcWindowCandidate> SelectWindowFamilyPopups(
    const WgcMainWindowContext& main,
    const std::vector<WgcWindowCandidate>& top_to_bottom_candidates,
    std::size_t max_popups = kMaxTrackedPopups) {
  std::vector<WgcWindowCandidate> result;
  if (main.hwnd == 0 || max_popups == 0 || top_to_bottom_candidates.empty()) {
    return result;
  }

  std::unordered_map<uint64_t, uint64_t> owner_lookup;
  owner_lookup.reserve(top_to_bottom_candidates.size());
  for (const auto& candidate : top_to_bottom_candidates) {
    if (candidate.hwnd != 0 && candidate.owner_hwnd != 0) {
      owner_lookup.emplace(candidate.hwnd, candidate.owner_hwnd);
    }
  }

  const std::size_t n = top_to_bottom_candidates.size();
  std::vector<bool> eligible(n, false);
  std::vector<bool> selected(n, false);
  std::vector<bool> rule1_owned(n, false);
  std::unordered_set<uint64_t> main_target{main.hwnd};
  std::unordered_set<uint64_t> family_set{main.hwnd};

  // Pass 1a: hard filter + Rule 1 (Owner chain tracing up to 8 hops, any PID).
  for (std::size_t i = 0; i < n; ++i) {
    const auto& c = top_to_bottom_candidates[i];
    if (!PassesHardPopupFilter(main, c)) continue;
    eligible[i] = true;
    if (OwnerChainContainsTarget(c, main_target, owner_lookup) &&
        !IsIndependentSecondMainWindow(main, c)) {
      selected[i] = true;
      rule1_owned[i] = true;
      family_set.insert(c.hwnd);
    }
  }

  // Determine whether the foreground window is already inside the main/owned
  // family (including via a pre-resolved owner chain or lookup table).
  bool foreground_in_family =
      (main.foreground_hwnd != 0 &&
       family_set.find(main.foreground_hwnd) != family_set.end());
  if (!foreground_in_family && main.foreground_hwnd != 0) {
    uint64_t cur = main.foreground_hwnd;
    for (std::size_t depth = 0; depth < kMaxOwnerChainDepth && cur != 0;
         ++depth) {
      const auto it = owner_lookup.find(cur);
      if (it == owner_lookup.end()) break;
      cur = it->second;
      if (family_set.find(cur) != family_set.end()) {
        foreground_in_family = true;
        break;
      }
    }
  }

  // Pass 1b: Rules 2, 3, and 4 against the main window.
  for (std::size_t i = 0; i < n; ++i) {
    if (!eligible[i] || selected[i]) continue;
    const auto& c = top_to_bottom_candidates[i];
    if (IsIndependentSecondMainWindow(main, c)) continue;

    // A window explicitly owned by some unrelated window (not in main_target)
    // must not be pulled in by unowned-popup heuristics; if its owner is
    // another family member, the transitive closure pass below handles it.
    const bool has_unrelated_owner = (c.owner_hwnd != 0);

    bool matched = false;
    // Rule 2: Classic Win32 menu (#32768 / ComboLBox).
    if (!has_unrelated_owner && IsClassicWin32MenuClass(c.class_name)) {
      const bool same_thread = (main.tid != 0 && c.tid == main.tid);
      const bool same_pid_menu_or_adjacent =
          (main.pid != 0 && c.pid == main.pid &&
           (main.in_menu_mode ||
            WgcRectsIntersectInflated(c.ext_rect, main.ext_rect,
                                      kXamlPopupInflatePx)));
      if (same_thread || same_pid_menu_or_adjacent) {
        matched = true;
      }
    }

    // Rule 3: Win11 WinUI3 / XAML Islands popup (Xaml_WindowedPopupClass /
    // PopupHost).
    if (!matched && !has_unrelated_owner && main.pid != 0 &&
        c.pid == main.pid && IsXamlPopupClass(c.class_name)) {
      const bool thread_or_fg =
          (main.tid != 0 && c.tid == main.tid) || foreground_in_family ||
          (main.foreground_hwnd != 0 && main.foreground_hwnd == c.hwnd);
      if (thread_or_fg &&
          WgcRectsIntersectInflated(c.ext_rect, main.ext_rect,
                                    kXamlPopupInflatePx)) {
        matched = true;
      }
    }

    // Rule 4: Generic same-process transient popup (WS_POPUP without
    // WS_EX_APPWINDOW). Classic menus and XAML popups are already decided by
    // the stricter Rules 2 and 3 so dual-window isolation cannot be bypassed.
    if (!matched && !has_unrelated_owner &&
        !IsClassicWin32MenuClass(c.class_name) &&
        !IsXamlPopupClass(c.class_name) && main.pid != 0 &&
        c.pid == main.pid && (c.style & kWgcStylePopup) != 0 &&
        (c.ex_style & kWgcExStyleAppWindow) == 0) {
      const bool same_thread_fg =
          (main.tid != 0 && c.tid == main.tid) &&
          (foreground_in_family ||
           (main.foreground_hwnd != 0 && main.foreground_hwnd == c.hwnd));
      const bool near_main = WgcRectsIntersectInflated(
          c.ext_rect, main.ext_rect, kGenericPopupInflatePx);
      if (same_thread_fg || near_main) {
        matched = true;
      }
    }

    if (matched) {
      selected[i] = true;
      family_set.insert(c.hwnd);
    }
  }

  // Pass 2: 1 round of transitive closure for secondary menus/popups attached
  // to already-selected owned dialogs (including cross-process dialogs such as
  // PickerHost.exe) and cascading classic/XAML submenus.
  std::vector<std::size_t> seed_indices;
  seed_indices.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    if (selected[i]) seed_indices.push_back(i);
  }

  if (!seed_indices.empty()) {
    for (std::size_t i = 0; i < n; ++i) {
      if (!eligible[i] || selected[i]) continue;
      const auto& c = top_to_bottom_candidates[i];
      if (IsIndependentSecondMainWindow(main, c)) continue;

      bool transitive_match =
          OwnerChainContainsTarget(c, family_set, owner_lookup);

      if (!transitive_match && c.owner_hwnd == 0) {
        const bool is_classic = IsClassicWin32MenuClass(c.class_name);
        const bool is_xaml = IsXamlPopupClass(c.class_name);
        const bool is_generic_popup = !is_classic && !is_xaml &&
                                      (c.style & kWgcStylePopup) != 0 &&
                                      (c.ex_style & kWgcExStyleAppWindow) == 0;
        if (is_classic || is_xaml || is_generic_popup) {
          for (const std::size_t seed_idx : seed_indices) {
            const auto& parent = top_to_bottom_candidates[seed_idx];
            const bool parent_is_owned_dialog = rule1_owned[seed_idx];
            if (is_classic) {
              if ((parent_is_owned_dialog ||
                   IsClassicWin32MenuClass(parent.class_name)) &&
                  ((parent.tid != 0 && c.tid == parent.tid) ||
                   (parent.pid != 0 && c.pid == parent.pid &&
                    WgcRectsIntersectInflated(c.ext_rect, parent.ext_rect,
                                              kXamlPopupInflatePx)))) {
                transitive_match = true;
                break;
              }
            } else if (is_xaml) {
              if ((parent_is_owned_dialog ||
                   IsXamlPopupClass(parent.class_name)) &&
                  parent.pid != 0 && c.pid == parent.pid &&
                  WgcRectsIntersectInflated(c.ext_rect, parent.ext_rect,
                                            kXamlPopupInflatePx)) {
                transitive_match = true;
                break;
              }
            } else if (is_generic_popup) {
              if (parent_is_owned_dialog && parent.pid != 0 &&
                  c.pid == parent.pid &&
                  WgcRectsIntersectInflated(c.ext_rect, parent.ext_rect,
                                            kGenericPopupInflatePx)) {
                transitive_match = true;
                break;
              }
            }
          }
        }
      }

      if (transitive_match) {
        selected[i] = true;
      }
    }
  }

  // Keep the topmost |max_popups| selected windows, then reverse to strict
  // bottom-to-top painter's Z-order.
  for (std::size_t i = 0; i < n && result.size() < max_popups; ++i) {
    if (selected[i]) {
      result.push_back(top_to_bottom_candidates[i]);
    }
  }
  std::reverse(result.begin(), result.end());
  return result;
}

// Computes the union canvas rectangle for |main_ext| and |popup_exts|, clamped
// to |virtual_desktop| (if valid), capped to |max_dim| x |max_dim| anchored to
// keep |main_ext| inside the frame, and floor-aligned to even NV12 dimensions.
inline WgcPixelRect ComputeCompositeCanvasBounds(
    const WgcPixelRect& main_ext,
    const std::vector<WgcPixelRect>& popup_exts,
    const WgcPixelRect& virtual_desktop,
    int32_t max_dim = kMaxCompositeCanvasDim) {
  if (!main_ext.valid() || max_dim < 2) return {};
  const int32_t even_max_dim = max_dim & ~1;
  if (even_max_dim < 2) return {};

  WgcPixelRect canvas = main_ext;
  for (const auto& popup : popup_exts) {
    if (popup.valid()) {
      canvas = WgcUnionRect(canvas, popup);
    }
  }

  if (virtual_desktop.valid()) {
    canvas = WgcIntersectRect(canvas, virtual_desktop);
    if (!canvas.valid()) return {};
  }

  const auto clamp_axis = [](int32_t canvas_start, int32_t canvas_len,
                             int32_t main_start, int32_t main_len,
                             int32_t limit, int32_t* out_start,
                             int32_t* out_len) {
    if (canvas_len <= limit) {
      *out_start = canvas_start;
      *out_len = canvas_len;
      return;
    }
    int64_t start = static_cast<int64_t>(canvas_start);
    const int64_t main_end =
        static_cast<int64_t>(main_start) + static_cast<int64_t>(main_len);
    const int64_t max_l = static_cast<int64_t>(limit);
    if (static_cast<int64_t>(main_len) >= max_l) {
      start = static_cast<int64_t>(main_start);
    } else {
      if (start + max_l < main_end) {
        start = main_end - max_l;
      }
      if (start > static_cast<int64_t>(main_start)) {
        start = static_cast<int64_t>(main_start);
      }
    }
    *out_start = static_cast<int32_t>(start);
    *out_len = limit;
  };

  int32_t clamped_left = canvas.left;
  int32_t clamped_width = canvas.width;
  int32_t clamped_top = canvas.top;
  int32_t clamped_height = canvas.height;
  clamp_axis(canvas.left, canvas.width, main_ext.left, main_ext.width,
             even_max_dim, &clamped_left, &clamped_width);
  clamp_axis(canvas.top, canvas.height, main_ext.top, main_ext.height,
             even_max_dim, &clamped_top, &clamped_height);

  canvas = {clamped_left, clamped_top, clamped_width, clamped_height};
  if (virtual_desktop.valid()) {
    canvas = WgcIntersectRect(canvas, virtual_desktop);
    if (!canvas.valid()) return {};
  }

  canvas.width &= ~1;
  canvas.height &= ~1;
  if (canvas.width < kMinWindowDimPx || canvas.height < kMinWindowDimPx) {
    return {};
  }
  return canvas;
}

// Computes the source crop rectangle inside a captured window texture
// (|tex_width| x |tex_height|) so invisible DWM resize borders present in
// |raw_rect| are trimmed out when the captured surface includes them.
inline WgcPixelRect ComputeDwmSourceCrop(int32_t tex_width, int32_t tex_height,
                                         const WgcPixelRect& raw_rect,
                                         const WgcPixelRect& ext_rect) {
  if (tex_width <= 0 || tex_height <= 0) return {};
  const WgcPixelRect full{0, 0, tex_width, tex_height};
  if (!raw_rect.valid() || !ext_rect.valid()) return full;

  const int64_t inset_left =
      detail::WgcMaxI64(0, static_cast<int64_t>(ext_rect.left) -
                               static_cast<int64_t>(raw_rect.left));
  const int64_t inset_top =
      detail::WgcMaxI64(0, static_cast<int64_t>(ext_rect.top) -
                               static_cast<int64_t>(raw_rect.top));
  const int64_t inset_right =
      detail::WgcMaxI64(0, raw_rect.right64() - ext_rect.right64());
  const int64_t inset_bottom =
      detail::WgcMaxI64(0, raw_rect.bottom64() - ext_rect.bottom64());

  if (inset_left == 0 && inset_top == 0 && inset_right == 0 &&
      inset_bottom == 0) {
    return full;
  }

  const int64_t diff_raw =
      detail::WgcAbsI64(static_cast<int64_t>(tex_width) - raw_rect.width) +
      detail::WgcAbsI64(static_cast<int64_t>(tex_height) - raw_rect.height);
  const int64_t diff_ext =
      detail::WgcAbsI64(static_cast<int64_t>(tex_width) - ext_rect.width) +
      detail::WgcAbsI64(static_cast<int64_t>(tex_height) - ext_rect.height);

  // Only crop DWM invisible borders when the captured surface matches raw_rect
  // rather than already being cropped to ext_rect.
  if (diff_raw <= 2 && diff_ext > diff_raw + 2) {
    const int64_t crop_w =
        static_cast<int64_t>(tex_width) - inset_left - inset_right;
    const int64_t crop_h =
        static_cast<int64_t>(tex_height) - inset_top - inset_bottom;
    if (crop_w >= kMinWindowDimPx && crop_h >= kMinWindowDimPx &&
        inset_left >= 0 && inset_top >= 0 &&
        inset_left + crop_w <= static_cast<int64_t>(tex_width) &&
        inset_top + crop_h <= static_cast<int64_t>(tex_height)) {
      return {static_cast<int32_t>(inset_left),
              static_cast<int32_t>(inset_top), static_cast<int32_t>(crop_w),
              static_cast<int32_t>(crop_h)};
    }
  }
  return full;
}

// 150ms exit-debounce cooldown state machine to prevent canvas teardown and
// encoder reconfiguration flicker when switching between menus (e.g. File ->
// Edit).
class PopupCompositeDebounceState {
 public:
  explicit PopupCompositeDebounceState(int64_t cooldown_ms = kPopupExitCooldownMs)
      : cooldown_ms_(cooldown_ms > 0 ? cooldown_ms : kPopupExitCooldownMs) {}

  struct StepResult {
    bool composite_active = false;
    bool in_cooldown = false;
    bool transitioned_to_active = false;
    bool transitioned_to_idle = false;
    int64_t remaining_cooldown_ms = 0;
    WgcPixelRect canvas_rect{};
  };

  void Reset() {
    active_ = false;
    cooling_ = false;
    cooldown_start_ms_ = 0;
    held_canvas_rect_ = {};
    held_main_rect_ = {};
  }

  bool IsActive() const { return active_; }
  bool IsCooling() const { return cooling_; }

  StepResult Update(bool has_live_popups, const WgcPixelRect& main_ext,
                    const WgcPixelRect& live_canvas_rect, int64_t now_ms) {
    StepResult out{};
    const bool was_active = active_;

    if (has_live_popups && live_canvas_rect.valid()) {
      active_ = true;
      cooling_ = false;
      cooldown_start_ms_ = 0;
      held_canvas_rect_ = live_canvas_rect;
      held_main_rect_ = main_ext;
      out.composite_active = true;
      out.transitioned_to_active = !was_active;
      out.canvas_rect = live_canvas_rect;
      return out;
    }

    if (!active_) {
      out.composite_active = false;
      return out;
    }

    // Exit immediately if the main window itself moved or resized while no
    // popup is visible so dragging/resizing stays crisp.
    if (main_ext.valid() && held_main_rect_.valid() &&
        main_ext != held_main_rect_) {
      Reset();
      out.composite_active = false;
      out.transitioned_to_idle = true;
      return out;
    }

    if (!cooling_) {
      cooling_ = true;
      cooldown_start_ms_ = now_ms;
    }

    const int64_t elapsed = now_ms - cooldown_start_ms_;
    if (elapsed >= cooldown_ms_ || elapsed < 0 || !held_canvas_rect_.valid()) {
      Reset();
      out.composite_active = false;
      out.transitioned_to_idle = true;
      return out;
    }

    out.composite_active = true;
    out.in_cooldown = true;
    out.remaining_cooldown_ms = cooldown_ms_ - elapsed;
    out.canvas_rect = held_canvas_rect_;
    return out;
  }

 private:
  int64_t cooldown_ms_ = kPopupExitCooldownMs;
  bool active_ = false;
  bool cooling_ = false;
  int64_t cooldown_start_ms_ = 0;
  WgcPixelRect held_canvas_rect_{};
  WgcPixelRect held_main_rect_{};
};

#if defined(_WIN32) && !defined(CROSSDESK_WGC_WINDOW_FAMILY_POLICY_ONLY)

namespace detail {

inline HRESULT WgcFamilyDwmGetWindowAttribute(HWND hwnd, DWORD attribute,
                                              PVOID pv_attribute,
                                              DWORD cb_attribute) {
  using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
  static const DwmGetWindowAttributeFn fn = []() -> DwmGetWindowAttributeFn {
    HMODULE module = LoadLibraryExW(L"dwmapi.dll", nullptr,
                                    LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) module = GetModuleHandleW(L"dwmapi.dll");
    if (!module) module = LoadLibraryW(L"dwmapi.dll");
    if (!module) return nullptr;
    return reinterpret_cast<DwmGetWindowAttributeFn>(
        GetProcAddress(module, "DwmGetWindowAttribute"));
  }();
  if (!fn) return E_NOTIMPL;
  return fn(hwnd, attribute, pv_attribute, cb_attribute);
}

inline std::string WgcFamilyWideToUtf8(const wchar_t* text, int length) {
  if (!text || length <= 0) return {};
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0,
                                        nullptr, nullptr);
  if (bytes <= 0) return {};
  std::string out(static_cast<std::size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), bytes, nullptr,
                      nullptr);
  return out;
}

inline WgcPixelRect WinRectToWgcPixelRect(const RECT& r) {
  const int64_t w = static_cast<int64_t>(r.right) - static_cast<int64_t>(r.left);
  const int64_t h = static_cast<int64_t>(r.bottom) - static_cast<int64_t>(r.top);
  if (w <= 0 || h <= 0) return {};
  return {static_cast<int32_t>(r.left), static_cast<int32_t>(r.top),
          static_cast<int32_t>(w), static_cast<int32_t>(h)};
}

}  // namespace detail

inline bool QueryWgcWindowRectsWin32(HWND hwnd, WgcPixelRect* out_ext,
                                     WgcPixelRect* out_raw = nullptr) {
  if (!hwnd || !IsWindow(hwnd) || !out_ext) return false;
  ScopedWindowsPhysicalCoordinates physical_coords;

  RECT raw_r{};
  const bool has_raw = GetWindowRect(hwnd, &raw_r) != FALSE;
  RECT ext_r{};
  const bool has_ext = SUCCEEDED(detail::WgcFamilyDwmGetWindowAttribute(
      hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_r, sizeof(ext_r)));
  if (!has_ext && !has_raw) return false;

  const RECT& chosen_ext = has_ext ? ext_r : raw_r;
  const RECT& chosen_raw = has_raw ? raw_r : ext_r;
  *out_ext = detail::WinRectToWgcPixelRect(chosen_ext);
  if (out_raw) {
    *out_raw = detail::WinRectToWgcPixelRect(chosen_raw);
  }
  return out_ext->valid();
}

inline WgcPixelRect QueryWgcVirtualDesktopRectWin32() {
  ScopedWindowsPhysicalCoordinates physical_coords;
  const int32_t left = static_cast<int32_t>(GetSystemMetrics(SM_XVIRTUALSCREEN));
  const int32_t top = static_cast<int32_t>(GetSystemMetrics(SM_YVIRTUALSCREEN));
  const int32_t width =
      static_cast<int32_t>(GetSystemMetrics(SM_CXVIRTUALSCREEN));
  const int32_t height =
      static_cast<int32_t>(GetSystemMetrics(SM_CYVIRTUALSCREEN));
  if (width <= 0 || height <= 0) return {};
  return {left, top, width, height};
}

inline bool IsWindowInOwnerChainWin32(HWND candidate, HWND main_hwnd) {
  if (!candidate || !main_hwnd) return false;
  if (candidate == main_hwnd) return true;
  HWND current = GetWindow(candidate, GW_OWNER);
  for (std::size_t depth = 0; depth < kMaxOwnerChainDepth && current != nullptr;
       ++depth) {
    if (current == main_hwnd) return true;
    current = GetWindow(current, GW_OWNER);
  }
  return false;
}

struct WgcFamilyPopupWindow {
  HWND hwnd = nullptr;
  std::string class_name;
  WgcPixelRect ext_rect{};
  WgcPixelRect raw_rect{};
  bool is_layered = false;
  bool prefer_print_window = false;
};

struct WgcWindowFamilySnapshot {
  WgcPixelRect main_ext{};
  WgcPixelRect main_raw{};
  WgcPixelRect virtual_desktop{};
  std::vector<WgcFamilyPopupWindow> popups;  // Strict bottom-to-top Z-order.
};

inline bool EnumerateWgcWindowFamilyWin32(
    HWND main_hwnd, WgcWindowFamilySnapshot* out_snapshot,
    std::size_t max_popups = kMaxTrackedPopups) {
  if (!out_snapshot) return false;
  *out_snapshot = {};
  if (!main_hwnd || !IsWindow(main_hwnd) || IsIconic(main_hwnd) != FALSE) {
    return false;
  }

  ScopedWindowsPhysicalCoordinates physical_coords;
  if (!QueryWgcWindowRectsWin32(main_hwnd, &out_snapshot->main_ext,
                                &out_snapshot->main_raw)) {
    return false;
  }
  out_snapshot->virtual_desktop = QueryWgcVirtualDesktopRectWin32();

  DWORD main_pid = 0;
  const DWORD main_tid = GetWindowThreadProcessId(main_hwnd, &main_pid);
  if (main_pid == 0) return true;

  GUITHREADINFO gti{};
  gti.cbSize = sizeof(gti);
  const bool in_menu_mode =
      (main_tid != 0 && GetGUIThreadInfo(main_tid, &gti) != FALSE &&
       (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)) != 0);

  WgcMainWindowContext main_ctx{};
  main_ctx.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(main_hwnd));
  main_ctx.pid = static_cast<uint32_t>(main_pid);
  main_ctx.tid = static_cast<uint32_t>(main_tid);
  main_ctx.enabled = (IsWindowEnabled(main_hwnd) != FALSE);
  main_ctx.in_menu_mode = in_menu_mode;
  main_ctx.foreground_hwnd = static_cast<uint64_t>(
      reinterpret_cast<uintptr_t>(GetForegroundWindow()));
  main_ctx.ext_rect = out_snapshot->main_ext;
  main_ctx.raw_rect = out_snapshot->main_raw;
  main_ctx.virtual_desktop = out_snapshot->virtual_desktop;

  struct EnumState {
    HWND main_hwnd;
    DWORD main_pid;
    std::vector<WgcWindowCandidate> candidates;
  };
  EnumState state{main_hwnd, main_pid, {}};
  state.candidates.reserve(32);

  EnumWindows(
      [](HWND hwnd, LPARAM lparam) -> BOOL {
        auto* ctx = reinterpret_cast<EnumState*>(lparam);
        if (!ctx || !hwnd || hwnd == ctx->main_hwnd) return TRUE;
        if (IsWindowVisible(hwnd) == FALSE || IsIconic(hwnd) != FALSE) {
          return TRUE;
        }
        const LONG_PTR style_ptr = GetWindowLongPtrW(hwnd, GWL_STYLE);
        const uint32_t style =
            static_cast<uint32_t>(static_cast<uintptr_t>(style_ptr) & 0xFFFFFFFFu);
        if ((style & kWgcStyleChild) != 0) return TRUE;

        DWORD pid = 0;
        const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
        const HWND owner = GetWindow(hwnd, GW_OWNER);

        // Keep non-popup cross-process windows only if they carry an owner
        // chain (e.g. out-of-process file dialogs such as PickerHost.exe).
        if (pid != ctx->main_pid && owner == nullptr &&
            (style & kWgcStylePopup) == 0) {
          return TRUE;
        }

        wchar_t class_buf[128]{};
        const int class_len = GetClassNameW(
            hwnd, class_buf,
            static_cast<int>(sizeof(class_buf) / sizeof(class_buf[0])));
        if (class_len <= 0) return TRUE;
        std::string class_name =
            detail::WgcFamilyWideToUtf8(class_buf, class_len);
        if (IsWgcFamilyExcludedClassName(class_name)) return TRUE;

        DWORD cloaked = 0;
        const bool is_cloaked =
            SUCCEEDED(detail::WgcFamilyDwmGetWindowAttribute(
                hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
            cloaked != 0;
        if (is_cloaked) return TRUE;

        const LONG_PTR ex_style_ptr = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        const uint32_t ex_style = static_cast<uint32_t>(
            static_cast<uintptr_t>(ex_style_ptr) & 0xFFFFFFFFu);

        bool layered_zero_alpha = false;
        if ((ex_style & kWgcExStyleLayered) != 0) {
          BYTE alpha = 255;
          DWORD lwa_flags = 0;
          if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &lwa_flags) !=
                  FALSE &&
              (lwa_flags & LWA_ALPHA) != 0 && alpha == 0) {
            layered_zero_alpha = true;
          }
        }
        if (layered_zero_alpha) return TRUE;

        DWORD affinity = 0;
        if (GetWindowDisplayAffinity(hwnd, &affinity) != FALSE &&
            affinity == WDA_EXCLUDEFROMCAPTURE) {
          return TRUE;
        }

        WgcPixelRect ext_rect{};
        WgcPixelRect raw_rect{};
        if (!QueryWgcWindowRectsWin32(hwnd, &ext_rect, &raw_rect)) {
          return TRUE;
        }

        WgcWindowCandidate candidate{};
        candidate.hwnd =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        candidate.owner_hwnd =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(owner));
        HWND cur_owner = owner;
        uint8_t chain_len = 0;
        while (cur_owner != nullptr &&
               chain_len < static_cast<uint8_t>(kMaxOwnerChainDepth)) {
          candidate.owner_chain[chain_len++] =
              static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cur_owner));
          HWND next_owner = GetWindow(cur_owner, GW_OWNER);
          if (next_owner == cur_owner || next_owner == hwnd) break;
          cur_owner = next_owner;
        }
        candidate.owner_chain_len = chain_len;
        candidate.pid = static_cast<uint32_t>(pid);
        candidate.tid = static_cast<uint32_t>(tid);
        candidate.style = style;
        candidate.ex_style = ex_style;
        candidate.visible = true;
        candidate.iconic = false;
        candidate.enabled = (IsWindowEnabled(hwnd) != FALSE);
        candidate.cloaked = false;
        candidate.layered_zero_alpha = false;
        candidate.display_affinity = static_cast<uint32_t>(affinity);
        candidate.class_name = std::move(class_name);
        candidate.ext_rect = ext_rect;
        candidate.raw_rect = raw_rect;
        ctx->candidates.push_back(std::move(candidate));
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&state));

  const auto selected =
      SelectWindowFamilyPopups(main_ctx, state.candidates, max_popups);
  out_snapshot->popups.reserve(selected.size());
  for (const auto& item : selected) {
    WgcFamilyPopupWindow popup{};
    popup.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(item.hwnd));
    popup.class_name = item.class_name;
    popup.ext_rect = item.ext_rect;
    popup.raw_rect = item.raw_rect;
    popup.is_layered = (item.ex_style & kWgcExStyleLayered) != 0;
    popup.prefer_print_window =
        PrefersPrintWindowCaptureClass(item.class_name);
    out_snapshot->popups.push_back(std::move(popup));
  }
  return true;
}

#endif  // defined(_WIN32) && !defined(CROSSDESK_WGC_WINDOW_FAMILY_POLICY_ONLY)

}  // namespace crossdesk

#endif  // _WGC_WINDOW_FAMILY_H_
