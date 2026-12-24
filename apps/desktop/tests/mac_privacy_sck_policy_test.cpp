/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>

#define CROSSDESK_AUTO_MATCH_POLICY_ONLY 1
#include "gui/runtime/display_resolution_state.h"
#include "platform/macos/privacy/privacy_guard_protocol.h"
#include "platform/macos/privacy/privacy_state_policy.h"
#include "platform/macos/screen_capturer/sck_capture_policy.h"

namespace {

int g_failures = 0;

void Expect(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++g_failures;
  }
}

#define EXPECT_TRUE(x) Expect(static_cast<bool>(x), #x, __LINE__)
#define EXPECT_FALSE(x) Expect(!static_cast<bool>(x), "!(" #x ")", __LINE__)
#define EXPECT_EQ(a, b) Expect((a) == (b), #a " == " #b, __LINE__)

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using namespace crossdesk;

void TestSckStreamRebuildPolicy() {
  // No existing stream always requires creation.
  EXPECT_TRUE(ShouldRebuildSckStream(false, 0, 100, 0, 0));

  // Same display ID: allow in-place reuse (e.g. privacy cover filter update).
  EXPECT_FALSE(ShouldRebuildSckStream(true, 100, 100, 0, 0));

  // Virtual display -> physical display (privacy exit) MUST rebuild SCStream.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 999, 100, 0, 0));
  // Physical display -> virtual display (privacy enter) MUST rebuild SCStream.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 100, 999, 0, 0));
  // Primary monitor -> secondary monitor switch MUST rebuild SCStream.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 100, 200, 0, 0));
  // Unknown applied display ID MUST rebuild SCStream.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 0, 100, 0, 0));

  // Display <-> single-window mode switches MUST rebuild SCStream.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 100, 0, 0, 42));
  EXPECT_TRUE(ShouldRebuildSckStream(true, 0, 100, 42, 0));
  // Window A -> Window B MUST rebuild SCStream; same window can reuse.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 0, 0, 42, 43));
  EXPECT_FALSE(ShouldRebuildSckStream(true, 0, 0, 42, 42));

  // Queue depth raised to prevent IOSurface pool starvation.
  EXPECT_TRUE(kSckStreamQueueDepth >= 6);
}

void TestSckHealthDistinguishesRealFramesFromIdleDelivery() {
  const auto t0 = Clock::now();

  // Case 1: Stream started/reconfigured, idle_image_ is non-empty and
  // last_delivery was refreshed 500ms ago, yet NO real SCFrameStatusComplete
  // arrived after reconfigure -> MUST trigger recovery at 2.8s!
  SckCaptureHealthInput stalled{};
  stalled.stream_running = true;
  stalled.received_real_frame = true;
  stalled.has_idle_image = true;
  stalled.filter_revision_matches = true;
  stalled.capture_attempt_started = t0;
  stalled.last_reconfigure_time = t0 + 1000ms;
  stalled.last_real_frame_time = t0 + 500ms;  // Older than last_reconfigure_time!
  stalled.last_delivery = t0 + 3500ms;        // Synthetic idle keepalive was fresh!
  stalled.now = t0 + 3700ms;                  // 2.7s since reconfigure -> wait
  EXPECT_EQ(EvaluateSckCaptureHealth(stalled), SckCaptureHealthAction::kNone);

  stalled.now = t0 + 3800ms;                  // 2.8s since reconfigure -> RECOVER!
  EXPECT_EQ(EvaluateSckCaptureHealth(stalled),
            SckCaptureHealthAction::kRecoverNoRealFrame);

  // Case 2: Newly built stream delivered 0 real frames -> RECOVER at 2.8s.
  SckCaptureHealthInput no_first_frame{};
  no_first_frame.stream_running = true;
  no_first_frame.received_real_frame = false;
  no_first_frame.has_idle_image = true;  // Even if stale idle image existed.
  no_first_frame.capture_attempt_started = t0;
  no_first_frame.last_reconfigure_time = t0;
  no_first_frame.last_delivery = t0 + 2500ms;
  no_first_frame.now = t0 + 2800ms;
  EXPECT_EQ(EvaluateSckCaptureHealth(no_first_frame),
            SckCaptureHealthAction::kRecoverNoRealFrame);

  // Case 3: Healthy stream received real frame AFTER reconfigure, now desktop
  // is genuinely static -> delivers idle keepalive every 1s WITHOUT recovering.
  SckCaptureHealthInput healthy_idle{};
  healthy_idle.stream_running = true;
  healthy_idle.received_real_frame = true;
  healthy_idle.has_idle_image = true;
  healthy_idle.filter_revision_matches = true;
  healthy_idle.capture_attempt_started = t0;
  healthy_idle.last_reconfigure_time = t0;
  healthy_idle.last_real_frame_time = t0 + 50ms;
  healthy_idle.last_delivery = t0 + 50ms;
  healthy_idle.now = t0 + 500ms;
  EXPECT_EQ(EvaluateSckCaptureHealth(healthy_idle),
            SckCaptureHealthAction::kNone);

  healthy_idle.now = t0 + 1100ms;
  EXPECT_EQ(EvaluateSckCaptureHealth(healthy_idle),
            SckCaptureHealthAction::kDeliverIdleImage);

  healthy_idle.last_delivery = t0 + 1100ms;
  healthy_idle.now = t0 + 5000ms;
  EXPECT_EQ(EvaluateSckCaptureHealth(healthy_idle),
            SckCaptureHealthAction::kDeliverIdleImage);

  // Case 4: Suspended stream recovers at 2.8s.
  SckCaptureHealthInput suspended = healthy_idle;
  suspended.suspended_since = t0 + 2000ms;
  suspended.now = t0 + 4800ms;
  EXPECT_EQ(EvaluateSckCaptureHealth(suspended),
            SckCaptureHealthAction::kRecoverSuspended);

  // Case 5: Recovery backoff retry fires once deadline passes.
  SckCaptureHealthInput backing_off{};
  backing_off.recovery_pending = true;
  backing_off.next_recovery = t0 + 1000ms;
  backing_off.now = t0 + 999ms;
  EXPECT_EQ(EvaluateSckCaptureHealth(backing_off),
            SckCaptureHealthAction::kNone);
  backing_off.now = t0 + 1000ms;
  EXPECT_EQ(EvaluateSckCaptureHealth(backing_off),
            SckCaptureHealthAction::kRetryRecovery);

  // Case 6: Minimized target window does not falsely trigger stall recovery.
  SckCaptureHealthInput minimized = no_first_frame;
  minimized.window_minimized = true;
  EXPECT_EQ(EvaluateSckCaptureHealth(minimized), SckCaptureHealthAction::kNone);
}

