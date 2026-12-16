#include "route_quality_monitor.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#undef NDEBUG
#include <cassert>

namespace {

using namespace minirtc;

void SetTestEnv(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value ? value : "");
#else
  if (value != nullptr) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}

RouteQualityConfig DefaultConfig() { return RouteQualityConfig{}; }

RouteQualitySample MakeSample(int64_t now_ms, double rtt_ms, double loss_rate,
                              uint64_t rx = 10, uint64_t tx = 10) {
  RouteQualitySample s;
  s.now_ms = now_ms;
  s.rtt_ms = rtt_ms;
  s.loss_rate = loss_rate;
  s.packets_rx = rx;
  s.packets_tx = tx;
  return s;
}

void TestNameHelpers() {
  assert(std::strcmp(RouteTierName(RouteTier::P2P), "p2p") == 0);
  assert(std::strcmp(RouteTierName(RouteTier::RelayUdp), "relay-udp") == 0);
  assert(std::strcmp(RouteTierName(RouteTier::RelayTcpTls), "relay-tcp-tls") ==
         0);

  assert(std::strcmp(RoutePreferenceName(RoutePreference::Auto), "auto") == 0);
  assert(std::strcmp(RoutePreferenceName(RoutePreference::ForceP2P),
                     "force-p2p") == 0);
  assert(std::strcmp(RoutePreferenceName(RoutePreference::ForceRelayUdp),
                     "force-relay-udp") == 0);
  assert(std::strcmp(RoutePreferenceName(RoutePreference::ForceRelayTcpTls),
                     "force-relay-tcp-tls") == 0);
}

void TestGracePeriodImmunity() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 10000, true, true);

  for (int i = 0; i < 20; ++i) {
    const int64_t t = 10000 + i * 200;  // 10000 .. 13800 (< 15000)
    const RouteAction action =
        monitor.OnSample(MakeSample(t, 500.0, 0.50, 20, 20));
    assert(action.type == RouteActionType::None);
  }
  const RouteAction boundary_before =
      monitor.OnSample(MakeSample(14999, 500.0, 0.50, 20, 20));
  assert(boundary_before.type == RouteActionType::None);

  auto snap = monitor.Snapshot();
  assert(snap.window_samples == 0);
  assert(snap.bad_samples_in_window == 0);
  assert(snap.degrade_count == 0);
  assert(snap.last_rtt_ms == 500.0);
  assert(std::fabs(snap.last_loss_rate - 0.50) < 1e-9);

  // At exact grace_period boundary (15000ms), samples enter the window.
  const RouteAction boundary_at =
      monitor.OnSample(MakeSample(15000, 500.0, 0.50, 20, 20));
  assert(boundary_at.type == RouteActionType::None);
  snap = monitor.Snapshot();
  assert(snap.window_samples == 1);
  assert(snap.bad_samples_in_window == 1);
}

void TestLowTrafficLossImmunityAndClamping() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);

  // High loss with < 5 total packets must NOT count as bad when RTT is healthy.
  for (int i = 0; i < 20; ++i) {
    const RouteAction action =
        monitor.OnSample(MakeSample(5000 + i * 1000, 40.0, 0.80, 2, 2));
    assert(action.type == RouteActionType::None);
  }
  auto snap = monitor.Snapshot();
  assert(snap.window_samples == 20);
  assert(snap.bad_samples_in_window == 0);
  assert(snap.degrade_count == 0);

  // Loss > 1.0 is clamped to 1.0, negative loss is clamped to 0.0, NaN -> 0.0.
  monitor.OnSample(MakeSample(30000, -1.0, 15.0, 1, 1));
  assert(std::fabs(monitor.Snapshot().last_loss_rate - 1.0) < 1e-9);
  assert(monitor.Snapshot().last_rtt_ms == -1.0);
  monitor.OnSample(MakeSample(31000, -1.0, -0.5, 1, 1));
  assert(std::fabs(monitor.Snapshot().last_loss_rate - 0.0) < 1e-9);
  monitor.OnSample(MakeSample(32000, std::numeric_limits<double>::quiet_NaN(),
                              std::numeric_limits<double>::quiet_NaN(), 1, 1));
  assert(std::fabs(monitor.Snapshot().last_loss_rate - 0.0) < 1e-9);
  assert(monitor.Snapshot().last_rtt_ms == -1.0);

  // Valid RTT >= max_rtt_ms still counts as bad even when packets == 0.
  monitor.Reset(0);
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  RouteAction last_action;
  for (int i = 0; i < 15; ++i) {
    last_action =
        monitor.OnSample(MakeSample(5000 + i * 1000, 200.0, 0.0, 0, 0));
    if (i < 14) {
      assert(last_action.type == RouteActionType::None);
    }
  }
  assert(last_action.type == RouteActionType::SwitchToRelayUdp);
  assert(last_action.target_tier == RouteTier::RelayUdp);
  assert(last_action.reason == "high-rtt");

  // Exactly 5 packets (2 rx + 3 tx) satisfies min_packets_for_loss.
  monitor.Reset(0);
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  for (int i = 0; i < 15; ++i) {
    last_action =
        monitor.OnSample(MakeSample(5000 + i * 1000, -1.0, 0.10, 2, 3));
    if (i < 14) {
      assert(last_action.type == RouteActionType::None);
    }
  }
  assert(last_action.type == RouteActionType::SwitchToRelayUdp);
  assert(last_action.reason == "high-loss");
}

