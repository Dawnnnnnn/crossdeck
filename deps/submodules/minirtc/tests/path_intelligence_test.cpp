/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "ice_agent.h"
#include "path_intelligence.h"
#include "port_mapping.h"

namespace {

using namespace minirtc;

bool HasEndpoint(const std::vector<TrackedEndpoint>& eps, const std::string& ip,
                 uint16_t port) {
  return std::any_of(eps.begin(), eps.end(), [&](const TrackedEndpoint& e) {
    return e.ip == ip && e.port == port;
  });
}

void TestEndpointStabilityTracker() {
  EndpointStabilityTracker tracker;
  assert(tracker.Size() == 0);

  // 1. Retention across transient STUN drops.
  auto active = tracker.Update({{"203.0.113.10", 40001, "stun"}}, 1000);
  assert(tracker.Size() == 1);
  assert(active.size() == 1);
  assert(HasEndpoint(active, "203.0.113.10", 40001));

  // Transient drop (empty current list) still retains cached endpoint.
  active = tracker.Update({}, 50000);
  assert(tracker.Size() == 1);
  assert(active.size() == 1);
  assert(HasEndpoint(active, "203.0.113.10", 40001));

  // Refresh extends lifetime past original expiry (1000 + 310000 = 311000).
  active = tracker.Update({{"203.0.113.10", 40001, "stun"}}, 200000);
  assert(tracker.Size() == 1);
  active = tracker.Update({}, 400000);
  assert(tracker.Size() == 1);
  assert(HasEndpoint(active, "203.0.113.10", 40001));

  // Just before 5m10s expiry (200000 + 310000 - 1 = 509999) -> still alive.
  active = tracker.Update({}, 509999);
  assert(tracker.Size() == 1);
  assert(HasEndpoint(active, "203.0.113.10", 40001));

  // At 5m10s expiry (200000 + 310000 = 510000) -> evicted.
  active = tracker.Update({}, 510000);
  assert(tracker.Size() == 0);
  assert(active.empty());

  // 2. Max-6-per-IP oldest eviction.
  tracker.Clear();
  for (uint16_t i = 0; i < 6; ++i) {
    active = tracker.Update(
        {{"203.0.113.5", static_cast<uint16_t>(40001 + i), "stun"}},
        1000 + static_cast<int64_t>(i) * 100);
    assert(tracker.Size() == static_cast<size_t>(i + 1));
  }
  assert(tracker.Size() == EndpointStabilityTracker::kDefaultMaxPortsPerIp);

  // Inserting 7th port for the same IP evicts oldest (40001).
  active = tracker.Update({{"203.0.113.5", 40007, "portmap"}}, 2000);
  assert(tracker.Size() == 6);
  assert(!HasEndpoint(active, "203.0.113.5", 40001));
  for (uint16_t p = 40002; p <= 40007; ++p) {
    assert(HasEndpoint(active, "203.0.113.5", p));
  }

  // Another IP has its own independent 6-port budget.
  active = tracker.Update({{"198.51.100.9", 50001, "static-hint"}}, 2100);
  assert(tracker.Size() == 7);
  assert(HasEndpoint(active, "198.51.100.9", 50001));
  assert(HasEndpoint(active, "203.0.113.5", 40002));

  tracker.Clear();
  assert(tracker.Size() == 0);

  std::cout << "[PASS] TestEndpointStabilityTracker\n";
}

void TestIsBetterPathScoring() {
  // Address scope classification (IPv4 & IPv6).
  assert(ClassifyAddressScope("127.0.0.1") == AddressScope::Loopback);
  assert(ClassifyAddressScope("::1") == AddressScope::Loopback);
  assert(ClassifyAddressScope("169.254.12.34") == AddressScope::LinkLocal);
  assert(ClassifyAddressScope("fe80::1%en0") == AddressScope::LinkLocal);
  assert(ClassifyAddressScope("10.0.0.5") == AddressScope::Private);
  assert(ClassifyAddressScope("172.16.20.1") == AddressScope::Private);
  assert(ClassifyAddressScope("192.168.1.42") == AddressScope::Private);
  assert(ClassifyAddressScope("fd12:3456:789a::1") == AddressScope::Private);
  assert(ClassifyAddressScope("::ffff:192.168.1.42") == AddressScope::Private);
  assert(ClassifyAddressScope("203.0.113.10") == AddressScope::Public);
  assert(ClassifyAddressScope("2001:db8::1") == AddressScope::Public);

  // 1. Direct always beats Relay (even if relay RTT is lower).
  {
    PathCandidateQuality direct{"203.0.113.1", 40000, false, false, 4, 80.0,
                                1200};
    PathCandidateQuality relay{"198.51.100.1", 3478, true, false, 4, 10.0,
                               1200};
    assert(IsBetterPath(direct, relay));
    assert(!IsBetterPath(relay, direct));
  }

  // 2. Direct UDP beats Direct TCP unless UDP RTT is unknown or >3x TCP.
  {
    PathCandidateQuality udp_ok{"203.0.113.1", 40000, false, false, 4, 45.0,
                                1200};
    PathCandidateQuality tcp_ok{"203.0.113.1", 40000, false, true, 4, 20.0,
                                1200};
    assert(IsBetterPath(udp_ok, tcp_ok));
    assert(!IsBetterPath(tcp_ok, udp_ok));

    PathCandidateQuality udp_bad{"203.0.113.1", 40000, false, false, 4, 70.0,
                                 1200};
    assert(!IsBetterPath(udp_bad, tcp_ok));
    assert(IsBetterPath(tcp_ok, udp_bad));

    PathCandidateQuality udp_unknown{"203.0.113.1", 40000, false, false, 4,
                                     -1.0, 1200};
    assert(!IsBetterPath(udp_unknown, tcp_ok));
    assert(IsBetterPath(tcp_ok, udp_unknown));
  }

  // 3. LAN Private (+20) beats Public Hairpin when latencies are close.
  {
    PathCandidateQuality lan{"192.168.1.20", 40000, false, false, 4, 6.0, 1200};
    PathCandidateQuality pub_hairpin{"203.0.113.20", 40000, false, false, 4,
                                     5.0, 1200};
    assert(IsBetterPath(lan, pub_hairpin));
    assert(!IsBetterPath(pub_hairpin, lan));
  }

  // 4. IPv6 (+10) wins when RTT is close (22ms vs 20ms).
  {
    PathCandidateQuality v6{"2001:db8::1", 40000, false, false, 6, 22.0, 1200};
    PathCandidateQuality v4{"203.0.113.1", 40000, false, false, 4, 20.0, 1200};
    assert(IsBetterPath(v6, v4));
    assert(!IsBetterPath(v4, v6));
  }

  // 5. Fast IPv4 (20ms) beats detour IPv6 (180ms).
  {
    PathCandidateQuality fast_v4{"203.0.113.1", 40000, false, false, 4, 20.0,
                                 1200};
    PathCandidateQuality slow_v6{"2001:db8::1", 40000, false, false, 6, 180.0,
                                 1200};
    assert(IsBetterPath(fast_v4, slow_v6));
    assert(!IsBetterPath(slow_v6, fast_v4));
  }

  // 6. Hysteresis (2% relative AND >=3ms absolute) prevents flapping on tie.
  {
    PathCandidateQuality cur{"203.0.113.1", 40000, false, false, 4, 20.0, 1200};
    PathCandidateQuality tiny_gain{"203.0.113.2", 40001, false, false, 4, 19.7,
                                   1200};
    PathCandidateQuality real_gain{"203.0.113.2", 40001, false, false, 4, 15.0,
                                   1200};
    assert(!IsBetterPath(tiny_gain, cur));
    assert(IsBetterPath(real_gain, cur));

    // >= 3ms absolute but < 2% relative (200ms -> 196.5ms = 1.75%) -> rejected.
    PathCandidateQuality high_rtt{"203.0.113.1", 40000, false, false, 4, 200.0,
                                  1200};
    PathCandidateQuality sub_2pct{"203.0.113.2", 40001, false, false, 4, 196.5,
                                  1200};
    assert(!IsBetterPath(sub_2pct, high_rtt));

    // >= 2% relative but < 3ms absolute (10ms -> 8ms = 20%, 2ms) -> rejected.
    PathCandidateQuality low_rtt{"203.0.113.1", 40000, false, false, 4, 10.0,
                                 1200};
    PathCandidateQuality sub_3ms{"203.0.113.2", 40001, false, false, 4, 8.0,
                                 1200};
    assert(!IsBetterPath(sub_3ms, low_rtt));
  }

  // 7. Same-address higher MTU upgrade.
  {
    PathCandidateQuality base{"203.0.113.1", 40000, false, false, 4, 20.0,
                              1200};
    PathCandidateQuality higher_mtu{"203.0.113.1", 40000, false, false, 4, 20.0,
                                    1440};
    assert(IsBetterPath(higher_mtu, base));
    assert(!IsBetterPath(base, higher_mtu));
    assert(!IsBetterPath(base, base));
  }

  std::cout << "[PASS] TestIsBetterPathScoring\n";
}

void TestPathMtuProberAndDfFlag() {
  // 1. Real UDP socket DF flag test.
  {
    assert(!SetSocketDontFragment(-1, false, true));

    int fd4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(fd4 >= 0);
    assert(SetSocketDontFragment(static_cast<intptr_t>(fd4), false, true));
    assert(SetSocketDontFragment(static_cast<intptr_t>(fd4), false, false));
#ifdef _WIN32
    closesocket(fd4);
#else
    close(fd4);
#endif

    int fd6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (fd6 >= 0) {
      assert(SetSocketDontFragment(static_cast<intptr_t>(fd6), true, true));
      assert(SetSocketDontFragment(static_cast<intptr_t>(fd6), true, false));
#ifdef _WIN32
      closesocket(fd6);
#else
      close(fd6);
#endif
    }
  }

  // 2. PathMtuProber state machine: 1200 -> 1440 on ACKs, immediate ceiling
  //    clamp on EMSGSIZE(1472), payload MTU math.
  {
    const auto& std_sizes = PathMtuProber::StandardProbeSizes();
    assert((std_sizes == std::vector<uint32_t>{1200, 1280, 1360, 1400, 1440,
                                               1472}));

    PathMtuProber prober;
    assert(prober.confirmed_mtu() == 1200);
    assert(!prober.completed());
    const uint32_t base_v4_payload = prober.recommended_payload_mtu(false);
    const uint32_t base_v6_payload = prober.recommended_payload_mtu(true);
    assert(base_v4_payload < 1200 && base_v6_payload < base_v4_payload);
    assert(base_v4_payload - base_v6_payload == 20);

    auto batch1 = prober.NextProbes(0, 3);
    assert((batch1 == std::vector<uint32_t>{1280, 1360, 1400}));
    prober.OnProbeSent(1280, 1, 0);
    prober.OnProbeSent(1360, 2, 0);
    prober.OnProbeSent(1400, 3, 0);

    // Next batch yields remaining sizes while batch1 is in-flight.
    auto batch2 = prober.NextProbes(10, 3);
    assert((batch2 == std::vector<uint32_t>{1440, 1472}));
    prober.OnProbeSent(1440, 4, 10);
    prober.OnProbeSent(1472, 5, 10);

    // No further probes while all are in-flight.
    assert(prober.NextProbes(20, 3).empty());

    // EMSGSIZE on 1472 immediately clamps ceiling below 1472.
    prober.OnProbeErrorMsgSize(1472);
    assert(!prober.OnProbeAcked(5, 25));  // Erased by ceiling clamp.

    // ACK 1440 directly jumps confirmed_mtu to 1440 and completes probing!
    assert(prober.OnProbeAcked(4, 30));
    assert(prober.confirmed_mtu() == 1440);
    assert(prober.completed());
    assert(prober.NextProbes(40, 3).empty());

    // Older/smaller ACKs do not regress confirmed_mtu.
    assert(!prober.OnProbeAcked(1, 35));
    assert(prober.confirmed_mtu() == 1440);

    const uint32_t up_v4_payload = prober.recommended_payload_mtu(false);
    const uint32_t up_v6_payload = prober.recommended_payload_mtu(true);
    assert(up_v4_payload > base_v4_payload);
    assert(up_v4_payload < 1440);
    assert(up_v4_payload - up_v6_payload == 20);

    // Timeout & retry exhaustion path.
    prober.Reset();
    assert(prober.confirmed_mtu() == 1200);
    assert(!prober.completed());
    for (int attempt = 0; attempt < 3; ++attempt) {
      const int64_t t = static_cast<int64_t>(attempt) * 2000;
      auto probes = prober.NextProbes(t, 10);
      assert(probes.size() == 5);  // 1280, 1360, 1400, 1440, 1472
      uint32_t pid = static_cast<uint32_t>(100 + attempt * 10);
      for (uint32_t sz : probes) {
        prober.OnProbeSent(sz, pid++, t);
      }
      prober.OnTick(t + 1600);
    }
    assert(prober.completed());
    assert(prober.confirmed_mtu() == 1200);

    // B7: Blackhole detection & safe step-down (1440 -> 1200 -> 1100) +
    // kMinPayloadMtu floor of 1024.
    static_assert(PathMtuProber::kMinPayloadMtu == 1024u,
                  "payload MTU floor must be 1024");
    prober.Reset();
    prober.OnProbeSent(1440, 500, 0);
    assert(prober.OnProbeAcked(500, 20));
    assert(prober.confirmed_mtu() == 1440);
    assert(!prober.blackhole_detected());

    // 3 consecutive timeouts at confirmed_mtu (1440) -> step down to 1200.
    for (int i = 0; i < 3; ++i) {
      const int64_t t = 10000 + static_cast<int64_t>(i) * 20000;
      const uint32_t check_sz = prober.NextBlackholeCheckProbe(t, 10000);
      assert(check_sz == 1440u);
      prober.OnProbeSent(check_sz, static_cast<uint32_t>(600 + i), t);
      const bool stepped = prober.OnTick(t + 1600);
      assert(stepped == (i == 2));
    }
    assert(prober.blackhole_detected());
    assert(prober.confirmed_mtu() == 1200u);

    // 3 more consecutive timeouts at 1200 -> step down safely to 1100.
    for (int i = 0; i < 3; ++i) {
      const bool stepped = prober.RecordCurrentMtuProbeResult(false);
      assert(stepped == (i == 2));
    }
    assert(prober.confirmed_mtu() == PathMtuProber::kBlackholeFallbackMtu);
    assert(prober.recommended_payload_mtu(false) == 1032u);

    // EMSGSIZE below confirmed_mtu immediately lowers confirmed_mtu safely.
    prober.Reset();
    prober.OnProbeSent(1280, 700, 0);
    assert(prober.OnProbeAcked(700, 10));
    prober.OnProbeSent(1440, 701, 20);
    assert(prober.OnProbeAcked(701, 30));
    assert(prober.confirmed_mtu() == 1440u);
    prober.OnProbeErrorMsgSize(1300u);
    assert(prober.confirmed_mtu() == 1280u);
    assert(prober.blackhole_detected());
  }

  std::cout << "[PASS] TestPathMtuProberAndDfFlag\n";
}

void TestNatLifetimeProberAndStaticHint() {
  // 1. B1: NatLifetimeProber finer CGNAT gradient {8, 12, 15, 20, 30, 60}s
  //    and 0.7 * observed keepalive clamped to [8s, 45s].
  {
    const auto& def_sec = NatLifetimeProber::DefaultIntervalsSec();
    assert((def_sec == std::vector<uint32_t>{8, 12, 15, 20, 30, 60}));

    NatLifetimeProber prober;
    assert(!prober.active());
    assert(!prober.finished());
    assert(prober.recommended_keepalive_ms() == 10000u);

    prober.Start(0);
    assert(prober.active());
    assert(!prober.finished());
    assert(!prober.ShouldSendProbe(7999));
    assert(prober.ShouldSendProbe(8000));

    // Step 1: 8s succeeds -> 0.7 * 8000 = 5600 clamped to 8000 floor.
    prober.OnProbeSent(8000);
    assert(prober.in_flight());
    assert(!prober.IsProbeTimedOut(10499, 2500));
    assert(prober.IsProbeTimedOut(10500, 2500));
    assert(!prober.ShouldSendProbe(8000));
    prober.OnProbeAcked(8050);
    assert(prober.observed_alive_ms() == 8000u);
    assert(prober.recommended_keepalive_ms() == 8000u);
    assert(prober.active());

    // Step 2: 12s succeeds -> 0.7 * 12000 = 8400ms.
    assert(!prober.ShouldSendProbe(20049));
    assert(prober.ShouldSendProbe(20050));
    prober.OnProbeSent(20050);
    prober.OnProbeAcked(20100);
    assert(prober.observed_alive_ms() == 12000u);
    assert(prober.recommended_keepalive_ms() == 8400u);
    assert(prober.active());

    // Step 3: 15s times out -> locks alive=12s, recommended keepalive = 8.4s.
    assert(!prober.ShouldSendProbe(35099));
    assert(prober.ShouldSendProbe(35100));
    prober.OnProbeSent(35100);
    assert(prober.IsProbeTimedOut(37600, 2500));
    prober.OnProbeTimeout(37600);
    assert(prober.finished());
    assert(!prober.active());
    assert(prober.observed_alive_ms() == 12000u);
    assert(prober.recommended_keepalive_ms() == 8400u);

    // Full default gradient ACKed (max 60s -> 0.7 * 60000 = 42000ms).
    prober.Reset();
    prober.Start(0);
    int64_t t = 0;
    for (uint32_t iv : {8000u, 12000u, 15000u, 20000u, 30000u, 60000u}) {
      t += iv;
      assert(prober.ShouldSendProbe(t));
      prober.OnProbeSent(t);
      t += 20;
      prober.OnProbeAcked(t);
    }
    assert(prober.finished());
    assert(prober.observed_alive_ms() == 60000u);
    assert(prober.recommended_keepalive_ms() == 42000u);

    // Upper clamp (custom 120s -> 0.7 * 120s = 84s clamped to 45s).
    NatLifetimeProber long_prober({120000u});
    long_prober.Start(0);
    long_prober.OnProbeSent(120000);
    long_prober.OnProbeAcked(120020);
    assert(long_prober.recommended_keepalive_ms() == 45000u);

    // Clamp lower bound (8s immediate timeout -> alive=0, keepalive=8s).
    prober.Reset();
    prober.Start(0);
    prober.OnProbeSent(8000);
    prober.OnProbeTimeout(10500);
    assert(prober.finished());
    assert(prober.observed_alive_ms() == 0u);
    assert(prober.recommended_keepalive_ms() == 8000u);
  }

  // 2. BuildStaticPortForwardHint.
  {
    const auto h1 = BuildStaticPortForwardHint(NatType::LinearSymmetric,
                                               "203.0.113.5", 52000, 51820);
    assert(h1.has_value());
    assert(h1->ip == "203.0.113.5");
    assert(h1->port == 51820);

    const auto h2 = BuildStaticPortForwardHint(NatType::RandomSymmetric,
                                               "198.51.100.8", 41234, 40000);
    assert(h2.has_value());
    assert(h2->ip == "198.51.100.8");
    assert(h2->port == 40000);

    // Non-symmetric NAT -> nullopt.
    assert(!BuildStaticPortForwardHint(NatType::Cone, "203.0.113.5", 52000,
                                       51820)
                .has_value());
    assert(!BuildStaticPortForwardHint(NatType::None, "203.0.113.5", 52000,
                                       51820)
                .has_value());
    assert(!BuildStaticPortForwardHint(NatType::Unknown, "203.0.113.5", 52000,
                                       51820)
                .has_value());

    // Private / CGNAT IP -> nullopt.
    assert(!BuildStaticPortForwardHint(NatType::LinearSymmetric, "192.168.1.5",
                                       52000, 51820)
                .has_value());
    assert(!BuildStaticPortForwardHint(NatType::RandomSymmetric, "100.64.0.1",
                                       52000, 51820)
                .has_value());

    // Zero or identical local port -> nullopt.
    assert(!BuildStaticPortForwardHint(NatType::LinearSymmetric, "203.0.113.5",
                                       52000, 0)
                .has_value());
    assert(!BuildStaticPortForwardHint(NatType::LinearSymmetric, "203.0.113.5",
                                       51820, 51820)
                .has_value());
  }

  std::cout << "[PASS] TestNatLifetimeProberAndStaticHint\n";
}

void TestNatProfileCachePersistenceAndStunPrioritization() {
  // 1. Fingerprint determinism, order-invariance across local interfaces, and
  //    sensitivity to gateway changes.
  const std::string fp1 = ComputeGatewayFingerprint(
      "192.168.10.12", "192.168.10.1", {"192.168.10.12", "10.0.0.5"});
  const std::string fp2 = ComputeGatewayFingerprint(
      "192.168.10.12", "192.168.10.1", {"10.0.0.5", "192.168.10.12", "2001:db8::1"});
  const std::string fp_other_gw = ComputeGatewayFingerprint(
      "192.168.10.12", "192.168.20.1", {"192.168.10.12", "10.0.0.5"});
  assert(fp1.size() == 64);
  assert(fp1 == fp2);
  assert(fp1 != fp_other_gw);
  assert(ComputeGatewayFingerprint("", "", {}).empty());

  // 2. PrioritizeStunByProfile promotes working STUNs first while preserving
  //    every original server deterministically.
  const std::vector<StunEndpoint> servers = {
      {"192.0.2.10", 3478},
      {"192.0.2.20", 3478},
      {"192.0.2.30", 3478},
      {"192.0.2.40", 3478},
  };
  NatGatewayProfile hint;
  hint.fingerprint = fp1;
  hint.working_stun_servers = {"192.0.2.30:3478", "192.0.2.20:3478"};
  const auto reordered = PrioritizeStunByProfile(servers, hint);
  assert(reordered.size() == 4);
  assert(reordered[0].host == "192.0.2.30");
  assert(reordered[1].host == "192.0.2.20");
  assert(reordered[2].host == "192.0.2.10");
  assert(reordered[3].host == "192.0.2.40");

  // 3. Persistence across NatProfileCache instances + merge + 7-day TTL expiry.
  const std::string tmp_path = "/tmp/minirtc_nat_profile_cache_test.json";
  const int64_t t0 = 1700000000000LL;
  {
    NatProfileCache writer(tmp_path);
    writer.Clear();
    assert(!writer.Lookup(fp1, t0).has_value());

    NatGatewayProfile p;
    p.fingerprint = fp1;
    p.nat_type = "linear-symmetric";
    p.nat_filter = "port-restricted";
    p.port_step = 2;
    p.port_jitter = 1;
    p.double_nat = true;
    p.detected_nat_hops = 2;
    p.known_egress_ips = {"203.0.113.10", "192.168.1.1"};  // private filtered
    p.working_stun_servers = {"192.0.2.30:3478"};
    p.preferred_local_ip = "192.168.255.10";
    p.preferred_egress_ip = "203.0.113.10";
    writer.MergeAndStore(p, t0);
    assert(writer.Size() == 1);
  }
  {
    NatProfileCache reader(tmp_path);
    const auto hit = reader.Lookup(fp1, t0 + 5000);
    assert(hit.has_value());
    assert(hit->nat_type == "linear-symmetric");
    assert(hit->nat_filter == "port-restricted");
    assert(hit->port_step == 2 && hit->port_jitter == 1);
    assert(hit->double_nat && hit->detected_nat_hops == 2);
    assert(hit->known_egress_ips.size() == 1 &&
           hit->known_egress_ips[0] == "203.0.113.10");
    assert(hit->working_stun_servers.size() == 1 &&
           hit->working_stun_servers[0] == "192.0.2.30:3478");
    assert(hit->preferred_local_ip == "192.168.255.10");
    assert(hit->preferred_egress_ip == "203.0.113.10");
    assert(hit->hit_count == 1);

    // Merge a newly observed public egress IP; invalid preferred_local_ip and
    // private preferred_egress_ip must be ignored.
    NatGatewayProfile upd;
    upd.fingerprint = fp1;
    upd.known_egress_ips = {"203.0.113.11"};
    upd.preferred_local_ip = "not-an-ip";
    upd.preferred_egress_ip = "192.168.1.99";
    reader.MergeAndStore(upd, t0 + 10000);
    const auto hit2 = reader.Lookup(fp1, t0 + 12000);
    assert(hit2.has_value());
    assert(hit2->known_egress_ips.size() == 2);
    assert(hit2->known_egress_ips[0] == "203.0.113.11");
    assert(hit2->known_egress_ips[1] == "203.0.113.10");
    assert(hit2->preferred_local_ip == "192.168.255.10");
    assert(hit2->preferred_egress_ip == "203.0.113.10");

    // Updating preferred_egress_ip to a winning public IP promotes it to index 0
    // of known_egress_ips and persists across cache reload.
    NatGatewayProfile win_upd;
    win_upd.fingerprint = fp1;
    win_upd.preferred_egress_ip = "203.0.113.10";
    reader.MergeAndStore(win_upd, t0 + 13000);
    {
      NatProfileCache reloader(tmp_path);
      const auto hit3 = reloader.Lookup(fp1, t0 + 14000);
      assert(hit3.has_value());
      assert(hit3->preferred_egress_ip == "203.0.113.10");
      assert(hit3->known_egress_ips.size() == 2);
      assert(hit3->known_egress_ips[0] == "203.0.113.10");
      assert(hit3->known_egress_ips[1] == "203.0.113.11");
    }

    // 7-day TTL expiry evicts stale profile.
    const auto expired =
        reader.Lookup(fp1, t0 + 13000 + NatProfileCache::kDefaultTtlMs + 1);
    assert(!expired.has_value());
    assert(reader.Size() == 0);

    // LRU cap enforcement (kMaxProfiles = 32).
    for (size_t i = 0; i < NatProfileCache::kMaxProfiles + 5; ++i) {
      NatGatewayProfile item;
      item.fingerprint = ComputeGatewayFingerprint(
          "10.0.0." + std::to_string(i + 1), "10.0.0.254", {});
      item.nat_type = "cone";
      reader.MergeAndStore(item, t0 + static_cast<int64_t>(i) * 1000);
    }
    assert(reader.Size() == NatProfileCache::kMaxProfiles);
    reader.Clear();
  }

  std::cout << "[PASS] TestNatProfileCachePersistenceAndStunPrioritization\n";
}

void TestSleepWakeAndPortMappingSafetyAndD1() {
  // D5: OS sleep/wake and SIGSTOP/SIGCONT suspend detection.
  assert(!DetectSystemSleepWake(1000, 1005));
  assert(!DetectSystemSleepWake(1000, 1500));   // Small NTP jitter <= 3000ms
  assert(DetectSystemSleepWake(4000, 4000));    // 4s SIGSTOP/SIGCONT (> 3500ms)
  assert(DetectSystemSleepWake(1000, 6500));    // OS suspend (wall skew > 3000ms)
  assert(DetectSystemSleepWake(1000, -3000));   // Large negative clock step
  assert(!DetectSystemSleepWake(-100, 100));

  // D1: Unverified IPv6 (unknown RTT <= 0) must NEVER beat measured IPv4.
  {
    PathCandidateQuality measured_v4{"203.0.113.10", 40000, false, false, 4,
                                     50.0, 1200};
    PathCandidateQuality unverified_v6{"2001:db8::10", 40000, false, false, 6,
                                       -1.0, 1200};
    assert(!IsBetterPath(unverified_v6, measured_v4));
    assert(IsBetterPath(measured_v4, unverified_v6));
  }

  // D6: Strict private/CGNAT/RFC2544 UPnP rejection + live STUN cross-check.
  assert(!IsPublicPortMappingIp(""));
  assert(!IsPublicPortMappingIp("0.0.0.0"));
  assert(!IsPublicPortMappingIp("127.0.0.1"));
  assert(!IsPublicPortMappingIp("10.0.0.1"));
  assert(!IsPublicPortMappingIp("172.16.0.1"));
  assert(!IsPublicPortMappingIp("192.168.1.1"));
  assert(!IsPublicPortMappingIp("100.64.0.1"));
  assert(!IsPublicPortMappingIp("100.127.255.254"));
  assert(!IsPublicPortMappingIp("169.254.10.20"));
  assert(!IsPublicPortMappingIp("198.18.0.1"));
  assert(!IsPublicPortMappingIp("198.19.255.254"));
  assert(IsPublicPortMappingIp("203.0.113.10"));
  assert(IsPublicPortMappingIp("8.8.8.8"));

  PortMappingLease private_lease;
  private_lease.protocol = PortMappingProtocol::Upnp;
  private_lease.external_ip = "100.64.1.2";
  private_lease.external_port = 50000;
  private_lease.internal_port = 50000;
  private_lease.lifetime_sec = 300;
  private_lease.external_is_public = false;
  assert(!IsPortMappingLeaseSafeForInjection(private_lease, {"203.0.113.10"}));
  // Even if caller mistakenly set external_is_public=true on RFC1918/CGNAT,
  // IsPortMappingLeaseSafeForInjection still strictly rejects it!
  private_lease.external_is_public = true;
  assert(!IsPortMappingLeaseSafeForInjection(private_lease, {}));

  PortMappingLease bogus_public_lease;
  bogus_public_lease.protocol = PortMappingProtocol::Upnp;
  bogus_public_lease.external_ip = "203.0.113.250";
  bogus_public_lease.external_port = 50000;
  bogus_public_lease.internal_port = 50000;
  bogus_public_lease.lifetime_sec = 300;
  bogus_public_lease.external_is_public = true;
  // Mismatches live STUN IP -> rejected!
  assert(!IsPortMappingLeaseSafeForInjection(bogus_public_lease,
                                             {"203.0.113.10"}));
  // Matches live STUN IP -> accepted!
  assert(IsPortMappingLeaseSafeForInjection(
      bogus_public_lease, {"203.0.113.10", "203.0.113.250"}));

  // C8: NatProfileCache retains up to 16 public ECMP egress IPs.
  {
    const std::string tmp_path = "/tmp/minirtc_nat_profile_ecmp16_test.json";
    NatProfileCache cache(tmp_path);
    cache.Clear();
    const std::string fp =
        ComputeGatewayFingerprint("10.1.0.2", "10.1.0.1", {});
    NatGatewayProfile p;
    p.fingerprint = fp;
    for (int i = 1; i <= 12; ++i) {
      p.known_egress_ips.push_back("203.0.113." + std::to_string(i));
    }
    cache.MergeAndStore(p, 1700000000000LL);
    const auto hit = cache.Lookup(fp, 1700000005000LL);
    assert(hit.has_value());
    assert(hit->known_egress_ips.size() == 12u);
    cache.Clear();
  }

  std::cout << "[PASS] TestSleepWakeAndPortMappingSafetyAndD1\n";
}

void TestMultiNicCachedEgressPoolAndWideStunFanout() {
  const int64_t now_unix_ms = 1700000100000LL;
  NatGatewayProfile profile;
  profile.fingerprint =
      ComputeGatewayFingerprint("192.168.255.10", "192.168.255.1",
                                {"192.168.255.10", "30.26.143.46"});
  profile.nat_type = "random-symmetric";
  profile.preferred_local_ip = "192.168.255.10";
  profile.preferred_egress_ip = "198.51.100.26";
  profile.known_egress_ips = {
      "198.51.100.26", "198.51.100.213", "198.51.100.200", "198.51.100.189",
      "203.0.113.68",  "203.0.113.52",   "203.0.113.142",  "192.168.1.99"};
  profile.updated_at_ms = now_unix_ms - 60000;

  // 1. Multi-NIC: preferred NIC gets preferred_egress_ip injected at index 0
  //    plus recent cached public egress IPs (capped at 6, skipping live sample
  //    IP and private IPs).
  {
    PunchMappingSnapshot primary_snap;
    primary_snap.local_ip = "192.168.255.10";
    primary_snap.addr_family = 4;
    primary_snap.samples.push_back(
        {1, 1, "192.0.2.1", "198.51.100.213", 3478, 41000, 1000, 1});

    const size_t injected = IceAgent::ApplyCachedEgressPoolToSnapshot(
        primary_snap, profile, now_unix_ms, /*v4_nic_count=*/2u);
    assert(injected == 6u);
    assert(primary_snap.extra_ips.size() == 6u);
    assert(primary_snap.extra_ips[0] == "198.51.100.26");
    assert(std::find(primary_snap.extra_ips.begin(),
                     primary_snap.extra_ips.end(),
                     "198.51.100.213") == primary_snap.extra_ips.end());
    assert(std::find(primary_snap.extra_ips.begin(),
                     primary_snap.extra_ips.end(),
                     "192.168.1.99") == primary_snap.extra_ips.end());
    // Idempotent on repeat application.
    assert(IceAgent::ApplyCachedEgressPoolToSnapshot(
               primary_snap, profile, now_unix_ms, 2u) == 0u);
  }

  // 2. Multi-NIC isolation: secondary NIC must NEVER absorb preferred NIC's
  //    cached egress pool, even if secondary NIC gathered first (v4_nic_count=1).
  {
    PunchMappingSnapshot secondary_snap;
    secondary_snap.local_ip = "30.26.143.46";
    secondary_snap.addr_family = 4;
    secondary_snap.samples.push_back(
        {2, 1, "192.0.2.1", "203.0.113.9", 3478, 42000, 1000, 1});
    assert(IceAgent::ApplyCachedEgressPoolToSnapshot(
               secondary_snap, profile, now_unix_ms, /*v4_nic_count=*/2u) == 0u);
    assert(secondary_snap.extra_ips.empty());
    assert(IceAgent::ApplyCachedEgressPoolToSnapshot(
               secondary_snap, profile, now_unix_ms, /*v4_nic_count=*/1u) == 0u);
    assert(secondary_snap.extra_ips.empty());
  }

  // 3. Expired egress pool (> 24h) does NOT inject missing IPs, yet still
  //    reorders an already-live preferred_egress_ip to index 0.
  {
    NatGatewayProfile stale = profile;
    stale.updated_at_ms =
        now_unix_ms - NatProfileCache::kEgressPoolFreshMs - 1000;
    PunchMappingSnapshot snap_missing;
    snap_missing.local_ip = "192.168.255.10";
    snap_missing.addr_family = 4;
    assert(IceAgent::ApplyCachedEgressPoolToSnapshot(
               snap_missing, stale, now_unix_ms, 2u) == 0u);
    assert(snap_missing.extra_ips.empty());

    PunchMappingSnapshot snap_live;
    snap_live.local_ip = "192.168.255.10";
    snap_live.addr_family = 4;
    snap_live.extra_ips = {"198.51.100.200", "198.51.100.26"};
    assert(IceAgent::ApplyCachedEgressPoolToSnapshot(
               snap_live, stale, now_unix_ms, 2u) == 0u);
    assert(snap_live.extra_ips[0] == "198.51.100.26");
  }

  // 4. Wide STUN fan-out triggers on cached multi-egress preferred NIC even
  //    when initial 3-STUN probe only saw 1 response and 0 extra_ips.
  {
    ConcurrentStunProbeResult one_resp;
    one_resp.udp_reachable = true;
    one_resp.best_mapped = {"198.51.100.213", 41000};
    StunServerObservation obs;
    obs.mapped = one_resp.best_mapped;
    one_resp.observations.push_back(obs);

    assert(IceAgent::ShouldRunWideStunFanout(
        one_resp, /*udp_server_count=*/8u, profile, now_unix_ms,
        "192.168.255.10", /*nic_count=*/2u));
    // Secondary NIC does not run unnecessary wide fan-out without live extra_ips.
    assert(!IceAgent::ShouldRunWideStunFanout(
        one_resp, 8u, profile, now_unix_ms, "30.26.143.46", 2u));
    // Too few STUN servers -> no fan-out.
    assert(!IceAgent::ShouldRunWideStunFanout(
        one_resp, 3u, profile, now_unix_ms, "192.168.255.10", 2u));
    // Stale profile -> no cached-only fan-out.
    NatGatewayProfile stale = profile;
    stale.updated_at_ms =
        now_unix_ms - NatProfileCache::kEgressPoolFreshMs - 1000;
    assert(!IceAgent::ShouldRunWideStunFanout(
        one_resp, 8u, stale, now_unix_ms, "192.168.255.10", 2u));
    // Live extra_ips always triggers wide fan-out on any NIC.
    ConcurrentStunProbeResult multi_live = one_resp;
    multi_live.extra_ips.push_back("198.51.100.26");
    assert(IceAgent::ShouldRunWideStunFanout(
        multi_live, 8u, std::nullopt, now_unix_ms, "30.26.143.46", 2u));
  }

  // 5. EndpointStabilityTracker preserves per-NIC source tags for scoped
  //    multi-NIC restoration without cross-NIC contamination.
  {
    EndpointStabilityTracker tracker(310000, 6);
    tracker.Update({{"198.51.100.26", 41001, "stun:192.168.255.10"},
                    {"203.0.113.9", 42001, "stun:30.26.143.46"}},
                   1000);
    const auto retained = tracker.Update(
        {{"198.51.100.213", 41002, "stun:192.168.255.10"}}, 5000);
    bool found_pref_retained = false;
    bool found_sec_tag = false;
    for (const auto& te : retained) {
      if (te.ip == "198.51.100.26" && te.source == "stun:192.168.255.10") {
        found_pref_retained = true;
      }
      if (te.ip == "203.0.113.9" && te.source == "stun:30.26.143.46") {
        found_sec_tag = true;
      }
    }
    assert(found_pref_retained && found_sec_tag);
  }

  std::cout << "[PASS] TestMultiNicCachedEgressPoolAndWideStunFanout\n";
}

}  // namespace

int main() {
  TestEndpointStabilityTracker();
  TestIsBetterPathScoring();
  TestPathMtuProberAndDfFlag();
  TestNatLifetimeProberAndStaticHint();
  TestNatProfileCachePersistenceAndStunPrioritization();
  TestSleepWakeAndPortMappingSafetyAndD1();
  TestMultiNicCachedEgressPoolAndWideStunFanout();
  std::cout << "ALL PATH INTELLIGENCE TESTS PASSED!\n";
  return 0;
}
