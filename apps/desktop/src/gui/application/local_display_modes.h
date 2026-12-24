/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _LOCAL_DISPLAY_MODES_H_
#define _LOCAL_DISPLAY_MODES_H_

#include <extended_display_protocol.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "application/local_resolution_match.h"

#if defined(CROSSDESK_LOCAL_DISPLAY_MODES_PLATFORM)
#include <SDL3/SDL.h>
#include <slint.h>
#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include "platform/window_drag.h"
#elif (defined(__linux__) && !defined(__OHOS__))
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#ifdef Status
#undef Status
#endif
#endif
#endif

namespace crossdesk {

struct LocalDisplayModeCandidate {
  int width = 0;
  int height = 0;
  bool is_native_physical = false;
  bool is_current_logical = false;
  int suggested_dpi_percent = 0;
};

struct LocalDisplayModeInventory {
  // True physical panel pixels (e.g. MBP 16" 3456x2234 via native mode flag,
  // avoiding 2x oversampled virtual backing buffers such as 4112x2658).
  int native_physical_width = 0;
  int native_physical_height = 0;
  // Current desktop logical resolution (e.g. 1728x1117 or 2056x1329 on macOS,
  // or physical / scale on Windows/Linux).
  int current_logical_width = 0;
  int current_logical_height = 0;
  // Current OS UI scale factor (e.g. 2.0f on Retina, 1.5f on Windows 150%).
  float display_scale = 1.0f;
  // True when the local monitor is operating in HiDPI / scaled mode.
  bool is_hidpi = false;
  // All desktop-usable resolutions reported for the active local monitor.
  std::vector<LocalDisplayModeCandidate> supported_modes;
};

struct ExtendedDisplayResolutionOption {
  enum class Kind : uint8_t {
    MatchLocalNative = 0,
    LocalSupported = 1,
    CommonPreset = 2,
    Custom = 3,
  };