void TestThreshold14Vs15AndSlidingWindowEviction() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);

  // 14 bad samples must not trigger degradation.
  for (int i = 0; i < 14; ++i) {
    const RouteAction action =
        monitor.OnSample(MakeSample(5000 + i * 1000, 30.0, 0.15, 10, 10));
    assert(action.type == RouteActionType::None);
  }
  auto snap = monitor.Snapshot();
  assert(snap.bad_samples_in_window == 14);
  assert(snap.window_samples == 14);
  assert(snap.degrade_count == 0);

  // 15th bad sample triggers P2P -> RelayUdp.
  const RouteAction action15 =
      monitor.OnSample(MakeSample(19000, 30.0, 0.15, 10, 10));
  assert(action15.type == RouteActionType::SwitchToRelayUdp);
  assert(action15.target_tier == RouteTier::RelayUdp);
  assert(action15.reason == "high-loss");

  snap = monitor.Snapshot();
  assert(snap.window_samples == 0);
  assert(snap.bad_samples_in_window == 0);
  assert(snap.degrade_count == 1);
  assert(snap.last_degrade_reason == "high-loss");
  assert(snap.next_upgrade_probe_ms == 19000 + 120000);

  // Non-consecutive window eviction: 10 bad + 6 good + 14 bad -> [6 good, 14 bad].
  monitor.Reset(0);
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  int64_t t = 5000;
  for (int i = 0; i < 10; ++i, t += 1000) {
    assert(monitor.OnSample(MakeSample(t, 250.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
  }
  for (int i = 0; i < 6; ++i, t += 1000) {
    assert(monitor.OnSample(MakeSample(t, 20.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
  }
  for (int i = 0; i < 14; ++i, t += 1000) {
    assert(monitor.OnSample(MakeSample(t, 250.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
  }
  assert(monitor.Snapshot().window_samples == 20);
  assert(monitor.Snapshot().bad_samples_in_window == 14);

  // Next bad sample evicts the first good sample, reaching 15/20 bad.
  const RouteAction evicted_trigger =
      monitor.OnSample(MakeSample(t, 250.0, 0.0, 10, 10));
  assert(evicted_trigger.type == RouteActionType::SwitchToRelayUdp);
  assert(evicted_trigger.reason == "high-rtt");
}

void TestDirectFallbackWithoutUdpRelayAndNoRelay() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, false, true);

  RouteAction action;
  for (int i = 0; i < 15; ++i) {
    action = monitor.OnSample(MakeSample(5000 + i * 1000, 260.0, 0.25, 10, 10));
    if (i < 14) {
      assert(action.type == RouteActionType::None);
    }
  }
  assert(action.type == RouteActionType::SwitchToRelayTcpTls);
  assert(action.target_tier == RouteTier::RelayTcpTls);
  assert(action.reason == "high-loss-and-rtt");

  // No relays available at all -> never triggers degrade.
  monitor.Reset(0);
  monitor.OnRouteChanged(RouteTier::P2P, 0, false, false);
  for (int i = 0; i < 20; ++i) {
    assert(monitor.OnSample(MakeSample(5000 + i * 1000, 300.0, 0.50, 10, 10))
               .type == RouteActionType::None);
  }
  assert(monitor.Snapshot().degrade_count == 0);

  // Once a relay becomes available, the next bad sample degrades immediately.
  monitor.SetAvailableRelays(false, true);
  action = monitor.OnSample(MakeSample(25000, 300.0, 0.50, 10, 10));
  assert(action.type == RouteActionType::SwitchToRelayTcpTls);
  assert(action.target_tier == RouteTier::RelayTcpTls);
}

void TestTwoTierDegradationAndTerminalTier() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);

  // Tier 1: P2P -> RelayUdp (mixed high-loss and high-rtt in the same window).
  RouteAction action;
  for (int i = 0; i < 8; ++i) {
    action = monitor.OnSample(MakeSample(5000 + i * 1000, 40.0, 0.20, 10, 10));
    assert(action.type == RouteActionType::None);
  }
  for (int i = 8; i < 15; ++i) {
    action = monitor.OnSample(MakeSample(5000 + i * 1000, 250.0, 0.01, 10, 10));
    if (i < 14) {
      assert(action.type == RouteActionType::None);
    }
  }
  assert(action.type == RouteActionType::SwitchToRelayUdp);
  assert(action.target_tier == RouteTier::RelayUdp);
  assert(action.reason == "high-loss-and-rtt");
  assert(monitor.Snapshot().degrade_count == 1);

  // Confirm route changed to RelayUdp at t=20000.
  monitor.OnRouteChanged(RouteTier::RelayUdp, 20000, true, true);
  assert(monitor.Snapshot().current_tier == RouteTier::RelayUdp);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 19000 + 120000);

  // Grace period on RelayUdp (20000..24999) is immune.
  for (int i = 0; i < 15; ++i) {
    assert(monitor.OnSample(MakeSample(20000 + i * 200, 300.0, 0.30, 10, 10))
               .type == RouteActionType::None);
  }
  assert(monitor.Snapshot().window_samples == 0);

  // Tier 2: RelayUdp -> RelayTcpTls after grace period.
  for (int i = 0; i < 15; ++i) {
    action =
        monitor.OnSample(MakeSample(25000 + i * 1000, 220.0, 0.0, 10, 10));
    if (i < 14) {
      assert(action.type == RouteActionType::None);
    }
  }
  assert(action.type == RouteActionType::SwitchToRelayTcpTls);
  assert(action.target_tier == RouteTier::RelayTcpTls);
  assert(action.reason == "high-rtt");
  assert(monitor.Snapshot().degrade_count == 2);
  assert(monitor.Snapshot().last_degrade_reason == "high-rtt");
  assert(monitor.Snapshot().next_upgrade_probe_ms == 39000 + 240000);

  // Terminal tier: RelayTcpTls cannot degrade further.
  monitor.OnRouteChanged(RouteTier::RelayTcpTls, 40000, true, true);
  for (int i = 0; i < 20; ++i) {
    action =
        monitor.OnSample(MakeSample(45000 + i * 1000, 400.0, 0.50, 10, 10));
    assert(action.type == RouteActionType::None);
  }
  assert(monitor.Snapshot().degrade_count == 2);
}

void TestCooldownRecoveryExponentialBackoffAndStabilityReset() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);

  // 1st degrade at t=19000 -> cooldown 120s -> next probe at 139000.
  for (int i = 0; i < 15; ++i) {
    monitor.OnSample(MakeSample(5000 + i * 1000, 300.0, 0.0, 10, 10));
  }
  assert(monitor.Snapshot().next_upgrade_probe_ms == 139000);
  monitor.OnRouteChanged(RouteTier::RelayUdp, 20000, true, true);

  // Before cooldown expires -> no probe.
  assert(monitor.OnSample(MakeSample(138999, 40.0, 0.0, 10, 10)).type ==
         RouteActionType::None);

  // At exact cooldown expiry -> ProbeUpgradeToP2P and push next probe by 120s.
  RouteAction probe = monitor.OnSample(MakeSample(139000, 40.0, 0.0, 10, 10));
  assert(probe.type == RouteActionType::ProbeUpgradeToP2P);
  assert(probe.target_tier == RouteTier::P2P);
  assert(probe.reason == "cooldown-recovery");
  assert(monitor.Snapshot().recovery_probe_count == 1);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 139000 + 120000);

  // Subsequent sample does NOT spam probes.
  assert(monitor.OnSample(MakeSample(140000, 40.0, 0.0, 10, 10)).type ==
         RouteActionType::None);

  // Probe succeeds -> back to P2P at t=141000.
  monitor.OnRouteChanged(RouteTier::P2P, 141000, true, true);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 0);

  // Ping-pong: degrades again within < 60s -> 2nd degrade backoff = 240s.
  RouteAction deg2;
  for (int i = 0; i < 15; ++i) {
    deg2 = monitor.OnSample(MakeSample(146000 + i * 1000, 300.0, 0.0, 10, 10));
  }
  assert(deg2.type == RouteActionType::SwitchToRelayUdp);
  assert(monitor.Snapshot().degrade_count == 2);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 160000 + 240000);

  // Back to P2P and ping-pong again -> 3rd degrade backoff capped at 300s.
  monitor.OnRouteChanged(RouteTier::P2P, 400000, true, true);
  RouteAction deg3;
  for (int i = 0; i < 15; ++i) {
    deg3 = monitor.OnSample(MakeSample(405000 + i * 1000, 300.0, 0.0, 10, 10));
  }
  assert(deg3.type == RouteActionType::SwitchToRelayUdp);
  assert(monitor.Snapshot().degrade_count == 3);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 419000 + 300000);

  // Recover to P2P and remain continuously stable for >= 60s -> backoff resets!
  monitor.OnRouteChanged(RouteTier::P2P, 800000, true, true);
  for (int i = 0; i <= 60; ++i) {
    assert(monitor.OnSample(MakeSample(800000 + i * 1000, 25.0, 0.0, 10, 10))
               .type == RouteActionType::None);
  }

  // Next degrade after 60s of stability starts again at base cooldown 120s.
  RouteAction deg4;
  for (int i = 0; i < 15; ++i) {
    deg4 = monitor.OnSample(MakeSample(865000 + i * 1000, 300.0, 0.0, 10, 10));
  }
  assert(deg4.type == RouteActionType::SwitchToRelayUdp);
  assert(monitor.Snapshot().degrade_count == 4);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 879000 + 120000);
}

