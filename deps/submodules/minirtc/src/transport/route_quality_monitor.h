#ifndef _ROUTE_QUALITY_MONITOR_H_
#define _ROUTE_QUALITY_MONITOR_H_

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

  static RouteQualityConfig FromEnvironment();
};

struct RouteQualitySample {
  int64_t now_ms = 0;
  double rtt_ms = -1.0;
  double loss_rate = 0.0;
  uint64_t packets_rx = 0;
  uint64_t packets_tx = 0;
};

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
  void SetAvailableRelays(bool has_udp_relay, bool has_tcp_tls_relay);
  RouteAction SetManualPreference(RoutePreference pref, int64_t now_ms);
  RouteAction OnSample(const RouteQualitySample& sample);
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
