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
constexpr DataSize kAimdBurstLowRttWanLossyCeiling = DataSize::Bytes(32'000);
constexpr DataSize kAimdBurstLowRttWanCeiling = DataSize::Bytes(48'000);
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
constexpr TimeDelta kAimdBurstLowRttWanMaxDebtTime = TimeDelta::Millis(8);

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

  // Faster, smoother L4S/ECN CE burst contraction: reacts before packet loss
  // using a shorter cooldown (50 ms) and proportional beta in [0.65, 0.90].
  void OnEcnCe(Timestamp now, double beta = 0.75) {
    constexpr TimeDelta kEcnBurstCooldown = TimeDelta::Millis(50);
    if (last_backoff_time_.IsFinite() && now >= last_backoff_time_ &&
        now - last_backoff_time_ < kEcnBurstCooldown) {
      return;
    }
    last_backoff_time_ = now;
    const double clamped_beta = std::clamp(beta, 0.55, 0.95);
    const int64_t shrunk = static_cast<int64_t>(
        std::llround(static_cast<double>(window_.bytes()) * clamped_beta));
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

// SCReAMv2 / L4S (RFC 9330 / RFC 9331 / RFC 8888) ECN CE congestion response.
// Tracks the fraction of ECN-capable packets marked CE via an asymmetric EWMA
// alpha, triggers early burst-window contraction on any CE signal, and applies
// smooth per-RTT multiplicative rate backoff when consecutive or high-density
// CE marks are observed—lowering 5G/broadband tail latency with zero packet
// loss. Completely inert when peers send Not-ECT (ect_packets == 0).
struct L4sEcnDecision {
  bool ecn_active = false;
  bool should_reduce_rate = false;
  bool should_shrink_burst = false;
  double rate_scale = 1.0;        // Multiplicative factor in [0.55, 1.0]
  double burst_scale = 1.0;       // Burst window scale factor in [0.50, 1.0]
  double alpha = 0.0;
  int consecutive_ce_reports = 0;
};

class L4sEcnController {
 public:
  static constexpr double kEwmaGainDown = 1.0 / 16.0;
  static constexpr double kEwmaGainUp = 0.25;
  static constexpr double kHighDensityCeThreshold = 0.05;
  static constexpr double kSingleReportHighCeThreshold = 0.15;
  static constexpr double kMinRateScale = 0.55;
  static constexpr double kMaxRateScale = 0.95;
  static constexpr TimeDelta kMinBackoffInterval = TimeDelta::Millis(20);
  static constexpr TimeDelta kMaxBackoffInterval = TimeDelta::Millis(100);
  static constexpr TimeDelta kCongestionHoldDuration = TimeDelta::Millis(200);

  void Reset() {
    alpha_ = 0.0;
    consecutive_ce_reports_ = 0;
    total_ce_packets_ = 0;
    total_ect_packets_ = 0;
    last_backoff_time_ = Timestamp::MinusInfinity();
    congested_until_ = Timestamp::MinusInfinity();
  }

  L4sEcnDecision OnFeedback(Timestamp now, TimeDelta rtt,
                            size_t received_packets, size_t ect_packets,
                            size_t ce_packets) {
    L4sEcnDecision decision;
    if (received_packets == 0 || (ect_packets == 0 && ce_packets == 0)) {
      return decision;
    }

    const size_t denom = std::max(ect_packets, ce_packets);
    total_ect_packets_ += denom;
    total_ce_packets_ += ce_packets;
    decision.ecn_active = true;

    const double instant_ce =
        static_cast<double>(ce_packets) / static_cast<double>(denom);
    const double gain = instant_ce > alpha_ ? kEwmaGainUp : kEwmaGainDown;
    alpha_ = (1.0 - gain) * alpha_ + gain * instant_ce;
    alpha_ = std::clamp(alpha_, 0.0, 1.0);

    if (ce_packets > 0) {
      ++consecutive_ce_reports_;
      decision.should_shrink_burst = true;
      decision.burst_scale =
          std::clamp(1.0 - 0.6 * std::max(alpha_, instant_ce), 0.50, 0.90);
      if (now.IsFinite()) {
        congested_until_ = std::max(congested_until_, now + kCongestionHoldDuration);
      }

      const bool sustained_ce = consecutive_ce_reports_ >= 2;
      const bool high_density_ce =
          (ce_packets >= 2 && instant_ce >= kHighDensityCeThreshold) ||
          instant_ce >= kSingleReportHighCeThreshold;

      if (sustained_ce || high_density_ce) {
        const TimeDelta cooldown =
            (rtt.IsFinite() && rtt > TimeDelta::Zero())
                ? std::clamp(rtt, kMinBackoffInterval, kMaxBackoffInterval)
                : TimeDelta::Millis(40);
        const bool cooldown_elapsed =
            !last_backoff_time_.IsFinite() || !now.IsFinite() ||
            now < last_backoff_time_ || (now - last_backoff_time_) >= cooldown;
        if (cooldown_elapsed) {
          if (now.IsFinite()) last_backoff_time_ = now;
          // SCReAMv2 / DCTCP-inspired smooth multiplicative reduction:
          // scale = 1 - 0.5 * effective_alpha, bounded in [0.55, 0.95].
          const double effective_alpha =
              std::max(alpha_, sustained_ce ? std::max(instant_ce, 0.16)
                                            : instant_ce);
          decision.should_reduce_rate = true;
          decision.rate_scale =
              std::clamp(1.0 - 0.5 * effective_alpha, kMinRateScale, kMaxRateScale);
        }
      }
    } else {
      consecutive_ce_reports_ = 0;
      if (alpha_ < 0.005) {
        alpha_ = 0.0;
      }
    }

    decision.alpha = alpha_;
    decision.consecutive_ce_reports = consecutive_ce_reports_;
    return decision;
  }

  bool IsCongested(Timestamp now) const {
    return congested_until_.IsFinite() && now.IsFinite() &&
           now < congested_until_;
  }

  double alpha() const { return alpha_; }
  int consecutive_ce_reports() const { return consecutive_ce_reports_; }
  uint64_t total_ce_packets() const { return total_ce_packets_; }
  uint64_t total_ect_packets() const { return total_ect_packets_; }

 private:
  double alpha_ = 0.0;
  int consecutive_ce_reports_ = 0;
  uint64_t total_ce_packets_ = 0;
  uint64_t total_ect_packets_ = 0;
  Timestamp last_backoff_time_ = Timestamp::MinusInfinity();
  Timestamp congested_until_ = Timestamp::MinusInfinity();
};

// Tiered AIMD burst ceiling by measured RTT on healthy direct links:
// - <= 3 ms lossless LAN: 128 KB (whole-frame instant drain)
// - 3-15 ms clean lossless low-RTT WAN/Wi-Fi: up to 48 KB, strictly bounded by
//   pacing_rate * 8 ms so shallow home routers / Wi-Fi AP queues never overflow
// - <= 15 ms direct link with slight loss (fraction_loss in 1..4): immediately
//   steps back to 32 KB (still bounded by pacing_rate * 8 ms)
// - 15-25 ms direct links: 24 KB
// - relay, unknown RTT, > 25 ms, or >= 5 fraction_loss: conservative 63 KB cap.
inline DataSize ComputeAimdBurstCeiling(
    bool relay_path, TimeDelta rtt, uint8_t fraction_loss = 0,
    DataRate pacing_rate = DataRate::PlusInfinity()) {
  if (relay_path || fraction_loss >= 5 || !rtt.IsFinite() ||
      rtt <= TimeDelta::Zero() || rtt > kLowRttDirectMaxRtt) {
    return kDefaultMaxBurstSize;
  }
  if (fraction_loss == 0 && rtt <= kLanDirectMaxRtt) {
    return kAimdBurstCeiling;
  }
  if (rtt <= kLowRttWanDirectMaxRtt) {
    DataSize ceiling = (fraction_loss == 0)
                           ? kAimdBurstLowRttWanCeiling
                           : kAimdBurstLowRttWanLossyCeiling;
    if (pacing_rate.IsFinite() && pacing_rate > DataRate::Zero()) {
      const DataSize wire_time_cap = std::max(
          DataSize::Bytes(2'400),
          pacing_rate * kAimdBurstLowRttWanMaxDebtTime);
      ceiling = std::min(ceiling, wire_time_cap);
    }
    return ceiling;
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
// MTU. At baseline/unprobed MTU (<= 1200 B) while RS-FEC is emitting parity,
// stay within 1100 B so legacy peers and 1200 B paths never fragment. Once
// DPLPMTUD confirms a larger PMTU (> 1200 B), relax the rigid 1100 B clamp up
// to kFecExpandedPayloadLimit (1320 B) after reserving the 18 B MF\x01 FEC
// envelope (16 B header + 2 B length prefix) alongside IP/UDP/SRTP/RTP/FU
// overhead, keeping 100% compatibility with the MF\x01 wire header.
inline uint32_t ComputeVideoRtpMaxPayloadSize(
    uint32_t confirmed_wire_mtu, size_t network_overhead_bytes,
    bool enable_srtp, bool fec_active, uint32_t max_packetizer_payload,
    uint32_t min_payload = 900) {
  constexpr uint32_t kFecSafePayloadLimit = 1100;
  constexpr uint32_t kFecExpandedPayloadLimit = 1320;
  constexpr uint32_t kBaselineWireMtu = 1200;
  // 12 B RTP + 8 B AST extension + 2 B RTX OSN + 4 B codec FU + 2 B margin.
  constexpr size_t kRtpProtocolOverhead = 28;
  // 16 B MF\x01 FEC header + 2 B symbol length prefix.
  constexpr size_t kFecEnvelopeOverhead = 18;
  const size_t srtp_overhead = enable_srtp ? 16 : 0;
  const size_t fec_overhead = fec_active ? kFecEnvelopeOverhead : 0;
  const size_t total_overhead =
      network_overhead_bytes + srtp_overhead + kRtpProtocolOverhead +
      fec_overhead;
  uint32_t derived = kFecSafePayloadLimit;
  if (confirmed_wire_mtu > total_overhead + min_payload) {
    derived = static_cast<uint32_t>(confirmed_wire_mtu - total_overhead);
  } else if (confirmed_wire_mtu > 0) {
    derived = min_payload;
  }
  uint32_t upper = max_packetizer_payload;
  if (fec_active) {
    const uint32_t fec_cap = (confirmed_wire_mtu > kBaselineWireMtu)
                                 ? kFecExpandedPayloadLimit
                                 : kFecSafePayloadLimit;
    upper = std::min(fec_cap, max_packetizer_payload);
  }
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