void TestManualPreferenceLockingAndPriority() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);

  // ForceRelayUdp from P2P triggers immediate manual switch.
  RouteAction action =
      monitor.SetManualPreference(RoutePreference::ForceRelayUdp, 1000);
  assert(action.type == RouteActionType::SwitchToRelayUdp);
  assert(action.target_tier == RouteTier::RelayUdp);
  assert(action.reason == "manual");
  assert(monitor.Snapshot().preference == RoutePreference::ForceRelayUdp);

  monitor.OnRouteChanged(RouteTier::RelayUdp, 1500, true, true);

  // While locked to ForceRelayUdp, bad samples never auto-degrade to TcpTls.
  for (int i = 0; i < 20; ++i) {
    assert(monitor.OnSample(MakeSample(10000 + i * 1000, 500.0, 0.80, 20, 20))
               .type == RouteActionType::None);
  }
  assert(monitor.Snapshot().degrade_count == 0);
  assert(monitor.Snapshot().window_samples == 0);

  // Re-selecting ForceRelayUdp when already on RelayUdp returns None.
  assert(monitor.SetManualPreference(RoutePreference::ForceRelayUdp, 31000)
             .type == RouteActionType::None);

  // ForceRelayTcpTls switches immediately.
  action =
      monitor.SetManualPreference(RoutePreference::ForceRelayTcpTls, 32000);
  assert(action.type == RouteActionType::SwitchToRelayTcpTls);
  assert(action.target_tier == RouteTier::RelayTcpTls);
  assert(action.reason == "manual");
  monitor.OnRouteChanged(RouteTier::RelayTcpTls, 32500, true, true);

  // ForceP2P from RelayTcpTls triggers immediate manual probe.
  action = monitor.SetManualPreference(RoutePreference::ForceP2P, 33000);
  assert(action.type == RouteActionType::ProbeUpgradeToP2P);
  assert(action.target_tier == RouteTier::P2P);
  assert(action.reason == "manual");
  monitor.OnRouteChanged(RouteTier::P2P, 33500, true, true);

  // While locked to ForceP2P, bad samples never auto-degrade.
  for (int i = 0; i < 20; ++i) {
    assert(monitor.OnSample(MakeSample(40000 + i * 1000, 500.0, 0.80, 20, 20))
               .type == RouteActionType::None);
  }
  assert(monitor.Snapshot().degrade_count == 0);

  // Restoring Auto while already on P2P returns None and re-enables auto degrade.
  assert(monitor.SetManualPreference(RoutePreference::Auto, 65000).type ==
         RouteActionType::None);
  RouteAction auto_deg;
  for (int i = 0; i < 15; ++i) {
    auto_deg =
        monitor.OnSample(MakeSample(70000 + i * 1000, 300.0, 0.0, 10, 10));
  }
  assert(auto_deg.type == RouteActionType::SwitchToRelayUdp);
  monitor.OnRouteChanged(RouteTier::RelayUdp, 85000, true, true);

  // Lock to ForceRelayUdp then unlock back to Auto -> probes P2P manually.
  monitor.SetManualPreference(RoutePreference::ForceRelayUdp, 86000);
  action = monitor.SetManualPreference(RoutePreference::Auto, 87000);
  assert(action.type == RouteActionType::ProbeUpgradeToP2P);
  assert(action.target_tier == RouteTier::P2P);
  assert(action.reason == "manual");

  // ForceRelayUdp when UDP relay unavailable returns None.
  monitor.OnRouteChanged(RouteTier::P2P, 90000, false, true);
  assert(monitor.SetManualPreference(RoutePreference::ForceRelayUdp, 91000)
             .type == RouteActionType::None);
}