  Kind kind = Kind::CommonPreset;
  int width = 0;
  int height = 0;
  // Suggested Windows DPI percent (0 = Auto, or a canonical kExtendedDisplayDpiScales entry).
  int suggested_dpi_percent = 0;
  bool is_native_hidpi = false;
  bool is_current_logical = false;
};

namespace local_display_modes_detail {

inline constexpr int64_t kDirectNativePixelBudget = 3840LL * 2160LL;
inline constexpr std::size_t kMaxLocalSupportedOptions = 24;

inline bool NormalizeLocalModeWithinProtocol(int width, int height,
                                             int* out_width,
                                             int* out_height) noexcept {
  if (width < kMinExtendedDisplayWidth || width > kMaxExtendedDisplayWidth ||
      height < kMinExtendedDisplayHeight || height > kMaxExtendedDisplayHeight) {
    return false;
  }
  const int ew = width & ~1;
  const int eh = height & ~1;
  if (!ValidExtendedDisplayResolution(ew, eh)) {
    return false;
  }
  if (out_width != nullptr) *out_width = ew;
  if (out_height != nullptr) *out_height = eh;
  return true;
}

inline bool FitsDirectNativePixelBudget(int width, int height) noexcept {
  return width >= kMinExtendedDisplayWidth &&
         width <= kMaxExtendedDisplayWidth &&
         height >= kMinExtendedDisplayHeight &&
         height <= kMaxExtendedDisplayHeight &&
         static_cast<int64_t>(width) * static_cast<int64_t>(height) <=
             kDirectNativePixelBudget;
}

inline int ComputeSuggestedNativeDpiPercent(int native_w, int logical_w,
                                            float display_scale) noexcept {
  double ratio = 0.0;
  if (logical_w > 0 && native_w > logical_w) {
    ratio = static_cast<double>(native_w) / static_cast<double>(logical_w);
  } else if (std::isfinite(display_scale) && display_scale > 1.01f) {
    ratio = static_cast<double>(display_scale);
  }
  if (ratio <= 1.01) return 0;
  const int raw_percent = static_cast<int>(std::lround(ratio * 100.0));
  return NormalizeExtendedDisplayDpiPercent(raw_percent);
}

}  // namespace local_display_modes_detail

// Builds the ordered resolution dropdown model for the Extended Display connect
// dialog from a local display inventory:
//   [0] Match local screen (prefers 1:1 native physical pixels on HiDPI panels
//       within the 4K pixel budget with a matching Windows DPI recommendation)
//   [1..k] Local monitor supported resolutions (deduplicated, even-aligned,
//       area-descending, with 100% DPI recommendation on HiDPI logical modes)
//   [k+1..m] Standard common presets not already listed
//   [last] Custom resolution entry
inline std::vector<ExtendedDisplayResolutionOption>
BuildExtendedDisplayResolutionOptions(const LocalDisplayModeInventory& inv) {
  using local_display_modes_detail::ComputeSuggestedNativeDpiPercent;
  using local_display_modes_detail::FitsDirectNativePixelBudget;
  using local_display_modes_detail::kMaxLocalSupportedOptions;
  using local_display_modes_detail::NormalizeLocalModeWithinProtocol;

  const float safe_scale =
      (std::isfinite(inv.display_scale) && inv.display_scale > 0.5f)
          ? inv.display_scale
          : 1.0f;
  const bool inventory_hidpi =
      inv.is_hidpi || safe_scale > 1.01f ||
      (inv.native_physical_width > 0 && inv.current_logical_width > 0 &&
       inv.native_physical_width > inv.current_logical_width);

  // 1. Resolve index 0 (Match Local Screen).
  ExtendedDisplayResolutionOption match_local{};
  match_local.kind = ExtendedDisplayResolutionOption::Kind::MatchLocalNative;

  int native_ew = 0;
  int native_eh = 0;
  const bool has_direct_native =
      inv.native_physical_width > 0 && inv.native_physical_height > 0 &&
      FitsDirectNativePixelBudget(inv.native_physical_width,
                                  inv.native_physical_height) &&
      NormalizeLocalModeWithinProtocol(inv.native_physical_width,
                                       inv.native_physical_height, &native_ew,
                                       &native_eh);

  if (has_direct_native) {
    match_local.width = native_ew;
    match_local.height = native_eh;
    if (inventory_hidpi) {
      match_local.is_native_hidpi = true;
      match_local.suggested_dpi_percent = ComputeSuggestedNativeDpiPercent(
          inv.native_physical_width, inv.current_logical_width, safe_scale);
    }
  } else if (inv.current_logical_width > 0 && inv.current_logical_height > 0) {
    const auto matched = ComputeLocalMatchResolution(
        inv.current_logical_width, inv.current_logical_height, safe_scale);
    int matched_ew = 0;
    int matched_eh = 0;
    if (NormalizeLocalModeWithinProtocol(matched.width, matched.height,
                                         &matched_ew, &matched_eh)) {
      match_local.width = matched_ew;
      match_local.height = matched_eh;
      const bool picked_physical =
          matched.width > inv.current_logical_width ||
          matched.height > inv.current_logical_height;
      if (inventory_hidpi && picked_physical) {
        match_local.is_native_hidpi = true;
        match_local.suggested_dpi_percent = ComputeSuggestedNativeDpiPercent(
            matched.width, inv.current_logical_width, safe_scale);
      }
    } else {
      NormalizeExtendedDisplayResolution(matched.width, matched.height,
                                         &match_local.width,
                                         &match_local.height);
    }
  } else {
    match_local.width = kDefaultExtendedDisplayWidth;
    match_local.height = kDefaultExtendedDisplayHeight;
  }

  std::vector<ExtendedDisplayResolutionOption> options;
  options.push_back(match_local);

  // 2. Collect local supported resolutions (even-aligned, deduplicated,
  // excluding index 0, sorted by pixel area descending).
  int cur_logical_ew = 0;
  int cur_logical_eh = 0;
  const bool has_cur_logical = NormalizeLocalModeWithinProtocol(
      inv.current_logical_width, inv.current_logical_height, &cur_logical_ew,
      &cur_logical_eh);

  struct LocalAgg {
    int width = 0;
    int height = 0;
    bool is_current_logical = false;
    int explicit_dpi = 0;
  };
  std::map<std::pair<int, int>, LocalAgg> local_map;

  auto insert_local = [&](int raw_w, int raw_h, bool is_cur_logical,
                          int suggested_dpi) {
    int ew = 0;
    int eh = 0;
    if (!NormalizeLocalModeWithinProtocol(raw_w, raw_h, &ew, &eh)) return;
    if (ew == match_local.width && eh == match_local.height) return;
    const auto key = std::make_pair(ew, eh);
    auto& entry = local_map[key];
    entry.width = ew;
    entry.height = eh;
    if (is_cur_logical ||
        (has_cur_logical && ew == cur_logical_ew && eh == cur_logical_eh)) {
      entry.is_current_logical = true;
    }
    if (suggested_dpi > 0 && entry.explicit_dpi == 0) {
      entry.explicit_dpi = NormalizeExtendedDisplayDpiPercent(suggested_dpi);
    }
  };

  for (const auto& cand : inv.supported_modes) {
    insert_local(cand.width, cand.height, cand.is_current_logical,
                 cand.suggested_dpi_percent);
  }
  if (has_cur_logical) {
    insert_local(cur_logical_ew, cur_logical_eh, true, 0);
  }

  std::vector<LocalAgg> local_sorted;
  local_sorted.reserve(local_map.size());
  for (const auto& [_, entry] : local_map) {
    local_sorted.push_back(entry);
  }
  std::sort(local_sorted.begin(), local_sorted.end(),
            [](const LocalAgg& a, const LocalAgg& b) {
              const int64_t area_a =
                  static_cast<int64_t>(a.width) * static_cast<int64_t>(a.height);
              const int64_t area_b =
                  static_cast<int64_t>(b.width) * static_cast<int64_t>(b.height);
              if (area_a != area_b) return area_a > area_b;
              if (a.width != b.width) return a.width > b.width;
              return a.height > b.height;
            });

  if (local_sorted.size() > kMaxLocalSupportedOptions) {
    const auto cur_it = std::find_if(
        local_sorted.begin() + static_cast<std::ptrdiff_t>(kMaxLocalSupportedOptions),
        local_sorted.end(),
        [](const LocalAgg& entry) { return entry.is_current_logical; });
    if (cur_it != local_sorted.end()) {
      local_sorted[kMaxLocalSupportedOptions - 1] = *cur_it;
    }
    local_sorted.resize(kMaxLocalSupportedOptions);
  }

  auto already_present = [&](int w, int h) -> bool {
    for (const auto& opt : options) {
      if (opt.width == w && opt.height == h) return true;
    }
    return false;
  };

  for (const auto& entry : local_sorted) {
    ExtendedDisplayResolutionOption opt{};
    opt.kind = ExtendedDisplayResolutionOption::Kind::LocalSupported;
    opt.width = entry.width;
    opt.height = entry.height;
    opt.is_current_logical = entry.is_current_logical;
    if (entry.explicit_dpi > 0) {
      opt.suggested_dpi_percent = entry.explicit_dpi;
    } else if (inventory_hidpi) {
      // Logical / lower-resolution modes on HiDPI displays should default to
      // 100% DPI on Windows so they are not double-scaled after switching away
      // from the native HiDPI entry.
      opt.suggested_dpi_percent = 100;
    } else {
      opt.suggested_dpi_percent = 0;
    }
    options.push_back(opt);
  }

  // 3. Append standard common presets that are not already present.
  constexpr std::array<std::pair<int, int>, 4> kCommonPresets = {{
      {3840, 2160},
      {2560, 1600},
      {2560, 1440},
      {1920, 1080},
  }};
  for (const auto& [pw, ph] : kCommonPresets) {
    if (already_present(pw, ph)) continue;
    ExtendedDisplayResolutionOption opt{};
    opt.kind = ExtendedDisplayResolutionOption::Kind::CommonPreset;
    opt.width = pw;
    opt.height = ph;
    if (inventory_hidpi) {
      if (pw >= 3840 && ph >= 2160) {
        opt.suggested_dpi_percent =
            match_local.suggested_dpi_percent > 100
                ? match_local.suggested_dpi_percent
                : 150;
      } else {
        opt.suggested_dpi_percent = 100;
      }
    } else {
      opt.suggested_dpi_percent = 0;
    }
    options.push_back(opt);
  }

  // 4. Final item is always Custom.
  ExtendedDisplayResolutionOption custom{};
  custom.kind = ExtendedDisplayResolutionOption::Kind::Custom;
  options.push_back(custom);
  return options;
}

// Finds the canonical index in kExtendedDisplayDpiScales (0=Auto, 1=100%, ...,
// 8=300%) corresponding to |dpi_percent|.
inline int ExtendedDisplayDpiScaleIndex(int dpi_percent) noexcept {
  const int normalized = NormalizeExtendedDisplayDpiPercent(dpi_percent);
  for (std::size_t i = 0; i < kExtendedDisplayDpiScales.size(); ++i) {
    if (kExtendedDisplayDpiScales[i] == normalized) {
      return static_cast<int>(i);
    }
  }
  return 0;
}

// Finds the index of (width, height) in |options|, or -1 if absent.
inline int FindExtendedDisplayResolutionOptionIndex(
    const std::vector<ExtendedDisplayResolutionOption>& options, int width,
    int height) noexcept {
  if (width <= 0 || height <= 0) return -1;
  for (std::size_t i = 0; i < options.size(); ++i) {
    if (options[i].kind == ExtendedDisplayResolutionOption::Kind::Custom) {
      continue;
    }
    if (options[i].width == width && options[i].height == height) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

// Determines whether an active host-applied resolution (applied_width x
// applied_height) should be persisted with use_custom_resolution=true.
// - When the applied resolution matches the previously saved explicit
//   resolution, preserves the user's prior choice (so a selected local mode
//   stays in the dropdown and an explicitly entered custom resolution stays
//   in Custom even if it matches a dropdown entry).
// - Otherwise, marks custom only when (applied_width, applied_height) is not
//   present among |options| (local native/supported modes + common presets).
inline bool ResolveAppliedExtendedDisplayUseCustomResolution(
    const std::vector<ExtendedDisplayResolutionOption>& options,
    int applied_width, int applied_height, bool has_saved_prefs,
    bool saved_use_custom_resolution, int saved_width,
    int saved_height) noexcept {
  if (has_saved_prefs && saved_width == applied_width &&
      saved_height == applied_height) {
    return saved_use_custom_resolution;
  }
  return FindExtendedDisplayResolutionOptionIndex(options, applied_width,
                                                  applied_height) < 0;
}

#if defined(CROSSDESK_LOCAL_DISPLAY_MODES_PLATFORM)

inline void PopulateInventoryFromSdlFallback(SDL_DisplayID display,
                                             float window_scale,
                                             LocalDisplayModeInventory* inv) {
  if (inv == nullptr || display == 0) return;
  const float safe_window_scale =
      (std::isfinite(window_scale) && window_scale > 0.5f) ? window_scale : 1.0f;
  const float content_scale = SDL_GetDisplayContentScale(display);
  const float effective_scale =
      (std::isfinite(content_scale) && content_scale > safe_window_scale)
          ? content_scale
          : safe_window_scale;
  if (effective_scale > inv->display_scale) {
    inv->display_scale = effective_scale;
  }

  if (const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(display)) {
    const float density =
        (std::isfinite(desktop->pixel_density) && desktop->pixel_density > 0.5f)
            ? desktop->pixel_density
            : 1.0f;
    if (inv->current_logical_width <= 0 || inv->current_logical_height <= 0) {
      inv->current_logical_width = desktop->w;
      inv->current_logical_height = desktop->h;
    }
    if (density > 1.01f) {
      inv->is_hidpi = true;
      if (density > inv->display_scale) inv->display_scale = density;
    } else if (inv->display_scale > 1.01f) {
      inv->is_hidpi = true;
    }
    if (inv->native_physical_width <= 0 || inv->native_physical_height <= 0) {
      inv->native_physical_width = static_cast<int>(std::lround(
          static_cast<double>(desktop->w) * static_cast<double>(density)));
      inv->native_physical_height = static_cast<int>(std::lround(
          static_cast<double>(desktop->h) * static_cast<double>(density)));
    }
  }

  int count = 0;
  SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(display, &count);
  if (modes != nullptr) {
    for (int i = 0; i < count; ++i) {
      const SDL_DisplayMode* mode = modes[i];
      if (mode == nullptr || mode->w <= 0 || mode->h <= 0) continue;
      const float density =
          (std::isfinite(mode->pixel_density) && mode->pixel_density > 0.5f)
              ? mode->pixel_density
              : 1.0f;
      LocalDisplayModeCandidate logical{};
      logical.width = mode->w;
      logical.height = mode->h;
      logical.is_current_logical = (mode->w == inv->current_logical_width &&
                                    mode->h == inv->current_logical_height);
      inv->supported_modes.push_back(logical);
      if (density > 1.01f) {
        const int pw = static_cast<int>(std::lround(
            static_cast<double>(mode->w) * static_cast<double>(density)));
        const int ph = static_cast<int>(std::lround(
            static_cast<double>(mode->h) * static_cast<double>(density)));
        if (pw != mode->w || ph != mode->h) {
          LocalDisplayModeCandidate phys{};
          phys.width = pw;
          phys.height = ph;
          inv->supported_modes.push_back(phys);
        }
      }
    }
    SDL_free(modes);
  }
}

#if defined(__APPLE__)
inline LocalDisplayModeInventory QueryLocalDisplayModeInventory(
    const slint::Window& window, SDL_DisplayID fallback_display) {
  LocalDisplayModeInventory inv{};
  float backing_scale = 1.0f;
  const std::uint32_t cg_id_u32 =
      MacDisplayIdForWindow(window.appkit_view(), &backing_scale);
  const CGDirectDisplayID cg_id =
      cg_id_u32 != 0 ? static_cast<CGDirectDisplayID>(cg_id_u32)
                     : CGMainDisplayID();
  inv.display_scale = (std::isfinite(backing_scale) && backing_scale > 0.5f)
                          ? backing_scale
                          : 1.0f;
  if (inv.display_scale > 1.01f) inv.is_hidpi = true;

  CGDisplayModeRef current_mode = CGDisplayCopyDisplayMode(cg_id);
  int current_pixel_w = 0;
  int current_pixel_h = 0;
  if (current_mode != nullptr) {
    inv.current_logical_width =
        static_cast<int>(CGDisplayModeGetWidth(current_mode));
    inv.current_logical_height =
        static_cast<int>(CGDisplayModeGetHeight(current_mode));
    current_pixel_w =
        static_cast<int>(CGDisplayModeGetPixelWidth(current_mode));
    current_pixel_h =
        static_cast<int>(CGDisplayModeGetPixelHeight(current_mode));
    if (inv.current_logical_width > 0 &&
        current_pixel_w > inv.current_logical_width) {
      inv.is_hidpi = true;
      const float ratio = static_cast<float>(current_pixel_w) /
                          static_cast<float>(inv.current_logical_width);
      if (ratio > inv.display_scale) inv.display_scale = ratio;
    }
  }

  const void* opt_key = kCGDisplayShowDuplicateLowResolutionModes;
  const void* opt_val = kCFBooleanTrue;
  CFDictionaryRef options = CFDictionaryCreate(
      nullptr, &opt_key, &opt_val, 1, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  CFArrayRef modes = CGDisplayCopyAllDisplayModes(cg_id, options);
  if (options != nullptr) CFRelease(options);

  int native_flagged_w = 0;
  int native_flagged_h = 0;
  int max_1x_w = 0;
  int max_1x_h = 0;

  if (modes != nullptr) {
    const CFIndex count = CFArrayGetCount(modes);
    for (CFIndex i = 0; i < count; ++i) {
      auto mode = static_cast<CGDisplayModeRef>(
          const_cast<void*>(CFArrayGetValueAtIndex(modes, i)));
      if (mode == nullptr || !CGDisplayModeIsUsableForDesktopGUI(mode)) {
        continue;
      }
      const uint32_t flags = CGDisplayModeGetIOFlags(mode);
      if ((flags & (kDisplayModeInterlacedFlag | kDisplayModeStretchedFlag)) !=
          0) {
        continue;
      }
      const std::size_t raw_w = CGDisplayModeGetWidth(mode);
      const std::size_t raw_h = CGDisplayModeGetHeight(mode);
      const std::size_t raw_pw = CGDisplayModeGetPixelWidth(mode);
      const std::size_t raw_ph = CGDisplayModeGetPixelHeight(mode);
      if (raw_w == 0 || raw_h == 0 || raw_pw == 0 || raw_ph == 0 ||
          raw_w > 32768 || raw_h > 32768 || raw_pw > 32768 || raw_ph > 32768) {
        continue;
      }
      const int w = static_cast<int>(raw_w);
      const int h = static_cast<int>(raw_h);
      const int pw = static_cast<int>(raw_pw);
      const int ph = static_cast<int>(raw_ph);

      if ((flags & kDisplayModeNativeFlag) != 0) {
        if (static_cast<int64_t>(pw) * static_cast<int64_t>(ph) >
            static_cast<int64_t>(native_flagged_w) *
                static_cast<int64_t>(native_flagged_h)) {
          native_flagged_w = pw;
          native_flagged_h = ph;
        }
      }
      if (pw == w && ph == h) {
        if (static_cast<int64_t>(pw) * static_cast<int64_t>(ph) >
            static_cast<int64_t>(max_1x_w) * static_cast<int64_t>(max_1x_h)) {
          max_1x_w = pw;
          max_1x_h = ph;
        }
      }
      if (pw > w || ph > h) {
        inv.is_hidpi = true;
      }

      LocalDisplayModeCandidate cand{};
      cand.width = w;
      cand.height = h;
      cand.is_current_logical =
          (w == inv.current_logical_width && h == inv.current_logical_height);
      inv.supported_modes.push_back(cand);
    }
    CFRelease(modes);
  }
  if (current_mode != nullptr) {
    CGDisplayModeRelease(current_mode);
  }

  // Prefer the panel's true native physical pixel count (kDisplayModeNativeFlag)
  // so macOS scaled modes like "More Space" (2056x1329 with 4112x2658 2x
  // offscreen backing) still anchor to the real 3456x2234 panel.
  if (native_flagged_w > 0 && native_flagged_h > 0) {
    inv.native_physical_width = native_flagged_w;
    inv.native_physical_height = native_flagged_h;
  } else if (max_1x_w > 0 && max_1x_h > 0 &&
             (current_pixel_w <= 0 ||
              static_cast<int64_t>(max_1x_w) * static_cast<int64_t>(max_1x_h) <=
                  static_cast<int64_t>(current_pixel_w) *
                      static_cast<int64_t>(current_pixel_h))) {
    inv.native_physical_width = max_1x_w;
    inv.native_physical_height = max_1x_h;
  } else if (current_pixel_w > 0 && current_pixel_h > 0) {
    inv.native_physical_width = current_pixel_w;
    inv.native_physical_height = current_pixel_h;
  }

  if (inv.current_logical_width <= 0 || inv.current_logical_height <= 0 ||
      inv.supported_modes.empty()) {
    PopulateInventoryFromSdlFallback(fallback_display, window.scale_factor(),
                                     &inv);
  }
  return inv;
}

#elif defined(_WIN32)
inline LocalDisplayModeInventory QueryLocalDisplayModeInventory(
    const slint::Window& window, SDL_DisplayID fallback_display) {
  LocalDisplayModeInventory inv{};
  const float scale =
      (std::isfinite(window.scale_factor()) && window.scale_factor() > 0.5f)
          ? window.scale_factor()
          : 1.0f;
  inv.display_scale = scale;
  inv.is_hidpi = scale > 1.01f;

  HMONITOR monitor = nullptr;
  if (const HWND hwnd = window.win32_hwnd(); hwnd != nullptr) {
    monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  }
  if (monitor == nullptr) {
    const POINT origin{0, 0};
    monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
  }

  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (monitor != nullptr && GetMonitorInfoW(monitor, &mi) != FALSE &&
      mi.szDevice[0] != L'\0') {
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (EnumDisplaySettingsExW(mi.szDevice, ENUM_CURRENT_SETTINGS, &current,
                               0) != FALSE &&
        current.dmPelsWidth > 0 && current.dmPelsHeight > 0 &&
        current.dmPelsWidth <= 32768 && current.dmPelsHeight <= 32768) {
      inv.native_physical_width = static_cast<int>(current.dmPelsWidth);
      inv.native_physical_height = static_cast<int>(current.dmPelsHeight);
      inv.current_logical_width = static_cast<int>(
          std::lround(static_cast<double>(current.dmPelsWidth) /
                      static_cast<double>(scale)));
      inv.current_logical_height = static_cast<int>(
          std::lround(static_cast<double>(current.dmPelsHeight) /
                      static_cast<double>(scale)));
      const bool current_portrait = current.dmPelsHeight > current.dmPelsWidth;
      const DWORD target_bpp =
          current.dmBitsPerPel > 0 ? current.dmBitsPerPel : 32;

      for (DWORD idx = 0; idx < 16384; ++idx) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsExW(mi.szDevice, idx, &dm, 0) == FALSE) break;
        if (dm.dmBitsPerPel != target_bpp ||
            (dm.dmDisplayFlags & DM_INTERLACED) != 0 ||
            dm.dmPelsWidth == 0 || dm.dmPelsHeight == 0 ||
            dm.dmPelsWidth > 32768 || dm.dmPelsHeight > 32768) {
          continue;
        }
        const bool mode_portrait = dm.dmPelsHeight > dm.dmPelsWidth;
        if (mode_portrait != current_portrait) continue;

        LocalDisplayModeCandidate cand{};
        cand.width = static_cast<int>(dm.dmPelsWidth);
        cand.height = static_cast<int>(dm.dmPelsHeight);
        cand.is_native_physical =
            (cand.width == inv.native_physical_width &&
             cand.height == inv.native_physical_height);
        inv.supported_modes.push_back(cand);
      }
    }
  }

  if (inv.native_physical_width <= 0 || inv.native_physical_height <= 0 ||
      inv.supported_modes.empty()) {
    PopulateInventoryFromSdlFallback(fallback_display, scale, &inv);
  }
  return inv;
}

#elif (defined(__linux__) && !defined(__OHOS__))
inline void SupplementInventoryFromXrandr(const slint::Window& window,
                                          LocalDisplayModeInventory* inv) {
  if (inv == nullptr || window.wayland_surface() != nullptr) return;
  const char* driver = SDL_GetCurrentVideoDriver();
  if (driver != nullptr && SDL_strcmp(driver, "wayland") == 0) return;

  Display* xdisplay = XOpenDisplay(nullptr);
  if (xdisplay == nullptr) return;

  int opcode = 0;
  int event_base = 0;
  int error_base = 0;
  int major = 1;
  int minor = 3;
  if (!XQueryExtension(xdisplay, "XWAYLAND", &opcode, &event_base, &error_base) &&
      XRRQueryVersion(xdisplay, &major, &minor) &&
      (major > 1 || (major == 1 && minor >= 3))) {
    const Window root = DefaultRootWindow(xdisplay);
    XRRScreenResources* res = XRRGetScreenResourcesCurrent(xdisplay, root);
    if (res != nullptr) {
      const RROutput primary_output = XRRGetOutputPrimary(xdisplay, root);
      RROutput target_output = None;
      Rotation target_rotation = RR_Rotate_0;

      for (int i = 0; i < res->noutput; ++i) {
        const RROutput out_id = res->outputs[i];
        XRROutputInfo* out_info = XRRGetOutputInfo(xdisplay, res, out_id);
        if (out_info == nullptr) continue;
        if (out_info->connection == RR_Connected && out_info->crtc != None) {
          XRRCrtcInfo* crtc = XRRGetCrtcInfo(xdisplay, res, out_info->crtc);
          if (crtc != nullptr) {
            const bool matches_current =
                inv->native_physical_width > 0 &&
                inv->native_physical_height > 0 &&
                static_cast<int>(crtc->width) == inv->native_physical_width &&
                static_cast<int>(crtc->height) == inv->native_physical_height;
            if (matches_current || out_id == primary_output ||
                target_output == None) {
              target_output = out_id;
              target_rotation = crtc->rotation;
              if (matches_current) {
                XRRFreeCrtcInfo(crtc);
                XRRFreeOutputInfo(out_info);
                break;
              }
            }
            XRRFreeCrtcInfo(crtc);
          }
        }
        XRRFreeOutputInfo(out_info);
      }

      if (target_output != None) {
        XRROutputInfo* out_info = XRRGetOutputInfo(xdisplay, res, target_output);
        if (out_info != nullptr) {
          const bool rotated_90 =
              (target_rotation & (RR_Rotate_90 | RR_Rotate_270)) != 0;
          for (int m = 0; m < out_info->nmode; ++m) {
            const RRMode mode_id = out_info->modes[m];
            for (int r = 0; r < res->nmode; ++r) {
              const XRRModeInfo& info = res->modes[r];
              if (info.id != mode_id) continue;
              if ((info.modeFlags & (RR_Interlace | RR_DoubleScan)) != 0) break;
              const int mw =
                  rotated_90 ? static_cast<int>(info.height)
                             : static_cast<int>(info.width);
              const int mh =
                  rotated_90 ? static_cast<int>(info.width)
                             : static_cast<int>(info.height);
              if (mw > 0 && mh > 0 && mw <= 32768 && mh <= 32768) {
                LocalDisplayModeCandidate cand{};
                cand.width = mw;
                cand.height = mh;
                inv->supported_modes.push_back(cand);
              }
              break;
            }
          }
          XRRFreeOutputInfo(out_info);
        }
      }
      XRRFreeScreenResources(res);
    }
  }
  XCloseDisplay(xdisplay);
}

inline LocalDisplayModeInventory QueryLocalDisplayModeInventory(
    const slint::Window& window, SDL_DisplayID fallback_display) {
  LocalDisplayModeInventory inv{};
  const float scale =
      (std::isfinite(window.scale_factor()) && window.scale_factor() > 0.5f)
          ? window.scale_factor()
          : 1.0f;
  inv.display_scale = scale;
  inv.is_hidpi = scale > 1.01f;

  PopulateInventoryFromSdlFallback(fallback_display, scale, &inv);
  if (inv.supported_modes.size() <= 1) {
    SupplementInventoryFromXrandr(window, &inv);
  }
  return inv;
}

#else
inline LocalDisplayModeInventory QueryLocalDisplayModeInventory(
    const slint::Window& window, SDL_DisplayID fallback_display) {
  LocalDisplayModeInventory inv{};
  PopulateInventoryFromSdlFallback(fallback_display, window.scale_factor(),
                                   &inv);
  return inv;
}
#endif

#endif  // CROSSDESK_LOCAL_DISPLAY_MODES_PLATFORM

}  // namespace crossdesk

#endif  // _LOCAL_DISPLAY_MODES_H_