void TestPrivacyCoversNotificationAndWakingDisplays() {
  // Exiting virtual display_off while recovery_pending_ + awaiting_recovery_filter_
  // MUST interrupt backoff, clear stale awaiting_recovery_filter_, stop retiring
  // virtual stream, and start wake grace for external monitors.
  const auto exit_virtual = EvaluatePrivacyCoversChanged(
      /*capture_requested=*/true,
      /*recovery_pending=*/true,
      /*awaiting_recovery_filter=*/true,
      /*capturing_privacy_display=*/true,
      /*has_active_covers_or_cursor=*/false,
      /*display_off_target=*/0,
      /*applied_stream_is_privacy_virtual=*/true);
  EXPECT_TRUE(exit_virtual.interrupt_recovery_backoff);
  EXPECT_TRUE(exit_virtual.clear_awaiting_recovery_filter);
  EXPECT_TRUE(exit_virtual.stop_retiring_virtual_stream);
  EXPECT_TRUE(exit_virtual.enter_privacy_exit_grace);

  // While covers are STILL active, awaiting_recovery_filter_ MUST NOT be cleared.
  const auto covers_active = EvaluatePrivacyCoversChanged(
      true, true, true, false, true, 0, false);
  EXPECT_TRUE(covers_active.interrupt_recovery_backoff);
  EXPECT_FALSE(covers_active.clear_awaiting_recovery_filter);
  EXPECT_FALSE(covers_active.stop_retiring_virtual_stream);

  // External secondary monitor stays protected during post-privacy wake grace,
  // then falls back once grace expires.
  const auto now = Clock::now();
  EXPECT_TRUE(ShouldWaitForWakingDisplay(true, true, now, {}));
  EXPECT_FALSE(ShouldWaitForWakingDisplay(false, true, now, now + 3s));
  EXPECT_TRUE(ShouldWaitForWakingDisplay(true, false, now, now + 3s));
  EXPECT_FALSE(ShouldWaitForWakingDisplay(true, false, now + 3s, now + 3s));
}

