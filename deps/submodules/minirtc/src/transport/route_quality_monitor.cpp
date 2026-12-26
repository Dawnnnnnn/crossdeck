#include "route_quality_monitor.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>

namespace minirtc {

namespace {

constexpr int64_t kP2PStableResetMs = 60000;
constexpr int64_t kNetworkChangeUpgradeDebounceMs = 1500;
constexpr double kRttBaselineSpikeMarginMs = 150.0;
constexpr double kExtremeRttMs = 600.0;
constexpr double kMaxHealthyBaselineRttMs = 450.0;

std::string TrimAscii(const std::string& input) {
  size_t begin = 0;
  while (begin < input.size() &&
         std::isspace(static_cast<unsigned char>(input[begin])) != 0) {
    ++begin;
  }
  size_t end = input.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(input[end - 1])) != 0) {
    --end;
  }
  return input.substr(begin, end - begin);
}

std::optional<std::string> ReadEnvString(const char* name) {
#ifdef _WIN32
  char* raw = nullptr;
  size_t len = 0;
  if (_dupenv_s(&raw, &len, name) != 0 || raw == nullptr) {
    return std::nullopt;
  }
  std::string value(raw);
  std::free(raw);
#else
  const char* raw = std::getenv(name);
  if (raw == nullptr) {
    return std::nullopt;
  }
  std::string value(raw);
#endif
  value = TrimAscii(value);
  if (value.empty()) {
    return std::nullopt;
  }
  return value;
}

std::optional<bool> ParseEnvBool(const std::string& value) {
  std::string lower = value;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (lower == "0" || lower == "false" || lower == "off" || lower == "no") {
    return false;
  }
  if (lower == "1" || lower == "true" || lower == "on" || lower == "yes") {
    return true;
  }
  return std::nullopt;
}

std::optional<double> ParseEnvDouble(const std::string& value) {
  errno = 0;
  char* end = nullptr;
  const double parsed = std::strtod(value.c_str(), &end);
  if (errno == ERANGE || end != value.c_str() + value.size() ||
      !std::isfinite(parsed)) {
    return std::nullopt;
  }
  return parsed;
}

std::optional<uint32_t> ParseEnvUint32(const std::string& value) {
  uint32_t parsed = 0;
  const char* begin = value.data();
  const char* end = begin + value.size();
  const auto res = std::from_chars(begin, end, parsed);
  if (res.ec != std::errc{} || res.ptr != end) {
    return std::nullopt;
  }
  return parsed;
}

std::optional<int64_t> ParseEnvInt64(const std::string& value) {
  int64_t parsed = 0;
  const char* begin = value.data();
  const char* end = begin + value.size();
  const auto res = std::from_chars(begin, end, parsed);
  if (res.ec != std::errc{} || res.ptr != end) {
    return std::nullopt;
  }
  return parsed;
}

RouteQualityConfig SanitizeConfig(RouteQualityConfig config) {
  if (!std::isfinite(config.max_loss_rate) || config.max_loss_rate < 0.0 ||
      config.max_loss_rate > 1.0) {
    config.max_loss_rate =
        std::isfinite(config.max_loss_rate)
            ? (std::clamp)(config.max_loss_rate, 0.0, 1.0)
            : 0.10;
  }
  if (!std::isfinite(config.max_rtt_ms) || config.max_rtt_ms < 0.0) {
    config.max_rtt_ms = 200.0;
  }
  if (config.bad_samples_threshold == 0) {
    config.bad_samples_threshold = 1;
  }
  if (config.window_size == 0) {
    config.window_size = 1;
  }
  if (config.window_size < config.bad_samples_threshold) {
    config.window_size = config.bad_samples_threshold;
  }
  if (config.grace_period_ms < 0) {
    config.grace_period_ms = 0;
  }
  if (config.upgrade_cooldown_ms < 0) {
    config.upgrade_cooldown_ms = 0;
  }
  if (config.max_upgrade_cooldown_ms < config.upgrade_cooldown_ms) {
    config.max_upgrade_cooldown_ms = config.upgrade_cooldown_ms;
  }
  if (config.silent_blackhole_ms < 0) {
    config.silent_blackhole_ms = 0;
  }
  if (config.relay_periodic_upgrade_ms < 0) {
    config.relay_periodic_upgrade_ms = 0;
  }
  if (config.max_relay_periodic_upgrade_ms < config.relay_periodic_upgrade_ms) {
    config.max_relay_periodic_upgrade_ms = config.relay_periodic_upgrade_ms;
  }
  return config;
}

