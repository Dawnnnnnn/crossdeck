/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef CROSSDESK_MACOS_VIRTUAL_DISPLAY_MODE_POLICY_H_
#define CROSSDESK_MACOS_VIRTUAL_DISPLAY_MODE_POLICY_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace crossdesk {

// Pure C++ mode-table, aspect-ratio, HiDPI backing, and refresh-rate policies
// for macOS CGVirtualDisplay so they can be exhaustively unit-tested on any OS.

inline constexpr std::array<int, 5> kMacVirtualDisplayRefreshRates = {
    30, 60, 90, 120, 144};
inline constexpr std::array<int, 4> kMacVirtualDisplayStandardRefreshRates = {
    30, 60, 90, 120};
inline constexpr uint32_t kMacVirtualDisplayMinWidth = 640u;
inline constexpr uint32_t kMacVirtualDisplayMaxWidth = 6144u;
inline constexpr uint32_t kMacVirtualDisplayMinHeight = 480u;
inline constexpr uint32_t kMacVirtualDisplayMaxHeight = 3456u;
inline constexpr uint32_t kMacVirtualDisplayDefaultMaxPixelsWide = 5120u;
inline constexpr uint32_t kMacVirtualDisplayDefaultMaxPixelsHigh = 3200u;

struct MacVirtualDisplayModeSpec {
  uint32_t width = 0;
  uint32_t height = 0;
  int refresh_hz = 60;

  bool operator==(const MacVirtualDisplayModeSpec& other) const {
    return width == other.width && height == other.height &&
           refresh_hz == other.refresh_hz;
  }
};

struct MacVirtualDisplayConfig {
  uint32_t preferred_width = 1920u;
  uint32_t preferred_height = 1080u;
  int preferred_refresh_hz = 60;
  bool hidpi = true;
  std::vector<std::pair<uint32_t, uint32_t>> custom_resolutions;
};

struct MacVirtualDisplayBounds {
  uint32_t max_pixels_wide = kMacVirtualDisplayDefaultMaxPixelsWide;
  uint32_t max_pixels_high = kMacVirtualDisplayDefaultMaxPixelsHigh;
  double width_mm = 509.0;
  double height_mm = 286.0;
};

// Maps any requested capture frame rate to the nearest supported virtual
// display tier in {30, 60, 90, 120, 144} Hz (resolving VDISP-14 where 30/90Hz
// were previously clamped away).
inline int SelectMacVirtualDisplayRefreshHz(int requested_fps) {
  if (requested_fps <= 0) return 60;
  if (requested_fps <= 30) return 30;
  if (requested_fps <= 60) return 60;
  if (requested_fps <= 90) return 90;
  if (requested_fps <= 120) return 120;
  return 144;
}

// Clamps and even-aligns an arbitrary client resolution (16:9, 16:10, 4:3,
// 21:9, 32:9, 20:9, portrait tablet/phone, etc.) into safe virtual display
// limits. Returns {0, 0} when either input dimension is zero.
inline std::pair<uint32_t, uint32_t> SanitizeMacVirtualDisplaySize(
    uint32_t width, uint32_t height) {
  if (width == 0 || height == 0) return {0u, 0u};
  const uint32_t w =
      std::clamp(width, kMacVirtualDisplayMinWidth, kMacVirtualDisplayMaxWidth) &
      ~1u;
  const uint32_t h =
      std::clamp(height, kMacVirtualDisplayMinHeight,
                 kMacVirtualDisplayMaxHeight) &
      ~1u;
  return {w, h};
}

// Curated multi-aspect resolution baseline spanning 16:9, 16:10 (MacBook),
// 4:3 (tablet), 21:9 & 32:9 (ultrawide), and 20:9 (smartphone), plus common
// HiDPI 2x logical/backing pairs.
inline const std::vector<std::pair<uint32_t, uint32_t>>&
MacVirtualDisplayBaselineResolutions() {
  static const std::vector<std::pair<uint32_t, uint32_t>> kBaseline = {
      // 16:9 standard desktop / 4K / QHD / HD
      {1920u, 1080u},
      {3840u, 2160u},
      {2560u, 1440u},
      {1600u, 900u},
      {1280u, 720u},
      // 16:10 MacBook / Retina / workstation
      {2560u, 1600u},
      {2880u, 1800u},
      {1920u, 1200u},
      {1680u, 1050u},
      {1440u, 900u},
      {1280u, 800u},
      // 4:3 tablets / iPad
      {2048u, 1536u},
      {1600u, 1200u},
      {1400u, 1050u},
      {1024u, 768u},
      // 21:9 ultrawide (including 2x HiDPI logical pair 1720x720)
      {3440u, 1440u},
      {2560u, 1080u},
      {1720u, 720u},
      // 32:9 super-ultrawide
      {5120u, 1440u},
      {3840u, 1080u},
      // 20:9 mobile / smartphone (including 2x HiDPI logical pair 1200x540)
      {2400u, 1080u},
      {1600u, 720u},
      {1200u, 540u},
  };
  return kBaseline;
}

