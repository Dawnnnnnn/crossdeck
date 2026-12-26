#ifndef _ROUTE_QUALITY_MONITOR_H_
#define _ROUTE_QUALITY_MONITOR_H_

#include <cmath>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

namespace minirtc {

enum class RouteTier : uint8_t { P2P = 0, RelayUdp = 1, RelayTcpTls = 2 };

enum class RoutePreference : uint8_t {
  Auto = 0,
  ForceP2P = 1,
  ForceRelayUdp = 2,
  ForceRelayTcpTls = 3
};

enum class RouteActionType : uint8_t {
  None = 0,
  SwitchToRelayUdp = 1,
  SwitchToRelayTcpTls = 2,
  ProbeUpgradeToP2P = 3
};

const char* RouteTierName(RouteTier tier);
const char* RoutePreferenceName(RoutePreference pref);

struct RouteQualityConfig {
  bool enabled = true;
  double max_loss_rate = 0.10;
  double max_rtt_ms = 200.0;
  uint32_t bad_samples_threshold = 15;
  uint32_t window_size = 20;
  int64_t grace_period_ms = 5000;
  int64_t upgrade_cooldown_ms = 120000;
  int64_t max_upgrade_cooldown_ms = 300000;
  uint32_t min_packets_for_loss = 5;
  // 4.0s silent blackhole protection: if P2P is actively
  // transmitting after having received packets, but receives 0 packets for >=
  // silent_blackhole_ms, immediately fail over to relay without waiting for the
  // 15-sample loss/RTT window. Set to 0 to disable.
  int64_t silent_blackhole_ms = 4000;
  // Continuous periodic P2P upgrade base interval while on relay without active
  // degradation lock, with exponential backoff (15s -> 30s -> 60s -> 120s ->
  // 180s). Set to 0 to disable periodic probing without prior degrade.
  int64_t relay_periodic_upgrade_ms = 15000;
  int64_t max_relay_periodic_upgrade_ms = 180000;

  static RouteQualityConfig FromEnvironment();
};

struct RouteQualitySample {
  int64_t now_ms = 0;
  double rtt_ms = -1.0;
  double loss_rate = 0.0;
  uint64_t packets_rx = 0;
  uint64_t packets_tx = 0;
  // Authenticated inbound control/feedback packets (e.g., verified RTCP/SRTCP
  // and SRTP-authenticated DataAck RTP) received during this sampling interval.
  // Strictly isolated from `packets_rx` so it never contaminates
  // `min_packets_for_loss` RTP loss-degradation thresholds.
  uint64_t control_packets_rx = 0;
};

// Pure SEC-P1-01 gate determining whether an inbound RTCP/SRTCP packet is
// authenticated and valid enough to count toward inbound control liveness.
inline bool ShouldCountVerifiedRtcpControlPacket(bool enable_srtp,
                                                 bool srtp_active,
                                                 bool srtcp_enabled,
                                                 bool srtcp_decrypt_ok,
                                                 bool parse_rtcp_ok) {
  if (enable_srtp && !srtp_active) {
    return false;
  }
  if (enable_srtp && srtcp_enabled && !srtcp_decrypt_ok) {
    return false;
  }
  return parse_rtcp_ok;
}

// Pure SEC-P1-01 gate determining whether an inbound DataAck RTP packet is
// authenticated enough to count toward inbound control liveness.
inline bool ShouldCountVerifiedDataAckPacket(bool enable_srtp, bool srtp_active,
                                             bool audio_data_srtp_enabled,
                                             bool srtp_decrypt_ok) {
  if (enable_srtp) {
    return srtp_active && audio_data_srtp_enabled && srtp_decrypt_ok;
  }
  return true;
}

// Pure delta-construction helper shared by IceTransport and unit tests.
// Computes per-interval RTP and authenticated control packet deltas without
// unsigned underflow across resets and derives the clamped loss rate.
inline RouteQualitySample BuildRouteQualitySample(
    int64_t now_ms, double rtt_ms, float video_loss_rate, float total_loss_rate,
    uint32_t cur_packets_rx, uint32_t cur_packets_tx,
    uint64_t cur_control_packets_rx, uint32_t& prev_packets_rx,
    uint32_t& prev_packets_tx, uint64_t& prev_control_packets_rx) {
  RouteQualitySample sample;
  sample.now_ms = now_ms;
  sample.rtt_ms = std::isfinite(rtt_ms) ? rtt_ms : -1.0;
  const double raw_loss = static_cast<double>(
      video_loss_rate > 0.0f ? video_loss_rate : total_loss_rate);
  if (!std::isfinite(raw_loss) || raw_loss < 0.0) {
    sample.loss_rate = 0.0;
  } else if (raw_loss > 1.0) {
    sample.loss_rate = 1.0;
  } else {
    sample.loss_rate = raw_loss;
  }
  sample.packets_rx = (cur_packets_rx >= prev_packets_rx)
                          ? static_cast<uint64_t>(cur_packets_rx - prev_packets_rx)
                          : static_cast<uint64_t>(cur_packets_rx);
  sample.packets_tx = (cur_packets_tx >= prev_packets_tx)
                          ? static_cast<uint64_t>(cur_packets_tx - prev_packets_tx)
                          : static_cast<uint64_t>(cur_packets_tx);
  sample.control_packets_rx =
      (cur_control_packets_rx >= prev_control_packets_rx)
          ? (cur_control_packets_rx - prev_control_packets_rx)
          : cur_control_packets_rx;
  prev_packets_rx = cur_packets_rx;
  prev_packets_tx = cur_packets_tx;
  prev_control_packets_rx = cur_control_packets_rx;
  return sample;
}

struct RouteAction {
  RouteActionType type = RouteActionType::None;
  RouteTier target_tier = RouteTier::P2P;
  std::string reason;
};

struct RouteMonitorSnapshot {
  RouteTier current_tier = RouteTier::P2P;
  RoutePreference preference = RoutePreference::Auto;
  uint32_t bad_samples_in_window = 0;
  uint32_t window_samples = 0;
  uint32_t degrade_count = 0;
  uint32_t recovery_probe_count = 0;
  double last_rtt_ms = -1.0;
  double baseline_rtt_ms = -1.0;
  double last_loss_rate = 0.0;
  std::string last_degrade_reason;
  int64_t next_upgrade_probe_ms = 0;
};

class RouteQualityMonitor {
 public:
  explicit RouteQualityMonitor(
      RouteQualityConfig config = RouteQualityConfig::FromEnvironment());