double ClampLossRate(double loss_rate) {
  if (std::isnan(loss_rate)) {
    return 0.0;
  }
  return (std::clamp)(loss_rate, 0.0, 1.0);
}

}  // namespace

const char* RouteTierName(RouteTier tier) {
  switch (tier) {
    case RouteTier::P2P:
      return "p2p";
    case RouteTier::RelayUdp:
      return "relay-udp";
    case RouteTier::RelayTcpTls:
      return "relay-tcp-tls";
  }
  return "unknown";
}

const char* RoutePreferenceName(RoutePreference pref) {
  switch (pref) {
    case RoutePreference::Auto:
      return "auto";
    case RoutePreference::ForceP2P:
      return "force-p2p";
    case RoutePreference::ForceRelayUdp:
      return "force-relay-udp";
    case RoutePreference::ForceRelayTcpTls:
      return "force-relay-tcp-tls";
  }
  return "unknown";
}

RouteQualityConfig RouteQualityConfig::FromEnvironment() {
  RouteQualityConfig config;

  if (const auto raw = ReadEnvString("MINIRTC_ROUTE_AUTO_DEGRADE")) {
    if (const auto parsed = ParseEnvBool(*raw)) {
      config.enabled = *parsed;
    }
  }
  if (const auto raw = ReadEnvString("MINIRTC_ROUTE_MAX_LOSS_PCT")) {
    if (const auto parsed = ParseEnvDouble(*raw);
        parsed && *parsed > 0.0 && *parsed <= 100.0) {
      config.max_loss_rate = *parsed / 100.0;
    }
  }
  if (const auto raw = ReadEnvString("MINIRTC_ROUTE_MAX_RTT_MS")) {
    if (const auto parsed = ParseEnvDouble(*raw); parsed && *parsed > 0.0) {
      config.max_rtt_ms = *parsed;
    }
  }
  if (const auto raw = ReadEnvString("MINIRTC_ROUTE_BAD_SAMPLES")) {
    if (const auto parsed = ParseEnvUint32(*raw); parsed && *parsed > 0) {
      config.bad_samples_threshold = *parsed;
      if (config.window_size < config.bad_samples_threshold) {
        config.window_size = config.bad_samples_threshold;
      }
    }
  }
  if (const auto raw = ReadEnvString("MINIRTC_ROUTE_UPGRADE_COOLDOWN_MS")) {
    if (const auto parsed = ParseEnvInt64(*raw); parsed && *parsed >= 0) {
      config.upgrade_cooldown_ms = *parsed;
      if (config.max_upgrade_cooldown_ms < config.upgrade_cooldown_ms) {
        config.max_upgrade_cooldown_ms = config.upgrade_cooldown_ms;
      }
    }
  }
  if (const auto raw = ReadEnvString("MINIRTC_ROUTE_SILENT_BLACKHOLE_MS")) {
    if (const auto parsed = ParseEnvInt64(*raw); parsed && *parsed >= 0) {
      config.silent_blackhole_ms = *parsed;
    }
  }
  if (const auto raw = ReadEnvString("MINIRTC_ROUTE_RELAY_UPGRADE_MS")) {
    if (const auto parsed = ParseEnvInt64(*raw); parsed && *parsed >= 0) {
      config.relay_periodic_upgrade_ms = *parsed;
      if (config.max_relay_periodic_upgrade_ms <
          config.relay_periodic_upgrade_ms) {
        config.max_relay_periodic_upgrade_ms =
            config.relay_periodic_upgrade_ms;
      }
    }
  }

  return SanitizeConfig(config);
}

RouteQualityMonitor::RouteQualityMonitor(RouteQualityConfig config)
    : config_(SanitizeConfig(config)) {}

