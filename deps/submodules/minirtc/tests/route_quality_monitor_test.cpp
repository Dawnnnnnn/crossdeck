#include "route_quality_monitor.h"
#include "minirtc_types.h"

#include <cmath>
#include <cstddef>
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
                              uint64_t rx = 10, uint64_t tx = 10,
                              uint64_t ctrl_rx = 0) {
  RouteQualitySample s;
  s.now_ms = now_ms;
  s.rtt_ms = rtt_ms;
  s.loss_rate = loss_rate;
  s.packets_rx = rx;
  s.packets_tx = tx;
  s.control_packets_rx = ctrl_rx;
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

  // Valid RTT >= max_rtt_ms after low-RTT baseline still counts as bad even
  // when packets == 0.
  monitor.Reset(0);
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  // Establish low healthy baseline (20ms) during grace period.
  assert(monitor.OnSample(MakeSample(1000, 20.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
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

  // Inbound loss_rate must ONLY be gated by inbound packets_rx >= 5.
  // High outbound packets_tx with packets_rx < 5 must remain immune.
  monitor.Reset(0);
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  for (int i = 0; i < 20; ++i) {
    assert(monitor.OnSample(MakeSample(5000 + i * 1000, -1.0, 0.50, 2, 100))
               .type == RouteActionType::None);
  }
  assert(monitor.Snapshot().bad_samples_in_window == 0);
  assert(monitor.Snapshot().degrade_count == 0);

  // Exactly 5 inbound packets (rx=5, tx=0) satisfies min_packets_for_loss.
  monitor.Reset(0);
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  for (int i = 0; i < 15; ++i) {
    last_action =
        monitor.OnSample(MakeSample(5000 + i * 1000, -1.0, 0.10, 5, 0));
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

  // Non-consecutive window eviction: low baseline (20ms), then 10 bad + 6 good
  // + 14 bad -> [6 good, 14 bad].
  monitor.Reset(0);
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  assert(monitor.OnSample(MakeSample(1000, 20.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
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
  // Establish low healthy baseline RTT (20ms) during grace period.
  assert(monitor.OnSample(MakeSample(1000, 20.0, 0.0, 10, 10)).type ==
         RouteActionType::None);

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

  // B3: On RelayUdp, steady high RTT with 0% loss must NOT blindly cascade to
  // RelayTcpTls!
  for (int i = 0; i < 20; ++i) {
    assert(monitor.OnSample(MakeSample(25000 + i * 1000, 320.0, 0.0, 10, 10))
               .type == RouteActionType::None);
  }
  assert(monitor.Snapshot().degrade_count == 1);

  // Tier 2: RelayUdp -> RelayTcpTls triggers cleanly when RelayUdp suffers
  // packet loss >= 10%, AND stays fully decoupled from P2P upgrade backoff:
  // degrade_count and next_upgrade_probe_ms MUST remain untouched.
  for (int i = 0; i < 15; ++i) {
    action =
        monitor.OnSample(MakeSample(45000 + i * 1000, 220.0, 0.15, 10, 10));
    if (i < 14) {
      assert(action.type == RouteActionType::None);
    }
  }
  assert(action.type == RouteActionType::SwitchToRelayTcpTls);
  assert(action.target_tier == RouteTier::RelayTcpTls);
  assert(action.reason == "high-loss");
  assert(monitor.Snapshot().degrade_count == 1);
  assert(monitor.Snapshot().last_degrade_reason == "high-loss-and-rtt");
  assert(monitor.Snapshot().next_upgrade_probe_ms == 19000 + 120000);

  // Terminal tier: RelayTcpTls cannot degrade further, while the original
  // P2P cooldown probe deadline is preserved across RelayUdp -> RelayTcpTls.
  monitor.OnRouteChanged(RouteTier::RelayTcpTls, 60000, true, true);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 19000 + 120000);
  for (int i = 0; i < 20; ++i) {
    action =
        monitor.OnSample(MakeSample(65000 + i * 1000, 400.0, 0.50, 10, 10));
    assert(action.type == RouteActionType::None);
  }
  assert(monitor.Snapshot().degrade_count == 1);
}

void TestCooldownRecoveryExponentialBackoffAndStabilityReset() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  assert(monitor.OnSample(MakeSample(1000, 20.0, 0.0, 10, 10)).type ==
         RouteActionType::None);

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
  assert(monitor.OnSample(MakeSample(142000, 20.0, 0.0, 10, 10)).type ==
         RouteActionType::None);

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
  assert(monitor.OnSample(MakeSample(401000, 20.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  RouteAction deg3;
  for (int i = 0; i < 15; ++i) {
    deg3 = monitor.OnSample(MakeSample(405000 + i * 1000, 300.0, 0.0, 10, 10));
  }
  assert(deg3.type == RouteActionType::SwitchToRelayUdp);
  assert(monitor.Snapshot().degrade_count == 3);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 419000 + 300000);

  // Recover to P2P and remain continuously stable for >= 60s -> BOTH
  // degrade_count and backoff_count reset cleanly!
  monitor.OnRouteChanged(RouteTier::P2P, 800000, true, true);
  for (int i = 0; i <= 60; ++i) {
    assert(monitor.OnSample(MakeSample(800000 + i * 1000, 25.0, 0.0, 10, 10))
               .type == RouteActionType::None);
  }
  assert(monitor.Snapshot().degrade_count == 0);
  assert(monitor.Snapshot().last_degrade_reason.empty());

  // Next degrade after 60s of stability starts again at degrade_count=1 and
  // base cooldown 120s.
  RouteAction deg4;
  for (int i = 0; i < 15; ++i) {
    deg4 = monitor.OnSample(MakeSample(865000 + i * 1000, 300.0, 0.0, 10, 10));
  }
  assert(deg4.type == RouteActionType::SwitchToRelayUdp);
  assert(monitor.Snapshot().degrade_count == 1);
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
  assert(monitor.OnSample(MakeSample(66000, 20.0, 0.0, 10, 10)).type ==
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
  assert(defaults.silent_blackhole_ms == 4000);
  assert(defaults.relay_periodic_upgrade_ms == 15000);
  assert(defaults.max_relay_periodic_upgrade_ms == 180000);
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

void TestSilentBlackhole4000msFastFallback() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
  // Establish healthy bidirectional traffic after grace period.
  assert(monitor.OnSample(MakeSample(5000, 20.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  // Outbound continues, inbound drops to 0 for 3500ms (< 4000ms): not yet.
  assert(monitor.OnSample(MakeSample(8500, -1.0, 0.0, 0, 10)).type ==
         RouteActionType::None);
  // At 4000ms silence -> immediate failover to RelayUdp without waiting 15 samples!
  const RouteAction act = monitor.OnSample(MakeSample(9000, -1.0, 0.0, 0, 10));
  assert(act.type == RouteActionType::SwitchToRelayUdp);
  assert(act.target_tier == RouteTier::RelayUdp);
  assert(act.reason == "silent-blackhole");
  assert(monitor.Snapshot().degrade_count == 1);
  assert(monitor.Snapshot().last_degrade_reason == "silent-blackhole");
}

void TestPeriodicRelayUpgradeDefaultExponentialBackoff() {
  RouteQualityMonitor monitor(DefaultConfig());
  // Session starts directly on relay (degrade_count == 0) with default 15s base
  // and 15s -> 30s -> 60s -> 120s -> 180s exponential backoff.
  monitor.OnRouteChanged(RouteTier::RelayUdp, 10000, true, true);
  // 1st probe at +15s (t=25000).
  assert(monitor.OnSample(MakeSample(24999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction probe1 =
      monitor.OnSample(MakeSample(25000, 30.0, 0.0, 10, 10));
  assert(probe1.type == RouteActionType::ProbeUpgradeToP2P);
  assert(probe1.reason == "periodic-upgrade");

  // 2nd probe at +30s (t=55000).
  assert(monitor.OnSample(MakeSample(54999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction probe2 =
      monitor.OnSample(MakeSample(55000, 30.0, 0.0, 10, 10));
  assert(probe2.type == RouteActionType::ProbeUpgradeToP2P);
  assert(probe2.reason == "periodic-upgrade");

  // 3rd probe at +60s (t=115000).
  assert(monitor.OnSample(MakeSample(114999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction probe3 =
      monitor.OnSample(MakeSample(115000, 30.0, 0.0, 10, 10));
  assert(probe3.type == RouteActionType::ProbeUpgradeToP2P);

  // 4th probe at +120s (t=235000).
  assert(monitor.OnSample(MakeSample(234999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction probe4 =
      monitor.OnSample(MakeSample(235000, 30.0, 0.0, 10, 10));
  assert(probe4.type == RouteActionType::ProbeUpgradeToP2P);

  // 5th probe capped at +180s (t=415000).
  assert(monitor.OnSample(MakeSample(414999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction probe5 =
      monitor.OnSample(MakeSample(415000, 30.0, 0.0, 10, 10));
  assert(probe5.type == RouteActionType::ProbeUpgradeToP2P);

  // 6th probe stays capped at +180s (t=595000).
  assert(monitor.OnSample(MakeSample(594999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction probe6 =
      monitor.OnSample(MakeSample(595000, 30.0, 0.0, 10, 10));
  assert(probe6.type == RouteActionType::ProbeUpgradeToP2P);
  assert(monitor.Snapshot().recovery_probe_count == 6);

  // Returning to P2P resets periodic upgrade backoff back to 15s.
  monitor.OnRouteChanged(RouteTier::P2P, 600000, true, true);
  monitor.OnRouteChanged(RouteTier::RelayUdp, 610000, true, true);
  assert(monitor.OnSample(MakeSample(624999, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  assert(monitor.OnSample(MakeSample(625000, 30.0, 0.0, 10, 10)).type ==
         RouteActionType::ProbeUpgradeToP2P);
}

void TestB3SteadyHighLatencyWanAndS8SpikeRegression() {
  // 1. S37: Steady-state 280ms 0%-loss WAN P2P must NEVER false-downgrade.
  {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
    for (int i = 0; i < 30; ++i) {
      const RouteAction act =
          monitor.OnSample(MakeSample(1000 + i * 1000, 280.0, 0.0, 20, 20));
      assert(act.type == RouteActionType::None);
    }
    const auto snap = monitor.Snapshot();
    assert(snap.degrade_count == 0);
    assert(snap.baseline_rtt_ms > 270.0 && snap.baseline_rtt_ms < 290.0);

    // Sudden RTT spike (> baseline + 150 = 430ms) MUST degrade!
    RouteAction spike_act;
    for (int i = 0; i < 15; ++i) {
      spike_act =
          monitor.OnSample(MakeSample(35000 + i * 1000, 460.0, 0.0, 20, 20));
    }
    assert(spike_act.type == RouteActionType::SwitchToRelayUdp);
    assert(spike_act.reason == "high-rtt");
  }

  // 2. Steady-state 380ms 0%-loss WAN stays P2P; extreme >600ms spike degrades.
  {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
    for (int i = 0; i < 25; ++i) {
      assert(monitor.OnSample(MakeSample(1000 + i * 1000, 380.0, 0.0, 20, 20))
                 .type == RouteActionType::None);
    }
    assert(monitor.Snapshot().degrade_count == 0);
    RouteAction extreme;
    for (int i = 0; i < 15; ++i) {
      extreme =
          monitor.OnSample(MakeSample(30000 + i * 1000, 650.0, 0.0, 20, 20));
    }
    assert(extreme.type == RouteActionType::SwitchToRelayUdp);
    assert(extreme.reason == "high-rtt");
  }

  // 3. S8 regression: starts healthy at ~2ms RTT, then at t=5s injects
  //    280ms + 20% loss -> MUST degrade cleanly!
  {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
    for (int i = 0; i < 5; ++i) {
      assert(monitor.OnSample(MakeSample(i * 1000, 2.0, 0.0, 20, 20)).type ==
             RouteActionType::None);
    }
    assert(monitor.Snapshot().baseline_rtt_ms < 5.0);
    RouteAction s8_act;
    for (int i = 0; i < 15; ++i) {
      s8_act =
          monitor.OnSample(MakeSample(5000 + i * 1000, 280.0, 0.20, 20, 20));
    }
    assert(s8_act.type == RouteActionType::SwitchToRelayUdp);
    assert(s8_act.reason == "high-loss-and-rtt");
  }
}

void TestPeriodicUpgradeSkippedShortRetryAndAnswerStagger() {
  // 1. When periodic-upgrade is skipped because an active probe is running,
  //    OnPeriodicUpgradeSkipped rolls back exponential backoff and retries in
  //    4s instead of jumping straight to 30s.
  {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::RelayUdp, 10000, true, true);
    const RouteAction p1 =
        monitor.OnSample(MakeSample(25000, 30.0, 0.0, 10, 10));
    assert(p1.type == RouteActionType::ProbeUpgradeToP2P);
    assert(p1.reason == "periodic-upgrade");
    assert(monitor.Snapshot().recovery_probe_count == 1);

    // Caller skips because UDP punch is still active -> defer 4s, no backoff.
    monitor.OnPeriodicUpgradeSkipped(25000, 4000);
    assert(monitor.Snapshot().recovery_probe_count == 0);

    assert(monitor.OnSample(MakeSample(28999, 30.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
    const RouteAction retry =
        monitor.OnSample(MakeSample(29000, 30.0, 0.0, 10, 10));
    assert(retry.type == RouteActionType::ProbeUpgradeToP2P);
    assert(retry.reason == "periodic-upgrade");
    assert(monitor.Snapshot().recovery_probe_count == 1);

    // Next real probe follows normal +30s step (29000 + 30000 = 59000), not +60s!
    assert(monitor.OnSample(MakeSample(58999, 30.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
    const RouteAction p2 =
        monitor.OnSample(MakeSample(59000, 30.0, 0.0, 10, 10));
    assert(p2.type == RouteActionType::ProbeUpgradeToP2P);
    assert(monitor.Snapshot().recovery_probe_count == 2);
  }

  // 2. Answer-side stagger offset (+5000ms) shifts initial periodic-upgrade
  //    from T+15s to T+20s to eliminate dual-side simultaneous Hello conflict.
  {
    RouteQualityMonitor answer_monitor(DefaultConfig());
    answer_monitor.SetPeriodicUpgradeInitialOffsetMs(5000);
    answer_monitor.OnRouteChanged(RouteTier::RelayUdp, 10000, true, true);
    assert(answer_monitor.OnSample(MakeSample(25000, 30.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
    assert(answer_monitor.OnSample(MakeSample(29999, 30.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
    const RouteAction ans_p1 =
        answer_monitor.OnSample(MakeSample(30000, 30.0, 0.0, 10, 10));
    assert(ans_p1.type == RouteActionType::ProbeUpgradeToP2P);
    assert(ans_p1.reason == "periodic-upgrade");
  }
}

void TestEmptyNetTrafficStatsZeroInitialization() {
  static_assert(MiniRtcTraversalP2P == 0);
  static_assert(MiniRtcTraversalRelay == 1);
  static_assert(MiniRtcTraversalUnknown == 2);
  static_assert(sizeof(MiniRtcNetTrafficStats{}.local_candidate_type) == 12);
  static_assert(sizeof(MiniRtcNetTrafficStats{}.remote_candidate_type) == 12);
  static_assert(offsetof(MiniRtcNetTrafficStats, local_candidate_type) >
                offsetof(MiniRtcNetTrafficStats, port_mapping_injected));
  static_assert(offsetof(MiniRtcNetTrafficStats, remote_candidate_type) >
                offsetof(MiniRtcNetTrafficStats, local_candidate_type));

  const MiniRtcNetTrafficStats stats = MiniRtcEmptyNetTrafficStats();
  assert(stats.rtt_ms == -1.0);
  assert(stats.srtp_active == false);
  assert(stats.port_mapping_injected == false);
  assert(stats.local_endpoint[0] == '\0');
  assert(stats.remote_endpoint[0] == '\0');
  assert(stats.relay_protocol[0] == '\0');
  assert(stats.p2p_transport[0] == '\0');
  for (size_t i = 0; i < sizeof(stats.local_candidate_type); ++i) {
    assert(stats.local_candidate_type[i] == '\0');
  }
  for (size_t i = 0; i < sizeof(stats.remote_candidate_type); ++i) {
    assert(stats.remote_candidate_type[i] == '\0');
  }
}

void TestAsymmetricRemoteDesktop60sNoFalseDegrade() {
  // 1. Controlled host pushes continuous video/audio RTP (packets_tx=100,
  //    packets_rx=0) after a single initial control RTP packet during grace,
  //    while authenticated RTCP/SRTCP feedback keeps control_packets_rx >= 1.
  //    Covers the exact +5.01s post-grace boundary and 60s steady stream.
  {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::P2P, 10000, true, true);
    // Initial control packet inside 5s grace period (e.g. Live video settings).
    assert(monitor.OnSample(MakeSample(10400, -1.0, 0.0, 1, 60, 0)).type ==
           RouteActionType::None);
    // First post-grace sample at +5.01s (4610ms since last RTP rx > 4000ms):
    // must NOT false-degrade when verified control_packets_rx >= 1.
    assert(monitor.OnSample(MakeSample(15010, -1.0, 0.0, 0, 100, 1)).type ==
           RouteActionType::None);
    // Sustain 60s of one-way RTP push with authenticated RTCP control rx.
    for (int sec = 1; sec <= 60; ++sec) {
      const RouteAction act = monitor.OnSample(
          MakeSample(15010 + sec * 1000, -1.0, 0.0, 0, 100, 1));
      assert(act.type == RouteActionType::None);
    }
    const auto snap = monitor.Snapshot();
    assert(snap.degrade_count == 0);
    assert(snap.last_degrade_reason.empty());
  }

  // 2. Independently test liveness proven solely by fresh RTT (rtt_ms=16.0)
  //    with packets_rx=0 and control_packets_rx=0 across +5.01s and 60s.
  {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::P2P, 10000, true, true);
    assert(monitor.OnSample(MakeSample(10400, -1.0, 0.0, 1, 60, 0)).type ==
           RouteActionType::None);
    assert(monitor.OnSample(MakeSample(15010, 16.0, 0.0, 0, 100, 0)).type ==
           RouteActionType::None);
    for (int sec = 1; sec <= 60; ++sec) {
      const RouteAction act = monitor.OnSample(
          MakeSample(15010 + sec * 1000, 16.0, 0.0, 0, 100, 0));
      assert(act.type == RouteActionType::None);
    }
    const auto snap = monitor.Snapshot();
    assert(snap.degrade_count == 0);
    assert(snap.last_degrade_reason.empty());
  }
}

void TestRealBlackhole4000msFastFallbackPreservedAfterAsymmetricStream() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 10000, true, true);
  // Healthy asymmetric remote-desktop stream for 10s (past 5s grace period).
  for (int sec = 0; sec <= 10; ++sec) {
    const RouteAction act = monitor.OnSample(
        MakeSample(10000 + sec * 1000, 16.0, 0.0, 0, 100, 2));
    assert(act.type == RouteActionType::None);
  }
  assert(monitor.Snapshot().degrade_count == 0);

  // Genuine silent blackhole starts after t=20000: packets_rx=0,
  // control_packets_rx=0, rtt_ms=-1.0 while outbound RTP keeps transmitting.
  assert(monitor.OnSample(MakeSample(21000, -1.0, 0.0, 0, 100, 0)).type ==
         RouteActionType::None);
  assert(monitor.OnSample(MakeSample(22000, -1.0, 0.0, 0, 100, 0)).type ==
         RouteActionType::None);
  assert(monitor.OnSample(MakeSample(23500, -1.0, 0.0, 0, 100, 0)).type ==
         RouteActionType::None);
  assert(monitor.Snapshot().degrade_count == 0);

  // At exact +4000ms (t=24000), must fail over to RelayUdp immediately.
  const RouteAction act =
      monitor.OnSample(MakeSample(24000, -1.0, 0.0, 0, 100, 0));
  assert(act.type == RouteActionType::SwitchToRelayUdp);
  assert(act.target_tier == RouteTier::RelayUdp);
  assert(act.reason == "silent-blackhole");
  assert(monitor.Snapshot().degrade_count == 1);
  assert(monitor.Snapshot().last_degrade_reason == "silent-blackhole");
}

void TestControlPacketsIsolatedFromLossThreshold() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);

  // control_packets_rx=20 (> min_packets_for_loss=5) with packets_rx=0 and
  // packets_tx=0 must NEVER satisfy min_packets_for_loss or trigger loss
  // degradation even when loss_rate=0.50.
  for (int i = 0; i < 20; ++i) {
    const RouteAction act =
        monitor.OnSample(MakeSample(5000 + i * 1000, 20.0, 0.50, 0, 0, 20));
    assert(act.type == RouteActionType::None);
  }
  assert(monitor.Snapshot().bad_samples_in_window == 0);
  assert(monitor.Snapshot().degrade_count == 0);

  // Outbound packets_tx=50 + control_packets_rx=15 with packets_rx=2 (< 5)
  // must STILL remain below min_packets_for_loss.
  for (int i = 0; i < 20; ++i) {
    const RouteAction act =
        monitor.OnSample(MakeSample(25000 + i * 1000, 20.0, 0.50, 2, 50, 15));
    assert(act.type == RouteActionType::None);
  }
  assert(monitor.Snapshot().bad_samples_in_window == 0);
  assert(monitor.Snapshot().degrade_count == 0);

  // Once real inbound RTP packets reach 5 (rx=5, tx=0), high-loss degrades.
  RouteAction loss_act;
  for (int i = 0; i < 15; ++i) {
    loss_act =
        monitor.OnSample(MakeSample(45000 + i * 1000, 20.0, 0.50, 5, 0, 15));
    if (i < 14) {
      assert(loss_act.type == RouteActionType::None);
    }
  }
  assert(loss_act.type == RouteActionType::SwitchToRelayUdp);
  assert(loss_act.reason == "high-loss");
}

void TestIceTransportSampleGlueAndSpoofedSrtcpBlackhole() {
  RouteQualityMonitor monitor(DefaultConfig());
  monitor.OnRouteChanged(RouteTier::P2P, 10000, true, true);
  uint32_t prev_rx = 0;
  uint32_t prev_tx = 0;
  uint64_t prev_ctrl = 0;
  uint64_t verified_ctrl = 0;
  uint32_t cur_rx = 1;
  uint32_t cur_tx = 60;

  // Initial grace packet.
  const RouteQualitySample s0 = BuildRouteQualitySample(
      10400, -1.0, 0.0f, 0.0f, cur_rx, cur_tx, verified_ctrl, prev_rx, prev_tx,
      prev_ctrl);
  assert(monitor.OnSample(s0).type == RouteActionType::None);

  // 10s of verified SRTCP keepalive under zero inbound RTP.
  for (int sec = 1; sec <= 10; ++sec) {
    cur_tx += 100;
    if (ShouldCountVerifiedRtcpControlPacket(true, true, true, true, true)) {
      ++verified_ctrl;
    }
    const RouteQualitySample s = BuildRouteQualitySample(
        15000 + sec * 1000, -1.0, 0.0f, 0.0f, cur_rx, cur_tx, verified_ctrl,
        prev_rx, prev_tx, prev_ctrl);
    assert(s.packets_rx == 0 && s.packets_tx == 100 &&
           s.control_packets_rx == 1);
    assert(monitor.OnSample(s).type == RouteActionType::None);
  }

  // Genuine blackhole + flood of spoofed/decrypt-failed SRTCP -> still
  // switches to RelayUdp at exact +4000ms.
  for (int step = 1; step <= 4; ++step) {
    cur_tx += 100;
    for (int f = 0; f < 50; ++f) {
      if (ShouldCountVerifiedRtcpControlPacket(true, true, true, false, true)) {
        ++verified_ctrl;
      }
    }
    const RouteQualitySample s = BuildRouteQualitySample(
        25000 + step * 1000, -1.0, 0.0f, 0.0f, cur_rx, cur_tx, verified_ctrl,
        prev_rx, prev_tx, prev_ctrl);
    assert(s.control_packets_rx == 0);
    const RouteAction act = monitor.OnSample(s);
    if (step < 4) {
      assert(act.type == RouteActionType::None);
    } else {
      assert(act.type == RouteActionType::SwitchToRelayUdp);
      assert(act.reason == "silent-blackhole");
    }
  }
}

void TestRelayInternalDegradePreservesPeriodicUpgrade() {
  RouteQualityMonitor monitor(DefaultConfig());
  // Session starts directly on RelayUdp (degrade_count == 0).
  monitor.OnRouteChanged(RouteTier::RelayUdp, 10000, true, true);

  // 1st periodic upgrade probe at +15s (t=25000); next scheduled at +30s
  // (t=55000).
  const RouteAction p1 =
      monitor.OnSample(MakeSample(25000, 30.0, 0.0, 10, 10));
  assert(p1.type == RouteActionType::ProbeUpgradeToP2P);
  assert(p1.reason == "periodic-upgrade");
  assert(monitor.Snapshot().degrade_count == 0);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 0);

  // RelayUdp experiences sustained packet loss from t=26000..40000 and
  // escalates internally to RelayTcpTls at t=40000.
  RouteAction relay_esc;
  for (int i = 0; i < 15; ++i) {
    relay_esc =
        monitor.OnSample(MakeSample(26000 + i * 1000, 40.0, 0.20, 10, 10));
    if (i < 14) {
      assert(relay_esc.type == RouteActionType::None);
    }
  }
  assert(relay_esc.type == RouteActionType::SwitchToRelayTcpTls);
  assert(monitor.Snapshot().degrade_count == 0);
  assert(monitor.Snapshot().next_upgrade_probe_ms == 0);

  // Switching RelayUdp -> RelayTcpTls must NOT disable periodic-upgrade or
  // replace it with a 120s cooldown. Next probe still fires on schedule at
  // t=55000!
  monitor.OnRouteChanged(RouteTier::RelayTcpTls, 41000, true, true);
  assert(monitor.OnSample(MakeSample(54999, 40.0, 0.0, 10, 10)).type ==
         RouteActionType::None);
  const RouteAction p2 =
      monitor.OnSample(MakeSample(55000, 40.0, 0.0, 10, 10));
  assert(p2.type == RouteActionType::ProbeUpgradeToP2P);
  assert(p2.reason == "periodic-upgrade");
  assert(monitor.Snapshot().degrade_count == 0);
}

void TestOnNetworkChangedRecoveryAndForceRelayImmunity() {
  // 1. Auto + degraded Relay (in 120s cooldown): OnNetworkChanged clears
  //    degrade/backoff/cooldown and schedules a 1500ms debounced P2P probe.
  {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
    for (int i = 0; i < 15; ++i) {
      monitor.OnSample(MakeSample(5000 + i * 1000, 30.0, 0.25, 10, 10));
    }
    assert(monitor.Snapshot().degrade_count == 1);
    assert(monitor.Snapshot().next_upgrade_probe_ms == 19000 + 120000);
    monitor.OnRouteChanged(RouteTier::RelayUdp, 20000, true, true);

    monitor.OnNetworkChanged(30000);
    const auto snap = monitor.Snapshot();
    assert(snap.degrade_count == 0);
    assert(snap.last_degrade_reason.empty());
    assert(snap.next_upgrade_probe_ms == 0);

    // Debounce: 1499ms later is still None; 1500ms fires ProbeUpgradeToP2P.
    assert(monitor.OnSample(MakeSample(31499, 30.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
    const RouteAction act =
        monitor.OnSample(MakeSample(31500, 30.0, 0.0, 10, 10));
    assert(act.type == RouteActionType::ProbeUpgradeToP2P);
    assert(act.target_tier == RouteTier::P2P);
    assert(act.reason == "network-changed");

    // If probe does not immediately switch, gentle periodic fallback resumes
    // from the agile 15s baseline (31500 + 15000 = 46500).
    assert(monitor.OnSample(MakeSample(46499, 30.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
    const RouteAction next_periodic =
        monitor.OnSample(MakeSample(46500, 30.0, 0.0, 10, 10));
    assert(next_periodic.type == RouteActionType::ProbeUpgradeToP2P);
    assert(next_periodic.reason == "periodic-upgrade");
  }

  // 2. Auto + P2P: OnNetworkChanged must NOT degrade or disturb P2P tier.
  {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
    assert(monitor.OnSample(MakeSample(6000, 20.0, 0.0, 10, 10)).type ==
           RouteActionType::None);
    monitor.OnNetworkChanged(10000);
    assert(monitor.Snapshot().current_tier == RouteTier::P2P);
    assert(monitor.Snapshot().degrade_count == 0);
    // Samples right after network change enjoy fresh grace and stay on P2P.
    assert(monitor.OnSample(MakeSample(11500, 250.0, 0.25, 10, 10)).type ==
           RouteActionType::None);
    assert(monitor.Snapshot().current_tier == RouteTier::P2P);
  }

  // 3. ForceRelayUdp / ForceRelayTcpTls: OnNetworkChanged MUST NEVER trigger
  //    auto P2P upgrade!
  for (RoutePreference pref :
       {RoutePreference::ForceRelayUdp, RoutePreference::ForceRelayTcpTls}) {
    RouteQualityMonitor monitor(DefaultConfig());
    monitor.OnRouteChanged(RouteTier::P2P, 0, true, true);
    monitor.SetManualPreference(pref, 1000);
    monitor.OnRouteChanged(
        pref == RoutePreference::ForceRelayUdp ? RouteTier::RelayUdp
                                               : RouteTier::RelayTcpTls,
        2000, true, true);
    monitor.OnNetworkChanged(5000);
    for (int t = 5500; t <= 200000; t += 1000) {
      assert(monitor.OnSample(MakeSample(t, 20.0, 0.0, 10, 10)).type ==
             RouteActionType::None);
    }
    assert(monitor.Snapshot().recovery_probe_count == 0);
  }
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
  TestSilentBlackhole4000msFastFallback();
  TestPeriodicRelayUpgradeDefaultExponentialBackoff();
  TestB3SteadyHighLatencyWanAndS8SpikeRegression();
  TestPeriodicUpgradeSkippedShortRetryAndAnswerStagger();
  TestEmptyNetTrafficStatsZeroInitialization();
  TestAsymmetricRemoteDesktop60sNoFalseDegrade();
  TestRealBlackhole4000msFastFallbackPreservedAfterAsymmetricStream();
  TestControlPacketsIsolatedFromLossThreshold();
  TestIceTransportSampleGlueAndSpoofedSrtcpBlackhole();
  TestRelayInternalDegradePreservesPeriodicUpgrade();
  TestOnNetworkChangedRecoveryAndForceRelayImmunity();
  std::cout << "All route_quality_monitor tests passed!" << std::endl;
  return 0;
}