void TestDisabledConfigAndReset() {
  RouteQualityConfig cfg = DefaultConfig();
  cfg.enabled = false;
  RouteQualityMonitor monitor(cfg);
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);

  for (int i = 0; i < 20; ++i) {
    assert(monitor.OnSample(MakeSample(5000 + i * 1000, 400.0, 0.50, 10, 10))
               .type == RouteActionType::None);
  }
  auto snap = monitor.Snapshot();
  assert(snap.degrade_count == 0);
  assert(snap.window_samples == 0);
  assert(snap.last_rtt_ms == 400.0);
  assert(std::fabs(snap.last_loss_rate - 0.50) < 1e-9);

  // Verify Reset clears all runtime fields cleanly.
  RouteQualityMonitor monitor2(DefaultConfig());
  monitor2.OnRouteChanged(RouteTier::P2P, 0, true, true);
  for (int i = 0; i < 15; ++i) {
    monitor2.OnSample(MakeSample(5000 + i * 1000, 300.0, 0.25, 10, 10));
  }
  monitor2.OnRouteChanged(RouteTier::RelayUdp, 20000, true, true);
  monitor2.SetManualPreference(RoutePreference::ForceRelayUdp, 21000);
  monitor2.Reset(50000);

  snap = monitor2.Snapshot();
  assert(snap.current_tier == RouteTier::P2P);
  assert(snap.preference == RoutePreference::Auto);
  assert(snap.bad_samples_in_window == 0);
  assert(snap.window_samples == 0);
  assert(snap.degrade_count == 0);
  assert(snap.recovery_probe_count == 0);
  assert(snap.last_rtt_ms == -1.0);
  assert(std::fabs(snap.last_loss_rate - 0.0) < 1e-9);
  assert(snap.last_degrade_reason.empty());
  assert(snap.next_upgrade_probe_ms == 0);
}