void RouteQualityMonitor::OnRouteChanged(RouteTier actual_tier, int64_t now_ms,
                                         bool has_udp_relay,
                                         bool has_tcp_tls_relay) {
  std::lock_guard<std::mutex> lock(mutex_);
  const RouteTier prev_tier = current_tier_;
  current_tier_ = actual_tier;
  has_udp_relay_ = has_udp_relay;
  has_tcp_tls_relay_ = has_tcp_tls_relay;
  route_entered_ms_ = now_ms;
  baseline_rtt_ms_ = -1.0;
  baseline_rtt_samples_ = 0;
  ClearWindowLocked();

  if (actual_tier == RouteTier::P2P) {
    p2p_stable_since_ms_ = now_ms;
    has_p2p_stable_since_ = true;
    next_upgrade_probe_ms_ = 0;
    next_periodic_relay_upgrade_ms_ = 0;
    next_network_change_upgrade_ms_ = 0;
    periodic_upgrade_backoff_count_ = 0;
  } else {
    has_p2p_stable_since_ = false;
    // Keep any active periodic/network-change P2P upgrade schedule intact when
    // stepping internally between relay transports (RelayUdp <-> RelayTcpTls).
    if (prev_tier == RouteTier::P2P || next_periodic_relay_upgrade_ms_ == 0) {
      periodic_upgrade_backoff_count_ = 0;
      next_periodic_relay_upgrade_ms_ =
          config_.relay_periodic_upgrade_ms > 0
              ? (now_ms + config_.relay_periodic_upgrade_ms +
                 periodic_upgrade_initial_offset_ms_)
              : 0;
    }
  }
  seen_rx_on_current_route_ = false;
  last_rx_activity_ms_ = now_ms;
}

void RouteQualityMonitor::OnNetworkChanged(int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  // Strictly preserve ForceRelay / ForceP2P manual locking semantics.
  if (!config_.enabled || preference_ != RoutePreference::Auto) {
    return;
  }
  ClearWindowLocked();
  baseline_rtt_ms_ = -1.0;
  baseline_rtt_samples_ = 0;
  route_entered_ms_ = now_ms;
  last_rx_activity_ms_ = now_ms;

  if (current_tier_ == RouteTier::P2P) {
    // Already on P2P: refresh grace window without resetting to degraded.
    seen_rx_on_current_route_ = false;
    return;
  }

  // Currently on Relay (Auto mode): immediately clear degrade/backoff/cooldown
  // state and schedule a short-debounce ProbeUpgradeToP2P.
  degrade_count_ = 0;
  backoff_count_ = 0;
  last_degrade_reason_.clear();
  next_upgrade_probe_ms_ = 0;
  periodic_upgrade_backoff_count_ = 0;
  const int64_t scheduled_ms = now_ms + kNetworkChangeUpgradeDebounceMs;
  next_network_change_upgrade_ms_ = scheduled_ms;
  if (config_.relay_periodic_upgrade_ms > 0) {
    next_periodic_relay_upgrade_ms_ = scheduled_ms;
  }
}

void RouteQualityMonitor::SetAvailableRelays(bool has_udp_relay,
                                             bool has_tcp_tls_relay) {
  std::lock_guard<std::mutex> lock(mutex_);
  has_udp_relay_ = has_udp_relay;
  has_tcp_tls_relay_ = has_tcp_tls_relay;
}