void TestMacPrivacyDisplaysOffAndAutoMatchExclusion() {
  // Inactive -> false everywhere.
  EXPECT_FALSE(ComputeMacPrivacyDisplaysOff(
      false, false, false, false, MacPrivacyOutputState::inactive));

  // Zero-topology hardware blackout active -> true.
  EXPECT_TRUE(ComputeMacPrivacyDisplaysOff(
      true, true, true, false, MacPrivacyOutputState::hardware_blackout));
  EXPECT_TRUE(ComputeMacPrivacyDisplaysOff(
      false, false, true, false, MacPrivacyOutputState::hardware_blackout));

  // Legacy virtual display isolated -> true.
  EXPECT_TRUE(ComputeMacPrivacyDisplaysOff(
      false, false, true, true, MacPrivacyOutputState::isolated));

  // Preparing display_off while transitioning -> true (prevents lock flash).
  EXPECT_TRUE(ComputeMacPrivacyDisplaysOff(
      false, false, true, true, MacPrivacyOutputState::transitioning));

  // Active cover/black overlay -> true (prevents lock flash).
  EXPECT_TRUE(ComputeMacPrivacyDisplaysOff(
      false, true, true, false, MacPrivacyOutputState::inactive));

  // Auto-match mutual exclusion: starting/stopping/transitioning sets
  // privacy_transitioning=true and defers resolution changes.
  const auto starting_env = ComputeMacAutoMatchPrivacyEnv(
      /*state_starting_or_stopping=*/true, false, false, true, true,
      MacPrivacyOutputState::transitioning);
  EXPECT_TRUE(starting_env.privacy_active);
  EXPECT_TRUE(starting_env.privacy_transitioning);
  EXPECT_FALSE(starting_env.block_for_virtual_isolation);

  const auto stopping_env = ComputeMacAutoMatchPrivacyEnv(
      /*state_starting_or_stopping=*/true, true, false, true, false,
      MacPrivacyOutputState::transitioning);
  EXPECT_TRUE(stopping_env.privacy_active);
  EXPECT_TRUE(stopping_env.privacy_transitioning);

  const auto hw_on_env = ComputeMacAutoMatchPrivacyEnv(
      /*state_starting_or_stopping=*/false, true, true, true, false,
      MacPrivacyOutputState::hardware_blackout);
  EXPECT_TRUE(hw_on_env.privacy_active);
  EXPECT_FALSE(hw_on_env.privacy_transitioning);
  EXPECT_FALSE(hw_on_env.block_for_virtual_isolation);

  const auto isolated_env = ComputeMacAutoMatchPrivacyEnv(
      /*state_starting_or_stopping=*/false, true, true, true, false,
      MacPrivacyOutputState::isolated);
  EXPECT_TRUE(isolated_env.privacy_active);
  EXPECT_FALSE(isolated_env.privacy_transitioning);
  EXPECT_TRUE(isolated_env.block_for_virtual_isolation);

  // Verify AutoMatchDeferredState wakes once macOS privacy finishes transitioning.
  AutoMatchDeferredState deferred;
  DeferredAutoMatchEntry entry{};
  entry.remote_id = "peer-1";
  entry.epoch = 7;
  entry.request_id = 1;
  entry.target_width = 2560;
  entry.target_height = 1600;
  EXPECT_TRUE(deferred.Defer(entry, "privacy_display_transitioning", 1000));

  AutoMatchHostEnvironment env_busy{};
  env_busy.privacy_active = starting_env.privacy_active;
  env_busy.privacy_transitioning = starting_env.privacy_transitioning;
  EXPECT_TRUE(deferred.TakeAllReady(7, env_busy, 1100).empty());

  AutoMatchHostEnvironment env_settled{};
  env_settled.privacy_active = hw_on_env.privacy_active;
  env_settled.privacy_transitioning = hw_on_env.privacy_transitioning;
  EXPECT_EQ(deferred.TakeAllReady(7, env_settled, 1200).size(), size_t{1});

  // Virtual display isolation blocks until privacy becomes completely inactive.
  EXPECT_TRUE(deferred.Defer(entry, "privacy_display_active", 2000));
  AutoMatchHostEnvironment env_isolated{};
  env_isolated.privacy_active = isolated_env.privacy_active;
  env_isolated.privacy_transitioning = isolated_env.privacy_transitioning;
  EXPECT_TRUE(deferred.TakeAllReady(7, env_isolated, 2100).empty());

  AutoMatchHostEnvironment env_off{};
  EXPECT_EQ(deferred.TakeAllReady(7, env_off, 2200).size(), size_t{1});
}

