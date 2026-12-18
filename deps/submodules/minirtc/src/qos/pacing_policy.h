/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-18
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PACING_POLICY_H_
#define _PACING_POLICY_H_

#include <algorithm>
#include <cstdint>
#include <optional>

#include "api/units/data_rate.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"

namespace minirtc::webrtc {

constexpr TimeDelta kLowRttDirectMaxRtt = TimeDelta::Millis(25);
constexpr TimeDelta kDefaultPacerHoldBackWindow = TimeDelta::Millis(5);
constexpr TimeDelta kLowRttPacerHoldBackWindow = TimeDelta::Millis(1);
constexpr TimeDelta kWifiTransientSpikeWindow = TimeDelta::Millis(150);
constexpr TimeDelta kWifiTransientSpikeMaxDelta = TimeDelta::Millis(150);
constexpr TimeDelta kWifiTransientBackoffConfirmation = TimeDelta::Millis(180);

// Deduct the receiver's RFC 8888 feedback wait. Allow for ATO quantization,
// but never interpret missing or inconsistent timing as an empty queue.
inline TimeDelta ComputeWireRtt(
    TimeDelta feedback_rtt, TimeDelta arrival_time_offset) {
  constexpr auto kMaxAtoOvershootTolerance = TimeDelta::Millis(2);
  if (!feedback_rtt.IsFinite() || feedback_rtt < TimeDelta::Zero() ||
      !arrival_time_offset.IsFinite() ||
      arrival_time_offset < TimeDelta::Zero() ||
      arrival_time_offset - feedback_rtt > kMaxAtoOvershootTolerance) {
    return TimeDelta::PlusInfinity();
  }
  return std::max(TimeDelta::Zero(),
                  feedback_rtt - arrival_time_offset);
}

// Leave room for variable frame sizes. During recovery, reduce the
// headroom in proportion to the current estimate, including on fast paths.
inline DataRate ComputePacingRate(DataRate target, bool recovering,
                                  bool burst_hold, uint8_t fraction_loss) {
  if (!recovering) return target * 2.5;
  if (burst_hold) return target;
  return target * (fraction_loss >= 25 ? 1.25 : 1.5);
}

// Compute the temporary rate limit applied when resuming after video idle.
// On healthy low-RTT direct P2P links, keep a realistic fraction of the active
// target bitrate instead of choking down to 1.5 Mbps after every short pause.
inline std::optional<DataRate> ComputeVideoResumeLimit(
    bool relay_path, DataRate starting_rate, DataRate target_rate,
    TimeDelta rtt, bool burst_hold, uint8_t fraction_loss,
    bool has_recent_loss, DataRate refresh_allowance) {
  if (starting_rate <= DataRate::Zero()) return std::nullopt;
  const bool healthy_low_rtt_p2p =
      !relay_path && !burst_hold && fraction_loss < 5 && !has_recent_loss &&
      rtt.IsFinite() && rtt > TimeDelta::Zero() && rtt <= kLowRttDirectMaxRtt;
  if (healthy_low_rtt_p2p) {
    const DataRate safe_floor = std::max(starting_rate, refresh_allowance);
    const DataRate limit = std::max(safe_floor, target_rate * 0.5);
    if (target_rate <= limit) return std::nullopt;
    return limit;
  }
  return std::min(starting_rate, refresh_allowance);
}

// Keep encoder_budget aligned with any active resume_limit across all
// degradation preferences (including Balanced) on desktop screen streams.
inline int ApplyVideoResumeLimitToEncoderBudget(
    int encoder_budget, std::optional<DataRate> resume_limit,
    bool is_screen_content) {
  if (!resume_limit || !is_screen_content || encoder_budget <= 0) {
    return encoder_budget;
  }
  return static_cast<int>(
      std::min<int64_t>(encoder_budget, resume_limit->bps()));
}

// Tighten pacer hold-back coalescing on healthy low-RTT direct P2P links while
// preserving the default 5 ms window on relay, high-RTT, or impaired paths.
inline TimeDelta ComputeMaxHoldBackWindow(bool relay_path, TimeDelta rtt,
                                          bool recovering, bool burst_hold,
                                          uint8_t fraction_loss) {
  if (!relay_path && !recovering && !burst_hold && fraction_loss < 5 &&
      rtt.IsFinite() && rtt > TimeDelta::Zero() && rtt <= kLowRttDirectMaxRtt) {
    return kLowRttPacerHoldBackWindow;
  }
  return kDefaultPacerHoldBackWindow;
}

// Detect a brief, lossless RTT spike (such as a Wi-Fi off-channel scan) while
// the direct path's min-RTT baseline remains low and recently confirmed.
inline bool IsTransientLowRttSpike(bool direct_video, TimeDelta direct_min_rtt,
                                   TimeDelta min_wire_rtt,
                                   Timestamp last_low_rtt_at, Timestamp now,
                                   bool lossless, bool no_pushback,
                                   bool excess_in_flight) {
  constexpr TimeDelta kHeadroom = TimeDelta::Millis(15);
  if (!direct_video || !lossless || !no_pushback || excess_in_flight) {
    return false;
  }
  if (!direct_min_rtt.IsFinite() || !min_wire_rtt.IsFinite() ||
      !last_low_rtt_at.IsFinite() || now < last_low_rtt_at) {
    return false;
  }
  if (direct_min_rtt > kLowRttDirectMaxRtt) return false;
  if (min_wire_rtt <= direct_min_rtt + kHeadroom) return false;
  if (min_wire_rtt > direct_min_rtt + kWifiTransientSpikeMaxDelta) return false;
  return now - last_low_rtt_at <= kWifiTransientSpikeWindow;
}

}  // namespace minirtc::webrtc

#endif