RouteAction RouteQualityMonitor::SetManualPreference(RoutePreference pref,
                                                     int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  const RoutePreference prev_pref = preference_;
  preference_ = pref;
  ClearWindowLocked();

  switch (pref) {
    case RoutePreference::ForceRelayUdp:
      next_network_change_upgrade_ms_ = 0;
      if (current_tier_ != RouteTier::RelayUdp && has_udp_relay_) {
        return {RouteActionType::SwitchToRelayUdp, RouteTier::RelayUdp,
                "manual"};
      }
      return {RouteActionType::None, current_tier_, ""};

    case RoutePreference::ForceRelayTcpTls:
      next_network_change_upgrade_ms_ = 0;
      if (current_tier_ != RouteTier::RelayTcpTls && has_tcp_tls_relay_) {
        return {RouteActionType::SwitchToRelayTcpTls, RouteTier::RelayTcpTls,
                "manual"};
      }
      return {RouteActionType::None, current_tier_, ""};

    case RoutePreference::ForceP2P:
      if (current_tier_ != RouteTier::P2P) {
        return {RouteActionType::ProbeUpgradeToP2P, RouteTier::P2P, "manual"};
      }
      return {RouteActionType::None, current_tier_, ""};

    case RoutePreference::Auto: {
      if (prev_pref != RoutePreference::Auto) {
        route_entered_ms_ = now_ms;
        if (current_tier_ == RouteTier::P2P) {
          p2p_stable_since_ms_ = now_ms;
          has_p2p_stable_since_ = true;
        }
      }
      if (current_tier_ != RouteTier::P2P) {
        const bool was_manually_locked_to_relay =
            prev_pref == RoutePreference::ForceRelayUdp ||
            prev_pref == RoutePreference::ForceRelayTcpTls;
        const bool cooldown_elapsed =
            degrade_count_ > 0 && next_upgrade_probe_ms_ > 0 &&
            now_ms >= next_upgrade_probe_ms_;
        if (was_manually_locked_to_relay || cooldown_elapsed) {
          if (cooldown_elapsed) {
            const int64_t cooldown =
                ComputeCooldownMsLocked(backoff_count_ > 0 ? backoff_count_ : 1);
            next_upgrade_probe_ms_ = cooldown > 0 ? (now_ms + cooldown) : 0;
          }
          return {RouteActionType::ProbeUpgradeToP2P, RouteTier::P2P, "manual"};
        }
      }
      return {RouteActionType::None, current_tier_, ""};
    }
  }
  return {RouteActionType::None, current_tier_, ""};
}

