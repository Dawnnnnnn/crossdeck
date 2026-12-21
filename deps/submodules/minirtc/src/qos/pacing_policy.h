/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-18
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PACING_POLICY_H_
#define _PACING_POLICY_H_

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"

namespace minirtc::webrtc {

constexpr TimeDelta kLowRttDirectMaxRtt = TimeDelta::Millis(25);
constexpr TimeDelta kUltraLowRttDirectMaxRtt = TimeDelta::Millis(15);
constexpr TimeDelta kDefaultPacerHoldBackWindow = TimeDelta::Millis(5);
constexpr TimeDelta kLowRttPacerHoldBackWindow = TimeDelta::Millis(1);
constexpr TimeDelta kUltraLowRttPacerHoldBackWindow = TimeDelta::Zero();
constexpr TimeDelta kWifiTransientSpikeWindow = TimeDelta::Millis(150);
constexpr TimeDelta kWifiTransientSpikeMaxDelta = TimeDelta::Millis(150);
constexpr TimeDelta kWifiTransientBackoffConfirmation = TimeDelta::Millis(180);

// Adaptive burst window bounds for uncongested interactive desktop frames.
constexpr DataSize kAimdBurstFloor = DataSize::Bytes(24'000);
constexpr DataSize kAimdBurstInitial = DataSize::Bytes(32'000);
constexpr DataSize kAimdBurstCeiling = DataSize::Bytes(128'000);
constexpr double kAimdBurstBeta = 0.85;
constexpr DataSize kAimdBurstAiGapThreshold = DataSize::Bytes(32'000);
constexpr DataSize kAimdBurstAiStepFar = DataSize::Bytes(16'000);
constexpr DataSize kAimdBurstAiStepNear = DataSize::Bytes(8'000);
constexpr TimeDelta kAimdBurstAiDwellTime = TimeDelta::Seconds(4);
constexpr double kAimdBurstMinUtilization = 0.90;
constexpr double kAimdBurstMinHitRatio = 0.30;
constexpr TimeDelta kAimdBurstBackoffCooldown = TimeDelta::Millis(200);
constexpr TimeDelta kAimdBurstMaxDebtTime = TimeDelta::Millis(100);

// AIMD burst size controller for interactive media pacing.
// Allows typical desktop delta frames (15-60 KB, up to 128 KB) to drain with
// near-zero pacing delay on healthy direct links, while shrinking the burst
// window multiplicatively when congestion or queue growth is detected.
class AimdBurstSizeController {
 public:
  AimdBurstSizeController() = default;

  DataSize current_window() const { return window_; }

  void Reset() {
    window_ = kAimdBurstInitial;
    last_backoff_time_ = Timestamp::MinusInfinity();
    dwell_start_ = Timestamp::MinusInfinity();
    burst_samples_ = 0;
    burst_hits_ = 0;
  }

  void OnCongestion(Timestamp now) {
    if (last_backoff_time_.IsFinite() && now >= last_backoff_time_ &&
        now - last_backoff_time_ < kAimdBurstBackoffCooldown) {
      return;
    }
    last_backoff_time_ = now;
    const int64_t shrunk = static_cast<int64_t>(
        std::llround(static_cast<double>(window_.bytes()) * kAimdBurstBeta));
    window_ = std::max(kAimdBurstFloor, DataSize::Bytes(shrunk));
    dwell_start_ = Timestamp::MinusInfinity();
    burst_samples_ = 0;
    burst_hits_ = 0;
  }

  void OnBurstCompleted(DataSize burst_bytes, Timestamp now, bool healthy) {
    if (!healthy) {
      dwell_start_ = Timestamp::MinusInfinity();
      burst_samples_ = 0;
      burst_hits_ = 0;
      return;
    }
    if (burst_bytes <= DataSize::Zero() || !now.IsFinite()) {
      return;
    }
    if (!dwell_start_.IsFinite() || now < dwell_start_) {
      dwell_start_ = now;
      burst_samples_ = 0;
      burst_hits_ = 0;
    }
    ++burst_samples_;
    if (static_cast<double>(burst_bytes.bytes()) >=
        static_cast<double>(window_.bytes()) * kAimdBurstMinUtilization) {
      ++burst_hits_;
    }
    if (now - dwell_start_ >= kAimdBurstAiDwellTime) {
      const double hit_ratio =
          burst_samples_ > 0
              ? static_cast<double>(burst_hits_) /
                    static_cast<double>(burst_samples_)
              : 0.0;
      if (hit_ratio >= kAimdBurstMinHitRatio && window_ < kAimdBurstCeiling) {
        const DataSize step = (kAimdBurstCeiling - window_ > kAimdBurstAiGapThreshold)
                                  ? kAimdBurstAiStepFar
                                  : kAimdBurstAiStepNear;
        window_ = std::min(kAimdBurstCeiling, window_ + step);
      }
      dwell_start_ = now;
      burst_samples_ = 0;
      burst_hits_ = 0;
    }
  }

  // Computes the effective byte budget that may be drained immediately in a
  // single burst, bounded both by the AIMD window and the pacing rate debt cap.
  DataSize EffectiveBurstBudget(bool enabled, DataRate pacing_rate) const {
    if (!enabled || pacing_rate <= DataRate::Zero()) {
      return DataSize::Zero();
    }
    const DataSize rate_bounded = pacing_rate * kAimdBurstMaxDebtTime;
    return std::min(window_, rate_bounded);
  }

 private:
  DataSize window_ = kAimdBurstInitial;
  Timestamp last_backoff_time_ = Timestamp::MinusInfinity();
  Timestamp dwell_start_ = Timestamp::MinusInfinity();
  int burst_samples_ = 0;
  int burst_hits_ = 0;
};

// Tighten RFC 8888 CCFB minimum feedback interval on low-RTT links so BWE
// converges and reacts to queueing within a single frame period while the
// generator's 5% bandwidth debt budget still enforces strict rate safety.
inline TimeDelta ComputeMinFeedbackInterval(TimeDelta rtt) {
  if (!rtt.IsFinite() || rtt <= TimeDelta::Zero() ||
      rtt > TimeDelta::Millis(50)) {
    return TimeDelta::Millis(25);
  }
  if (rtt <= kLowRttDirectMaxRtt) {
    return TimeDelta::Millis(10);
  }
  return TimeDelta::Millis(15);
}

inline TimeDelta ComputeMaxMarkerWaitInterval(TimeDelta rtt) {
  if (!rtt.IsFinite() || rtt <= TimeDelta::Zero() ||
      rtt > TimeDelta::Millis(50)) {
    return TimeDelta::Millis(25);
  }
  if (rtt <= kLowRttDirectMaxRtt) {
    return TimeDelta::Millis(15);
  }
  return TimeDelta::Millis(20);
}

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

// Tighten pacer hold-back coalescing on healthy low-RTT direct P2P links:
// 0 ms hold-back on lossless ultra-low-RTT direct paths (<= 15 ms), 1 ms on
// healthy low-RTT P2P (<= 25 ms), and 5 ms on relay, high-RTT, or impaired
// paths.
inline TimeDelta ComputeMaxHoldBackWindow(bool relay_path, TimeDelta rtt,
                                          bool recovering, bool burst_hold,
                                          uint8_t fraction_loss) {
  if (!relay_path && !recovering && !burst_hold && rtt.IsFinite() &&
      rtt > TimeDelta::Zero()) {
    if (fraction_loss == 0 && rtt <= kUltraLowRttDirectMaxRtt) {
      return kUltraLowRttPacerHoldBackWindow;
    }
    if (fraction_loss < 5 && rtt <= kLowRttDirectMaxRtt) {
      return kLowRttPacerHoldBackWindow;
    }
  }
  return kDefaultPacerHoldBackWindow;
}

// Derives a safe RTP video payload ceiling from the DPLPMTUD-confirmed wire
// MTU. While RS-FEC is actively emitting parity, stay within 1100 B so full
// RTP packets remain under kFecMaxMediaPacket (1148 B). When FEC is inactive
// (e.g. lossless low-RTT direct paths), expand up to `max_packetizer_payload`
// after reserving IP/UDP, SRTP, RTP, extension, RTX OSN, and FU overhead.
inline uint32_t ComputeVideoRtpMaxPayloadSize(
    uint32_t confirmed_wire_mtu, size_t network_overhead_bytes,
    bool enable_srtp, bool fec_active, uint32_t max_packetizer_payload,
    uint32_t min_payload = 900) {
  constexpr uint32_t kFecSafePayloadLimit = 1100;
  // 12 B RTP + 8 B AST extension + 2 B RTX OSN + 4 B codec FU + 2 B margin.
  constexpr size_t kRtpProtocolOverhead = 28;
  const size_t srtp_overhead = enable_srtp ? 16 : 0;
  const size_t total_overhead =
      network_overhead_bytes + srtp_overhead + kRtpProtocolOverhead;
  uint32_t derived = kFecSafePayloadLimit;
  if (confirmed_wire_mtu > total_overhead + min_payload) {
    derived = static_cast<uint32_t>(confirmed_wire_mtu - total_overhead);
  } else if (confirmed_wire_mtu > 0) {
    derived = min_payload;
  }
  const uint32_t upper =
      fec_active ? std::min(kFecSafePayloadLimit, max_packetizer_payload)
                 : max_packetizer_payload;
  return std::clamp(derived, std::min(min_payload, upper), upper);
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
