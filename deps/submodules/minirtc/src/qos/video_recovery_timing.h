/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_RECOVERY_TIMING_H_
#define _VIDEO_RECOVERY_TIMING_H_

#include <algorithm>
#include <cstdint>

namespace minirtc {
namespace video_recovery {

constexpr int64_t kDecodeOutputTimeoutMs = 2000;
constexpr int64_t kRtxLifetimeMs = 1000;
constexpr int64_t kDeltaAssemblyLimitMs = 1500;
constexpr int64_t kKeyframeAssemblyLimitMs = 5000;

// `successful_nack_count` is the number of successful NACK transmissions for
// one missing packet.  Once an RTT sample exists, keep the early recovery
// attempts close together: a 1x/1x/2x schedule gives a lossy TURN path four
// transmission opportunities before the frame recovery deadline.  Capping at
// 2x RTT keeps the later duplicate-request rate bounded.
constexpr int NackRetryRttMultiplier(bool has_rtt_sample,
                                     int successful_nack_count) {
  if (successful_nack_count <= 0) {
    return 1;
  }
  if (has_rtt_sample) {
    return successful_nack_count <= 2 ? 1 : 2;
  }

  // Before a Karn-safe RTT sample exists, preserve the conservative bootstrap
  // behavior based on the 100 ms default RTT.
  const int backoff_shift = std::min(successful_nack_count, 3);
  return 1 << backoff_shift;
}

constexpr int64_t SoftFrameRecoveryDeadlineMs(int64_t rtt_ms) {
  return std::clamp<int64_t>(2 * rtt_ms + 20, 45, 500);
}

constexpr int64_t SoftFirConfirmationDelayMs(int64_t rtt_ms) {
  // A soft deadline is an early warning, not proof that recovery has failed.
  // Leave enough time for the next aggressive NACK/RTX exchange to complete
  // before requesting a large key frame.  Bound the delay so low-RTT paths do
  // not emit FIR for a packet that was already in flight, while high-RTT paths
  // still retain useful time before the hard deadline.
  return std::clamp<int64_t>(rtt_ms + 10, 20, 150);
}

constexpr int64_t TailMissingFirDelayMs(int64_t rtt_ms) {
  // Scale the missing-tail FIR delay with path RTT so low-RTT direct links
  // recover promptly after speculative tail NACKs while WAN/relay paths keep
  // their full 250 ms sparse-desktop discovery window.
  return std::clamp<int64_t>(3 * rtt_ms + 30, 60, 250);
}

constexpr int64_t HardFrameRecoveryDeadlineMs(int64_t rtt_ms) {
  // The measured-RTT retry schedule sends at approximately 0x, 1x, 2x and 4x
  // RTT.  Reserve one more RTT plus processing margin for the final RTX to
  // return before abandoning the frame.
  // Keep the floor well above SoftFrameRecoveryDeadlineMs +
  // SoftFirConfirmationDelayMs so a low-RTT loss still gets the normal
  // soft-warning -> FIR escalation path.
  return std::clamp<int64_t>(5 * rtt_ms + 50, 120, kRtxLifetimeMs);
}

constexpr int64_t FirRetryIntervalMs(int64_t rtt_ms) {
  if (rtt_ms <= 0) return 600;
  return (std::max<int64_t>)(std::clamp<int64_t>(4 * rtt_ms + 60, 120, 300),
                             3 * rtt_ms);
}

// Gentle exponential backoff for repeated speculative soft-FIRs when continuous
// clean decoding has not resumed (e.g. 120 -> 240 -> 480 -> 960 -> 1920 ->
// 2000 ms on low-RTT direct links). Hard frame timeouts never use this backoff
// so real frame loss still recovers promptly at FirRetryIntervalMs(rtt_ms).
constexpr int64_t SoftFirRetryIntervalMs(int64_t rtt_ms,
                                         int consecutive_soft_firs) {
  const int64_t base_ms = FirRetryIntervalMs(rtt_ms);
  const int64_t cap_ms = (std::max<int64_t>)(2000, base_ms);
  if (base_ms >= cap_ms) return cap_ms;
  const int shift = std::clamp(consecutive_soft_firs, 0, 5);
  return (std::min<int64_t>)(base_ms << shift, cap_ms);
}

}  // namespace video_recovery
}  // namespace minirtc

#endif