RouteAction RouteQualityMonitor::OnSample(const RouteQualitySample& sample) {
  std::lock_guard<std::mutex> lock(mutex_);

  const double loss_rate = ClampLossRate(sample.loss_rate);
  const double rtt_ms = std::isfinite(sample.rtt_ms) ? sample.rtt_ms : -1.0;
  last_loss_rate_ = loss_rate;
  last_rtt_ms_ = rtt_ms;

  if (preference_ != RoutePreference::Auto || !config_.enabled) {
    return {RouteActionType::None, current_tier_, ""};
  }

  const bool in_grace_period =
      config_.grace_period_ms > 0 &&
      (sample.now_ms < route_entered_ms_ ||
       sample.now_ms - route_entered_ms_ < config_.grace_period_ms);

  const uint64_t min_packets = config_.min_packets_for_loss;
  // `loss_rate` measures inbound RTP sequence gaps; only inbound RTP packet
  // volume may gate it so outbound-heavy streams with tiny inbound traffic
  // never trigger false loss degradation.
  const bool enough_packets = (sample.packets_rx >= min_packets);
  const bool loss_bad = enough_packets && loss_rate >= config_.max_loss_rate;

  // Learn rolling healthy baseline RTT on P2P so steady-state 250-400ms
  // 0%-loss WAN links are never falsely downgraded to relay, while sudden RTT
  // spikes (e.g., 2ms -> 280ms) or extreme >600ms spikes still degrade.
  if (current_tier_ == RouteTier::P2P && rtt_ms > 0.0 &&
      rtt_ms <= kMaxHealthyBaselineRttMs && !loss_bad) {
    if (baseline_rtt_samples_ == 0) {
      baseline_rtt_ms_ = rtt_ms;
      baseline_rtt_samples_ = 1;
    } else if ((in_grace_period || baseline_rtt_samples_ < 3) &&
               rtt_ms <= baseline_rtt_ms_ + kRttBaselineSpikeMarginMs) {
      baseline_rtt_ms_ = 0.7 * baseline_rtt_ms_ + 0.3 * rtt_ms;
      ++baseline_rtt_samples_;
    } else if (!in_grace_period && rtt_ms < baseline_rtt_ms_) {
      baseline_rtt_ms_ = 0.9 * baseline_rtt_ms_ + 0.1 * rtt_ms;
    }
  }

  const double effective_rtt_threshold =
      (baseline_rtt_samples_ > 0)
          ? (std::max)(config_.max_rtt_ms,
                       baseline_rtt_ms_ + kRttBaselineSpikeMarginMs)
          : config_.max_rtt_ms;
  const bool raw_rtt_bad =
      rtt_ms >= 0.0 &&
      (rtt_ms > kExtremeRttMs || rtt_ms >= effective_rtt_threshold);
  // Avoid blind RelayUdp -> RelayTcpTls cascade when RelayUdp is not losing
  // packets (switching steady high-RTT UDP relay to TCP/TLS only adds HoL).
  const bool rtt_bad =
      (current_tier_ == RouteTier::RelayUdp) ? false : raw_rtt_bad;
  const bool bad = loss_bad || rtt_bad;

  if (current_tier_ == RouteTier::P2P) {
    if (bad) {
      p2p_stable_since_ms_ = sample.now_ms;
      has_p2p_stable_since_ = true;
    } else if (!has_p2p_stable_since_) {
      p2p_stable_since_ms_ = sample.now_ms;
      has_p2p_stable_since_ = true;
    } else if ((backoff_count_ > 0 || degrade_count_ > 0) &&
               sample.now_ms >= p2p_stable_since_ms_ &&
               sample.now_ms - p2p_stable_since_ms_ >= kP2PStableResetMs) {
      degrade_count_ = 0;
      backoff_count_ = 0;
      last_degrade_reason_.clear();
      p2p_stable_since_ms_ = sample.now_ms;
    }
  }

  // Track inbound activity for silent blackhole detection on P2P paths.
  // Asymmetric remote-desktop hosts continuously push video/audio RTP while the
  // idle controller only sends authenticated RTCP/SRTCP feedback and
  // Receiver-RTT probes. Count verified control traffic or a valid RTT sample
  // as inbound liveness without feeding it into RTP loss-rate thresholds.
  const bool has_inbound_activity =
      (sample.packets_rx > 0) || (sample.control_packets_rx > 0) ||
      (rtt_ms >= 0.0);
  if (has_inbound_activity) {
    seen_rx_on_current_route_ = true;
    last_rx_activity_ms_ = sample.now_ms;
  }
  if (!in_grace_period && current_tier_ == RouteTier::P2P &&
      config_.silent_blackhole_ms > 0 && seen_rx_on_current_route_ &&
      !has_inbound_activity && sample.packets_tx > 0 &&
      sample.now_ms >= last_rx_activity_ms_ &&
      sample.now_ms - last_rx_activity_ms_ >= config_.silent_blackhole_ms) {
    RouteActionType action_type = RouteActionType::None;
    RouteTier target_tier = current_tier_;
    if (has_udp_relay_) {
      action_type = RouteActionType::SwitchToRelayUdp;
      target_tier = RouteTier::RelayUdp;
    } else if (has_tcp_tls_relay_) {
      action_type = RouteActionType::SwitchToRelayTcpTls;
      target_tier = RouteTier::RelayTcpTls;
    }
    if (action_type != RouteActionType::None) {
      ClearWindowLocked();
      seen_rx_on_current_route_ = false;
      ++degrade_count_;
      ++backoff_count_;
      const int64_t cooldown = ComputeCooldownMsLocked(backoff_count_);
      next_upgrade_probe_ms_ = cooldown > 0 ? (sample.now_ms + cooldown) : 0;
      last_degrade_reason_ = "silent-blackhole";
      return {action_type, target_tier, "silent-blackhole"};
    }
  }

  if (!in_grace_period) {
    if (window_.size() >= config_.window_size) {
      const SampleFlags evicted = window_.front();
      window_.pop_front();
      if (evicted.bad) {
        --bad_samples_in_window_;
      }
      if (evicted.loss_bad) {
        --loss_bad_samples_in_window_;
      }
      if (evicted.rtt_bad) {
        --rtt_bad_samples_in_window_;
      }
    }

    window_.push_back(SampleFlags{bad, loss_bad, rtt_bad});
    if (bad) {
      ++bad_samples_in_window_;
    }
    if (loss_bad) {
      ++loss_bad_samples_in_window_;
    }
    if (rtt_bad) {
      ++rtt_bad_samples_in_window_;
    }

    if (bad_samples_in_window_ >= config_.bad_samples_threshold) {
      RouteActionType action_type = RouteActionType::None;
      RouteTier target_tier = current_tier_;

      if (current_tier_ == RouteTier::P2P) {
        if (has_udp_relay_) {
          action_type = RouteActionType::SwitchToRelayUdp;
          target_tier = RouteTier::RelayUdp;
        } else if (has_tcp_tls_relay_) {
          action_type = RouteActionType::SwitchToRelayTcpTls;
          target_tier = RouteTier::RelayTcpTls;
        }
      } else if (current_tier_ == RouteTier::RelayUdp) {
        if (has_tcp_tls_relay_) {
          action_type = RouteActionType::SwitchToRelayTcpTls;
          target_tier = RouteTier::RelayTcpTls;
        }
      }

      if (action_type != RouteActionType::None) {
        const std::string reason = ResolveDegradeReasonLocked();
        ClearWindowLocked();
        if (current_tier_ == RouteTier::P2P) {
          ++degrade_count_;
          ++backoff_count_;
          const int64_t cooldown = ComputeCooldownMsLocked(backoff_count_);
          next_upgrade_probe_ms_ =
              cooldown > 0 ? (sample.now_ms + cooldown) : 0;
          next_network_change_upgrade_ms_ = 0;
          last_degrade_reason_ = reason;
        }
        // Internal RelayUdp -> RelayTcpTls failover is fully decoupled from
        // P2P upgrade scheduling: never bump degrade_count_/backoff_count_,
        // never overwrite next_upgrade_probe_ms_, and never suppress
        // periodic-upgrade.
        return {action_type, target_tier, reason};
      }
    }
  }

  if ((current_tier_ == RouteTier::RelayUdp ||
       current_tier_ == RouteTier::RelayTcpTls) &&
      next_network_change_upgrade_ms_ > 0 &&
      sample.now_ms >= next_network_change_upgrade_ms_) {
    next_network_change_upgrade_ms_ = 0;
    ++recovery_probe_count_;
    periodic_upgrade_backoff_count_ = 0;
    next_periodic_relay_upgrade_ms_ =
        config_.relay_periodic_upgrade_ms > 0
            ? (sample.now_ms + config_.relay_periodic_upgrade_ms)
            : 0;
    return {RouteActionType::ProbeUpgradeToP2P, RouteTier::P2P,
            "network-changed"};
  }

  if ((current_tier_ == RouteTier::RelayUdp ||
       current_tier_ == RouteTier::RelayTcpTls) &&
      degrade_count_ > 0 && next_upgrade_probe_ms_ > 0 &&
      sample.now_ms >= next_upgrade_probe_ms_) {
    ++recovery_probe_count_;
    const int64_t cooldown =
        ComputeCooldownMsLocked(backoff_count_ > 0 ? backoff_count_ : 1);
    next_upgrade_probe_ms_ = cooldown > 0 ? (sample.now_ms + cooldown) : 0;
    return {RouteActionType::ProbeUpgradeToP2P, RouteTier::P2P,
            "cooldown-recovery"};
  }

  // Continuous periodic relay-to-P2P upgrade probing with exponential backoff
  // (e.g. 15s -> 30s -> 60s -> 120s) when on relay without active degrade lock.
  if ((current_tier_ == RouteTier::RelayUdp ||
       current_tier_ == RouteTier::RelayTcpTls) &&
      degrade_count_ == 0 && config_.relay_periodic_upgrade_ms > 0 &&
      next_periodic_relay_upgrade_ms_ > 0 &&
      sample.now_ms >= next_periodic_relay_upgrade_ms_) {
    ++recovery_probe_count_;
    ++periodic_upgrade_backoff_count_;
    const int64_t next_delay =
        ComputePeriodicUpgradeDelayMsLocked(periodic_upgrade_backoff_count_);
    next_periodic_relay_upgrade_ms_ =
        next_delay > 0 ? (sample.now_ms + next_delay) : 0;
    return {RouteActionType::ProbeUpgradeToP2P, RouteTier::P2P,
            "periodic-upgrade"};
  }

  return {RouteActionType::None, current_tier_, ""};
}

