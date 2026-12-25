#ifndef _CONGESTION_CONTROL_H_
#define _CONGESTION_CONTROL_H_

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>

#include "acknowledged_bitrate_estimator_interface.h"
#include "alr_detector.h"
#include "api/transport/network_control.h"
#include "api/transport/network_types.h"
#include "bitrate_limits.h"
#include "delay_based_bwe.h"
#include "delivery_rate_limiter.h"
#include "pacing_policy.h"
#include "packet_loss_tracker.h"
#include "probe_bitrate_estimator.h"
#include "probe_controller.h"
#include "send_side_bandwidth_estimation.h"

namespace minirtc {

using namespace webrtc;

class CongestionControl {
 public:
  explicit CongestionControl(StartingBitrates starting_bitrates = {},
                             bool disable_receiver_padding_probing = true,
                             RelayQosConfig relay_config =
                                 RelayQosConfig::FromEnvironment(),
                             int max_network_bps = kDefaultMaxNetworkBitrateBps);
  ~CongestionControl();

 public:
  NetworkControlUpdate OnNetworkAvailability(NetworkAvailability msg);

  NetworkControlUpdate OnProcessInterval(ProcessInterval msg);

  NetworkControlUpdate OnTransportPacketsFeedback(
      TransportPacketsFeedback report);

  void OnSentPacket(size_t bytes_sent, Timestamp at_time,
                    int probe_cluster_id = PacedPacketInfo::kNotAProbe,
                    bool is_video = false,
                    DataSize data_in_flight = DataSize::Zero(),
                    bool is_keyframe = false);

  void HoldProbesUntil(Timestamp until) {
    probe_controller_->HoldProbesUntil(until);
  }
  void OnProbeCompleted(int cluster_id, int sent_packets, Timestamp at_time);
  void OnProbeAborted(int cluster_id, Timestamp at_time, const char* reason);
  void OnVideoSendPaused(bool paused, Timestamp at_time);
  void SetMaxTotalAllocatedBitrate(DataRate bitrate);
  // Sum of active video stream quality ceilings; when set, ALR and untested
  // queue checks evaluate against min(network_target, video_ceiling) so a
  // full-rate 20 Mbps stream does not stay trapped in ALR under a 125 Mbps BWE.
  void SetVideoRateCeiling(DataRate ceiling);
  std::optional<DataRate> AcknowledgedBitrate() const {
    return acknowledged_bitrate_estimator_
               ? acknowledged_bitrate_estimator_->bitrate()
               : std::nullopt;
  }
  DataRate StableTargetRate() const { return last_stable_target_rate_; }
  PacerConfig GetPacingRates(Timestamp at_time) const;
  // Read on the controller queue before posting an encoder allocation.
  std::optional<DataRate> VideoResumeLimit(Timestamp at_time) const;
  // Tightest active temporary pacing cap (resume or ALR throttle) below the
  // network target rate, used to keep encoder bitrates aligned with the pacer.
  std::optional<DataRate> VideoPacingLimit(Timestamp at_time) const;

  NetworkControlUpdate SetRelayPath(bool relay_path, Timestamp at_time,
                                    bool route_changed = false,
                                    bool lan_direct = false,
                                    bool host_lan_pair = false);

  // One-shot startup promotion when ICE selected-pair had no STUN RTT sample
  // (`rtt_us == 0`) and early lossless feedback/RTT within the first 500 ms
  // confirms a LAN path.
  NetworkControlUpdate PromoteLanStartupBitrate(Timestamp at_time,
                                                TimeDelta measured_rtt);

  bool IsOverusing() const {
    return delay_based_bwe_->last_state() == BandwidthUsage::kBwOverusing;
  }

  double L4sEcnAlpha() const { return l4s_ecn_controller_.alpha(); }
  uint64_t L4sEcnCePackets() const {
    return l4s_ecn_controller_.total_ce_packets();
  }

  void MaybeTriggerOnNetworkChanged(NetworkControlUpdate* update,
                                    Timestamp at_time);

 private:
  void ClampConstraints();
  std::vector<ProbeClusterConfig> ResetConstraints(
      TargetRateConstraints new_constraints);
  void UpdatePacketLoss(Timestamp at_time);
  void ResetDirectFeedback();
  bool TryPromoteLanStartupLocked(Timestamp at_time, TimeDelta measured_rtt);
  DataRate EffectiveAlrTargetRate(DataRate target_rate) const;

