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
constexpr TimeDelta kLowRttWanDirectMaxRtt = TimeDelta::Millis(15);
constexpr TimeDelta kLanDirectMaxRtt = TimeDelta::Millis(3);
constexpr TimeDelta kUltraLowRttDirectMaxRtt = kLanDirectMaxRtt;
constexpr TimeDelta kDefaultPacerHoldBackWindow = TimeDelta::Millis(5);
constexpr TimeDelta kLowRttPacerHoldBackWindow = TimeDelta::Millis(1);
constexpr TimeDelta kUltraLowRttPacerHoldBackWindow = TimeDelta::Zero();
constexpr TimeDelta kWifiTransientSpikeWindow = TimeDelta::Millis(150);
constexpr TimeDelta kWifiTransientSpikeMaxDelta = TimeDelta::Millis(150);
constexpr TimeDelta kWifiTransientBackoffConfirmation = TimeDelta::Millis(180);

// Adaptive burst window bounds for uncongested interactive desktop frames.
constexpr DataSize kDefaultMaxBurstSize = DataSize::Bytes(63'000);
constexpr DataSize kAimdBurstFloor = DataSize::Bytes(24'000);
constexpr DataSize kAimdBurstInitial = DataSize::Bytes(32'000);
constexpr DataSize kAimdBurstMidRttDirectCeiling = DataSize::Bytes(24'000);
constexpr DataSize kAimdBurstLowRttWanCeiling = DataSize::Bytes(32'000);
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
  DataSize ceiling() const { return ceiling_; }

  void SetCeiling(DataSize ceiling) {
    ceiling_ = std::clamp(ceiling, kAimdBurstFloor, kAimdBurstCeiling);
    if (window_ > ceiling_) {
      window_ = ceiling_;
      dwell_start_ = Timestamp::MinusInfinity();
      burst_samples_ = 0;
      burst_hits_ = 0;
    }
  }

  void Reset() {
    ceiling_ = kAimdBurstCeiling;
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
    window_ =
        std::min(ceiling_, std::max(kAimdBurstFloor, DataSize::Bytes(shrunk)));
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
      if (hit_ratio >= kAimdBurstMinHitRatio && window_ < ceiling_) {
        const DataSize step = (ceiling_ - window_ > kAimdBurstAiGapThreshold)
                                  ? kAimdBurstAiStepFar
                                  : kAimdBurstAiStepNear;
        window_ = std::min(ceiling_, window_ + step);
      }
      dwell_start_ = now;
      burst_samples_ = 0;
      burst_hits_ = 0;
    }
  }

  // Computes the effective byte budget that may be drained immediately in a
  // single burst, bounded by the AIMD window, active ceiling, and pacing rate
  // debt cap.
  DataSize EffectiveBurstBudget(
      bool enabled, DataRate pacing_rate,
      DataSize max_burst_ceiling = kAimdBurstCeiling) const {
    if (!enabled || pacing_rate <= DataRate::Zero() ||
        max_burst_ceiling <= DataSize::Zero()) {
      return DataSize::Zero();
    }
    const DataSize rate_bounded = pacing_rate * kAimdBurstMaxDebtTime;
    return std::min({window_, ceiling_, max_burst_ceiling, rate_bounded});
  }

 private:
  DataSize ceiling_ = kAimdBurstCeiling;
  DataSize window_ = kAimdBurstInitial;
  Timestamp last_backoff_time_ = Timestamp::MinusInfinity();
  Timestamp dwell_start_ = Timestamp::MinusInfinity();
  int burst_samples_ = 0;
  int burst_hits_ = 0;
};

// Tiered AIMD burst ceiling by measured RTT on healthy direct links:
// - <= 3 ms lossless LAN: 128 KB (whole-frame instant drain)
// - 3-15 ms low-RTT WAN/Wi-Fi (or <= 3 ms LAN with slight loss < 5): 32 KB
//   (small 15-30 KB deltas drain immediately; 45-128 KB frames micro-pace in
//   2-4 smooth batches so shallow Wi-Fi AP / ISP queues are not burst-dropped)
// - 15-25 ms direct links: 24 KB
// - relay, unknown RTT, > 25 ms, or >= 5 fraction_loss: conservative 63 KB cap.
inline DataSize ComputeAimdBurstCeiling(bool relay_path, TimeDelta rtt,
                                        uint8_t fraction_loss = 0) {
  if (relay_path || fraction_loss >= 5 || !rtt.IsFinite() ||
      rtt <= TimeDelta::Zero() || rtt > kLowRttDirectMaxRtt) {
    return kDefaultMaxBurstSize;
  }
  if (fraction_loss == 0 && rtt <= kLanDirectMaxRtt) {
    return kAimdBurstCeiling;
  }
  if (rtt <= kLowRttWanDirectMaxRtt) {
    return kAimdBurstLowRttWanCeiling;
  }
  return kAimdBurstMidRttDirectCeiling;
}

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
// 0 ms hold-back on lossless true-LAN direct paths (<= 3 ms), 1 ms on healthy
// low-RTT WAN/Wi-Fi P2P (<= 25 ms, or <= 3 ms with slight loss < 5), and 5 ms
// on relay, high-RTT, or impaired paths.
inline TimeDelta ComputeMaxHoldBackWindow(bool relay_path, TimeDelta rtt,
                                          bool recovering, bool burst_hold,
                                          uint8_t fraction_loss) {
  if (!relay_path && !recovering && !burst_hold && rtt.IsFinite() &&
      rtt > TimeDelta::Zero()) {
    if (fraction_loss == 0 && rtt <= kLanDirectMaxRtt) {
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