void TestFromEnvironment() {
  SetTestEnv("MINIRTC_ROUTE_AUTO_DEGRADE", "0");
  SetTestEnv("MINIRTC_ROUTE_MAX_LOSS_PCT", "15");
  SetTestEnv("MINIRTC_ROUTE_MAX_RTT_MS", "350.5");
  SetTestEnv("MINIRTC_ROUTE_BAD_SAMPLES", "12");
  SetTestEnv("MINIRTC_ROUTE_UPGRADE_COOLDOWN_MS", "45000");

  const RouteQualityConfig cfg = RouteQualityConfig::FromEnvironment();
  assert(!cfg.enabled);
  assert(std::fabs(cfg.max_loss_rate - 0.15) < 1e-9);
  assert(std::fabs(cfg.max_rtt_ms - 350.5) < 1e-9);
  assert(cfg.bad_samples_threshold == 12);
  assert(cfg.upgrade_cooldown_ms == 45000);

  // Clean up environment variables.
  SetTestEnv("MINIRTC_ROUTE_AUTO_DEGRADE", nullptr);
  SetTestEnv("MINIRTC_ROUTE_MAX_LOSS_PCT", nullptr);
  SetTestEnv("MINIRTC_ROUTE_MAX_RTT_MS", nullptr);
  SetTestEnv("MINIRTC_ROUTE_BAD_SAMPLES", nullptr);
  SetTestEnv("MINIRTC_ROUTE_UPGRADE_COOLDOWN_MS", nullptr);

  const RouteQualityConfig defaults = RouteQualityConfig::FromEnvironment();
  assert(defaults.enabled);
  assert(std::fabs(defaults.max_loss_rate - 0.10) < 1e-9);
  assert(std::fabs(defaults.max_rtt_ms - 200.0) < 1e-9);
  assert(defaults.bad_samples_threshold == 15);
  assert(defaults.window_size == 20);
  assert(defaults.upgrade_cooldown_ms == 120000);
}