  RouteQualityMonitor(const RouteQualityMonitor&) = delete;
  RouteQualityMonitor& operator=(const RouteQualityMonitor&) = delete;

  void OnRouteChanged(RouteTier actual_tier, int64_t now_ms, bool has_udp_relay,
                      bool has_tcp_tls_relay);
  void OnNetworkChanged(int64_t now_ms);
  void SetAvailableRelays(bool has_udp_relay, bool has_tcp_tls_relay);
  RouteAction SetManualPreference(RoutePreference pref, int64_t now_ms);
  RouteAction OnSample(const RouteQualitySample& sample);
  // Called when a periodic-upgrade probe was skipped because an active P2P
  // punch/rebind probe was already in flight: rolls back the exponential
  // backoff step and schedules a short retry (default 4s) instead of waiting
  // 30s-120s.
  void OnPeriodicUpgradeSkipped(int64_t now_ms, int64_t retry_delay_ms = 4000);
  // Optional stagger offset (ms) added to the first periodic relay-to-P2P
  // upgrade trigger (e.g. +5000ms on Answer side to prevent dual-side conflict).
  void SetPeriodicUpgradeInitialOffsetMs(int64_t offset_ms);
  void Reset(int64_t now_ms);
  RouteMonitorSnapshot Snapshot() const;

 private:
  struct SampleFlags {
    bool bad = false;
    bool loss_bad = false;
    bool rtt_bad = false;
  };

  void ClearWindowLocked();
  int64_t ComputeCooldownMsLocked(uint32_t backoff_count) const;
  int64_t ComputePeriodicUpgradeDelayMsLocked(uint32_t backoff_count) const;
  std::string ResolveDegradeReasonLocked() const;

  mutable std::mutex mutex_;
  RouteQualityConfig config_;
  RouteTier current_tier_ = RouteTier::P2P;
  RoutePreference preference_ = RoutePreference::Auto;
  bool has_udp_relay_ = false;
  bool has_tcp_tls_relay_ = false;

  int64_t route_entered_ms_ = 0;
  int64_t p2p_stable_since_ms_ = 0;
  bool has_p2p_stable_since_ = false;
  bool seen_rx_on_current_route_ = false;
  int64_t last_rx_activity_ms_ = 0;
  int64_t next_periodic_relay_upgrade_ms_ = 0;
  int64_t next_network_change_upgrade_ms_ = 0;
  uint32_t periodic_upgrade_backoff_count_ = 0;
  int64_t periodic_upgrade_initial_offset_ms_ = 0;
  double baseline_rtt_ms_ = -1.0;
  uint32_t baseline_rtt_samples_ = 0;

  std::deque<SampleFlags> window_;
  uint32_t bad_samples_in_window_ = 0;
  uint32_t loss_bad_samples_in_window_ = 0;
  uint32_t rtt_bad_samples_in_window_ = 0;

  uint32_t degrade_count_ = 0;
  uint32_t backoff_count_ = 0;
  uint32_t recovery_probe_count_ = 0;
  double last_rtt_ms_ = -1.0;
  double last_loss_rate_ = 0.0;
  std::string last_degrade_reason_;
  int64_t next_upgrade_probe_ms_ = 0;
};

}  // namespace minirtc

#endif  // _ROUTE_QUALITY_MONITOR_H_
