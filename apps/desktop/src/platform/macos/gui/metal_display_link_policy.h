/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef CROSSDESK_MACOS_METAL_DISPLAY_LINK_POLICY_H_
#define CROSSDESK_MACOS_METAL_DISPLAY_LINK_POLICY_H_

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace crossdesk {

// Pure C++ frame-pacing policies for macOS 14+ CAMetalDisplayLink so ProMotion
// refresh-rate ranges, idle-pause transitions, and runtime opt-in/fallback
// logic can be unit-tested across platforms.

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

namespace detail {

inline bool EqualsAsciiIgnoreCase(std::string_view value,
                                  std::string_view literal) noexcept {
  if (value.size() != literal.size()) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(value[i]);
    const unsigned char b = static_cast<unsigned char>(literal[i]);
    if (std::tolower(a) != std::tolower(b)) return false;
  }
  return true;
}

inline std::string_view TrimAsciiWhitespace(const char* raw) noexcept {
  if (raw == nullptr || raw[0] == '\0') return {};
  std::string_view view(raw);
  while (!view.empty() &&
         std::isspace(static_cast<unsigned char>(view.front()))) {
    view.remove_prefix(1);
  }
  while (!view.empty() &&
         std::isspace(static_cast<unsigned char>(view.back()))) {
    view.remove_suffix(1);
  }
  return view;
}

}  // namespace detail

// Parses CROSSDESK_MACOS_METAL_DISPLAY_LINK diagnostic opt-in values
// ("1", "true", "on", "yes", case-insensitive). Unset/empty/other values
// return false so Metal defaults to immediate event-driven dispatch.
inline bool IsMetalDisplayLinkEnvEnabled(const char* env_value) noexcept {
  const std::string_view val = detail::TrimAsciiWhitespace(env_value);
  if (val.empty()) return false;
  return detail::EqualsAsciiIgnoreCase(val, "1") ||
         detail::EqualsAsciiIgnoreCase(val, "true") ||
         detail::EqualsAsciiIgnoreCase(val, "on") ||
         detail::EqualsAsciiIgnoreCase(val, "yes");
}

// Preserves explicit disable recognition ("0", "false", "off", "no") for
// diagnostic scripts and callers that pass an explicit kill-switch value.
inline bool IsMetalDisplayLinkEnvDisabled(const char* env_value) noexcept {
  const std::string_view val = detail::TrimAsciiWhitespace(env_value);
  if (val.empty()) return false;
  return detail::EqualsAsciiIgnoreCase(val, "0") ||
         detail::EqualsAsciiIgnoreCase(val, "false") ||
         detail::EqualsAsciiIgnoreCase(val, "off") ||
         detail::EqualsAsciiIgnoreCase(val, "no");
}

// Evaluates whether CAMetalDisplayLink should be enabled at runtime based on
// OS version, dynamic NSClassFromString(@"CAMetalDisplayLink") lookup, and
// explicit diagnostic opt-in/disable overrides.
// Defaults to false so frames dispatch immediately on arrival via render_queue
// with displaySyncEnabled=NO (~4.8-5.6 ms recv-to-present instead of 35-46 ms
// VSync queuing under CAMetalDisplayLink).
inline bool ShouldUseMetalDisplayLink(bool os_supports_macos_14,
                                      bool class_available,
                                      bool env_disabled = false,
                                      bool env_enabled = false) noexcept {
  return os_supports_macos_14 && class_available && env_enabled &&
         !env_disabled;
}

inline bool ShouldUseMetalDisplayLinkForEnv(bool os_supports_macos_14,
                                            bool class_available,
                                            const char* env_value) noexcept {
  return ShouldUseMetalDisplayLink(os_supports_macos_14, class_available,
                                   IsMetalDisplayLinkEnvDisabled(env_value),
                                   IsMetalDisplayLinkEnvEnabled(env_value));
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