// Builds a deduplicated, ordered mode list for CGVirtualDisplaySettings.
// The preferred resolution & refresh rate is always emitted first so macOS
// WindowServer selects it immediately on initial attachment.
inline std::vector<MacVirtualDisplayModeSpec> BuildMacVirtualDisplayModes(
    const MacVirtualDisplayConfig& config,
    const std::vector<int>& refresh_rates = {30, 60, 90, 120, 144}) {
  std::vector<int> ordered_rates;
  const int preferred_hz =
      SelectMacVirtualDisplayRefreshHz(config.preferred_refresh_hz);
  if (std::find(refresh_rates.begin(), refresh_rates.end(), preferred_hz) !=
      refresh_rates.end()) {
    ordered_rates.push_back(preferred_hz);
  }
  for (int hz : refresh_rates) {
    if (hz > 0 &&
        std::find(ordered_rates.begin(), ordered_rates.end(), hz) ==
            ordered_rates.end()) {
      ordered_rates.push_back(hz);
    }
  }
  if (ordered_rates.empty()) {
    ordered_rates.push_back(60);
  }

  std::vector<MacVirtualDisplayModeSpec> modes;
  std::set<std::tuple<uint32_t, uint32_t, int>> seen;
  const auto append_resolution = [&](uint32_t raw_w, uint32_t raw_h,
                                     bool include_2x_backing) {
    const auto [w, h] = SanitizeMacVirtualDisplaySize(raw_w, raw_h);
    if (w == 0 || h == 0) return;
    for (int hz : ordered_rates) {
      const auto key = std::make_tuple(w, h, hz);
      if (seen.insert(key).second) {
        modes.push_back({w, h, hz});
      }
    }
    if (include_2x_backing) {
      const uint32_t w2 = w * 2u;
      const uint32_t h2 = h * 2u;
      if (w2 <= kMacVirtualDisplayMaxWidth &&
          h2 <= kMacVirtualDisplayMaxHeight) {
        for (int hz : ordered_rates) {
          const auto key2 = std::make_tuple(w2, h2, hz);
          if (seen.insert(key2).second) {
            modes.push_back({w2, h2, hz});
          }
        }
      }
    }
  };

  // 1. Preferred mode first (with 2x physical backing when HiDPI is enabled).
  const auto [pref_w, pref_h] =
      SanitizeMacVirtualDisplaySize(config.preferred_width,
                                    config.preferred_height);
  if (pref_w > 0 && pref_h > 0) {
    append_resolution(pref_w, pref_h, config.hidpi);
  } else {
    append_resolution(1920u, 1080u, config.hidpi);
  }

  // 2. Caller-requested custom aspect ratios / resolutions.
  for (const auto& [cw, ch] : config.custom_resolutions) {
    append_resolution(cw, ch, config.hidpi);
  }

  // 3. Curated baseline covering 16:9, 16:10, 4:3, 21:9, 32:9, and 20:9.
  for (const auto& [bw, bh] : MacVirtualDisplayBaselineResolutions()) {
    append_resolution(bw, bh, false);
  }
  return modes;
}

// Computes descriptor physical bounds (maxPixelsWide / maxPixelsHigh) and
// aspect-proportional physical size in millimeters so macOS WindowServer
// unlocks HiDPI 2x Retina backing and ultrawide modes without clamping.
inline MacVirtualDisplayBounds ComputeMacVirtualDisplayBounds(
    const std::vector<MacVirtualDisplayModeSpec>& modes, bool hidpi,
    uint32_t preferred_width = 1920u, uint32_t preferred_height = 1080u) {
  MacVirtualDisplayBounds bounds{};
  uint32_t max_w = kMacVirtualDisplayDefaultMaxPixelsWide;
  uint32_t max_h = kMacVirtualDisplayDefaultMaxPixelsHigh;
  for (const auto& m : modes) {
    max_w = std::max(max_w, m.width);
    max_h = std::max(max_h, m.height);
    if (hidpi) {
      if (m.width * 2u <= kMacVirtualDisplayMaxWidth &&
          m.height * 2u <= kMacVirtualDisplayMaxHeight) {
        max_w = std::max(max_w, m.width * 2u);
        max_h = std::max(max_h, m.height * 2u);
      }
    }
  }
  bounds.max_pixels_wide = std::min(max_w, kMacVirtualDisplayMaxWidth);
  bounds.max_pixels_high = std::min(max_h, kMacVirtualDisplayMaxHeight);

  const auto [pw, ph] =
      SanitizeMacVirtualDisplaySize(preferred_width, preferred_height);
  if (pw > 0 && ph > 0) {
    // Anchor on ~23-inch equivalent physical height (286 mm) for landscape or
    // equivalent width for portrait so macOS DPI heuristics match Retina/1x.
    const double aspect = static_cast<double>(pw) / static_cast<double>(ph);
    if (aspect >= 1.0) {
      bounds.height_mm = 286.0;
      bounds.width_mm = std::clamp(std::round(286.0 * aspect), 220.0, 1200.0);
    } else {
      bounds.width_mm = 286.0;
      bounds.height_mm = std::clamp(std::round(286.0 / aspect), 220.0, 900.0);
    }
  }
  return bounds;
}

}  // namespace crossdesk

#endif  // CROSSDESK_MACOS_VIRTUAL_DISPLAY_MODE_POLICY_H_