 private:
  const RelayQosConfig relay_config_;
  const bool wait_for_video_;
  const std::unique_ptr<ProbeController> probe_controller_;

  std::unique_ptr<SendSideBandwidthEstimation> bandwidth_estimation_;
  std::unique_ptr<AlrDetector> alr_detector_;
  std::unique_ptr<ProbeBitrateEstimator> probe_bitrate_estimator_;
  std::unique_ptr<DelayBasedBwe> delay_based_bwe_;
  std::unique_ptr<AcknowledgedBitrateEstimatorInterface>
      acknowledged_bitrate_estimator_;

  std::optional<TargetRateConstraints> initial_constraints_;
  StartingBitrates starting_bitrates_;

  DataRate min_target_rate_ = DataRate::Zero();
  DataRate min_data_rate_ = DataRate::Zero();
  DataRate max_data_rate_ = DataRate::PlusInfinity();
  std::optional<DataRate> starting_rate_;

  Timestamp next_loss_update_ = Timestamp::MinusInfinity();
  int lost_packets_since_last_loss_update_ = 0;
  int expected_packets_since_last_loss_update_ = 0;
  PacketLossTracker loss_tracker_;

  struct PendingProbe {
    int id;
    DataRate bitrate;
  };
  std::optional<PendingProbe> pending_relay_probe_;

  std::deque<int64_t> feedback_max_rtts_;

  DataRate last_loss_based_target_rate_;
  DataRate last_pushback_target_rate_ = DataRate::Zero();
  DataRate last_stable_target_rate_ = DataRate::Zero();
  double last_cwnd_reduce_ratio_ = 0.0;
  std::optional<DataRate> video_rate_ceiling_;
  LossBasedState last_loss_base_state_ = LossBasedState::kDelayBasedEstimate;

  uint8_t last_estimated_fraction_loss_ = 0;
  Timestamp burst_hold_until_ = Timestamp::MinusInfinity();
  Timestamp alr_queue_until_ = Timestamp::MinusInfinity();
  DeliveryRateLimiter delivery_limiter_;
  L4sEcnController l4s_ecn_controller_;
  L4sEcnDecision last_l4s_ecn_decision_;
  DataRate alr_pacing_limit_ = DataRate::PlusInfinity();
  bool burst_hold_active_ = false;
  TimeDelta last_estimated_round_trip_time_ = TimeDelta::PlusInfinity();
  Timestamp last_feedback_time_ = Timestamp::MinusInfinity();
  TimeDelta last_wire_rtt_ = TimeDelta::PlusInfinity();
  TimeDelta direct_min_rtt_ = TimeDelta::PlusInfinity();
  Timestamp direct_low_rtt_at_ = Timestamp::MinusInfinity();
  TimeDelta last_max_hold_back_window_ = TimeDelta::Millis(5);
  DataSize last_max_burst_size_ = DataSize::Bytes(63 * 1000);
  bool last_adaptive_burst_enabled_ = false;
  bool last_burst_backoff_ = false;
  bool last_transient_rtt_spike_ = false;
  Timestamp last_unsettled_loss_at_ = Timestamp::MinusInfinity();
  Timestamp clean_direct_since_ = Timestamp::MinusInfinity();
  Timestamp last_video_send_ = Timestamp::MinusInfinity();
  Timestamp resume_until_ = Timestamp::MinusInfinity();
  Timestamp first_video_send_ = Timestamp::MinusInfinity();

  bool previously_in_alr_ = false;
  bool last_reported_in_alr_ = false;
  bool relay_path_ = false;
  bool lan_direct_path_ = false;
  bool host_lan_pair_ = false;
  bool lan_startup_promoted_ = false;
  Timestamp route_started_at_ = Timestamp::MinusInfinity();
  std::optional<BandwidthLimitedCause> last_probe_limited_cause_;
  Timestamp last_diagnostic_time_ = Timestamp::MinusInfinity();
  DataSize outstanding_data_ = DataSize::Zero();
  std::optional<DataSize> current_data_window_;
  double encoding_rate_ratio_ = 1.0;
};
}  // namespace minirtc

#endif
