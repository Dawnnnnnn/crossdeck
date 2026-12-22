/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _LOCAL_RESOLUTION_MATCH_H_
#define _LOCAL_RESOLUTION_MATCH_H_

#include <cmath>

#include <display_resolution.h>

namespace crossdesk {

// Computes the target host resolution to match the controller's active monitor.
// On HiDPI displays (e.g. macOS Retina), uses physical pixels up to 4K
// (3840x2160) so 2K/4K/Retina laptop panels get crisp 1:1 native detail; for
// 5K/6K displays whose backing store exceeds 4K (e.g. 5120x2880 at 2x), falls
// back to logical points (e.g. 2560x1440) for clean integer scaling.
inline DisplayResolution ComputeLocalMatchResolution(int mode_width,
                                                     int mode_height,
                                                     float pixel_density) noexcept {
  if (mode_width <= 0 || mode_height <= 0) return {};
  constexpr int kMaxDirectPhysicalWidth = 3840;
  constexpr int kMaxDirectPhysicalHeight = 2160;
  if (std::isfinite(pixel_density) && pixel_density > 1.01f) {
    const int phys_w = static_cast<int>(std::lround(mode_width * pixel_density));
    const int phys_h = static_cast<int>(std::lround(mode_height * pixel_density));
    if (phys_w > 0 && phys_h > 0 && phys_w <= kMaxDirectPhysicalWidth &&
        phys_h <= kMaxDirectPhysicalHeight) {
      return {phys_w, phys_h};
    }
  }
  return {mode_width, mode_height};
}

}  // namespace crossdesk

#endif
