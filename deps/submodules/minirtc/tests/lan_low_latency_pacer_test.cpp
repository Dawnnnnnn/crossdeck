// c++ -std=c++17 -Isrc/common -Isrc/qos tests/lan_low_latency_pacer_test.cpp src/common/api/units/*.cc -o lan-pacer-test
#include "bitrate_limits.h"
#include "pacing_policy.h"
#include "video_recovery_timing.h"

#include <iostream>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

}  // namespace

int main() {
  using minirtc::webrtc::ApplyVideoResumeLimitToEncoderBudget;
  using minirtc::webrtc::ComputeAimdBurstCeiling;
  using minirtc::webrtc::ComputeMaxHoldBackWindow;
  using minirtc::webrtc::ComputePacingRate;
  using minirtc::webrtc::ComputeVideoResumeLimit;
  using minirtc::webrtc::ComputeWireRtt;
  using minirtc::webrtc::DataRate;
  using minirtc::webrtc::DataSize;
  using minirtc::webrtc::IsTransientLowRttSpike;
  using minirtc::webrtc::kAimdBurstCeiling;
  using minirtc::webrtc::kAimdBurstLowRttWanCeiling;
  using minirtc::webrtc::kAimdBurstLowRttWanLossyCeiling;
  using minirtc::webrtc::kAimdBurstMidRttDirectCeiling;
  using minirtc::webrtc::kDefaultMaxBurstSize;
  using minirtc::webrtc::TimeDelta;
  using minirtc::webrtc::Timestamp;
  namespace recovery = minirtc::video_recovery;

  bool ok = true;

  // Pacing scales with the target across the full bitrate range.
  {
    const auto zero = DataRate::Zero();
    const auto low = DataRate::BitsPerSec(2'500'000);
    const auto nominal = DataRate::BitsPerSec(20'000'000);
    const auto high = DataRate::BitsPerSec(50'000'000);

    ok &= Expect(ComputePacingRate(zero, false, false, 0) == zero,
                 "zero target rate must remain zero");
    ok &= Expect(ComputePacingRate(nominal, false, false, 0) ==
                     DataRate::BitsPerSec(50'000'000),
                 "standard pacing rate must remain 2.5x target");
    ok &= Expect(ComputePacingRate(low, false, false, 0) ==
                     DataRate::BitsPerSec(6'250'000),
                 "low target rate must remain proportional");
    ok &= Expect(ComputePacingRate(high, false, false, 0) ==
                     DataRate::BitsPerSec(125'000'000),
                 "high target rate must preserve 2.5x pacing");
  }

  // Wire RTT calculation deducts RFC 8888 receiver feedback wait (ATO).
  {
    // 3 ms LAN + 20 ms receiver feedback wait => 23 ms feedback_rtt, 20 ms ATO => 3 ms wire RTT.
    const auto lan_wire = ComputeWireRtt(
        TimeDelta::Millis(23), TimeDelta::Millis(20));
    ok &= Expect(lan_wire == TimeDelta::Millis(3),
                 "wire RTT must deduct 20 ms receiver feedback wait");

    // Genuine 30 ms WAN + 20 ms ATO => 30 ms wire RTT.
    const auto wan_wire = ComputeWireRtt(
        TimeDelta::Millis(50), TimeDelta::Millis(20));
    ok &= Expect(wan_wire == TimeDelta::Millis(30),
                 "wire RTT must preserve genuine 30 ms WAN propagation delay");

    // 1/1024 s ATO rounding on sub-ms LAN clamps safely to 0 ms.
    const auto sub_ms = ComputeWireRtt(
        TimeDelta::Millis(0), TimeDelta::Millis(1));
    ok &= Expect(sub_ms == TimeDelta::Zero(),
                 "small ATO quantization overshoot should clamp to 0 ms");

    // An implausible ATO provides no wire RTT sample.
    const auto bad_ato = ComputeWireRtt(
        TimeDelta::Millis(50), TimeDelta::Millis(500));
    ok &= Expect(bad_ato.IsPlusInfinity(),
                 "oversized ATO must not supply a wire RTT sample");

    // Missing ATO provides no wire RTT sample.
    const auto no_ato = ComputeWireRtt(
        TimeDelta::Millis(25), TimeDelta::PlusInfinity());
    ok &= Expect(no_ato.IsPlusInfinity(),
                 "missing ATO must not supply a wire RTT sample");
  }

  // VideoResumeLimit on clean low-RTT P2P vs impaired/relay paths, plus
  // encoder budget sync (Balanced mode must never leave encoder uncapped).
  {
    const auto start = DataRate::BitsPerSec(6'000'000);
    const auto refresh = DataRate::KilobitsPerSec(1500);

    // Clean 10 ms P2P at 50 Mbps: cap to 25 Mbps (half target), NOT 1.5 Mbps.
    const auto p2p_high = ComputeVideoResumeLimit(
        /*relay_path=*/false, start, DataRate::BitsPerSec(50'000'000),
        TimeDelta::Millis(10), /*burst_hold=*/false, /*fraction_loss=*/0,
        /*has_recent_loss=*/false, refresh);
    ok &= Expect(p2p_high.has_value() &&
                     *p2p_high == DataRate::BitsPerSec(25'000'000),
                 "healthy 10ms P2P at 50Mbps should use half-target resume floor");

    // Clean 10 ms P2P at 10 Mbps with 6 Mbps starting rate -> 6 Mbps floor.
    const auto p2p_mid = ComputeVideoResumeLimit(
        false, start, DataRate::BitsPerSec(10'000'000), TimeDelta::Millis(10),
        false, 0, false, refresh);
    ok &= Expect(p2p_mid.has_value() && *p2p_mid == start,
                 "healthy 10ms P2P at 10Mbps should keep at least starting_rate");

    // Clean 10 ms P2P at 5 Mbps (below starting_rate) -> no choke at all.
    const auto p2p_modest = ComputeVideoResumeLimit(
        false, start, DataRate::BitsPerSec(5'000'000), TimeDelta::Millis(10),
        false, 0, false, refresh);
    ok &= Expect(!p2p_modest.has_value(),
                 "healthy 10ms P2P below safe floor should not throttle on resume");

    // High-RTT WAN, relay, lossy, or burst-hold paths retain the 1.5 Mbps cap.
    const auto wan = ComputeVideoResumeLimit(
        false, start, DataRate::BitsPerSec(20'000'000), TimeDelta::Millis(60),
        false, 0, false, refresh);
    ok &= Expect(wan.has_value() && *wan == refresh,
                 "high-RTT WAN should keep conservative 1.5Mbps resume cap");

    const auto relay = ComputeVideoResumeLimit(
        true, start, DataRate::BitsPerSec(20'000'000), TimeDelta::Millis(10),
        false, 0, false, refresh);
    ok &= Expect(relay.has_value() && *relay == refresh,
                 "relay path should keep conservative 1.5Mbps resume cap");

    const auto lossy = ComputeVideoResumeLimit(
        false, start, DataRate::BitsPerSec(20'000'000), TimeDelta::Millis(10),
        false, 10, false, refresh);
    ok &= Expect(lossy.has_value() && *lossy == refresh,
                 "lossy P2P should keep conservative 1.5Mbps resume cap");

    const auto recent_loss = ComputeVideoResumeLimit(
        false, start, DataRate::BitsPerSec(20'000'000), TimeDelta::Millis(10),
        false, 0, true, refresh);
    ok &= Expect(recent_loss.has_value() && *recent_loss == refresh,
                 "P2P with recent settled loss should keep 1.5Mbps resume cap");

    // Encoder budget sync applies to screen content regardless of preference.
    ok &= Expect(ApplyVideoResumeLimitToEncoderBudget(
                     20'000'000, refresh, /*is_screen_content=*/true) ==
                     1'500'000,
                 "screen encoder budget must sync with active resume_limit");
    ok &= Expect(ApplyVideoResumeLimitToEncoderBudget(
                     50'000'000, p2p_high, true) == 25'000'000,
                 "screen encoder budget must match low-RTT P2P resume floor");
    ok &= Expect(ApplyVideoResumeLimitToEncoderBudget(
                     20'000'000, std::nullopt, true) == 20'000'000,
                 "encoder budget unchanged when resume_limit is inactive");
    ok &= Expect(ApplyVideoResumeLimitToEncoderBudget(
                     20'000'000, refresh, /*is_screen_content=*/false) ==
                     20'000'000,
                 "non-screen streams should not apply desktop resume clamp");
  }

  // Pacer hold-back window, tiered AIMD burst ceiling, dynamic RTP MTU,
  // & Wi-Fi transient RTT spike protection.
  {
    // True LAN (1-3 ms, lossless, healthy direct) keeps 0 ms hold-back + 128 KB ceiling.
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(1), false,
                                          false, 0) == TimeDelta::Zero(),
                 "healthy lossless 1ms LAN should use 0ms max hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(3), false,
                                          false, 0) == TimeDelta::Zero(),
                 "healthy lossless 3ms LAN should use 0ms max hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(2), false,
                                          false, 1) == TimeDelta::Millis(1),
                 "<=3ms LAN with any loss must step back from 0ms to 1ms hold-back");

    // Low-RTT WAN/Wi-Fi (3-25 ms, including 11 ms cross-city P2P) uses 1 ms hold-back.
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(4), false,
                                          false, 0) == TimeDelta::Millis(1),
                 "4ms direct WAN/Wi-Fi must use 1ms hold-back instead of 0ms LAN burst");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(11), false,
                                          false, 0) == TimeDelta::Millis(1),
                 "healthy 11ms public P2P must use 1ms max hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(11), false,
                                          false, 4) == TimeDelta::Millis(1),
                 "11ms P2P with fraction_loss < 5 keeps 1ms hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(11), false,
                                          false, 5) == TimeDelta::Millis(5),
                 "11ms P2P with fraction_loss >= 5 must step back to 5ms hold-back");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(20), false,
                                          false, 0) == TimeDelta::Millis(1),
                 "healthy 16-25ms P2P should use 1ms max hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(25), false,
                                          false, 0) == TimeDelta::Millis(1),
                 "25ms direct boundary should still use 1ms max hold-back window");

    // Relay, high-RTT (>25 ms), recovering, burst_hold, or unknown RTT keep 5 ms.
    ok &= Expect(ComputeMaxHoldBackWindow(true, TimeDelta::Millis(2), false,
                                          false, 0) == TimeDelta::Millis(5),
                 "relay path must preserve 5ms hold-back window even at 2ms RTT");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(26), false,
                                          false, 0) == TimeDelta::Millis(5),
                 ">25ms direct path must preserve 5ms hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(45), false,
                                          false, 0) == TimeDelta::Millis(5),
                 "high-RTT path must preserve 5ms hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(2), true,
                                          false, 0) == TimeDelta::Millis(5),
                 "recovering LAN path must preserve 5ms hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Millis(11), false,
                                          true, 0) == TimeDelta::Millis(5),
                 "burst_hold path must preserve 5ms hold-back window");
    ok &= Expect(ComputeMaxHoldBackWindow(false, TimeDelta::Zero(), false,
                                          false, 0) == TimeDelta::Millis(5),
                 "unknown (0ms) RTT must preserve 5ms hold-back window");

    // Tiered AIMD burst ceiling by RTT, relay flag, loss, and pacing-rate wire bound.
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(1)) ==
                     kAimdBurstCeiling,
                 "1ms lossless LAN should allow 128 KB burst ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(3)) ==
                     kAimdBurstCeiling,
                 "3ms lossless LAN should allow 128 KB burst ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(2), 1) ==
                     kAimdBurstLowRttWanLossyCeiling,
                 "<=3ms LAN with slight loss must step down ceiling to 32 KB");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(4)) ==
                     kAimdBurstLowRttWanCeiling,
                 "4ms clean direct path must allow up to 48 KB burst ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(11)) ==
                     kAimdBurstLowRttWanCeiling,
                 "11ms clean public P2P must allow up to 48 KB burst ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(12), 1) ==
                     kAimdBurstLowRttWanLossyCeiling,
                 "12ms public P2P with slight loss must step back to 32 KB ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(15)) ==
                     kAimdBurstLowRttWanCeiling,
                 "15ms clean direct boundary must allow up to 48 KB burst ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(12), 0,
                                         DataRate::BitsPerSec(20'000'000)) ==
                     DataSize::Bytes(20'000),
                 "12ms clean WAN at 20 Mbps pacing must stay strictly bounded by pacing_rate * 8ms");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(12), 0,
                                         DataRate::BitsPerSec(50'000'000)) ==
                     kAimdBurstLowRttWanCeiling,
                 "12ms clean WAN at 50 Mbps pacing reaches full 48 KB ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(12), 0,
                                         DataRate::BitsPerSec(1'000'000)) ==
                     DataSize::Bytes(2'400),
                 "narrow pacing rate must retain safe 2.4 KB minimum burst floor");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(16)) ==
                     kAimdBurstMidRttDirectCeiling,
                 "16ms direct path must cap burst ceiling at 24 KB");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(20)) ==
                     kAimdBurstMidRttDirectCeiling,
                 "20ms direct path must cap burst ceiling at 24 KB");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(25)) ==
                     kAimdBurstMidRttDirectCeiling,
                 "25ms direct boundary must cap burst ceiling at 24 KB");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(26)) ==
                     kDefaultMaxBurstSize,
                 ">25ms direct path must fall back to default 63 KB max burst size");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(45)) ==
                     kDefaultMaxBurstSize,
                 "45ms direct path must fall back to default 63 KB max burst size");
    ok &= Expect(ComputeAimdBurstCeiling(true, TimeDelta::Millis(2)) ==
                     kDefaultMaxBurstSize,
                 "relay path must fall back to default 63 KB max burst size");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Zero()) ==
                     kDefaultMaxBurstSize,
                 "unknown RTT must fall back to default 63 KB max burst size");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(2), 5) ==
                     kDefaultMaxBurstSize,
                 "fraction_loss >= 5 must fall back to default 63 KB max burst size");

    // Dynamic DPLPMTUD RTP max payload calculation & FEC safety clamping.
    using minirtc::webrtc::ComputeVideoRtpMaxPayloadSize;
    ok &= Expect(ComputeVideoRtpMaxPayloadSize(1472, 28, true, false, 1400) ==
                     1400,
                 "confirmed 1472B IPv4 LAN with FEC inactive should allow 1400B payload");
    ok &= Expect(ComputeVideoRtpMaxPayloadSize(1472, 48, true, false, 1400) ==
                     1380,
                 "confirmed 1472B IPv6 LAN with FEC inactive should allow 1380B payload");
    ok &= Expect(ComputeVideoRtpMaxPayloadSize(1472, 28, true, true, 1400) ==
                     1320,
                 "confirmed 1472B PMTU with active RS-FEC should relax payload cap to 1320B");
    ok &= Expect(ComputeVideoRtpMaxPayloadSize(1200, 28, true, true, 1400) ==
                     1100,
                 "baseline 1200B MTU with active RS-FEC must retain 1100B safety cap");
    ok &= Expect(ComputeVideoRtpMaxPayloadSize(1200, 28, true, false, 1400) ==
                     1128,
                 "baseline 1200B IPv4 direct path should derive 1128B payload");
    ok &= Expect(ComputeVideoRtpMaxPayloadSize(1100, 28, true, false, 1400) ==
                     1028,
                 "blackhole-stepped-down 1100B MTU should shrink payload to 1028B");
    ok &= Expect(ComputeVideoRtpMaxPayloadSize(1200, 64, true, false, 1400) ==
                     1092,
                 "TURN relay overhead should derive conservative 1092B payload");

    const Timestamp t0 = Timestamp::Millis(10'000);
    ok &= Expect(IsTransientLowRttSpike(
                     /*direct_video=*/true, TimeDelta::Millis(10),
                     TimeDelta::Millis(55), t0, t0 + TimeDelta::Millis(60),
                     /*lossless=*/true, /*no_pushback=*/true,
                     /*excess_in_flight=*/false),
                 "brief lossless Wi-Fi RTT spike on 10ms P2P should be shielded");
    ok &= Expect(!IsTransientLowRttSpike(
                     true, TimeDelta::Millis(10), TimeDelta::Millis(55), t0,
                     t0 + TimeDelta::Millis(200), true, true, false),
                 "sustained RTT growth >150ms must trigger real congestion backoff");
    ok &= Expect(!IsTransientLowRttSpike(
                     true, TimeDelta::Millis(10), TimeDelta::Millis(55), t0,
                     t0 + TimeDelta::Millis(60), false, true, false),
                 "lossy RTT spike must not be treated as transient Wi-Fi scan");
    ok &= Expect(!IsTransientLowRttSpike(
                     true, TimeDelta::Millis(10), TimeDelta::Millis(55), t0,
                     t0 + TimeDelta::Millis(60), true, true, true),
                 "excess in-flight data must disable transient spike shield");
    ok &= Expect(!IsTransientLowRttSpike(
                     true, TimeDelta::Millis(10), TimeDelta::Millis(220), t0,
                     t0 + TimeDelta::Millis(60), true, true, false),
                 "severe >150ms RTT outage must not be treated as transient spike");
  }

  // Low-RTT recovery timing tightens cleanly while preserving high-RTT/Relay.
  {
    ok &= Expect(recovery::SoftFrameRecoveryDeadlineMs(10) == 45,
                 "10ms P2P soft deadline should tighten to 45ms");
    ok &= Expect(recovery::SoftFirConfirmationDelayMs(10) == 20,
                 "10ms P2P soft FIR confirm delay should be 20ms");
    ok &= Expect(recovery::TailMissingFirDelayMs(10) == 60,
                 "10ms P2P tail-missing FIR delay should tighten to 60ms");
    ok &= Expect(recovery::HardFrameRecoveryDeadlineMs(10) == 120,
                 "10ms P2P hard deadline should tighten to 120ms");
    ok &= Expect(recovery::FirRetryIntervalMs(10) == 120,
                 "10ms P2P FIR retry interval floor should tighten to 120ms");
    ok &= Expect(recovery::FirRetryIntervalMs(12) == 120,
                 "12ms P2P FIR retry interval should recover at 120ms");
    ok &= Expect(recovery::FirRetryIntervalMs(25) == 160,
                 "25ms P2P FIR retry interval should scale smoothly (4*rtt+60)");
    ok &= Expect(recovery::SoftFirRetryIntervalMs(12, 0) == 120 &&
                     recovery::SoftFirRetryIntervalMs(12, 1) == 240 &&
                     recovery::SoftFirRetryIntervalMs(12, 2) == 480 &&
                     recovery::SoftFirRetryIntervalMs(12, 3) == 960 &&
                     recovery::SoftFirRetryIntervalMs(12, 4) == 1920 &&
                     recovery::SoftFirRetryIntervalMs(12, 5) == 2000,
                 "12ms P2P soft-FIR backoff must step 120->240->480->960->1920->2000ms");

    // High-RTT / Relay remains conservative.
    ok &= Expect(recovery::SoftFrameRecoveryDeadlineMs(80) == 180,
                 "80ms relay soft deadline should stay conservative");
    ok &= Expect(recovery::TailMissingFirDelayMs(80) == 250,
                 "80ms relay tail-missing FIR delay should remain 250ms");
    ok &= Expect(recovery::HardFrameRecoveryDeadlineMs(80) == 450,
                 "80ms relay hard deadline should stay conservative");
    ok &= Expect(recovery::FirRetryIntervalMs(80) == 300,
                 "80ms relay FIR retry interval should stay 300ms");
    ok &= Expect(recovery::FirRetryIntervalMs(120) == 360,
                 "120ms relay FIR retry interval should scale at 3*RTT");
    ok &= Expect(recovery::FirRetryIntervalMs(200) == 600,
                 "200ms relay FIR retry interval should scale at 3*RTT");
    ok &= Expect(recovery::FirRetryIntervalMs(0) == 600,
                 "unknown RTT FIR retry interval should stay 600ms");

    // Soft + confirm must ALWAYS leave room before hard deadline across RTTs.
    for (int64_t rtt = 1; rtt <= 200; ++rtt) {
      const int64_t soft = recovery::SoftFrameRecoveryDeadlineMs(rtt);
      const int64_t confirm = recovery::SoftFirConfirmationDelayMs(rtt);
      const int64_t hard = recovery::HardFrameRecoveryDeadlineMs(rtt);
      if (soft + confirm >= hard) {
        std::cerr << "FAIL: soft+confirm (" << (soft + confirm)
                  << ") >= hard (" << hard << ") at rtt=" << rtt << '\n';
        ok = false;
        break;
      }
    }
  }

  // AIMD adaptive burst window: additive increase on sustained high
  // utilization, multiplicative backoff (beta=0.85) on congestion, and
  // rate-bounded safety clamp.
  {
    using minirtc::webrtc::AimdBurstSizeController;
    using minirtc::webrtc::ComputeMaxMarkerWaitInterval;
    using minirtc::webrtc::ComputeMinFeedbackInterval;
    using minirtc::webrtc::DataSize;
    using minirtc::webrtc::kAimdBurstCeiling;
    using minirtc::webrtc::kAimdBurstFloor;
    using minirtc::webrtc::kAimdBurstInitial;

    AimdBurstSizeController aimd;
    ok &= Expect(aimd.current_window() == kAimdBurstInitial,
                 "AIMD burst window should start at 32 KB initial");

    // Healthy bursts hitting >=90% utilization over 4s dwell should step up by 16 KB.
    Timestamp now = Timestamp::Millis(10'000);
    for (int i = 0; i <= 40; ++i) {
      aimd.OnBurstCompleted(DataSize::Bytes(30'000),
                            now + TimeDelta::Millis(i * 100), /*healthy=*/true);
    }
    ok &= Expect(aimd.current_window() == DataSize::Bytes(48'000),
                 "AIMD burst window should additively grow by 16 KB when far from ceiling");

    // Ramp all the way up to ceiling (128 KB) using far (+16 KB) then near (+8 KB) steps.
    now = now + TimeDelta::Seconds(5);
    for (int cycle = 0; cycle < 8; ++cycle) {
      const DataSize hit_bytes = aimd.current_window();
      for (int i = 0; i <= 40; ++i) {
        aimd.OnBurstCompleted(hit_bytes, now + TimeDelta::Millis(i * 100), true);
      }
      now = now + TimeDelta::Seconds(5);
    }
    ok &= Expect(aimd.current_window() == kAimdBurstCeiling,
                 "AIMD burst window should reach 128 KB ceiling and clamp");

    // Congestion triggers beta=0.85 multiplicative backoff (with 200ms cooldown).
    const Timestamp backoff_t0 = now + TimeDelta::Seconds(1);
    aimd.OnCongestion(backoff_t0);
    ok &= Expect(aimd.current_window() == DataSize::Bytes(108'800),
                 "AIMD backoff from 128 KB must apply beta=0.85 -> 108.8 KB");
    aimd.OnCongestion(backoff_t0 + TimeDelta::Millis(50));
    ok &= Expect(aimd.current_window() == DataSize::Bytes(108'800),
                 "AIMD backoff cooldown must prevent duplicate backoff inside 200ms");

    // Repeated congestion backoffs clamp at the 24 KB floor.
    Timestamp t = backoff_t0 + TimeDelta::Millis(300);
    for (int i = 0; i < 20; ++i) {
      aimd.OnCongestion(t);
      t = t + TimeDelta::Millis(300);
    }
    ok &= Expect(aimd.current_window() == kAimdBurstFloor,
                 "AIMD burst window must never drop below 24 KB floor");

    // Effective burst budget obeys enable gate and pacing-rate safety cap.
    ok &= Expect(aimd.EffectiveBurstBudget(false, DataRate::BitsPerSec(20'000'000)) ==
                     DataSize::Zero(),
                 "disabled adaptive burst must yield zero budget");
    ok &= Expect(aimd.EffectiveBurstBudget(true, DataRate::BitsPerSec(6'250'000)) ==
                     kAimdBurstFloor,
                 "6.25 Mbps pacing rate supports 24 KB adaptive burst budget");
    ok &= Expect(aimd.EffectiveBurstBudget(true, DataRate::BitsPerSec(800'000)) ==
                     DataSize::Bytes(10'000),
                 "narrow pacing rate must cap adaptive burst to 100ms wire debt");

    // Ceiling convergence: ramping to 128 KB then tightening ceiling to 32 KB
    // or 24 KB must immediately clamp window_ and EffectiveBurstBudget, and
    // sustained bursts must never re-expand past the active ceiling.
    AimdBurstSizeController tiered_aimd;
    Timestamp tiered_t = Timestamp::Millis(100'000);
    for (int cycle = 0; cycle < 10; ++cycle) {
      const DataSize hit_bytes = tiered_aimd.current_window();
      for (int i = 0; i <= 40; ++i) {
        tiered_aimd.OnBurstCompleted(hit_bytes,
                                     tiered_t + TimeDelta::Millis(i * 100),
                                     /*healthy=*/true);
      }
      tiered_t = tiered_t + TimeDelta::Seconds(5);
    }
    ok &= Expect(tiered_aimd.current_window() == kAimdBurstCeiling,
                 "tiered AIMD pre-condition should reach 128 KB on LAN ceiling");

    tiered_aimd.SetCeiling(kAimdBurstLowRttWanCeiling);
    ok &= Expect(tiered_aimd.current_window() == kAimdBurstLowRttWanCeiling,
                 "SetCeiling(48 KB) must immediately clamp 128 KB window down to 48 KB");
    ok &= Expect(tiered_aimd.EffectiveBurstBudget(
                     true, DataRate::BitsPerSec(125'000'000)) ==
                     kAimdBurstLowRttWanCeiling,
                 "EffectiveBurstBudget must immediately reflect 48 KB ceiling");

    // Sustained full-utilization bursts must not grow above 48 KB ceiling.
    for (int cycle = 0; cycle < 3; ++cycle) {
      for (int i = 0; i <= 40; ++i) {
        tiered_aimd.OnBurstCompleted(kAimdBurstLowRttWanCeiling,
                                     tiered_t + TimeDelta::Millis(i * 100),
                                     true);
      }
      tiered_t = tiered_t + TimeDelta::Seconds(5);
    }
    ok &= Expect(tiered_aimd.current_window() == kAimdBurstLowRttWanCeiling,
                 "AIMD additive increase must never exceed active 48 KB ceiling");

    tiered_aimd.SetCeiling(kAimdBurstMidRttDirectCeiling);
    ok &= Expect(tiered_aimd.current_window() == kAimdBurstMidRttDirectCeiling &&
                     tiered_aimd.EffectiveBurstBudget(
                         true, DataRate::BitsPerSec(125'000'000)) ==
                         kAimdBurstMidRttDirectCeiling,
                 "SetCeiling(24 KB) must immediately clamp window and budget to 24 KB");
    ok &= Expect(tiered_aimd.EffectiveBurstBudget(
                     true, DataRate::BitsPerSec(125'000'000),
                     DataSize::Bytes(16'000)) == DataSize::Bytes(16'000),
                 "explicit max_burst_ceiling cap must bound EffectiveBurstBudget");

    // Low-RTT RFC 8888 CCFB feedback interval policy (11 ms P2P keeps 10 ms).
    ok &= Expect(ComputeMinFeedbackInterval(TimeDelta::Millis(11)) ==
                     TimeDelta::Millis(10),
                 "<=25ms RTT (including 11ms P2P) should keep 10ms CCFB min interval");
    ok &= Expect(ComputeMaxMarkerWaitInterval(TimeDelta::Millis(11)) ==
                     TimeDelta::Millis(15),
                 "<=25ms RTT (including 11ms P2P) should keep 15ms CCFB marker wait");
    ok &= Expect(ComputeMinFeedbackInterval(TimeDelta::Millis(40)) ==
                     TimeDelta::Millis(15),
                 "26-50ms RTT should use 15ms CCFB min interval");
    ok &= Expect(ComputeMinFeedbackInterval(TimeDelta::Millis(80)) ==
                     TimeDelta::Millis(25),
                 ">50ms RTT must preserve default 25ms CCFB min interval");
    ok &= Expect(ComputeMinFeedbackInterval(TimeDelta::PlusInfinity()) ==
                     TimeDelta::Millis(25),
                 "unknown RTT must preserve default 25ms CCFB min interval");
  }

  // Sub-millisecond RTT normalization, LAN 5 Mbps startup gate, and
  // burst-ceiling tier preservation (<= 3 ms wired vs 3-5 ms Wi-Fi 6 LAN).
  {
    using minirtc::IsLanStartupEligible;
    using minirtc::NormalizeRttUsToMs;
    using minirtc::StartingBitrates;

    // Sub-ms Gigabit LAN RTT (400 us) must never truncate to 0 ms.
    ok &= Expect(NormalizeRttUsToMs(400) == 1,
                 "400 us sub-ms RTT must normalize to 1 ms, not 0");
    ok &= Expect(NormalizeRttUsToMs(1) == 1,
                 "1 us positive RTT must normalize to 1 ms");
    ok &= Expect(NormalizeRttUsToMs(999) == 1,
                 "999 us sub-ms RTT must normalize to 1 ms");
    ok &= Expect(NormalizeRttUsToMs(5000) == 5,
                 "5000 us RTT must normalize to 5 ms");
    ok &= Expect(NormalizeRttUsToMs(0) == 0,
                 "0 us (no RTT sample) must remain 0 ms");
    ok &= Expect(NormalizeRttUsToMs(-100) == 0,
                 "negative RTT must remain 0 ms");
    ok &= Expect(NormalizeRttUsToMs(5'000'000) == 2000,
                 "huge RTT must clamp to 2000 ms ceiling");

    const StartingBitrates defaults;
    // host+host <= 5 ms (including sub-ms 400 us) -> 5 Mbps.
    ok &= Expect(IsLanStartupEligible(/*relay=*/false, 400, /*host=*/true),
                 "host+host 400 us must qualify for LAN startup");
    ok &= Expect(defaults.EffectiveStartBitrate(false, true) == 5'000'000,
                 "default LAN startup bitrate must be 5 Mbps");
    ok &= Expect(IsLanStartupEligible(/*relay=*/false, 5000, /*host=*/true),
                 "host+host 5000 us (Wi-Fi 6 LAN) must qualify for LAN startup");
    ok &= Expect(!IsLanStartupEligible(/*relay=*/false, 5001, /*host=*/true),
                 "host+host > 5 ms must not qualify for LAN startup");

    // srflx WAN 20 ms -> 2.5 Mbps; non-host 4 ms stays 2.5 Mbps; <= 3 ms qualifies.
    ok &= Expect(!IsLanStartupEligible(/*relay=*/false, 20'000, /*host=*/false),
                 "srflx 20 ms WAN must stay at 2.5 Mbps");
    ok &= Expect(defaults.EffectiveStartBitrate(false, false) == 2'500'000,
                 "WAN direct startup bitrate must remain 2.5 Mbps");
    ok &= Expect(!IsLanStartupEligible(/*relay=*/false, 4000, /*host=*/false),
                 "non-host 4 ms direct pair must stay conservative at 2.5 Mbps");
    ok &= Expect(IsLanStartupEligible(/*relay=*/false, 2000, /*host=*/false),
                 "ultra-low-RTT <= 3 ms direct pair qualifies for 5 Mbps startup");

    // TURN relay at 3 ms -> strictly 1.5 Mbps.
    ok &= Expect(!IsLanStartupEligible(/*relay=*/true, 3000, /*host=*/true),
                 "relay 3 ms must never qualify for LAN startup");
    ok &= Expect(defaults.EffectiveStartBitrate(true, true) == 1'500'000,
                 "relay startup bitrate must remain strictly 1.5 Mbps");

    // No RTT sample (rtt_us == 0) -> strictly conservative 2.5 Mbps.
    ok &= Expect(!IsLanStartupEligible(/*relay=*/false, 0, /*host=*/true),
                 "rtt_us == 0 (no sample) must stay conservative at 2.5 Mbps");

    // Explicit user override of direct_start_bitrate_bps must be respected.
    const auto user_capped = StartingBitrates::Normalize(1'800'000, 1'500'000);
    ok &= Expect(user_capped.EffectiveStartBitrate(false, true) == 1'800'000,
                 "explicit lower direct_bps override must not be raised to 5 Mbps");
    const auto user_high = StartingBitrates::Normalize(8'000'000, 1'500'000);
    ok &= Expect(user_high.EffectiveStartBitrate(false, true) == 8'000'000,
                 "explicit higher direct_bps override must not be lowered to 5 Mbps");

    // Burst ceiling tiering preserved: <= 3 ms wired = 128 KB, 3-5 ms clean Wi-Fi 6 = 48 KB (rate-bounded).
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Micros(400), 0) ==
                     kAimdBurstCeiling,
                 "sub-ms 400 us wired LAN must keep 128 KB whole-frame burst ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(4), 0) ==
                     kAimdBurstLowRttWanCeiling,
                 "4 ms clean Wi-Fi 6 LAN must allow up to 48 KB low-RTT WAN ceiling");
    ok &= Expect(ComputeAimdBurstCeiling(false, TimeDelta::Millis(4), 0,
                                         DataRate::BitsPerSec(12'500'000)) ==
                     DataSize::Bytes(12'500),
                 "4 ms Wi-Fi 6 LAN at 12.5 Mbps pacing must respect pacing_rate * 8ms cap");
  }

  return ok ? 0 : 1;
}