void RouteQualityMonitor::OnPeriodicUpgradeSkipped(int64_t now_ms,
                                                   int64_t retry_delay_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  if ((current_tier_ != RouteTier::RelayUdp &&
       current_tier_ != RouteTier::RelayTcpTls) ||
      degrade_count_ != 0 || config_.relay_periodic_upgrade_ms <= 0) {
    return;
  }
  if (periodic_upgrade_backoff_count_ > 0) {
    --periodic_upgrade_backoff_count_;
  }
  if (recovery_probe_count_ > 0) {
    --recovery_probe_count_;
  }
  const int64_t clamped_delay = (std::max<int64_t>)(
      1000, (std::min<int64_t>)(retry_delay_ms,
                                config_.relay_periodic_upgrade_ms));
  next_periodic_relay_upgrade_ms_ = now_ms + clamped_delay;
}

void RouteQualityMonitor::SetPeriodicUpgradeInitialOffsetMs(int64_t offset_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  periodic_upgrade_initial_offset_ms_ =
      (std::max<int64_t>)(0, (std::min<int64_t>)(offset_ms, 30000));
}

void RouteQualityMonitor::Reset(int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  current_tier_ = RouteTier::P2P;
  preference_ = RoutePreference::Auto;
  route_entered_ms_ = now_ms;
  p2p_stable_since_ms_ = now_ms;
  has_p2p_stable_since_ = true;
  seen_rx_on_current_route_ = false;
  last_rx_activity_ms_ = now_ms;
  next_periodic_relay_upgrade_ms_ = 0;
  next_network_change_upgrade_ms_ = 0;
  periodic_upgrade_backoff_count_ = 0;
  baseline_rtt_ms_ = -1.0;
  baseline_rtt_samples_ = 0;
  ClearWindowLocked();
  degrade_count_ = 0;
  backoff_count_ = 0;
  recovery_probe_count_ = 0;
  last_rtt_ms_ = -1.0;
  last_loss_rate_ = 0.0;
  last_degrade_reason_.clear();
  next_upgrade_probe_ms_ = 0;
}

