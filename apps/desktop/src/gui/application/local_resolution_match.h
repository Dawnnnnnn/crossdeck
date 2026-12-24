/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _LOCAL_RESOLUTION_MATCH_H_
#define _LOCAL_RESOLUTION_MATCH_H_

#include <cmath>
#include <cstdint>

#include <display_resolution.h>

namespace crossdesk {

// Computes the target host resolution to match the controller's active monitor.
// On HiDPI displays (e.g. macOS Retina), uses physical pixels while total pixel
// count stays within the 4K zero-downscale budget (3840x2160 = 8,294,400 px,
// each edge <= 4096) so Retina panels such as 3456x2234 (7.72M) and 3024x1964
// (5.94M) get crisp 1:1 native detail; for 5K/6K displays (e.g. 5120x2880 at
// 2x), falls back to logical points (e.g. 2560x1440) for clean integer scaling.
inline DisplayResolution ComputeLocalMatchResolution(int mode_width,
                                                     int mode_height,
                                                     float pixel_density) noexcept {
  if (mode_width <= 0 || mode_height <= 0) return {};
  constexpr int kMaxDirectPhysicalEdge = 4096;
  constexpr int64_t kMaxDirectPhysicalPixels = 3840LL * 2160LL;
  if (std::isfinite(pixel_density) && pixel_density > 1.01f) {
    const int phys_w = static_cast<int>(std::lround(
        static_cast<double>(mode_width) * static_cast<double>(pixel_density)));
    const int phys_h = static_cast<int>(std::lround(
        static_cast<double>(mode_height) * static_cast<double>(pixel_density)));
    if (phys_w > 0 && phys_h > 0 && phys_w <= kMaxDirectPhysicalEdge &&
        phys_h <= kMaxDirectPhysicalEdge &&
        static_cast<int64_t>(phys_w) * static_cast<int64_t>(phys_h) <=
            kMaxDirectPhysicalPixels) {
      return {phys_w, phys_h};
    }
  }
  return {mode_width, mode_height};
}

}  // namespace crossdesk

#endif
