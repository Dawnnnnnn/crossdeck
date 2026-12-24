/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PRIVACY_STATE_POLICY_H_
#define _PRIVACY_STATE_POLICY_H_

#include <chrono>
#include <cstdint>

namespace crossdesk {

// Mirrors the physical display output state of macOS privacy screen across
// zero-topology hardware blackout and legacy virtual-display isolation.
enum class MacPrivacyOutputState : uint8_t {
  inactive = 0,
  transitioning = 1,
  hardware_blackout = 2,
  isolated = 3,
};

struct MacAutoMatchPrivacyEnv {
  bool privacy_active = false;
  bool privacy_transitioning = false;
  bool block_for_virtual_isolation = false;
};

struct MacDisplayOffCapabilityProbe {
  bool os_supported = false;
  bool screen_recording_granted = false;
  bool accessibility_granted = false;
  bool has_online_physical_display = false;
  bool has_hardware_blackout_api = false;
  bool has_virtual_display_spi = false;
  bool cursor_api_supported = false;
};

struct MacDisplayOffCapabilityResult {
  bool supported = false;
  bool prefer_hardware_blackout = false;
  const char* reason = "";
};

// Returns true when macOS privacy screen currently protects or blacks out
// physical displays (used by disconnect-lock and extended-display exclusion).
inline bool ComputeMacPrivacyDisplaysOff(bool physical_displays_off,
                                         bool overlay_active,
                                         bool privacy_engaged,
                                         bool preparing_display_off,
                                         MacPrivacyOutputState output_state) {
  if (physical_displays_off) return true;
  if (output_state == MacPrivacyOutputState::hardware_blackout ||
      output_state == MacPrivacyOutputState::isolated) {
    return true;
  }
  if (preparing_display_off && output_state != MacPrivacyOutputState::inactive) {
    return true;
  }
  // Even cover/black overlays keep the local desktop hidden; prevent
  // disconnect-lock from flashing the unlocked desktop when active.
  return privacy_engaged && overlay_active;
}

// Evaluates privacy state for macOS auto-match resolution mutual exclusion.
inline MacAutoMatchPrivacyEnv ComputeMacAutoMatchPrivacyEnv(
    bool state_starting_or_stopping, bool overlay_active,
    bool physical_displays_off, bool privacy_engaged,
    bool preparing_display_off, MacPrivacyOutputState output_state) {
  MacAutoMatchPrivacyEnv env{};
  env.privacy_transitioning =
      state_starting_or_stopping ||
      output_state == MacPrivacyOutputState::transitioning ||
      preparing_display_off;
  env.privacy_active =
      env.privacy_transitioning || privacy_engaged || overlay_active ||
      physical_displays_off || output_state != MacPrivacyOutputState::inactive;
  env.block_for_virtual_isolation =
      output_state == MacPrivacyOutputState::isolated;
  return env;
}

// Validates permissions and backend APIs for macOS display_off mode.
// Prefers zero-topology hardware blackout whenever a physical display is
// online, and validates private display SPIs for headless/virtual fallback.
inline MacDisplayOffCapabilityResult EvaluateMacDisplayOffCapabilities(
    const MacDisplayOffCapabilityProbe& probe) {
  if (!probe.os_supported) {
    return {false, false, "Turning off physical displays requires macOS 14 or newer"};
  }
  if (!probe.screen_recording_granted) {
    return {false, false, "Grant Screen Recording permission to use privacy screen"};
  }
  if (!probe.accessibility_granted) {
    return {false, false,
            "Grant Accessibility permission to protect local input and enable local recovery"};
  }
  if (probe.has_online_physical_display && probe.has_hardware_blackout_api) {
    return {true, true, "macOS hardware display blackout available"};
  }
  if (probe.has_virtual_display_spi) {
    return {true, false, "macOS virtual display isolation available"};
  }
  return {false, false,
          "macOS physical display blackout and virtual display APIs are unavailable"};
}

// Tracks CGEventTap timeout/disable events so transient WindowServer or
// lock-screen pauses do not immediately fail-open privacy protection.
struct MacEventTapHealthTracker {
  static constexpr auto kTapDisableGrace = std::chrono::milliseconds(1500);
  static constexpr unsigned kMaxConsecutiveTapFailures = 3;

  std::chrono::steady_clock::time_point disabled_since{};
  unsigned consecutive_failures = 0;

  void Reset() {
    disabled_since = {};
    consecutive_failures = 0;
  }

  // Returns true only when the tap cannot be re-enabled past the grace window
  // on an active unlocked console (or accessibility permission was revoked).
  bool Observe(bool accessibility_trusted, bool tap_enabled_after_reenable,
               bool session_locked,
               std::chrono::steady_clock::time_point now) {
    if (!accessibility_trusted) return true;
    if (tap_enabled_after_reenable) {
      Reset();
      return false;
    }
    // macOS temporarily suspends event taps while the lock screen / secure
    // input owns the console. Do not fail-open privacy while locked.
    if (session_locked) {
      disabled_since = {};
      return false;
    }
    ++consecutive_failures;
    if (disabled_since == std::chrono::steady_clock::time_point{}) {
      disabled_since = now;
      return false;
    }
    return consecutive_failures >= kMaxConsecutiveTapFailures &&
           (now - disabled_since) >= kTapDisableGrace;
  }
};

}  // namespace crossdesk

#endif  // _PRIVACY_STATE_POLICY_H_