void TestCapabilitiesTapHealthAndGuardProtocol() {
  // Capability probe: physical display prefers zero-topology hardware blackout
  // even when private virtual display SPI is absent!
  MacDisplayOffCapabilityProbe probe{};
  probe.os_supported = true;
  probe.screen_recording_granted = true;
  probe.accessibility_granted = true;
  probe.has_online_physical_display = true;
  probe.has_hardware_blackout_api = true;
  probe.has_virtual_display_spi = false;
  auto res = EvaluateMacDisplayOffCapabilities(probe);
  EXPECT_TRUE(res.supported);
  EXPECT_TRUE(res.prefer_hardware_blackout);

  // Headless Mac (no online physical display) requires virtual display SPI.
  probe.has_online_physical_display = false;
  res = EvaluateMacDisplayOffCapabilities(probe);
  EXPECT_FALSE(res.supported);

  probe.has_virtual_display_spi = true;
  res = EvaluateMacDisplayOffCapabilities(probe);
  EXPECT_TRUE(res.supported);
  EXPECT_FALSE(res.prefer_hardware_blackout);

  // Missing Screen Recording / Accessibility / OS < 14 fails with clear reason.
  probe.accessibility_granted = false;
  EXPECT_FALSE(EvaluateMacDisplayOffCapabilities(probe).supported);
  probe.accessibility_granted = true;
  probe.screen_recording_granted = false;
  EXPECT_FALSE(EvaluateMacDisplayOffCapabilities(probe).supported);
  probe.screen_recording_granted = true;
  probe.os_supported = false;
  EXPECT_FALSE(EvaluateMacDisplayOffCapabilities(probe).supported);

  // Event tap resilience: transient timeout or lock screen does NOT fail-open.
  MacEventTapHealthTracker tracker{};
  const auto t0 = Clock::now();
  EXPECT_FALSE(tracker.Observe(true, false, false, t0));
  EXPECT_FALSE(tracker.Observe(true, false, false, t0 + 500ms));
  EXPECT_FALSE(tracker.Observe(true, true, false, t0 + 700ms));  // Re-enabled!
  EXPECT_FALSE(tracker.Observe(true, false, true, t0 + 3000ms));  // Locked!
  // Persistent failure while unlocked past grace fails cleanly.
  EXPECT_FALSE(tracker.Observe(true, false, false, t0 + 4000ms));
  EXPECT_FALSE(tracker.Observe(true, false, false, t0 + 4800ms));
  EXPECT_TRUE(tracker.Observe(true, false, false, t0 + 5600ms));
  // Revoked Accessibility always fails immediately.
  tracker.Reset();
  EXPECT_TRUE(tracker.Observe(false, true, false, t0));

  // Guard protocol validation & brightness clamping.
  EXPECT_TRUE(IsValidMacGuardPacketHeader({kMacGuardModeHardwareBlackout, 0}));
  EXPECT_TRUE(IsValidMacGuardPacketHeader(
      {kMacGuardModeHardwareBlackout, kMacGuardMaxDisplays}));
  EXPECT_FALSE(IsValidMacGuardPacketHeader(
      {kMacGuardModeHardwareBlackout, kMacGuardMaxDisplays + 1}));
  EXPECT_TRUE(IsValidMacGuardPacketHeader({kMacGuardModeVirtualDisplay, 0}));
  EXPECT_FALSE(IsValidMacGuardPacketHeader({kMacGuardModeVirtualDisplay, 1}));
  EXPECT_TRUE(IsValidMacGuardPacketHeader({kMacGuardModeDisarm, 0}));
  EXPECT_FALSE(IsValidMacGuardPacketHeader({0x12345678u, 0}));

  EXPECT_EQ(ClampMacBrightness(-0.5f), 0.0f);
  EXPECT_EQ(ClampMacBrightness(0.5f), 0.5f);
  EXPECT_EQ(ClampMacBrightness(1.5f), 1.0f);
  EXPECT_EQ(ClampMacBrightness(std::numeric_limits<float>::quiet_NaN()), 0.0f);
}

}  // namespace

int main() {
  TestSckStreamRebuildPolicy();
  TestSckHealthDistinguishesRealFramesFromIdleDelivery();
  TestPrivacyCoversNotificationAndWakingDisplays();
  TestMacPrivacyDisplaysOffAndAutoMatchExclusion();
  TestCapabilitiesTapHealthAndGuardProtocol();

  if (g_failures != 0) {
    std::cerr << g_failures << " test(s) failed\n";
    return 1;
  }
  std::cout << "All macOS privacy & SCK policy tests passed!\n";
  return 0;
}