void TestConcurrentAccess() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);

  std::thread stats_thread([&]() {
    for (int i = 0; i < 500; ++i) {
      monitor.OnSample(MakeSample(5000 + i * 100, (i % 2 == 0) ? 250.0 : 30.0,
                                  (i % 3 == 0) ? 0.20 : 0.01, 10, 10));
    }
  });

  std::thread ui_thread([&]() {
    for (int i = 0; i < 500; ++i) {
      const auto snap = monitor.Snapshot();
      (void)snap;
      if (i % 50 == 0) {
        monitor.SetAvailableRelays(true, true);
      }
      if (i % 100 == 0) {
        monitor.SetManualPreference(RoutePreference::Auto, 5000 + i * 100);
      }
    }
  });

  stats_thread.join();
  ui_thread.join();
}

void TestSilentBlackhole6500msFastFallback() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  // Establish healthy bidirectional traffic after grace period.
  assert(monitor.OnSample(MakeSample(5000, 20.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  // Outbound continues, inbound drops to 0 for 6000ms (< 6500ms): not yet.
  assert(monitor.OnSample(MakeSample(11000, -1.0, 0.0, 0, 10)).type ==
         RouteActionType::None);
  // At 6500ms silence -> immediate failover to RelayUdp without waiting 15 samples!
  const RouteAction act = monitor.OnSample(MakeSample(11500, -1.0, 0.0, 0, 10));
  assert(act.type == RouteActionType::SwitchToRelayUdp);
  assert(act.target_tier == RouteTier::RelayUdp);
  assert(act.reason == "silent-blackhole");
  assert(monitor.Snapshot().degrade_count == 1);
  assert(monitor.Snapshot().last_degrade_reason == "silent-blackhole");
}

void TestPeriodicRelayUpgradeWithoutPriorDegrade() {
  RouteQualityConfig cfg = DefaultConfig();
  cfg.relay_periodic_upgrade_ms = 60000;
  RouteQualityMonitor monitor(cfg);
  // Session starts directly on relay (degrade_count == 0).
  monitor.OnRouteChanged(RouteTier::RelayUdp, 10000, true, true);
  assert(monitor.OnSample(MakeSample(69999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction probe1 =
      monitor.OnSample(MakeSample(70000, 30.0, 0.0, 10, 10));
  assert(probe1.type == RouteActionType::ProbeUpgradeToP2P);
  assert(probe1.reason == "periodic-upgrade");
  // Next periodic probe arrives 60s later.
  assert(monitor.OnSample(MakeSample(129999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction probe2 =
      monitor.OnSample(MakeSample(130000, 30.0, 0.0, 10, 10));
  assert(probe2.type == RouteActionType::ProbeUpgradeToP2P);
  assert(probe2.reason == "periodic-upgrade");
  assert(monitor.Snapshot().recovery_probe_count == 2);
}

}  // namespace

int main() {
  TestNameHelpers();
  TestGracePeriodImmunity();
  TestLowTrafficLossImmunityAndClamping();
  TestThreshold14Vs15AndSlidingWindowEviction();
  TestDirectFallbackWithoutUdpRelayAndNoRelay();
  TestTwoTierDegradationAndTerminalTier();
  TestCooldownRecoveryExponentialBackoffAndStabilityReset();
  TestManualPreferenceLockingAndPriority();
  TestDisabledConfigAndReset();
  TestFromEnvironment();
  TestConcurrentAccess();
  TestSilentBlackhole6500msFastFallback();
  TestPeriodicRelayUpgradeWithoutPriorDegrade();
  std::cout << "All route_quality_monitor tests passed!" << std::endl;
  return 0;
}