RouteMonitorSnapshot RouteQualityMonitor::Snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  RouteMonitorSnapshot snap;
  snap.current_tier = current_tier_;
  snap.preference = preference_;
  snap.bad_samples_in_window = bad_samples_in_window_;
  snap.window_samples = static_cast<uint32_t>(window_.size());
  snap.degrade_count = degrade_count_;
  snap.recovery_probe_count = recovery_probe_count_;
  snap.last_rtt_ms = last_rtt_ms_;
  snap.baseline_rtt_ms = baseline_rtt_ms_;
  snap.last_loss_rate = last_loss_rate_;
  snap.last_degrade_reason = last_degrade_reason_;
  snap.next_upgrade_probe_ms = next_upgrade_probe_ms_;
  return snap;
}

void RouteQualityMonitor::ClearWindowLocked() {
  window_.clear();
  bad_samples_in_window_ = 0;
  loss_bad_samples_in_window_ = 0;
  rtt_bad_samples_in_window_ = 0;
}

int64_t RouteQualityMonitor::ComputeCooldownMsLocked(
    uint32_t backoff_count) const {
  if (config_.upgrade_cooldown_ms <= 0) {
    return 0;
  }
  const int64_t cap = (std::max)(config_.upgrade_cooldown_ms,
                                 config_.max_upgrade_cooldown_ms);
  const uint32_t shift =
      backoff_count > 1 ? (std::min<uint32_t>)(backoff_count - 1, 3u) : 0u;
  int64_t cooldown = config_.upgrade_cooldown_ms;
  for (uint32_t i = 0; i < shift; ++i) {
    if (cooldown > cap / 2) {
      return cap;
    }
    cooldown *= 2;
    if (cooldown >= cap) {
      return cap;
    }
  }
  return (std::min)(cooldown, cap);
}

int64_t RouteQualityMonitor::ComputePeriodicUpgradeDelayMsLocked(
    uint32_t backoff_count) const {
  if (config_.relay_periodic_upgrade_ms <= 0) {
    return 0;
  }
  const int64_t cap = (std::max)(config_.relay_periodic_upgrade_ms,
                                 config_.max_relay_periodic_upgrade_ms);
  const uint32_t shift = (std::min<uint32_t>)(backoff_count, 4u);
  int64_t delay = config_.relay_periodic_upgrade_ms;
  for (uint32_t i = 0; i < shift; ++i) {
    if (delay > cap / 2) {
      return cap;
    }
    delay *= 2;
    if (delay >= cap) {
      return cap;
    }
  }
  return (std::min)(delay, cap);
}

std::string RouteQualityMonitor::ResolveDegradeReasonLocked() const {
  const bool has_loss = loss_bad_samples_in_window_ > 0;
  const bool has_rtt = rtt_bad_samples_in_window_ > 0;
  if (has_loss && has_rtt) {
    return "high-loss-and-rtt";
  }
  if (has_loss) {
    return "high-loss";
  }
  return "high-rtt";
}

}  // namespace minirtc
