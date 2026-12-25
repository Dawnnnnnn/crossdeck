/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef CROSSDESK_MACOS_METAL_DISPLAY_LINK_POLICY_H_
#define CROSSDESK_MACOS_METAL_DISPLAY_LINK_POLICY_H_

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace crossdesk {

// Pure C++ frame-pacing policies for macOS 14+ CAMetalDisplayLink so ProMotion
// refresh-rate ranges, idle-pause transitions, and runtime fallback logic can
// be unit-tested across platforms.

struct MetalDisplayLinkFrameRateRange {
  float minimum = 30.0f;
  float maximum = 60.0f;
  float preferred = 60.0f;
};

inline constexpr double kMetalDisplayLinkIdlePauseGraceSeconds = 0.25;
inline constexpr float kMetalDisplayLinkPreferredFrameLatency = 1.0f;

// Computes a CAFrameRateRange aligned with the target display's peak refresh
// rate (e.g. 120Hz ProMotion MacBook Pro or 144Hz/240Hz external monitor).
// Keeps minimum >= 60Hz on high-refresh ProMotion panels while streaming active
// video so macOS does not dip down to 24Hz between bursty remote frames.
inline MetalDisplayLinkFrameRateRange ComputeMetalDisplayLinkFrameRateRange(
    float display_max_hz, bool direct_scanout = false) {
  if (!std::isfinite(display_max_hz) || display_max_hz < 24.0f) {
    display_max_hz = 60.0f;
  }
  const float clamped_max = std::clamp(display_max_hz, 24.0f, 240.0f);
  MetalDisplayLinkFrameRateRange range{};
  range.maximum = clamped_max;
  range.preferred = clamped_max;
  if (clamped_max >= 90.0f) {
    range.minimum = direct_scanout ? clamped_max : 60.0f;
  } else if (clamped_max >= 48.0f) {
    range.minimum = direct_scanout ? clamped_max : 30.0f;
  } else {
    range.minimum = clamped_max;
  }
  if (range.minimum > range.maximum) {
    range.minimum = range.maximum;
  }
  return range;
}

// Evaluates whether CAMetalDisplayLink should be enabled at runtime based on
// OS version, dynamic NSClassFromString(@"CAMetalDisplayLink") lookup, and an
// optional environment kill-switch.
inline bool ShouldUseMetalDisplayLink(bool os_supports_macos_14,
                                      bool class_available,
                                      bool env_disabled) {
  return os_supports_macos_14 && class_available && !env_disabled;
}

// Returns true once no frame/redraw work has occurred for the idle grace
// window, allowing CAMetalDisplayLink to pause and ProMotion to ramp down.
inline bool ShouldPauseMetalDisplayLinkForIdle(
    bool has_pending_work, double seconds_since_last_work,
    double idle_grace_seconds = kMetalDisplayLinkIdlePauseGraceSeconds) {
  if (has_pending_work) return false;
  if (!std::isfinite(seconds_since_last_work) ||
      seconds_since_last_work < 0.0) {
    return false;
  }
  return seconds_since_last_work >= idle_grace_seconds;
}

// Evaluates frame deadline headroom in milliseconds from CAMetalDisplayLink
// timestamps (target_timestamp - now_host_time). Negative values indicate a
// tight/missed deadline where immediate presentation is preferred.
inline double ComputeDisplayLinkDeadlineHeadroomMs(double target_timestamp,
                                                   double now_host_time) {
  if (!std::isfinite(target_timestamp) || !std::isfinite(now_host_time) ||
      target_timestamp <= 0.0) {
    return 0.0;
  }
  return (target_timestamp - now_host_time) * 1000.0;
}

}  // namespace crossdesk

#endif  // CROSSDESK_MACOS_METAL_DISPLAY_LINK_POLICY_H_
