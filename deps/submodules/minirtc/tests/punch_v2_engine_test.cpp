#include <glib.h>

#include <cassert>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "ice_utils.h"
#include "nat_traversal.h"
#include "nice/agent.h"
#include "nice/interfaces.h"
#include "nice/punch.h"
#include "punch_budget.h"
#include "punch_config.h"
#include "punch_coordinator.h"
#include "punch_protocol.h"
#include "punch_runtime.h"
#include "punch_scheduler.h"

#undef NDEBUG
#include <cassert>

namespace {
using namespace minirtc;
using namespace minirtc::punch;

PunchConfig MakeV2Config() {
  PunchConfig c;
  c.mode = PunchMode::EnhancedV2;
  assert(c.Validate());
  return c;
}

PunchMappingSnapshot MakeSnap(
    uint64_t socket, const std::string& local_ip, uint16_t local_port,
    const std::string& foundation, const std::string& mapped_ip,
    const std::vector<std::pair<std::string, uint16_t>>& server_ports,
    int64_t now_ms, NicKind nic = NicKind::Wired, uint8_t family = 4) {
  PunchMappingSnapshot s;
  s.socket = socket;
  s.generation = 1;
  s.local_ip = local_ip;
  s.local_port = local_port;
  s.foundation = foundation;
  s.component = 1;
  s.nic_kind = nic;
  s.nic_cost = NicKindCost(nic);
  s.addr_family = family;
  uint32_t seq = 1;
  for (const auto& [srv, port] : server_ports) {
    s.samples.push_back(
        {socket, 1, srv, mapped_ip, 3478, port, now_ms - 100, seq++});
  }
  return s;
}

void TestFiveNatClassification() {
  // 1. None (direct public IPv4)
  auto a_none = AnalyzeNatMappings(
      {{"192.0.2.1", 3478, "198.51.100.10", 50000, 1}}, "198.51.100.10", 50000);
  assert(a_none.nat_type == NatType::None);

  // 2. Cone (same mapped port across >=2 STUN servers)
  auto a_cone = AnalyzeNatMappings(
      {{"192.0.2.1", 3478, "198.51.100.10", 50000, 1},
       {"192.0.2.2", 3478, "198.51.100.10", 50000, 2}},
      "192.168.1.10", 50000);
  assert(a_cone.nat_type == NatType::Cone);

  // 3. LinearSymmetric (strict constant delta = +2)
  auto a_lin = AnalyzeNatMappings(
      {{"192.0.2.1", 3478, "198.51.100.10", 40000, 1},
       {"192.0.2.2", 3478, "198.51.100.10", 40002, 2},
       {"192.0.2.3", 3478, "198.51.100.10", 40004, 3}},
      "10.0.0.2", 50000);
  assert(a_lin.nat_type == NatType::LinearSymmetric);
  assert(a_lin.port_step == 2);
  assert(a_lin.port_jitter == 0);

  // 4. Quasi-linear (+1, +2 -> LinearSymmetric with jitter=1)
  auto a_qlin = AnalyzeNatMappings(
      {{"192.0.2.1", 3478, "198.51.100.10", 40000, 1},
       {"192.0.2.2", 3478, "198.51.100.10", 40001, 2},
       {"192.0.2.3", 3478, "198.51.100.10", 40003, 3}},
      "10.0.0.2", 50000);
  assert(a_qlin.nat_type == NatType::LinearSymmetric);
  assert(a_qlin.port_step == 1);
  assert(a_qlin.port_jitter == 1);

  // 5. RandomSymmetric (irregular ports)
  auto a_rand = AnalyzeNatMappings(
      {{"192.0.2.1", 3478, "198.51.100.10", 12000, 1},
       {"192.0.2.2", 3478, "198.51.100.10", 54123, 2},
       {"192.0.2.3", 3478, "198.51.100.10", 23456, 3}},
      "10.0.0.2", 50000);
  assert(a_rand.nat_type == NatType::RandomSymmetric);

  // 6. Global IPv6 direct
  assert(IsGlobalIpv6ForPunch("2409:8a1e:1234:5678::1"));
  assert(!IsGlobalIpv6ForPunch("fe80::1"));
  assert(!IsGlobalIpv6ForPunch("fc00::1"));
  assert(!IsGlobalIpv6ForPunch("::1"));
  assert(DetectIpFamily("2409:8a1e:1234::1") == 6);
  assert(DetectIpFamily("198.51.100.1") == 4);
}

void TestAllNineNatMatrixAndRoleSwap() {
  const int64_t now = 20000;
  const auto cfg = MakeV2Config();

  auto mk_hello = [&](const PunchMappingSnapshot& s) {
    auto h = PunchHelloV2({s}, cfg, 1, now, 180000, s.local_ip);
    assert(h.has_value());
    assert(IsV2Hello(*h));
    assert(!ControlPayload(Kind::Hello, *h).empty());
    return *h;
  };

  auto h_none = mk_hello(MakeSnap(1, "198.51.100.1", 50000, "f0", "198.51.100.1",
                                  {{"192.0.2.1", 50000}}, now));
  auto h_cone_a = mk_hello(MakeSnap(2, "192.168.1.2", 51000, "f1", "198.51.100.2",
                                    {{"192.0.2.1", 51000}, {"192.0.2.2", 51000}}, now));
  auto h_cone_b = mk_hello(MakeSnap(3, "192.168.2.2", 52000, "f2", "203.0.113.2",
                                    {{"192.0.2.1", 52000}, {"192.0.2.2", 52000}}, now));
  auto h_lin_a = mk_hello(MakeSnap(4, "10.0.0.2", 53000, "f3", "198.51.100.3",
                                   {{"192.0.2.1", 30000},
                                    {"192.0.2.2", 30002},
                                    {"192.0.2.3", 30004}},
                                   now));
  auto h_lin_b = mk_hello(MakeSnap(5, "10.0.1.2", 54000, "f4", "203.0.113.3",
                                   {{"192.0.2.1", 40000},
                                    {"192.0.2.2", 40001},
                                    {"192.0.2.3", 40002}},
                                   now));
  auto h_rand_a = mk_hello(MakeSnap(6, "10.1.0.2", 55000, "f5", "198.51.100.4",
                                    {{"192.0.2.1", 11000},
                                     {"192.0.2.2", 45123},
                                     {"192.0.2.3", 29876}},
                                    now));
  auto h_rand_b = mk_hello(MakeSnap(7, "10.2.0.2", 56000, "f6", "203.0.113.4",
                                    {{"192.0.2.1", 61000},
                                     {"192.0.2.2", 18345},
                                     {"192.0.2.3", 39211}},
                                    now));
  auto h_v6_a = mk_hello(MakeSnap(8, "2409:8a1e:1::10", 57000, "f7",
                                  "2409:8a1e:1::10", {}, now, NicKind::Wired, 6));
  auto h_v6_b = mk_hello(MakeSnap(9, "2409:8a1e:2::20", 58000, "f8",
                                  "2409:8a1e:2::20", {}, now, NicKind::Wired, 6));

  // 1. None <-> Random
  auto p_na = MakePunchPlanV2(h_none, h_rand_b);
  assert(p_na && (*p_na)["strategy"] == "none-any" && (*p_na)["offer_role"] == "direct");

  // 2. Cone <-> Linear
  auto p_cl = MakePunchPlanV2(h_cone_a, h_lin_b);
  assert(p_cl && (*p_cl)["strategy"] == "cone-linear");
  assert((*p_cl)["anchor"] == "offer" && (*p_cl)["offer_role"] == "anchor" &&
         (*p_cl)["answer_role"] == "pool");
  assert((*p_cl)["answer_port_step"] == 1 && (*p_cl)["linear_port_count"] == 50);

  // 3. Linear <-> Cone
  auto p_lc = MakePunchPlanV2(h_lin_a, h_cone_b);
  assert(p_lc && (*p_lc)["strategy"] == "cone-linear");
  assert((*p_lc)["anchor"] == "answer" && (*p_lc)["offer_role"] == "pool" &&
         (*p_lc)["answer_role"] == "anchor");
  assert((*p_lc)["offer_port_step"] == 2);

  // 4. Cone <-> Random
  auto p_cr = MakePunchPlanV2(h_cone_a, h_rand_b);
  assert(p_cr && (*p_cr)["strategy"] == "cone-random");
  assert((*p_cr)["pool_size"] == 300 && (*p_cr)["target_port_count"] == 640);
  assert((*p_cr)["probe_pps"] == 360);
  assert((*p_cr)["pool_rotate_ms"] == 5000 && (*p_cr)["stagger_ms"] == 250);
  assert((*p_cr)["port_reroll_ms"] == 5000);

  // 5. Linear <-> Linear (Symmetric <-> Symmetric!)
  auto p_ll = MakePunchPlanV2(h_lin_a, h_lin_b);
  assert(p_ll && (*p_ll)["strategy"] == "linear-linear");
  assert((*p_ll)["dual_pool"] == true && (*p_ll)["allow_new_remote"] == true);
  assert((*p_ll)["offer_role"] == "dual-linear" && (*p_ll)["answer_role"] == "dual-linear");
  assert((*p_ll)["pool_size"] == 30);

  // 6. Linear <-> Random (A1: asymmetric roles — Random side sweeps Linear window!)
  auto p_lr = MakePunchPlanV2(h_lin_a, h_rand_b);
  assert(p_lr && (*p_lr)["strategy"] == "linear-random");
  assert((*p_lr)["dual_pool"] == true && (*p_lr)["allow_new_remote"] == true);
  assert((*p_lr)["offer_role"] == "dual-random" &&
         (*p_lr)["answer_role"] == "dual-linear");
  assert((*p_lr)["pool_size"] == 180 && (*p_lr)["target_port_count"] == 180);
  assert((*p_lr)["linear_port_count"].get<uint32_t>() >= 64);

  auto p_rl = MakePunchPlanV2(h_rand_a, h_lin_b);
  assert(p_rl && (*p_rl)["strategy"] == "linear-random");
  assert((*p_rl)["offer_role"] == "dual-linear" &&
         (*p_rl)["answer_role"] == "dual-random");
  assert((*p_rl)["linear_port_count"].get<uint32_t>() >= 64);

  // 7. Random <-> Random (Symmetric <-> Symmetric!)
  auto p_rr = MakePunchPlanV2(h_rand_a, h_rand_b);
  assert(p_rr && (*p_rr)["strategy"] == "random-random");
  assert((*p_rr)["dual_pool"] == true && (*p_rr)["allow_new_remote"] == true);

  // 8. Cone <-> Cone with 5-epoch role swap
  auto p_cc0 = MakePunchPlanV2(h_cone_a, h_cone_b, 0, 0);
  auto p_cc5 = MakePunchPlanV2(h_cone_a, h_cone_b, 0, 5);
  assert(p_cc0 && (*p_cc0)["strategy"] == "cone-cone" && (*p_cc0)["anchor"] == "offer");
  assert((*p_cc0)["pool_size"] == 300 && (*p_cc0)["target_port_count"] == 250);
  assert(p_cc5 && (*p_cc5)["strategy"] == "cone-cone" && (*p_cc5)["anchor"] == "answer");

  // 9. Global IPv6 <-> Global IPv6
  auto p_v6 = MakePunchPlanV2(h_v6_a, h_v6_b);
  assert(p_v6 && (*p_v6)["strategy"] == "direct-ipv6" && (*p_v6)["addr_family"] == 6);
}

void TestMultiNicVpnDeterministicPairing() {
  const int64_t now = 20000;
  const auto cfg = MakeV2Config();
  // Offer has Wired (Random) + VPN (Cone) + Global IPv6 (Wired)
  std::vector<PunchMappingSnapshot> offer_snaps = {
      MakeSnap(1, "10.0.0.10", 50001, "f-vpn", "198.51.100.88",
               {{"192.0.2.1", 50001}, {"192.0.2.2", 50001}}, now,
               NicKind::VpnOverlay, 4),
      MakeSnap(2, "192.168.1.10", 50002, "f-eth", "198.51.100.10",
               {{"192.0.2.1", 20000}, {"192.0.2.2", 45000}, {"192.0.2.3", 31000}},
               now, NicKind::Wired, 4),
      MakeSnap(3, "2409:8a1e:1::10", 50003, "f-v6", "2409:8a1e:1::10", {}, now,
               NicKind::Wired, 6),
  };
  // Answer has Wifi (Cone) + VPN (Cone) + Global IPv6 (Wifi)
  std::vector<PunchMappingSnapshot> answer_snaps = {
      MakeSnap(10, "10.10.0.20", 60001, "f-vpn", "203.0.113.88",
               {{"192.0.2.1", 60001}, {"192.0.2.2", 60001}}, now,
               NicKind::VpnOverlay, 4),
      MakeSnap(11, "192.168.2.20", 60002, "f-wifi", "203.0.113.20",
               {{"192.0.2.1", 60002}, {"192.0.2.2", 60002}}, now,
               NicKind::Wifi, 4),
      MakeSnap(12, "2409:8a1e:2::20", 60003, "f-v6", "2409:8a1e:2::20", {}, now,
               NicKind::Wifi, 6),
  };
  auto offer_hello = PunchHelloV2(offer_snaps, cfg, 1, now, 180000);
  auto answer_hello = PunchHelloV2(answer_snaps, cfg, 1, now, 180000);
  assert(offer_hello && answer_hello);
  // Best pair must be Physical Wired IPv6 <-> Physical Wifi IPv6 (score = 30*100+5 = 3005),
  // second best Physical Wired IPv4 (Random) <-> Physical Wifi IPv4 (Cone) (score = 30*100+20 = 3020),
  // VPN pairs ranked last (score >= 9000)!
  auto plan0 = MakePunchPlanV2(*offer_hello, *answer_hello, 0, 0);
  auto plan1 = MakePunchPlanV2(*offer_hello, *answer_hello, 1, 0);
  assert(plan0 && (*plan0)["strategy"] == "direct-ipv6");
  assert(plan1 && (*plan1)["strategy"] == "cone-random");
  assert((*plan1)["offer_local"]["ip"] == "192.168.1.10");
  assert((*plan1)["answer_local"]["ip"] == "192.168.2.20");
}

void TestLinearPredictionAndStandaloneKeysAndSignalingCodec() {
  // Linear prediction with jitter
  auto ports = GenerateLinearPredictedPorts(40000, 2, 1, 10, {40002});
  assert(ports.size() == 10);
  assert(std::find(ports.begin(), ports.end(), 40002) == ports.end());
  assert(std::find(ports.begin(), ports.end(), 40004) != ports.end());
  assert(std::find(ports.begin(), ports.end(), 40003) != ports.end());  // jitter neighbor

  // Standalone HKDF key derivation determinism
  Keys k1{}, k2{};
  Id g1{}, g2{};
  assert(DeriveStandalonePunchKeys("offerU", "offerP", "ansU", "ansP", k1, g1));
  assert(DeriveStandalonePunchKeys("offerU", "offerP", "ansU", "ansP", k2, g2));
  assert(g1 == g2 && k1.offer_control == k2.offer_control &&
         k1.answer_probe == k2.answer_probe);
  assert(k1.offer_control != k1.answer_control &&
         k1.offer_probe != k1.answer_probe);

  // Signaling control packet round-trip codec
  Bytes raw{0xf3, 0x4d, 0x50, 0x31, 0x01, 0x01, 0x00, 0x05, 0xaa, 0xbb, 0xcc, 0xdd};
  std::string wire = EncodeSignalingControlCandidate(raw);
  assert(IsPunchSignalingCandidate(wire));
  auto decoded = DecodeSignalingControlCandidate(wire);
  assert(decoded.has_value() && *decoded == raw);
}

void TestMultiEgressIpFilterTcpAndCrossSocketCursor() {
  const int64_t now = 20000;
  const auto cfg = MakeV2Config();

  // 1. Multi-egress CGNAT public IPs + FullCone filter + TCP STUN info in HELLO/PREPARE
  auto snap_cone = MakeSnap(20, "192.168.10.2", 51000, "fc1", "198.51.100.10",
                            {{"192.0.2.1", 51000}, {"192.0.2.2", 51000}}, now);
  snap_cone.nat_filter = NatFilterType::FullCone;
  snap_cone.extra_ips = {"198.51.100.11", "198.51.100.12"};

  // 2. Symmetric NAT with only 2 same-socket samples (insufficient for linear alone)
  // promoted via cross-socket decrement confirmation (-2, jitter=1) + fresh base cursor!
  auto snap_sym = MakeSnap(21, "10.20.0.2", 52000, "sym1", "203.0.113.20",
                           {{"192.0.2.1", 40000}, {"192.0.2.2", 40005}}, now);
  snap_sym.nat_filter = NatFilterType::PortRestricted;
  snap_sym.cross_socket_linear_confirmed = true;
  snap_sym.cross_socket_step = -2;
  snap_sym.cross_socket_jitter = 1;
  snap_sym.fresh_mapped_port = 39800;
  snap_sym.extra_ips = {"203.0.113.21"};

  const auto analyzed = AnalyzePunchSnapshot(snap_sym, 1, now, 60000, true);
  assert(analyzed.nat_type == NatType::LinearSymmetric);
  assert(analyzed.port_step == -2);
  assert(analyzed.port_jitter == 1);

  PunchTcpHelloInfo tcp_offer;
  tcp_offer.nat_type = TcpNatType::Cone;
  tcp_offer.ip = "198.51.100.10";
  tcp_offer.port = 51001;
  tcp_offer.extra_ips = {"198.51.100.11"};

  PunchTcpHelloInfo tcp_answer;
  tcp_answer.nat_type = TcpNatType::Cone;
  tcp_answer.ip = "203.0.113.20";
  tcp_answer.port = 52001;

  auto h_offer = PunchHelloV2({snap_cone}, cfg, 1, now, 180000, snap_cone.local_ip, &tcp_offer);
  auto h_answer = PunchHelloV2({snap_sym}, cfg, 1, now, 180000, snap_sym.local_ip, &tcp_answer);
  assert(h_offer && h_answer);

  const auto p_offer_bytes = ControlPayload(Kind::Hello, *h_offer);
  const auto p_answer_bytes = ControlPayload(Kind::Hello, *h_answer);
  assert(!p_offer_bytes.empty() && p_offer_bytes.size() < kControlMax);
  assert(!p_answer_bytes.empty() && p_answer_bytes.size() < kControlMax);
  assert((*h_offer)["candidates"][0]["filter"] == "full-cone");
  assert((*h_offer)["candidates"][0]["extra_ips"].size() == 2);
  assert((*h_offer)["tcp"]["port"] == 51001);
  assert((*h_answer)["candidates"][0]["nat"] == "linear-symmetric");
  assert((*h_answer)["candidates"][0]["step"] == -2);
  assert((*h_answer)["candidates"][0]["port"] == 39800);  // refreshed cursor!

  auto plan = MakePunchPlanV2(*h_offer, *h_answer);
  assert(plan.has_value());
  assert(!ControlPayload(Kind::Prepare, *plan).empty());
  assert((*plan)["strategy"] == "cone-linear");
  assert((*plan)["offer_filter"] == "full-cone");
  assert((*plan)["answer_filter"] == "port-restricted");
  assert((*plan)["offer_extra_ips"].size() == 2);
  assert((*plan)["answer_extra_ips"].size() == 1);
  assert((*plan)["answer_endpoint"]["port"] == 39800);
  assert((*plan)["answer_port_step"] == -2);

  // Negative schema checks: accept up to 15 extra_ips (16-IP ECMP pool),
  // reject >15 extra_ips or invalid filter names (C8).
  PunchMappingSnapshot ecmp16_snap = snap_cone;
  ecmp16_snap.extra_ips.clear();
  for (int i = 1; i <= 15; ++i) {
    ecmp16_snap.extra_ips.push_back("198.51.100." + std::to_string(100 + i));
  }
  auto h_ecmp16 = PunchHelloV2({ecmp16_snap}, cfg, 1, now, 180000,
                               ecmp16_snap.local_ip, &tcp_offer);
  assert(h_ecmp16.has_value());
  assert((*h_ecmp16)["candidates"][0]["extra_ips"].size() == 15);
  assert(!ControlPayload(Kind::Hello, *h_ecmp16).empty());

  Json bad_hello = *h_ecmp16;
  bad_hello["samples"] = Json::array();
  bad_hello["candidates"][0]["extra_ips"].push_back("198.51.100.200");
  // Keep well under MTU cap so rejection proves the 15-item ExtraIpList schema limit.
  bad_hello.erase("tcp");
  assert(ControlPayload(Kind::Hello, bad_hello).empty());

  Json bad_filter = *h_offer;
  bad_filter["candidates"][0]["filter"] = "invalid-filter";
  assert(ControlPayload(Kind::Hello, bad_filter).empty());

  // Backward compatibility: legacy v2 HELLO without optional fields still negotiates cleanly
  Json legacy_v2_answer = *h_answer;
  legacy_v2_answer.erase("tcp");
  legacy_v2_answer["candidates"][0].erase("filter");
  legacy_v2_answer["candidates"][0].erase("extra_ips");
  assert(!ControlPayload(Kind::Hello, legacy_v2_answer).empty());
  auto compat_plan = MakePunchPlanV2(*h_offer, legacy_v2_answer);
  assert(compat_plan.has_value());
  assert((*compat_plan)["offer_filter"] == "full-cone");
  assert(!compat_plan->contains("answer_filter"));
}

void TestPortAllocationBandAndStratifiedSampling() {
  uint32_t rng_state = 0x12345678u;
  auto deterministic_rng = [&](uint32_t& out) -> bool {
    // xorshift32
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    out = rng_state;
    return true;
  };

  // 1. CGNAT PBA cluster detection: [41000, 41250, 41500]
  uint16_t center = 0, span = 0;
  const std::vector<uint16_t> pba_obs = {41000, 41250, 41500};
  const auto pba_band = InferPortAllocationBand(pba_obs, &center, &span);
  assert(pba_band == PortAllocationBand::CgnatPba);
  assert(std::string(PortAllocationBandName(pba_band)) == "cgnat-pba");
  assert(center == 41250 && span == 500);

  PortAllocationBand sampled_band = PortAllocationBand::Unknown;
  const std::set<uint16_t> excl = {41000, 41250};
  auto pba_ports = SamplePunchPortsStratified(180, pba_obs, excl,
                                              deterministic_rng, &sampled_band);
  assert(sampled_band == PortAllocationBand::CgnatPba);
  assert(pba_ports.size() == 180);
  std::set<uint16_t> unique_pba(pba_ports.begin(), pba_ports.end());
  assert(unique_pba.size() == 180);
  assert(!unique_pba.count(41000) && !unique_pba.count(41250));

  size_t in_pba_window = 0;
  for (uint16_t p : pba_ports) {
    if (p >= 41250 - 512 && p <= 41250 + 512) ++in_pba_window;
  }
  // >= 55% sampled ports must lie in the PBA window (target is 60% = 108/180).
  assert(in_pba_window * 100 >= pba_ports.size() * 55);
  // Tier 1 comes FIRST: first 108 ports must all be inside PBA window,
  // and the first 54 ports must all be inside the tight ±256 core.
  for (size_t i = 0; i < 54; ++i) {
    assert(pba_ports[i] >= 41250 - 256 && pba_ports[i] <= 41250 + 256);
  }
  for (size_t i = 0; i < 108; ++i) {
    assert(pba_ports[i] >= 41250 - 512 && pba_ports[i] <= 41250 + 512);
  }
  // Tier 2 (25% = 45 ports) lies in Linux ephemeral band [32768, 60999].
  for (size_t i = 108; i < 153; ++i) {
    assert(pba_ports[i] >= 32768 && pba_ports[i] <= 60999);
  }

  // 2. Linux ephemeral detection: [35000, 52000]
  const std::vector<uint16_t> linux_obs = {35000, 52000};
  assert(InferPortAllocationBand(linux_obs, &center, &span) ==
         PortAllocationBand::LinuxEphemeral);
  assert(std::string(PortAllocationBandName(PortAllocationBand::LinuxEphemeral)) ==
         "linux-ephemeral");
  assert(center == 43500 && span == 17000);
  auto linux_ports = SamplePunchPortsStratified(100, linux_obs, {},
                                                deterministic_rng, &sampled_band);
  assert(sampled_band == PortAllocationBand::LinuxEphemeral);
  assert(linux_ports.size() == 100);
  assert(std::set<uint16_t>(linux_ports.begin(), linux_ports.end()).size() == 100);
  for (size_t i = 0; i < 30; ++i) {
    assert(linux_ports[i] >= 43500 - 1024 && linux_ports[i] <= 43500 + 1024);
  }
  for (size_t i = 30; i < 80; ++i) {
    assert(linux_ports[i] >= 32768 && linux_ports[i] <= 60999);
  }

  // 3. IANA ephemeral detection: [51000, 62000]
  const std::vector<uint16_t> iana_obs = {51000, 62000};
  assert(InferPortAllocationBand(iana_obs, &center, &span) ==
         PortAllocationBand::IanaEphemeral);
  assert(std::string(PortAllocationBandName(PortAllocationBand::IanaEphemeral)) ==
         "iana-ephemeral");
  assert(center == 56500 && span == 11000);
  auto iana_ports = SamplePunchPortsStratified(100, iana_obs, {},
                                               deterministic_rng, &sampled_band);
  assert(sampled_band == PortAllocationBand::IanaEphemeral);
  assert(iana_ports.size() == 100);
  assert(std::set<uint16_t>(iana_ports.begin(), iana_ports.end()).size() == 100);
  for (size_t i = 0; i < 30; ++i) {
    assert(iana_ports[i] >= 56500 - 1024 && iana_ports[i] <= 56500 + 1024);
  }
  for (size_t i = 30; i < 80; ++i) {
    assert(iana_ports[i] >= 49152);
  }

  // 4. Full-range & empty observation fallback
  assert(InferPortAllocationBand({12000, 54000}) == PortAllocationBand::FullRange);
  assert(InferPortAllocationBand({}) == PortAllocationBand::Unknown);
  auto empty_ports = SamplePunchPortsStratified(64, {}, {}, deterministic_rng,
                                                &sampled_band);
  assert(sampled_band == PortAllocationBand::FullRange);
  assert(empty_ports.size() == 64);
}

void TestProtocolSyncMsAndTcpLinearStep() {
  const std::string digest(64, 'a');

  // Kind::Start backward compatibility without sync_ms + with valid sync_ms
  const auto start_legacy = ControlPayload(Kind::Start, {{"digest", digest}});
  assert(!start_legacy.empty());
  assert(ParseControl(Kind::Start, start_legacy).has_value());

  const auto start_sync =
      ControlPayload(Kind::Start, {{"digest", digest}, {"sync_ms", 60}});
  assert(!start_sync.empty());
  const auto parsed_sync = ParseControl(Kind::Start, start_sync);
  assert(parsed_sync && (*parsed_sync)["sync_ms"] == 60);

  assert(!ControlPayload(Kind::Start, {{"digest", digest}, {"sync_ms", 0}}).empty());
  assert(!ControlPayload(Kind::Start, {{"digest", digest}, {"sync_ms", 1000}}).empty());
  assert(ControlPayload(Kind::Start, {{"digest", digest}, {"sync_ms", 1001}}).empty());
  assert(ControlPayload(Kind::Start, {{"digest", digest}, {"sync_ms", -1}}).empty());
  assert(ControlPayload(Kind::Started, {{"digest", digest}, {"sync_ms", 50}}).empty());

  // HELLO["tcp"] with "linear-symmetric" and "step": 2 (plus boundary & negative checks)
  const int64_t now = 20000;
  const auto cfg = MakeV2Config();
  auto snap = MakeSnap(30, "192.168.1.30", 53000, "f30", "198.51.100.30",
                       {{"192.0.2.1", 53000}, {"192.0.2.2", 53000}}, now);
  PunchTcpHelloInfo tcp;
  tcp.nat_type = TcpNatType::Symmetric;
  tcp.ip = "198.51.100.30";
  tcp.port = 53001;
  tcp.port_step = 2;

  auto hello = PunchHelloV2({snap}, cfg, 1, now, 180000, snap.local_ip, &tcp);
  assert(hello.has_value());
  assert((*hello)["tcp"]["step"] == 2);
  assert(!ControlPayload(Kind::Hello, *hello).empty());

  // Explicitly validate "linear-symmetric" wire string with "step": 2
  Json linear_tcp_hello = *hello;
  linear_tcp_hello["tcp"]["nat"] = "linear-symmetric";
  linear_tcp_hello["tcp"]["step"] = 2;
  const auto wire = ControlPayload(Kind::Hello, linear_tcp_hello);
  assert(!wire.empty());
  const auto decoded_hello = ParseControl(Kind::Hello, wire);
  assert(decoded_hello && (*decoded_hello)["tcp"]["nat"] == "linear-symmetric" &&
         (*decoded_hello)["tcp"]["step"] == 2);

  // Valid negative step and boundary values; reject out-of-range steps
  linear_tcp_hello["tcp"]["step"] = -64;
  assert(!ControlPayload(Kind::Hello, linear_tcp_hello).empty());
  linear_tcp_hello["tcp"]["step"] = 64;
  assert(!ControlPayload(Kind::Hello, linear_tcp_hello).empty());
  linear_tcp_hello["tcp"]["step"] = 65;
  assert(ControlPayload(Kind::Hello, linear_tcp_hello).empty());
  linear_tcp_hello["tcp"]["step"] = -65;
  assert(ControlPayload(Kind::Hello, linear_tcp_hello).empty());

  // Zero port_step omits "step" field for backward compatibility
  tcp.port_step = 0;
  auto hello_no_step =
      PunchHelloV2({snap}, cfg, 1, now, 180000, snap.local_ip, &tcp);
  assert(hello_no_step && !(*hello_no_step)["tcp"].contains("step"));

  // TCP-only fallback HELLO also serializes "step" when port_step != 0
  tcp.port_step = -2;
  auto tcp_only_hello = PunchHelloV2({}, cfg, 1, now, 180000, {}, &tcp);
  assert(tcp_only_hello && (*tcp_only_hello)["tcp"]["step"] == -2);
  assert(!ControlPayload(Kind::Hello, *tcp_only_hello).empty());
}

void TestNegotiationRttMeasurementAndSync() {
  const int64_t now = 10000;
  const int64_t deadline = now + 180000;
  const auto cfg = MakeV2Config();

  auto offer_snap = MakeSnap(40, "192.168.1.40", 51000, "f40", "198.51.100.40",
                             {{"192.0.2.1", 51000}, {"192.0.2.2", 51000}}, now);
  auto answer_snap = MakeSnap(41, "10.0.0.41", 52000, "f41", "203.0.113.41",
                              {{"192.0.2.1", 40000},
                               {"192.0.2.2", 40002},
                               {"192.0.2.3", 40004}},
                              now);

  auto offer_hello = PunchHelloV2({offer_snap}, cfg, 1, now, 180000, offer_snap.local_ip);
  auto answer_hello = PunchHelloV2({answer_snap}, cfg, 1, now, 180000, answer_snap.local_ip);
  assert(offer_hello && answer_hello);

  Keys keys{};
  for (size_t i = 0; i < 32; ++i) {
    keys.offer_control[i] = static_cast<uint8_t>(i + 1);
    keys.answer_control[i] = static_cast<uint8_t>(i + 33);
    keys.offer_probe[i] = static_cast<uint8_t>(i + 65);
    keys.answer_probe[i] = static_cast<uint8_t>(i + 97);
  }
  const Id gen = GenerationId(GenerationContext("offerU40", "ansU41"));

  auto run_simulated_rtt = [&](int64_t one_way_ms, uint32_t expected_rtt,
                               uint32_t expected_sync) {
    struct InFlight {
      int64_t deliver_ms;
      Bytes bytes;
    };
    std::vector<InFlight> to_answer, to_offer;
    bool offer_started = false, answer_started = false;
    int64_t current_t = now;
    std::optional<uint32_t> observed_start_sync_ms;

    PunchNegotiation::Hooks offer_hooks;
    offer_hooks.send = [&](const Bytes& b) {
      if (auto pkt = Decode(b.data(), b.size(), keys.offer_control,
                            Domain::Control, gen)) {
        if (pkt->kind == Kind::Start) {
          auto j = ParseControl(Kind::Start, pkt->payload);
          if (j && j->contains("sync_ms")) {
            observed_start_sync_ms = (*j)["sync_ms"].get<uint32_t>();
          }
        }
      }
      to_answer.push_back({current_t + one_way_ms, b});
    };
    offer_hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlanV2(l, r, 0, 0);
    };
    offer_hooks.prepare = [](const Json&) { return true; };
    offer_hooks.start = [&](const Id&, const Json&, int64_t) {
      offer_started = true;
    };
    offer_hooks.random_round = [](Id& r) {
      r.fill(0x55);
      return true;
    };

    PunchNegotiation::Hooks answer_hooks;
    answer_hooks.send = [&](const Bytes& b) {
      to_offer.push_back({current_t + one_way_ms, b});
    };
    answer_hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlanV2(r, l, 0, 0);
    };
    answer_hooks.prepare = [](const Json&) { return true; };
    answer_hooks.start = [&](const Id&, const Json&, int64_t) {
      answer_started = true;
    };
    answer_hooks.random_round = [](Id& r) {
      r.fill(0xaa);
      return true;
    };

    PunchNegotiation offer_neg(true, gen, keys, std::move(offer_hooks));
    PunchNegotiation answer_neg(false, gen, keys, std::move(answer_hooks));
    assert(offer_neg.Begin(*offer_hello, now, deadline));
    assert(answer_neg.Begin(*answer_hello, now, deadline));

    for (current_t = now;
         current_t < now + 10000 && !(offer_started && answer_started);
         current_t += 5) {
      offer_neg.Tick(current_t);
      answer_neg.Tick(current_t);

      std::vector<InFlight> pending_a;
      auto cur_a = std::move(to_answer);
      to_answer.clear();
      for (auto& msg : cur_a) {
        if (msg.deliver_ms <= current_t)
          answer_neg.Receive(msg.bytes.data(), msg.bytes.size(), current_t);
        else
          pending_a.push_back(std::move(msg));
      }
      for (auto& msg : pending_a) to_answer.push_back(std::move(msg));

      std::vector<InFlight> pending_o;
      auto cur_o = std::move(to_offer);
      to_offer.clear();
      for (auto& msg : cur_o) {
        if (msg.deliver_ms <= current_t)
          offer_neg.Receive(msg.bytes.data(), msg.bytes.size(), current_t);
        else
          pending_o.push_back(std::move(msg));
      }
      for (auto& msg : pending_o) to_offer.push_back(std::move(msg));
    }

    assert(offer_started && answer_started);
    assert(offer_neg.control_rtt_ms() == expected_rtt);
    assert(offer_neg.local_sync_delay_ms() == expected_sync);
    assert(answer_neg.control_rtt_ms() == expected_rtt);
    assert(answer_neg.local_sync_delay_ms() == 0);
    assert(observed_start_sync_ms.has_value() &&
           *observed_start_sync_ms == expected_sync);
  };

  // Standard WAN RTT = 120ms (one-way 60ms) -> Offer sync delay = 60ms, Answer = 0
  run_simulated_rtt(60, 120, 60);
  // High-latency WAN RTT = 1500ms -> Offer sync delay capped at 500ms, Answer = 0
  run_simulated_rtt(750, 1500, 500);

  // TCP-fallback path (no PREPARE): Offer measures RTT from HELLO -> HELLO
  PunchTcpHelloInfo tcp_a, tcp_b;
  tcp_a.nat_type = TcpNatType::Cone;
  tcp_a.ip = "198.51.100.40";
  tcp_a.port = 51001;
  tcp_b.nat_type = TcpNatType::Cone;
  tcp_b.ip = "203.0.113.41";
  tcp_b.port = 52001;
  auto tcp_offer_hello = PunchHelloV2({}, cfg, 1, now, 180000, {}, &tcp_a);
  auto tcp_answer_hello = PunchHelloV2({}, cfg, 1, now, 180000, {}, &tcp_b);
  assert(tcp_offer_hello && tcp_answer_hello);

  std::string offer_stop_reason;
  Bytes ans_hello_pkt;
  PunchNegotiation::Hooks o_hooks;
  o_hooks.send = [](const Bytes&) {};
  o_hooks.plan = [](const Json& l, const Json& r) { return MakePunchPlanV2(l, r); };
  o_hooks.prepare = [](const Json&) { return true; };
  o_hooks.stop = [&](const std::string& r) { offer_stop_reason = r; };
  o_hooks.random_round = [](Id& r) { r.fill(0x11); return true; };

  PunchNegotiation::Hooks a_hooks;
  a_hooks.send = [&](const Bytes& b) { if (ans_hello_pkt.empty()) ans_hello_pkt = b; };
  a_hooks.plan = [](const Json& l, const Json& r) { return MakePunchPlanV2(r, l); };
  a_hooks.prepare = [](const Json&) { return true; };
  a_hooks.random_round = [](Id& r) { r.fill(0x22); return true; };

  PunchNegotiation tcp_offer_neg(true, gen, keys, std::move(o_hooks));
  PunchNegotiation tcp_answer_neg(false, gen, keys, std::move(a_hooks));
  assert(tcp_offer_neg.Begin(*tcp_offer_hello, now, deadline));
  assert(tcp_answer_neg.Begin(*tcp_answer_hello, now + 50, deadline));
  assert(!ans_hello_pkt.empty());
  tcp_offer_neg.Receive(ans_hello_pkt.data(), ans_hello_pkt.size(), now + 100);
  assert(offer_stop_reason == "tcp-fallback");
  assert(tcp_offer_neg.control_rtt_ms() == 100);
  assert(tcp_offer_neg.local_sync_delay_ms() == 50);
  assert(tcp_answer_neg.local_sync_delay_ms() == 0);
}

void TestLowTtlAndSymSymConfigParsing() {
  auto read_with = [](const std::map<std::string, std::string>& env) {
    return ReadPunchConfig(
        [&](const char* key) -> std::string {
          auto it = env.find(key);
          return it == env.end() ? std::string{} : it->second;
        },
        /*platform_supported=*/true);
  };

  // Defaults
  auto def = read_with({});
  assert(def.enabled() && def.v2_enabled() && def.Validate());
  assert(def.v2_sym_sym_ports == 180);
  assert(def.low_ttl_prewarm_enabled == true);
  assert(def.low_ttl_hops == 3);

  // Explicit bool + hops overrides
  auto disabled = read_with({{"MINIRTC_UDP_PUNCH_LOW_TTL", "0"},
                             {"MINIRTC_UDP_PUNCH_LOW_TTL_HOPS", "5"}});
  assert(disabled.enabled() && !disabled.low_ttl_prewarm_enabled &&
         disabled.low_ttl_hops == 5);

  auto enabled_str = read_with({{"MINIRTC_UDP_PUNCH_LOW_TTL", "true"},
                                {"MINIRTC_UDP_PUNCH_LOW_TTL_HOPS", "16"}});
  assert(enabled_str.enabled() && enabled_str.low_ttl_prewarm_enabled &&
         enabled_str.low_ttl_hops == 16);

  auto min_hops = read_with({{"MINIRTC_UDP_PUNCH_LOW_TTL_HOPS", "1"}});
  assert(min_hops.enabled() && min_hops.low_ttl_hops == 1);

  // Invalid values fail closed
  assert(!read_with({{"MINIRTC_UDP_PUNCH_LOW_TTL", "invalid"}}).enabled());
  assert(!read_with({{"MINIRTC_UDP_PUNCH_LOW_TTL_HOPS", "0"}}).enabled());
  assert(!read_with({{"MINIRTC_UDP_PUNCH_LOW_TTL_HOPS", "17"}}).enabled());
  assert(!read_with({{"MINIRTC_UDP_PUNCH_LOW_TTL_HOPS", "abc"}}).enabled());
}

void TestPunchSignalingCandidateValidation() {
  // Real encoded Punch v2 signaling control packet (as produced by IceAgent
  // standalone mode and sent through WebSocket "new_candidate" JSON).
  Bytes raw_ctrl = {0x4d, 0x52, 0x50, 0x31, 0x01, 0x02, 0xaa, 0xbb, 0xcc};
  const std::string wire = EncodeSignalingControlCandidate(raw_ctrl);
  assert(IsPunchSignalingCandidate(wire));

  // ParseIceCandidateSignal must remain strictly RFC 5245/8838 for real ICE
  // candidates (rejecting punch control frames).
  assert(!ParseIceCandidateSignal(wire, "ufragA").has_value());

  // ParsePunchSignalingCandidate must accept & normalize valid punch control
  // frames so PeerConnection::OnMessage queues them to MiniRtcConnection.
  const auto parsed = ParsePunchSignalingCandidate(wire, "ufragA");
  assert(parsed.has_value());
  assert(parsed->sdp == wire);
  assert(parsed->ufrag == "ufragA");
  const auto decoded = DecodeSignalingControlCandidate(parsed->sdp);
  assert(decoded.has_value() && *decoded == raw_ctrl);

  // Also normalize trimmed form without leading "a=".
  assert(wire.rfind("a=", 0) == 0);
  const std::string bare = "  " + wire.substr(2) + " \t";
  assert(IsPunchSignalingCandidate(bare));
  const auto parsed_bare = ParsePunchSignalingCandidate(bare, "ufragB");
  assert(parsed_bare.has_value());
  assert(parsed_bare->sdp == wire);
  assert(parsed_bare->ufrag == "ufragB");

  // Standard ICE candidates and EOC must NOT match ParsePunchSignalingCandidate.
  assert(!ParsePunchSignalingCandidate(
      "a=candidate:1 1 UDP 2122252543 192.168.1.104 50001 typ host", "ufragA"));
  assert(!ParsePunchSignalingCandidate("a=end-of-candidates", "ufragA"));

  // Malformed punch control candidates must fail closed.
  assert(!ParsePunchSignalingCandidate("a=x-minirtc-punch-ctrl:", "ufragA"));
  assert(!ParsePunchSignalingCandidate("a=x-minirtc-punch-ctrl:bad payload!",
                                       "ufragA"));
  assert(!ParsePunchSignalingCandidate("a=x-minirtc-punch-ctrl:AAAA\r\n",
                                       "bad ufrag"));
  assert(!ParsePunchSignalingCandidate(
      "a=x-minirtc-punch-ctrl:AAAA\nEXTRA", "ufragA"));
  assert(!ParsePunchSignalingCandidate(
      std::string("a=x-minirtc-punch-ctrl:") + std::string(2100, 'A'),
      "ufragA"));
}

void TestEnterpriseSingleStunAndCrossSocketFallback() {
  const int64_t now = 200000;
  auto cfg = MakeV2Config();

  // Cone peer (2+ STUN samples, stable port 26126).
  PunchMappingSnapshot win_cone;
  win_cone.socket = 1;
  win_cone.generation = 1;
  win_cone.local_ip = "192.168.1.104";
  win_cone.local_port = 60373;
  win_cone.foundation = "fwin";
  win_cone.samples = {
      {1, 1, "192.0.2.10", "198.51.100.166", 3478, 26126, now - 100, 1},
      {1, 1, "192.0.2.20", "198.51.100.166", 3478, 26126, now - 50, 2},
  };

  // Enterprise NAT peer: only 1 STUN server responded (firewall blocked extra STUNs).
  PunchMappingSnapshot mac_single;
  mac_single.socket = 2;
  mac_single.generation = 1;
  mac_single.local_ip = "10.10.0.69";
  mac_single.local_port = 54810;
  mac_single.foundation = "fmac";
  mac_single.samples = {
      {2, 1, "192.0.2.10", "203.0.113.213", 3478, 43429, now - 100, 3},
  };

  // Case 1: Without cross-socket confirmation or fallback flag, stays Unknown
  // (backwards-compatible with strict multi-STUN expectation).
  {
    const auto a = AnalyzePunchSnapshot(mac_single, 1, now, 60000, true);
    assert(a.nat_type == NatType::Unknown);
    assert(!PunchHelloV2({mac_single}, cfg, 1, now, 180000, mac_single.local_ip)
                .has_value());
  }

  // Case 2: Single-STUN cross-socket probe confirms linear step +2 (jitter 1).
  {
    auto snap = mac_single;
    snap.cross_socket_linear_confirmed = true;
    snap.cross_socket_step = 2;
    snap.cross_socket_jitter = 1;
    snap.single_sample_fallback = true;

    const auto a = AnalyzePunchSnapshot(snap, 1, now, 60000, true);
    assert(a.nat_type == NatType::LinearSymmetric);
    assert(a.port_step == 2);
    assert(a.port_jitter == 1);
    assert(a.port_pattern == "cross-socket-linear");

    auto offer_h = PunchHelloV2({win_cone}, cfg, 1, now, 180000,
                                win_cone.local_ip);
    auto answer_h = PunchHelloV2({snap}, cfg, 1, now, 180000, snap.local_ip);
    assert(offer_h && answer_h);
    auto plan = MakePunchPlanV2(*offer_h, *answer_h);
    assert(plan.has_value());
    assert((*plan)["strategy"].get<std::string>() == "cone-linear");
    assert((*plan)["offer_role"].get<std::string>() == "anchor");
    assert((*plan)["answer_role"].get<std::string>() == "pool");
    assert((*plan)["answer_port_step"].get<int>() == 2);
  }

  // Case 3: Single-STUN without confirmed linearity falls back conservatively
  // to RandomSymmetric when single_sample_fallback=true, still producing a
  // working ConeRandom plan against Windows Cone.
  {
    auto snap = mac_single;
    snap.single_sample_fallback = true;

    const auto a = AnalyzePunchSnapshot(snap, 1, now, 60000, true);
    assert(a.nat_type == NatType::RandomSymmetric);
    assert(a.mapping == "single-sample-conservative");

    auto offer_h = PunchHelloV2({win_cone}, cfg, 1, now, 180000,
                                win_cone.local_ip);
    auto answer_h = PunchHelloV2({snap}, cfg, 1, now, 180000, snap.local_ip);
    assert(offer_h && answer_h);
    auto plan = MakePunchPlanV2(*offer_h, *answer_h);
    assert(plan.has_value());
    assert((*plan)["strategy"].get<std::string>() == "cone-random");
  }
}

void TestPrflxDeltaPortPrediction() {
  RemotePortPredictor predictor;
  // Linear symmetric NAT PRFLX port delta scenarios (+2 and +1).
  const auto pred1 =
      predictor.ObservePeerReflexive("203.0.113.213", 43429, 43431);
  assert(!pred1.empty());
  assert(std::find(pred1.begin(), pred1.end(), 43433) != pred1.end());
  assert(std::find(pred1.begin(), pred1.end(), 43435) != pred1.end());
  assert(std::find(pred1.begin(), pred1.end(), 43432) != pred1.end());
  assert(std::find(pred1.begin(), pred1.end(), 43429) == pred1.end());
  assert(std::find(pred1.begin(), pred1.end(), 43431) == pred1.end());

  // Duplicate observation produces no redundant hypotheses.
  assert(predictor.ObservePeerReflexive("203.0.113.213", 43429, 43431)
             .empty());

  const auto pred2 =
      predictor.ObservePeerReflexive("203.0.113.213", 12361, 12362);
  assert(!pred2.empty());
  assert(std::find(pred2.begin(), pred2.end(), 12363) != pred2.end());
  assert(std::find(pred2.begin(), pred2.end(), 12364) != pred2.end());

  // Zero delta and excessive delta (>64) are ignored.
  assert(predictor.ObservePeerReflexive("203.0.113.213", 20000, 20000)
             .empty());
  assert(predictor.ObservePeerReflexive("203.0.113.213", 20000, 20500)
             .empty());
  assert(predictor.predictions() <= RemotePortPredictor::kMaxPredictions);
}

void TestDualStackIpv6DoesNotStarveIpv4() {
  const int64_t now = 300000;
  auto cfg = MakeV2Config();
  assert(cfg.v2_probe_pps == 360);

  // Dual-stack host (e.g. Windows 11 SLAAC + DHCPv6 + RFC 4941 temporary IPv6):
  // 4 Global IPv6 addresses (NatType::None, rank 0) + 1 IPv4 Cone (rank 1)
  // on the same wired NIC (nic_cost = 10).
  std::vector<PunchMappingSnapshot> dual_stack;
  for (int i = 1; i <= 4; ++i) {
    PunchMappingSnapshot v6;
    v6.socket = static_cast<uint64_t>(100 + i);
    v6.generation = 1;
    v6.local_ip = "2001:db8:1::" + std::to_string(i);
    v6.local_port = static_cast<uint16_t>(50000 + i);
    v6.foundation = "fv6_" + std::to_string(i);
    v6.addr_family = 6;
    v6.nic_kind = NicKind::Wired;
    v6.nic_cost = 10;
    dual_stack.push_back(v6);
  }
  PunchMappingSnapshot v4_cone;
  v4_cone.socket = 200;
  v4_cone.generation = 1;
  v4_cone.local_ip = "192.168.1.104";
  v4_cone.local_port = 51155;
  v4_cone.foundation = "fv4";
  v4_cone.addr_family = 4;
  v4_cone.nic_kind = NicKind::Wired;
  v4_cone.nic_cost = 10;
  v4_cone.samples = {
      {200, 1, "192.0.2.10", "198.51.100.166", 3478, 24806, now - 200, 1},
      {200, 1, "192.0.2.20", "198.51.100.166", 3478, 24806, now - 100, 2},
  };
  dual_stack.push_back(v4_cone);

  // CollectPunchCandidateGroups must preserve IPv4 alongside IPv6!
  const auto groups = CollectPunchCandidateGroups(
      dual_stack, v4_cone.local_ip, 1, now, 60000, true, 4);
  assert(groups.size() == 4);
  size_t v4_cnt = 0;
  size_t v6_cnt = 0;
  for (const auto& g : groups) {
    if (g.addr_family == 4) ++v4_cnt;
    if (g.addr_family == 6) ++v6_cnt;
  }
  assert(v4_cnt == 1);
  assert(v6_cnt == 3);

  // Also test 2 IPv4 + 4 IPv6 -> balanced 2 IPv4 + 2 IPv6.
  auto dual_stack_2v4 = dual_stack;
  PunchMappingSnapshot v4_wifi = v4_cone;
  v4_wifi.socket = 201;
  v4_wifi.local_ip = "192.168.2.104";
  v4_wifi.foundation = "fv4w";
  v4_wifi.nic_kind = NicKind::Wifi;
  v4_wifi.nic_cost = 20;
  v4_wifi.samples = {
      {201, 1, "192.0.2.10", "198.51.100.167", 3478, 24807, now - 200, 1},
      {201, 1, "192.0.2.20", "198.51.100.167", 3478, 24807, now - 100, 2},
  };
  dual_stack_2v4.push_back(v4_wifi);
  const auto groups_2v4 = CollectPunchCandidateGroups(
      dual_stack_2v4, v4_cone.local_ip, 1, now, 60000, true, 4);
  assert(groups_2v4.size() == 4);
  size_t v4_cnt2 = 0, v6_cnt2 = 0;
  for (const auto& g : groups_2v4) {
    if (g.addr_family == 4) ++v4_cnt2;
    if (g.addr_family == 6) ++v6_cnt2;
  }
  assert(v4_cnt2 == 2);
  assert(v6_cnt2 == 2);

  // Build dual-stack Hello with long extra_ips + TCP info to also stress MTU trim
  // and verify IPv4 is NEVER evicted in favor of redundant IPv6 entries.
  PunchTcpHelloInfo tcp_info;
  tcp_info.ip = "198.51.100.166";
  tcp_info.port = 25724;
  tcp_info.nat_type = TcpNatType::Unknown;
  auto offer_h = PunchHelloV2(dual_stack, cfg, 1, now, 180000,
                              v4_cone.local_ip, &tcp_info);
  assert(offer_h.has_value());
  bool hello_has_v4 = false;
  bool hello_has_v6 = false;
  for (const auto& c : (*offer_h)["candidates"]) {
    if (c.value("family", 4) == 4) hello_has_v4 = true;
    if (c.value("family", 4) == 6) hello_has_v6 = true;
  }
  assert(hello_has_v4);
  assert(hello_has_v6);

  // IPv4-only enterprise multi-egress Symmetric NAT peer.
  PunchMappingSnapshot ent_sym;
  ent_sym.socket = 300;
  ent_sym.generation = 1;
  ent_sym.local_ip = "10.10.0.69";
  ent_sym.local_port = 61762;
  ent_sym.foundation = "fent";
  ent_sym.addr_family = 4;
  ent_sym.nic_kind = NicKind::Wifi;
  ent_sym.nic_cost = 20;
  ent_sym.single_sample_fallback = true;
  ent_sym.extra_ips = {"203.0.113.26", "203.0.113.185"};
  ent_sym.samples = {
      {300, 1, "192.0.2.10", "203.0.113.213", 3478, 54787, now - 100, 3},
  };
  auto answer_h = PunchHelloV2({ent_sym}, cfg, 1, now, 180000, ent_sym.local_ip);
  assert(answer_h.has_value());

  // MakePunchPlanV2 must succeed on IPv4 ConeRandom (previously returned nullopt!).
  auto plan = MakePunchPlanV2(*offer_h, *answer_h);
  assert(plan.has_value());
  assert((*plan)["strategy"].get<std::string>() == "cone-random");
  assert((*plan)["addr_family"].get<int>() == 4);
  assert((*plan)["offer_role"].get<std::string>() == "anchor");
  assert((*plan)["answer_role"].get<std::string>() == "pool");
  assert((*plan)["probe_pps"].get<uint32_t>() == 360);
  assert(plan->contains("answer_extra_ips"));
  assert((*plan)["answer_extra_ips"].size() == 2);
}

void TestGoldenNeighborhoodAndMultiNicPairRotation() {
  // 1. Golden neighborhood must prioritize +1, +2, +3, +4, -1 around observed
  //    SRFLX ports while excluding already-known ports and clamping [1024, 65535].
  const std::vector<uint16_t> bases = {12361, 43429};
  const std::set<uint16_t> exclude = {12361, 43429, 12363};
  const auto neigh = BuildGoldenNeighborhoodPorts(bases, exclude, 40);
  assert(neigh.size() == 40);
  // Wave 1 interleaves +1 across bases, then +2 across bases, etc.
  assert(neigh[0] == 12362);  // 12361 + 1
  assert(neigh[1] == 43430);  // 43429 + 1
  assert(neigh[2] == 43431);  // 43429 + 2 (12361 + 2 == 12363 is excluded!)
  assert(neigh[3] == 12364);  // 12361 + 3
  assert(neigh[4] == 43432);  // 43429 + 3
  assert(std::find(neigh.begin(), neigh.end(), 12363) == neigh.end());
  assert(std::find(neigh.begin(), neigh.end(), 12360) != neigh.end());  // -1

  // 2. Virtual/VPN NIC names must be classified as VpnOverlay (cost 80) so
  //    physical adapters always rank first, and pair_index=1 rotates cleanly.
  assert(ClassifyNicKindByName("utun4") == NicKind::VpnOverlay);
  assert(ClassifyNicKindByName("vmnet8") == NicKind::VpnOverlay);
  assert(ClassifyNicKindByName("clash0") == NicKind::VpnOverlay);
  assert(ClassifyNicKindByName("bridge100") == NicKind::VpnOverlay);
  assert(ClassifyNicKindByName("eth0") == NicKind::Wired);

  PunchConfig cfg = MakeV2Config();
  const int64_t now = 60000;
  PunchMappingSnapshot offer_v4;
  offer_v4.socket = 401;
  offer_v4.generation = 1;
  offer_v4.local_ip = "192.168.0.104";
  offer_v4.local_port = 50001;
  offer_v4.foundation = "fo1";
  offer_v4.nic_kind = NicKind::Wired;
  offer_v4.nic_cost = 10;
  offer_v4.samples = {
      {401, 1, "192.0.2.10", "198.51.100.166", 3478, 24806, now - 100, 1},
      {401, 1, "192.0.2.20", "198.51.100.166", 3478, 24806, now - 50, 2},
  };
  PunchMappingSnapshot ans_phys;
  ans_phys.socket = 402;
  ans_phys.generation = 1;
  ans_phys.local_ip = "10.26.143.69";
  ans_phys.local_port = 61762;
  ans_phys.foundation = "fa1";
  ans_phys.nic_kind = NicKind::Wifi;
  ans_phys.nic_cost = 20;
  ans_phys.single_sample_fallback = true;
  ans_phys.samples = {
      {402, 1, "192.0.2.10", "203.0.113.213", 3478, 54787, now - 100, 1},
  };
  PunchMappingSnapshot ans_vpn;
  ans_vpn.socket = 403;
  ans_vpn.generation = 1;
  ans_vpn.local_ip = "192.168.255.10";
  ans_vpn.local_port = 63024;
  ans_vpn.foundation = "fa2";
  ans_vpn.nic_kind = NicKind::VpnOverlay;
  ans_vpn.nic_cost = 80;
  ans_vpn.samples = {
      {403, 1, "192.0.2.10", "203.0.113.213", 3478, 54788, now - 100, 1},
      {403, 1, "192.0.2.20", "203.0.113.26", 3478, 37029, now - 50, 2},
  };
  auto oh = PunchHelloV2({offer_v4}, cfg, 1, now, 180000, offer_v4.local_ip);
  auto ah = PunchHelloV2({ans_phys, ans_vpn}, cfg, 1, now, 180000, ans_phys.local_ip);
  assert(oh && ah);
  const auto og = ParseHelloCandidateGroups(*oh);
  const auto ag = ParseHelloCandidateGroups(*ah);
  assert(og.size() == 1 && ag.size() == 2);
  const auto ranked = RankPunchPairs(og, ag, true);
  assert(ranked.size() == 2);
  // Healthy multi-STUN secondary/VPN NIC (cost=80) outranks a single-STUN
  // firewalled physical NIC (cost=20+90=110), while rotation still covers both.
  assert(ranked[0].answer.local_ip == "192.168.255.10");
  assert(ranked[1].answer.local_ip == "10.26.143.69");
  auto p0 = MakePunchPlanV2(*oh, *ah, 0, 0);
  auto p1 = MakePunchPlanV2(*oh, *ah, 1, 1);
  assert(p0 && p1);
  assert((*p0)["answer_local"]["ip"] == "192.168.255.10");
  assert((*p1)["answer_local"]["ip"] == "10.26.143.69");
}

void TestObservedAddrCodecAndBackwardCompat() {
  Keys keys{};
  for (size_t i = 0; i < 32; ++i) {
    keys.offer_probe[i] = static_cast<uint8_t>(0x10 + i);
    keys.answer_probe[i] = static_cast<uint8_t>(0x50 + i);
  }
  const Id gen = GenerationId(GenerationContext("obsOffer", "obsAnswer"));
  Id round{};
  round.fill(0x77);

  // 1. Standard Probe & Ack wire size remains strictly 80 bytes (v1.7.12-3 compat).
  const Bytes probe_wire =
      Encode({Kind::Probe, gen, round, 1, ProbePayload({42, {1, 2, 3, 4}})},
             keys.offer_probe);
  const Bytes ack_wire =
      Encode({Kind::Ack, gen, round, 2, ProbePayload({42, {1, 2, 3, 4}})},
             keys.answer_probe);
  assert(probe_wire.size() == kProbeSize);
  assert(ack_wire.size() == kProbeSize);

  // 2. IPv4 ObservedAddr roundtrip (15B payload -> 75B packet, no STUN cookie).
  const ObservedAddr obs4{77, "203.0.113.88", 49152};
  const Bytes p4 = ObservedAddrPayload(obs4);
  assert(p4.size() == 15);
  const Bytes wire4 =
      Encode({Kind::ObservedAddr, gen, round, 3, p4}, keys.answer_probe);
  assert(wire4.size() == 75);
  // Ensure no plaintext STUN Magic Cookie (0x2112A442) anywhere on wire.
  const uint8_t stun_cookie[4] = {0x21, 0x12, 0xA4, 0x42};
  assert(std::search(wire4.begin(), wire4.end(), stun_cookie,
                     stun_cookie + 4) == wire4.end());

  const auto dec4 =
      Decode(wire4.data(), wire4.size(), keys.answer_probe, Domain::Probe, gen);
  assert(dec4.has_value());
  assert(dec4->kind == Kind::ObservedAddr);
  assert(dec4->round == round && dec4->sequence == 3);
  const auto parsed4 = ParseObservedAddr(dec4->payload);
  assert(parsed4.has_value());
  assert(parsed4->socket == 77 && parsed4->ip == "203.0.113.88" &&
         parsed4->port == 49152);

  // 3. IPv6 ObservedAddr roundtrip (27B payload -> 87B packet).
  const ObservedAddr obs6{88, "2001:db8::abcd:1", 55000};
  const Bytes p6 = ObservedAddrPayload(obs6);
  assert(p6.size() == 27);
  const Bytes wire6 =
      Encode({Kind::ObservedAddr, gen, round, 4, p6}, keys.offer_probe);
  assert(wire6.size() == 87);
  const auto dec6 =
      Decode(wire6.data(), wire6.size(), keys.offer_probe, Domain::Probe, gen);
  assert(dec6.has_value());
  const auto parsed6 = ParseObservedAddr(dec6->payload);
  assert(parsed6.has_value());
  assert(parsed6->socket == 88 && parsed6->ip == "2001:db8::abcd:1" &&
         parsed6->port == 55000);

  // 4. Reject wrong key, tampered bytes, wrong domain, and invalid payload.
  assert(!Decode(wire4.data(), wire4.size(), keys.offer_probe, Domain::Probe,
                 gen)
              .has_value());
  assert(!Decode(wire4.data(), wire4.size(), keys.answer_probe, Domain::Control,
                 gen)
              .has_value());
  Bytes tampered = wire4;
  tampered[tampered.size() - 5] ^= 0x01;
  assert(!Decode(tampered.data(), tampered.size(), keys.answer_probe,
                 Domain::Probe, gen)
              .has_value());
  assert(ObservedAddrPayload({1, "not-an-ip", 443}).empty());
  assert(ObservedAddrPayload({1, "203.0.113.1", 0}).empty());
  assert(!ParseObservedAddr(Bytes{1, 2, 3}).has_value());

  // 5. Compact 80-byte Kind::Ack OBS4 observed-address echo (libnice probe_shape compatible).
  const Bytes ack_obs_payload = ObservedAddrAckPayload(obs4);
  assert(ack_obs_payload.size() == 20);
  const Bytes ack_obs_wire =
      Encode({Kind::Ack, gen, round, 5, ack_obs_payload}, keys.answer_probe);
  assert(ack_obs_wire.size() == kProbeSize);
  assert(ack_obs_wire[5] == 0x21 && ack_obs_wire[6] == 0 && ack_obs_wire[7] == 20);
  assert(std::search(ack_obs_wire.begin(), ack_obs_wire.end(), stun_cookie,
                     stun_cookie + 4) == ack_obs_wire.end());
  const auto dec_ack_obs = Decode(ack_obs_wire.data(), ack_obs_wire.size(),
                                  keys.answer_probe, Domain::Probe, gen);
  assert(dec_ack_obs.has_value() && dec_ack_obs->kind == Kind::Ack);
  const auto parsed_ack_obs = ParseObservedAddrAck(dec_ack_obs->payload);
  assert(parsed_ack_obs.has_value());
  assert(parsed_ack_obs->socket == 77 && parsed_ack_obs->ip == "203.0.113.88" &&
         parsed_ack_obs->port == 49152);
  // Random normal Probe payload must NOT falsely parse as OBS4.
  assert(!ParseObservedAddrAck(ProbePayload({42, {1, 2, 3, 4}})).has_value());
  Bytes bad_tag = ack_obs_payload;
  bad_tag[19] ^= 0x01;
  assert(!ParseObservedAddrAck(bad_tag).has_value());
}

void TestPhase2RealWorldHardening() {
  const int64_t now = 50000;
  const auto cfg = MakeV2Config();

  // 1. A3: Large positive/negative steps (|step| <= 512) with relative jitter,
  //    RANSAC outlier tolerance, 2-sample step hint, and modular wraparound.
  {
    auto a_big = AnalyzeNatMappings(
        {{"192.0.2.1", 3478, "198.51.100.10", 40000, 1},
         {"192.0.2.2", 3478, "198.51.100.10", 40128, 2},
         {"192.0.2.3", 3478, "198.51.100.10", 40258, 3},
         {"192.0.2.4", 3478, "198.51.100.10", 40384, 4}},
        "10.0.0.2", 50000);
    assert(a_big.nat_type == NatType::LinearSymmetric);
    assert(a_big.port_step >= 126 && a_big.port_step <= 130);

    // Negative large step + modular wraparound across 1024 -> 65535.
    auto a_neg_wrap = AnalyzeNatMappings(
        {{"192.0.2.1", 3478, "198.51.100.10", 1100, 1},
         {"192.0.2.2", 3478, "198.51.100.10", 1036, 2},
         {"192.0.2.3", 3478, "198.51.100.10", 65484, 3}},
        "10.0.0.2", 50000);
    assert(a_neg_wrap.nat_type == NatType::LinearSymmetric);
    assert(a_neg_wrap.port_step == -64);
    assert(a_neg_wrap.port_jitter == 0);

    // Positive wraparound in GenerateLinearPredictedPorts (65530 + 10 -> 1028).
    auto wrapped_pos = GenerateLinearPredictedPorts(65530, 10, 0, 3, {});
    assert(wrapped_pos.size() == 3);
    assert(wrapped_pos[0] == 1028);
    assert(wrapped_pos[1] == 1038);
    assert(wrapped_pos[2] == 1048);

    // 2-sample candidate step hint records delta up to +/- 512.
    auto a_two = AnalyzeNatMappings(
        {{"192.0.2.1", 3478, "198.51.100.10", 40000, 1},
         {"192.0.2.2", 3478, "198.51.100.10", 40064, 2}},
        "10.0.0.2", 50000);
    assert(a_two.nat_type == NatType::RandomSymmetric);
    assert(a_two.port_step == 64);
  }

  // 2. B4: 2048-bit ReplayWindow tolerates 1500-packet reorder without drops
  //    and rejects >= 2048-old sequences, duplicates, and conflicts.
  {
    ReplayWindow rw;
    const Bytes p_hi = {1, 2, 3, 4};
    const Bytes p_mid = {5, 6, 7, 8};
    const Bytes p_bad = {9, 9, 9, 9};
    assert(rw.Accept(2500, p_hi) == ReplayWindow::Result::Fresh);
    assert(rw.Accept(1000, p_mid) == ReplayWindow::Result::Fresh);
    assert(rw.Accept(1000, p_mid) == ReplayWindow::Result::Duplicate);
    assert(rw.Accept(1000, p_bad) == ReplayWindow::Result::Conflict);
    assert(rw.Accept(452, p_mid) == ReplayWindow::Result::TooOld);
  }

  // 3. B5: Coordinator backoff >= 6s survives multi-second loss AND strips
  //    Answer's local socket-prep latency from Offer's control_rtt_ms_!
  {
    auto offer_snap = MakeSnap(90, "192.168.1.90", 51000, "f90", "198.51.100.90",
                               {{"192.0.2.1", 51000}, {"192.0.2.2", 51000}}, now);
    auto answer_snap = MakeSnap(91, "10.0.0.91", 52000, "f91", "203.0.113.91",
                                {{"192.0.2.1", 40000},
                                 {"192.0.2.2", 40002},
                                 {"192.0.2.3", 40004}},
                                now);
    auto oh = PunchHelloV2({offer_snap}, cfg, 1, now, 180000, offer_snap.local_ip);
    auto ah = PunchHelloV2({answer_snap}, cfg, 1, now, 180000, answer_snap.local_ip);
    assert(oh && ah);

    Keys keys{};
    for (size_t i = 0; i < 32; ++i) {
      keys.offer_control[i] = static_cast<uint8_t>(i + 11);
      keys.answer_control[i] = static_cast<uint8_t>(i + 43);
      keys.offer_probe[i] = static_cast<uint8_t>(i + 75);
      keys.answer_probe[i] = static_cast<uint8_t>(i + 107);
    }
    const Id gen = GenerationId(GenerationContext("b5Offer", "b5Ans"));

    struct Msg {
      int64_t at;
      Bytes bytes;
    };
    std::vector<Msg> to_ans, to_off;
    int64_t t = now;
    bool off_started = false, ans_started = false;
    int64_t ans_prep_ready_at = -1;
    int dropped_prepares = 0;

    PunchNegotiation::Hooks o_hooks;
    o_hooks.send = [&](const Bytes& b) {
      if (auto pkt = Decode(b.data(), b.size(), keys.offer_control,
                            Domain::Control, gen)) {
        // Drop first 4 PREPARE packets (~3.0s of total loss!) to verify >=6s backoff.
        if (pkt->kind == Kind::Prepare && dropped_prepares < 4) {
          ++dropped_prepares;
          return;
        }
      }
      to_ans.push_back({t + 50, b});  // 50ms one-way => 100ms RTT
    };
    o_hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlanV2(l, r, 0, 0);
    };
    o_hooks.prepare = [](const Json&) { return true; };
    o_hooks.start = [&](const Id&, const Json&, int64_t) { off_started = true; };
    o_hooks.random_round = [](Id& r) { r.fill(0x33); return true; };

    PunchNegotiation::Hooks a_hooks;
    bool saw_ready_wire = false;
    a_hooks.send = [&](const Bytes& b) {
      if (auto pkt = Decode(b.data(), b.size(), keys.answer_control,
                            Domain::Control, gen)) {
        if (pkt->kind == Kind::Ready) {
          saw_ready_wire = true;
          auto j = ParseControl(Kind::Ready, pkt->payload);
          assert(j.has_value());
          // Backward compatibility: never emit unknown fields on Kind::Ready
          // to legacy Offer peers.
          assert(!j->contains("prep_ms"));
        }
      }
      to_off.push_back({t + 50, b});
    };
    a_hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlanV2(r, l, 0, 0);
    };
    a_hooks.prepare = [&](const Json&) {
      // Simulate 300ms local socket allocation delay on Answer!
      ans_prep_ready_at = t + 300;
      return true;
    };
    a_hooks.poll_prepare = [&]() {
      return (t >= ans_prep_ready_at) ? PunchNegotiation::Preparation::Ready
                                      : PunchNegotiation::Preparation::Pending;
    };
    a_hooks.start = [&](const Id&, const Json&, int64_t) { ans_started = true; };
    a_hooks.random_round = [](Id& r) { r.fill(0x44); return true; };

    PunchNegotiation o_neg(true, gen, keys, std::move(o_hooks));
    PunchNegotiation a_neg(false, gen, keys, std::move(a_hooks));
    assert(o_neg.Begin(*oh, now, now + 180000));
    assert(a_neg.Begin(*ah, now, now + 180000));

    for (t = now; t < now + 10000 && !(off_started && ans_started && to_off.empty()); t += 10) {
      o_neg.Tick(t);
      a_neg.Tick(t);
      auto qa = std::move(to_ans);
      to_ans.clear();
      for (auto& m : qa) {
        if (m.at <= t) a_neg.Receive(m.bytes.data(), m.bytes.size(), t);
        else to_ans.push_back(std::move(m));
      }
      auto qo = std::move(to_off);
      to_off.clear();
      for (auto& m : qo) {
        if (m.at <= t) o_neg.Receive(m.bytes.data(), m.bytes.size(), t);
        else to_off.push_back(std::move(m));
      }
    }
    assert(off_started && ans_started && saw_ready_wire);
    assert(dropped_prepares == 4);
    // Answer's Ready -> Start RTT and Offer's Start -> Started RTT are pure 100ms
    // (stripped of local 300ms socket setup delay without wire schema changes).
    assert(a_neg.control_rtt_ms() == 100);
    assert(o_neg.control_rtt_ms() == 100);
  }

  // 4. C1: udp_blocked optional field serialized ONLY when true.
  {
    auto snap = MakeSnap(92, "192.168.1.92", 51092, "f92", "198.51.100.92",
                         {{"192.0.2.1", 51092}, {"192.0.2.2", 51092}}, now);
    auto h_normal = PunchHelloV2({snap}, cfg, 1, now, 180000, snap.local_ip, nullptr, false);
    assert(h_normal && !h_normal->contains("udp_blocked"));
    assert(!IsPeerUdpBlocked(*h_normal));

    auto h_blocked = PunchHelloV2({}, cfg, 1, now, 180000, "192.168.1.92", nullptr, true);
    assert(h_blocked && (*h_blocked)["udp_blocked"] == true);
    assert(IsPeerUdpBlocked(*h_blocked));
    assert(!ControlPayload(Kind::Hello, *h_blocked).empty());
  }

  // 5. C8: Per-egress-IP NAT classification preserves Cone/Linear per IP
  //    instead of flattening ECMP immediately to RandomSymmetric.
  {
    auto ecmp_cone = AnalyzeNatMappings(
        {{"192.0.2.1", 3478, "198.51.100.1", 50000, 1},
         {"192.0.2.2", 3478, "198.51.100.1", 50000, 2},
         {"192.0.2.3", 3478, "198.51.100.2", 50000, 3},
         {"192.0.2.4", 3478, "198.51.100.2", 50000, 4}},
        "10.0.0.5", 50000);
    assert(ecmp_cone.nat_type == NatType::Cone);
    assert(ecmp_cone.dominant_mapped_ip == "198.51.100.1" ||
           ecmp_cone.dominant_mapped_ip == "198.51.100.2");

    auto ecmp_lin = AnalyzeNatMappings(
        {{"192.0.2.1", 3478, "198.51.100.10", 40000, 1},
         {"192.0.2.2", 3478, "198.51.100.11", 31000, 2},
         {"192.0.2.3", 3478, "198.51.100.10", 40004, 3},
         {"192.0.2.4", 3478, "198.51.100.10", 40008, 4}},
        "10.0.0.5", 50000);
    assert(ecmp_lin.nat_type == NatType::LinearSymmetric);
    assert(ecmp_lin.port_step == 4);
    assert(ecmp_lin.dominant_mapped_ip == "198.51.100.10");
  }

  // 6. D1: Happy-Eyeballs Dual-Stack — unverified DirectIpv6 lead epoch <= 1500ms,
  //    while IPv4 fallback pair keeps full 20000ms epoch!
  {
    auto offer_v6 = MakeSnap(95, "2409:8a1e:1::95", 57095, "fv6a",
                             "2409:8a1e:1::95", {}, now, NicKind::Wired, 6);
    auto offer_v4 = MakeSnap(96, "192.168.1.95", 57096, "fv4a", "198.51.100.95",
                             {{"192.0.2.1", 57096}, {"192.0.2.2", 57096}}, now,
                             NicKind::Wired, 4);
    auto ans_v6 = MakeSnap(97, "2409:8a1e:2::97", 58097, "fv6b",
                           "2409:8a1e:2::97", {}, now, NicKind::Wifi, 6);
    auto ans_v4 = MakeSnap(98, "192.168.2.97", 58098, "fv4b", "203.0.113.97",
                           {{"192.0.2.1", 58098}, {"192.0.2.2", 58098}}, now,
                           NicKind::Wifi, 4);
    auto oh = PunchHelloV2({offer_v6, offer_v4}, cfg, 1, now, 180000);
    auto ah = PunchHelloV2({ans_v6, ans_v4}, cfg, 1, now, 180000);
    assert(oh && ah);
    auto p0 = MakePunchPlanV2(*oh, *ah, 0, 0);
    auto p1 = MakePunchPlanV2(*oh, *ah, 1, 0);
    assert(p0 && (*p0)["strategy"] == "direct-ipv6");
    // Wire epoch_ms stays >= 2000 for strict backward compatibility with older
    // peers' Prepare schema while PunchRuntime locally caps unverified IPv6
    // lead epoch to <= 1500ms.
    assert((*p0)["epoch_ms"].get<uint32_t>() == 2000u);
    assert(!ControlPayload(Kind::Prepare, *p0).empty());
    assert(p1 && (*p1)["addr_family"] == 4);
    assert((*p1)["epoch_ms"].get<uint32_t>() == 8000u);
  }

  // 7. A3 (m==2 quasi-linear jitter tolerance): +4 bucketed NAT yielding
  //    diffs (+6, +1) has max_dev=3 <= 3 -> LinearSymmetric; (+1, +9) has
  //    max_dev=4 > 3 -> stays RandomSymmetric.
  {
    auto quasi = AnalyzeNatMappings(
        {{"192.0.2.10", 3478, "198.51.100.10", 40001, 1},
         {"192.0.2.20", 3478, "198.51.100.10", 40007, 2},
         {"192.0.2.30", 3478, "198.51.100.10", 40008, 3}},
        "10.10.0.2", 45000);
    assert(quasi.nat_type == NatType::LinearSymmetric);
    assert(quasi.port_step >= 3 && quasi.port_step <= 4);
    assert(quasi.port_jitter == 3);

    auto random_wide = AnalyzeNatMappings(
        {{"192.0.2.10", 3478, "198.51.100.10", 40000, 1},
         {"192.0.2.20", 3478, "198.51.100.10", 40001, 2},
         {"192.0.2.30", 3478, "198.51.100.10", 40010, 3}},
        "10.10.0.2", 45000);
    assert(random_wide.nat_type == NatType::RandomSymmetric);
  }
}

void TestPunchV2SecurityIpFiltering() {
  // Disallowed special ranges MUST be rejected (unspecified, loopback,
  // link-local/cloud metadata, multicast, reserved, RFC 2544, and IPv4-mapped
  // IPv6 forms).
  for (const char* bad : {"0.0.0.0", "0.1.2.3", "127.0.0.1", "127.255.255.254",
                          "169.254.169.254", "169.254.0.1", "198.18.0.1",
                          "198.19.255.1", "224.0.0.1", "239.255.255.250",
                          "240.0.0.1", "255.255.255.255", "::", "::1",
                          "fe80::1", "ff02::1", "::ffff:169.254.169.254",
                          "::ffff:127.0.0.1"}) {
    assert(IsDisallowedSpecialIp(bad));
    assert(!IsAllowedPunchTargetIp(bad, {"10.10.0.2"}, true));
  }

  // RFC 5737 simulated WAN public IPs MUST remain allowed for NATLab E2E!
  for (const char* rfc5737 :
       {"192.0.2.10", "198.51.100.20", "203.0.113.30", "2409:8a1e:1::10"}) {
    assert(!IsDisallowedSpecialIp(rfc5737));
    assert(IsPublicAddressForPunch(rfc5737));
    assert(IsAllowedPunchTargetIp(rfc5737, {"10.10.0.2"}, true));
  }

  // RFC1918 / CGNAT: allow ONLY direct same-LAN subnet (S17/S36), never
  // arbitrary cross-network private/CGNAT IPs.
  assert(IsAllowedPunchTargetIp("10.10.0.3", {"10.10.0.2"}, true));
  assert(!IsAllowedPunchTargetIp("10.10.0.3", {"10.10.0.2"}, false));
  assert(!IsAllowedPunchTargetIp("10.20.0.3", {"10.10.0.2"}, true));
  assert(!IsAllowedPunchTargetIp("192.168.1.5", {"10.10.0.2"}, true));
  assert(!IsAllowedPunchTargetIp("100.64.0.5", {"10.10.0.2"}, true));

  // ParseHelloCandidateGroups MUST reject candidates with metadata/loopback/
  // private mapped_ip and strip disallowed/private extra_ips while keeping
  // valid public extra_ips.
  const int64_t now = 20000;
  const auto cfg = MakeV2Config();
  auto valid_snap =
      MakeSnap(10, "10.10.0.2", 50000, "f10", "198.51.100.10",
               {{"192.0.2.1", 50000}, {"192.0.2.2", 50000}}, now);
  auto h = PunchHelloV2({valid_snap}, cfg, 1, now, 180000, valid_snap.local_ip);
  assert(h.has_value());

  Json poisoned = *h;
  poisoned["candidates"][0]["extra_ips"] =
      Json::array({"169.254.169.254", "127.0.0.1", "10.10.0.99", "192.168.1.1",
                   "198.18.0.5", "198.51.100.99"});
  Json bad_meta = poisoned["candidates"][0];
  bad_meta["ip"] = "169.254.169.254";
  Json bad_priv = poisoned["candidates"][0];
  bad_priv["ip"] = "10.0.0.5";
  Json bad_loop = poisoned["candidates"][0];
  bad_loop["ip"] = "127.0.0.1";
  poisoned["candidates"].push_back(bad_meta);
  poisoned["candidates"].push_back(bad_priv);
  poisoned["candidates"].push_back(bad_loop);

  const auto parsed = ParseHelloCandidateGroups(poisoned);
  assert(parsed.size() == 1);
  assert(parsed[0].mapped_ip == "198.51.100.10");
  assert(parsed[0].extra_ips.size() == 1);
  assert(parsed[0].extra_ips[0] == "198.51.100.99");
}

void TestFastUpgradeSingleStunPenaltyPbaBlockAndLegacyCompat() {
  const int64_t now = 300000;
  // 1. Single-STUN firewalled corporate physical NIC (nic_cost=10) MUST rank
  //    behind a healthy secondary/VPN NIC (nic_cost=80, >=2 STUN samples).
  PunchMappingSnapshot corp_single;
  corp_single.socket = 101;
  corp_single.generation = 1;
  corp_single.local_ip = "30.26.143.63";
  corp_single.local_port = 57555;
  corp_single.foundation = "fcorp";
  corp_single.nic_kind = NicKind::Wired;
  corp_single.nic_cost = NicKindCost(NicKind::Wired);  // 10
  corp_single.single_sample_fallback = true;
  corp_single.samples = {
      {101, 1, "192.0.2.10", "198.51.100.213", 3478, 22650, now - 50, 1},
  };

  PunchMappingSnapshot vpn_healthy;
  vpn_healthy.socket = 102;
  vpn_healthy.generation = 1;
  vpn_healthy.local_ip = "192.168.255.10";
  vpn_healthy.local_port = 56935;
  vpn_healthy.foundation = "fvpn";
  vpn_healthy.nic_kind = NicKind::VpnOverlay;
  vpn_healthy.nic_cost = NicKindCost(NicKind::VpnOverlay);  // 80
  vpn_healthy.samples = {
      {102, 1, "192.0.2.10", "203.0.113.26", 3478, 16404, now - 80, 1},
      {102, 1, "192.0.2.20", "203.0.113.26", 3478, 16533, now - 40, 2},
  };

  const auto groups = CollectPunchCandidateGroups(
      {corp_single, vpn_healthy}, "", 1, now, 60000, true, 4);
  assert(groups.size() == 2);
  assert(groups[0].local_ip == "192.168.255.10");
  assert(groups[0].nic_cost == 80);
  assert(groups[1].local_ip == "30.26.143.63");
  assert(groups[1].nic_cost == 100);  // 10 + 90 single-STUN penalty

  // 2. SampleAlignedPbaBlockPorts covers the 256-port aligned block [16384..16639]
  //    and 512-port block [16384..16895] without overlap across rerolls.
  uint32_t rng_state = 0x13579BDFu;
  PunchRandom det_rng = [&](uint32_t& out) {
    rng_state = rng_state * 1664525u + 1013904223u;
    out = rng_state;
    return true;
  };
  std::set<uint16_t> excl = {16404};
  const auto wave1 = SampleAlignedPbaBlockPorts(16404, 120, 60, excl, det_rng);
  assert(wave1.size() == 180);
  size_t in_256 = 0, in_512 = 0;
  for (size_t i = 0; i < wave1.size(); ++i) {
    const uint16_t p = wave1[i];
    assert(excl.insert(p).second);
    if (i < 120) {
      assert(p >= 16384 && p <= 16639);
      ++in_256;
    } else {
      assert(p >= 16384 && p <= 16895);
      ++in_512;
    }
  }
  assert(in_256 == 120 && in_512 == 60);
  // Second reroll excluding wave1 covers all remaining ports of [16384..16639]
  const auto wave2 = SampleAlignedPbaBlockPorts(16404, 256, 0, excl, det_rng);
  assert(!wave2.empty() && wave2.size() <= 135);
  for (uint16_t p : wave2) {
    assert(p >= 16384 && p <= 16639);
    assert(excl.insert(p).second);
  }
  // 1 (base) + 120 (wave1) + 135 (wave2) == all 256 ports of [16384..16639]!
  for (uint16_t p = 16384; p <= 16639; ++p) {
    assert(excl.count(p) == 1);
  }

  // 3. Backward-compatible negotiation between new high-density defaults
  //    (pool=300, ports=640, pps=360, epoch=8s, rot=5s, reroll=5s, stag=250ms)
  //    and legacy v1.7.13-14 defaults (pool=150, ports=500, pps=200,
  //    epoch=8s/20s, rot=8s/10s, reroll=6s/20s, stag=600ms/2s).
  PunchConfig new_cfg = MakeV2Config();
  assert(new_cfg.v2_pool_size == 300);
  assert(new_cfg.v2_target_port_count == 640);
  assert(new_cfg.v2_probe_pps == 360);
  assert(new_cfg.v2_epoch_duration_ms == 8000);
  assert(new_cfg.v2_pool_rotate_ms == 5000);
  assert(new_cfg.v2_port_reroll_ms == 5000);
  assert(new_cfg.v2_stagger_delay_ms == 250);
  assert(new_cfg.Validate());

  PunchConfig legacy_cfg = MakeV2Config();
  legacy_cfg.v2_pool_size = 150;
  legacy_cfg.v2_target_port_count = 500;
  legacy_cfg.v2_probe_pps = 200;
  legacy_cfg.v2_epoch_duration_ms = 20000;
  legacy_cfg.v2_pool_rotate_ms = 8000;
  legacy_cfg.v2_port_reroll_ms = 6000;
  legacy_cfg.v2_stagger_delay_ms = 600;

  auto cone_snap =
      MakeSnap(201, "192.168.0.104", 52934, "fcone", "198.51.100.142",
               {{"192.0.2.10", 62331}, {"192.0.2.20", 62331}}, now);
  auto h_new = PunchHelloV2({cone_snap}, new_cfg, 1, now, 180000, cone_snap.local_ip);
  auto h_old = PunchHelloV2({vpn_healthy, corp_single}, legacy_cfg, 1, now, 180000,
                            vpn_healthy.local_ip);
  assert(h_new.has_value() && h_old.has_value());
  auto plan = MakePunchPlanV2(*h_new, *h_old, 0, 0);
  assert(plan.has_value());
  assert((*plan)["pool_size"].get<uint32_t>() == 150);
  assert((*plan)["target_port_count"].get<uint32_t>() == 500);
  assert((*plan)["probe_pps"].get<uint32_t>() == 200);
  assert((*plan)["epoch_ms"].get<uint32_t>() == 8000);
  assert((*plan)["pool_rotate_ms"].get<uint32_t>() == 5000);
  assert((*plan)["port_reroll_ms"].get<uint32_t>() == 5000);
  assert((*plan)["stagger_ms"].get<uint32_t>() == 250);
  assert((*plan)["answer_local"]["ip"].get<std::string>() == "192.168.255.10");
  assert(!ControlPayload(Kind::Prepare, *plan).empty());
}

void TestHighDensityWeightedEgressWaveRerollAimdAndStickiness() {
  // 1. High-density birthday defaults negotiate full 300/640/360/5000/5000/250
  //    between two updated peers and stay strictly within V2Budget bounds.
  const int64_t now = 600000;
  PunchConfig cfg = MakeV2Config();
  auto offer_cone =
      MakeSnap(301, "192.168.1.10", 50010, "fc", "198.51.100.10",
               {{"192.0.2.10", 50010}, {"192.0.2.20", 50010}}, now);
  auto answer_sym =
      MakeSnap(302, "10.0.0.10", 50020, "fs", "203.0.113.10",
               {{"192.0.2.10", 41001}, {"192.0.2.20", 58219}}, now);
  answer_sym.extra_ips = {"203.0.113.11"};
  auto h_offer = PunchHelloV2({offer_cone}, cfg, 1, now, 180000, offer_cone.local_ip);
  auto h_answer = PunchHelloV2({answer_sym}, cfg, 1, now, 180000, answer_sym.local_ip);
  assert(h_offer && h_answer);
  auto plan = MakePunchPlanV2(*h_offer, *h_answer, 0, 0);
  assert(plan.has_value());
  assert((*plan)["strategy"] == "cone-random");
  assert((*plan)["pool_size"].get<uint32_t>() == 300u);
  assert((*plan)["target_port_count"].get<uint32_t>() == 640u);
  assert((*plan)["probe_pps"].get<uint32_t>() == 360u);
  assert((*plan)["pool_rotate_ms"].get<uint32_t>() == 5000u);
  assert((*plan)["port_reroll_ms"].get<uint32_t>() == 5000u);
  assert((*plan)["stagger_ms"].get<uint32_t>() == 250u);
  assert(!ControlPayload(Kind::Prepare, *plan).empty());

  // 2. 3:1 primary/secondary egress weighting + full 640-port primary wave.
  {
    size_t weighted_slot = 0;
    size_t primary_cursor = 0;
    size_t secondary_cursor = 0;
    size_t primary_hits = 0;
    size_t sec_hits[2] = {0, 0};
    std::set<size_t> primary_ports_seen;
    size_t waves_completed = 0;
    // 2560 slots = 640 * 4 -> 1920 primary (3 full waves of 640) + 640 secondary.
    for (size_t i = 0; i < 2560; ++i) {
      const auto slot = PunchRuntime::SelectAnchorWeightedTarget(
          /*ip_count=*/3, /*port_count=*/640, weighted_slot, primary_cursor,
          secondary_cursor);
      if (slot.ip_index == 0) {
        ++primary_hits;
        primary_ports_seen.insert(slot.port_index);
      } else {
        assert(slot.ip_index == 1 || slot.ip_index == 2);
        ++sec_hits[slot.ip_index - 1];
      }
      if (slot.primary_wave_completed) ++waves_completed;
    }
    assert(primary_hits == 1920);
    assert(sec_hits[0] == 320 && sec_hits[1] == 320);
    assert(primary_ports_seen.size() == 640);
    assert(waves_completed == 3);
  }

  // 3. Wave-driven RTT drain buffer clamping & AIMD zero-RX no self-throttle.
  assert(PunchRuntime::ComputeAnchorWaveRerollDelayMs(0) == 120);
  assert(PunchRuntime::ComputeAnchorWaveRerollDelayMs(40) == 80);
  assert(PunchRuntime::ComputeAnchorWaveRerollDelayMs(180) == 180);
  assert(PunchRuntime::ComputeAnchorWaveRerollDelayMs(900) == 400);

  // Zero RX + zero send errors at target 360 pps MUST remain 360 pps!
  assert(PunchRuntime::ComputeNextAimdPps(360, 360, 0, 0) == 360);
  // After send-error backoff (e.g. 180 pps), recovers smoothly to full 360 pps
  // without stalling at legacy 200 pps cap.
  uint32_t pps = 180;
  for (int i = 0; i < 10; ++i) {
    pps = PunchRuntime::ComputeNextAimdPps(pps, 360, 0, 0);
  }
  assert(pps == 360);
  // Active send errors pause recovery until cleared.
  assert(PunchRuntime::ComputeNextAimdPps(180, 360, 2, 0) == 180);

  // 4. Preferred NIC 2-epoch stickiness in ConeRandom + tight m=2/m=3 linear guard.
  assert(PunchRuntime::ShouldHoldPreferredPairOnEpoch(
      0, PunchStrategy::ConeRandom, 1, true));
  assert(!PunchRuntime::ShouldHoldPreferredPairOnEpoch(
      0, PunchStrategy::ConeRandom, 2, true));
  assert(!PunchRuntime::ShouldHoldPreferredPairOnEpoch(
      1, PunchStrategy::ConeRandom, 1, true));
  assert(!PunchRuntime::ShouldHoldPreferredPairOnEpoch(
      0, PunchStrategy::ConeLinear, 1, true));
  assert(!PunchRuntime::ShouldHoldPreferredPairOnEpoch(
      0, PunchStrategy::ConeRandom, 1, false));

  // Random ports with 2 coincidentally close large deltas must NOT classify as linear.
  const auto false_m2 = EstimateRobustPortStep({40000, 40350, 40780}, 512, 512);
  assert(!false_m2.linear);
  const auto false_m3 =
      EstimateRobustPortStep({40000, 40320, 40690, 58100}, 512, 512);
  assert(!false_m3.linear);
  // True 4-socket linear step with 1 background spike still classifies cleanly.
  const auto true_m3 =
      EstimateRobustPortStep({40000, 40002, 40060, 40062}, 512, 512);
  assert(true_m3.linear && true_m3.step == 2);
}

void TestConnectedTransientMultiNicPrflxAndUniformDecay() {
  // 1. Transient CONNECTED during established relay must wait (Pending) up to
  //    3000ms instead of failing immediately with reason=resources.
  {
    int64_t wait_start = 0;
    assert(PunchRuntime::ShouldWaitPrepareConnectedState(
        /*standalone=*/false, /*relay_established=*/true,
        NICE_COMPONENT_STATE_CONNECTED, 10000, wait_start));
    assert(wait_start == 10000);
    assert(PunchRuntime::ShouldWaitPrepareConnectedState(
        false, true, NICE_COMPONENT_STATE_CONNECTED, 12999, wait_start));
    assert(!PunchRuntime::ShouldWaitPrepareConnectedState(
        false, true, NICE_COMPONENT_STATE_CONNECTED, 13000, wait_start));
    // Returning to READY clears wait_start and allows immediate open.
    assert(!PunchRuntime::ShouldWaitPrepareConnectedState(
        false, true, NICE_COMPONENT_STATE_READY, 13010, wait_start));
    assert(wait_start == 0);
    // Standalone never waits on CONNECTED.
    assert(!PunchRuntime::ShouldWaitPrepareConnectedState(
        true, true, NICE_COMPONENT_STATE_CONNECTED, 14000, wait_start));
    // Pre-relay CONNECTED preserves legacy wait without 3s cap.
    assert(PunchRuntime::ShouldWaitPrepareConnectedState(
        false, false, NICE_COMPONENT_STATE_CONNECTED, 20000, wait_start));
    assert(PunchRuntime::ShouldWaitPrepareConnectedState(
        false, false, NICE_COMPONENT_STATE_CONNECTED, 30000, wait_start));
  }

  // 2. Multi-NIC peers still merge STUN-authenticated PRFLX and primary-NIC
  //    TCP STUN egress IPs while rejecting other-NIC, SRFLX, private,
  //    loopback, metadata, and wrong-family IPs.
  {
    std::vector<std::string> peer_ips = {"198.51.100.26"};
    const std::vector<std::string> prflx = {
        "198.51.100.213", "203.0.113.99", "192.168.1.5", "169.254.169.254",
        "127.0.0.1", "2001:db8::1"};
    const std::vector<std::string> srflx = {"198.51.100.250"};
    const std::vector<std::string> tcp = {"198.51.100.189", "203.0.113.52",
                                          "203.0.113.99", "10.0.0.8"};
    const std::set<std::string> other_nic = {"203.0.113.99"};
    const size_t added = PunchRuntime::MergeDiscoveredPeerIps(
        peer_ips, prflx, srflx, tcp, other_nic, /*peer_family=*/4,
        /*remote_is_multi_nic=*/true, /*allow_tcp_ips=*/true, /*max_ips=*/16);
    assert(added == 3);
    assert(peer_ips.size() == 4);
    assert(peer_ips[0] == "198.51.100.26");
    assert(peer_ips[1] == "198.51.100.213");
    assert(peer_ips[2] == "198.51.100.189");
    assert(peer_ips[3] == "203.0.113.52");

    // Secondary NIC pair (allow_tcp_ips=false) must NOT absorb primary TCP IPs,
    // while single-NIC peers (remote_is_multi_nic=false) still merge SRFLX.
    std::vector<std::string> sec_ips = {"203.0.113.99"};
    const size_t sec_added = PunchRuntime::MergeDiscoveredPeerIps(
        sec_ips, {"198.51.100.213"}, srflx, tcp, {"198.51.100.26"}, 4,
        /*remote_is_multi_nic=*/true, /*allow_tcp_ips=*/false, 16);
    assert(sec_added == 1);
    assert(sec_ips.size() == 2 && sec_ips[1] == "198.51.100.213");

    std::vector<std::string> single_ips = {"198.51.100.26"};
    const size_t single_added = PunchRuntime::MergeDiscoveredPeerIps(
        single_ips, {}, srflx, {}, {}, 4, /*remote_is_multi_nic=*/false,
        /*allow_tcp_ips=*/false, 16);
    assert(single_added == 1 && single_ips.back() == "198.51.100.250");
  }

  // 3. Adaptive weight decay: uniform_mode=true distributes 1:1 across all
  //    egress IPs and covers every port on every IP without starvation.
  {
    size_t weighted_slot = 0;
    size_t primary_cursor = 0;
    size_t secondary_cursor = 0;
    std::array<std::set<size_t>, 4> ports_by_ip;
    size_t counts[4] = {0, 0, 0, 0};
    size_t waves = 0;
    for (size_t i = 0; i < 4 * 64; ++i) {
      const auto slot = PunchRuntime::SelectAnchorWeightedTarget(
          /*ip_count=*/4, /*port_count=*/64, weighted_slot, primary_cursor,
          secondary_cursor, /*uniform_mode=*/true);
      assert(slot.ip_index < 4);
      ++counts[slot.ip_index];
      ports_by_ip[slot.ip_index].insert(slot.port_index);
      if (slot.primary_wave_completed) ++waves;
    }
    assert(waves == 1);
    for (size_t ip = 0; ip < 4; ++ip) {
      assert(counts[ip] == 64);
      assert(ports_by_ip[ip].size() == 64);
    }
  }
}

void TestLinearFallbackStateResetSymmetricStickinessAndTokenBucketPrecheck() {
  // 1. Bug 3 pure helpers: strategy downgrade & symmetric preferred pair0.
  assert(PunchRuntime::FallbackStrategyAfterLinear(PunchStrategy::ConeLinear) ==
         PunchStrategy::ConeRandom);
  assert(
      PunchRuntime::FallbackStrategyAfterLinear(PunchStrategy::LinearLinear) ==
      PunchStrategy::RandomRandom);
  assert(
      PunchRuntime::FallbackStrategyAfterLinear(PunchStrategy::LinearRandom) ==
      PunchStrategy::RandomRandom);
  assert(PunchRuntime::FallbackStrategyAfterLinear(PunchStrategy::ConeRandom) ==
         PunchStrategy::ConeRandom);

  {
    PunchCandidateGroup offer_vpn;
    offer_vpn.local_ip = "192.168.255.10";
    offer_vpn.mapped_ip = "198.51.100.26";
    offer_vpn.mapped_port = 41000;
    offer_vpn.nat_type = NatType::RandomSymmetric;
    offer_vpn.nic_cost = 5u;  // cached preferred_local_ip promoted cost

    PunchCandidateGroup offer_sec;
    offer_sec.local_ip = "30.26.143.46";
    offer_sec.mapped_ip = "203.0.113.9";
    offer_sec.mapped_port = 42000;
    offer_sec.nat_type = NatType::RandomSymmetric;
    offer_sec.nic_cost = 20u;

    PunchCandidateGroup ans_cell;
    ans_cell.local_ip = "10.0.0.5";
    ans_cell.mapped_ip = "198.51.100.151";
    ans_cell.mapped_port = 24518;
    ans_cell.nat_type = NatType::Cone;
    ans_cell.nic_cost = 40u;

    const auto ranked_offer =
        RankPunchPairs({offer_vpn, offer_sec}, {ans_cell}, false);
    const auto ranked_answer =
        RankPunchPairs({offer_vpn, offer_sec}, {ans_cell}, false);
    assert(ranked_offer.size() == 2u);
    assert(PunchRuntime::IsSymmetricPreferredPair0(ranked_offer));
    assert(PunchRuntime::IsSymmetricPreferredPair0(ranked_answer));

    // Neither side has preferred/low-cost NIC on pair 0 -> both return false.
    offer_vpn.nic_cost = 80u;
    offer_sec.nic_cost = 80u;
    const auto ranked_cold =
        RankPunchPairs({offer_vpn, offer_sec}, {ans_cell}, false);
    assert(!PunchRuntime::IsSymmetricPreferredPair0(ranked_cold));

    // Single pair -> no rotation anyway, returns false.
    const auto ranked_single = RankPunchPairs({offer_vpn}, {ans_cell}, false);
    assert(!PunchRuntime::IsSymmetricPreferredPair0(ranked_single));
  }

  // 2. Bug 6: Read-only CanSpend on PunchTokenBucket, PunchProbeBudget, and
  //    PunchProcessBudget matches Take without mutating state.
  {
    PunchTokenBucket bucket(100, 2, 1000);
    assert(bucket.CanSpend(1000));
    assert(bucket.CanSpend(1000));  // Non-mutating repeat check
    assert(bucket.Take(1000));
    assert(bucket.CanSpend(1000));
    assert(bucket.Take(1000));
    assert(!bucket.CanSpend(1000));
    assert(!bucket.CanSpend(1005));  // 5ms * 100 = 500 < 1000
    assert(bucket.CanSpend(1010));   // 10ms * 100 = 1000 >= 1000
    // Still non-mutating: Take(1005) still fails because last_ was not moved!
    assert(!bucket.Take(1005));
    assert(bucket.Take(1010));

    PunchProbeBudget pb(100, 2, 10, 1000, /*max_rounds=*/1, /*ack_reserve=*/1);
    assert(pb.CanSpend(1000, false));
    assert(pb.Take(1000, false));
    assert(pb.Take(1000, false));
    assert(!pb.CanSpend(1000, false));
    assert(pb.CanSpend(1010, false));

    PunchProcessBudget proc(1000);
    const uint64_t r1 = proc.Acquire();
    const uint64_t r2 = proc.Acquire();
    assert(r1 != 0 && r2 != 0);
    // Drain initial burst (16 tokens).
    for (int i = 0; i < 16; ++i) {
      assert(proc.CanSpend(r1, false, 1000));
      assert(proc.Take(r1, false, 1000));
    }
    assert(!proc.CanSpend(r1, false, 1000));
    // Queue r2 as waiting for a probe; at t=1002 (1 token refilled at 600pps):
    assert(!proc.Take(r2, false, 1000));
    assert(proc.CanSpend(r2, false, 1002));
    assert(!proc.CanSpend(r1, false, 1002));  // r2 is ahead in probe queue
    assert(proc.CanSpend(r1, true, 1002));    // ACK preempts non-ACK waiter
    assert(proc.Take(r1, true, 1002));
    proc.Release(r1);
    proc.Release(r2);
  }

  // 3. Real loopback NiceAgent + PunchRuntime integration tests for Bug 3
  //    (TriggerLinearFallback resets strategy_/epoch_started_ms_/waves AND
  //    RotateV2CandidatePair honors linear_fallback_pairs_ for both ConeLinear
  //    and LinearLinear) and Bug 6 (Tick never drops cursor slots when token
  //    bucket is exhausted: v2_cursor() == probes_tx()).
  {
    GMainContext* ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);

    NiceAgent* agent = nice_agent_new_full(
        ctx, NICE_COMPATIBILITY_RFC5245,
        static_cast<NiceAgentOption>(NICE_AGENT_OPTION_REGULAR_NOMINATION));
    assert(agent != nullptr);
    g_object_set(agent, "controlling-mode", TRUE, "upnp", FALSE, "ice-tcp",
                 FALSE, nullptr);
    GList* local_ips_list = nice_interfaces_get_local_ips(FALSE);
    std::string chosen_bind_ip;
    for (GList* it = local_ips_list; it; it = it->next) {
      const char* ip_str = static_cast<const char*>(it->data);
      if (ip_str && DetectIpFamily(ip_str) == 4 &&
          !IsDisallowedSpecialIp(ip_str)) {
        chosen_bind_ip = ip_str;
        break;
      }
    }
    g_list_free_full(local_ips_list, g_free);
    assert(!chosen_bind_ip.empty());
    NiceAddress bind_addr{};
    nice_address_init(&bind_addr);
    assert(nice_address_set_from_string(&bind_addr, chosen_bind_ip.c_str()));
    assert(nice_agent_add_local_address(agent, &bind_addr));
    const guint stream_id = nice_agent_add_stream(agent, 1);
    assert(stream_id != 0);
    nice_agent_attach_recv(
        agent, stream_id, 1, ctx,
        +[](NiceAgent*, guint, guint, guint, gchar*, gpointer) {}, nullptr);
    assert(nice_agent_set_remote_credentials(agent, stream_id, "remufrag",
                                             "rempassword123456789012"));
    bool gathered = false;
    g_signal_connect(
        agent, "candidate-gathering-done",
        G_CALLBACK(+[](NiceAgent*, guint, gpointer user) {
          *static_cast<bool*>(user) = true;
        }),
        &gathered);
    assert(nice_agent_gather_candidates(agent, stream_id));
    for (int i = 0; i < 200 && !gathered; ++i) {
      g_main_context_iteration(ctx, FALSE);
      g_usleep(2000);
    }
    assert(gathered);

    std::string host_ip;
    uint16_t host_port = 0;
    std::string host_foundation;
    GSList* locals = nice_agent_get_local_candidates(agent, stream_id, 1);
    for (GSList* it = locals; it; it = it->next) {
      const auto* c = static_cast<NiceCandidate*>(it->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          c->transport == NICE_CANDIDATE_TRANSPORT_UDP &&
          nice_address_ip_version(&c->addr) == 4) {
        char buf[NICE_ADDRESS_STRING_LEN] = {};
        nice_address_to_string(&c->addr, buf);
        host_ip = buf;
        host_port = nice_address_get_port(&c->addr);
        host_foundation = c->foundation;
        break;
      }
    }
    g_slist_free_full(locals,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    assert(!host_ip.empty() && host_port != 0);

    // Register remote UDP candidates for both candidate pairs.
    auto make_remote_cand = [&](const char* ip, uint16_t port,
                                const char* found) {
      NiceCandidate* rc =
          nice_candidate_new(NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE);
      rc->component_id = 1;
      rc->stream_id = stream_id;
      rc->transport = NICE_CANDIDATE_TRANSPORT_UDP;
      rc->priority = 100000;
      g_strlcpy(rc->foundation, found, NICE_CANDIDATE_MAX_FOUNDATION);
      nice_address_init(&rc->addr);
      assert(nice_address_set_from_string(&rc->addr, ip));
      nice_address_set_port(&rc->addr, port);
      return rc;
    };
    GSList* remote_list = nullptr;
    remote_list = g_slist_append(
        remote_list, make_remote_cand("198.51.100.26", 41000, "r1"));
    remote_list = g_slist_append(
        remote_list, make_remote_cand("203.0.113.9", 42000, "r2"));
    assert(nice_agent_set_remote_candidates(agent, stream_id, 1, remote_list) ==
           2);
    g_slist_free_full(remote_list,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));

    auto run_scenario = [&](bool linear_linear_mode) {
      const int64_t t0 = g_get_monotonic_time() / 1000;
      Keys keys{};
      for (size_t i = 0; i < 32; ++i) {
        keys.offer_control[i] = static_cast<uint8_t>(0x10 + i);
        keys.answer_control[i] = static_cast<uint8_t>(0x30 + i);
        keys.offer_probe[i] = static_cast<uint8_t>(0x50 + i);
        keys.answer_probe[i] = static_cast<uint8_t>(0x70 + i);
      }
      Id gen{};
      gen[0] = linear_linear_mode ? 2 : 1;

      PunchConfig cfg = MakeV2Config();
      cfg.v2_probe_pps = 100;
      cfg.burst_packets = 4;
      cfg.v2_epoch_duration_ms = 8000;
      cfg.v2_linear_fallback_ms = 5000;
      cfg.v2_linear_port_count = 12;
      cfg.v2_target_port_count = 64;
      cfg.v2_pool_size = 16;
      cfg.v2_sym_sym_ports = 20;
      cfg.v2_linear_linear_sockets = 8;
      cfg.low_ttl_prewarm_enabled = false;
      cfg.firewall_probe_enabled = false;
      assert(cfg.Validate());

      PunchMappingSnapshot local_snap;
      local_snap.socket = 1;
      local_snap.generation = linear_linear_mode ? 2 : 1;
      local_snap.local_ip = host_ip;
      local_snap.local_port = host_port;
      local_snap.foundation = host_foundation;
      local_snap.component = 1;
      local_snap.addr_family = 4;
      local_snap.nic_kind = NicKind::Wired;
      local_snap.nic_cost = 10;
      if (linear_linear_mode) {
        local_snap.samples = {
            {1, local_snap.generation, "192.0.2.1", "198.51.100.151", 3478,
             24518, t0 - 100, 1},
            {1, local_snap.generation, "192.0.2.2", "198.51.100.151", 3478,
             24520, t0 - 90, 2},
            {1, local_snap.generation, "192.0.2.3", "198.51.100.151", 3478,
             24522, t0 - 80, 3}};
      } else {
        local_snap.samples = {
            {1, local_snap.generation, "192.0.2.1", "198.51.100.151", 3478,
             24518, t0 - 100, 1},
            {1, local_snap.generation, "192.0.2.2", "198.51.100.151", 3478,
             24518, t0 - 90, 2}};
      }

      // Remote peer has 2 NICs: pair 0 is LinearSymmetric (with 2 egress IPs),
      // pair 1 is RandomSymmetric.
      PunchMappingSnapshot peer_nic0;
      peer_nic0.socket = 11;
      peer_nic0.generation = local_snap.generation;
      peer_nic0.local_ip = "192.168.255.10";
      peer_nic0.local_port = 51000;
      peer_nic0.foundation = "f0";
      peer_nic0.component = 1;
      peer_nic0.addr_family = 4;
      peer_nic0.nic_cost = 5;
      peer_nic0.extra_ips = {"198.51.100.213"};
      peer_nic0.samples = {
          {11, peer_nic0.generation, "192.0.2.1", "198.51.100.26", 3478, 41000,
           t0 - 100, 1},
          {11, peer_nic0.generation, "192.0.2.2", "198.51.100.26", 3478, 41002,
           t0 - 90, 2},
          {11, peer_nic0.generation, "192.0.2.3", "198.51.100.26", 3478, 41004,
           t0 - 80, 3}};

      PunchMappingSnapshot peer_nic1;
      peer_nic1.socket = 12;
      peer_nic1.generation = local_snap.generation;
      peer_nic1.local_ip = "30.26.143.46";
      peer_nic1.local_port = 52000;
      peer_nic1.foundation = "f1";
      peer_nic1.component = 1;
      peer_nic1.addr_family = 4;
      peer_nic1.nic_cost = 20;
      peer_nic1.samples = {
          {12, peer_nic1.generation, "192.0.2.1", "203.0.113.9", 3478, 42000,
           t0 - 100, 1},
          {12, peer_nic1.generation, "192.0.2.2", "203.0.113.9", 3478, 53111,
           t0 - 90, 2}};

      const auto peer_hello = PunchHelloV2(
          {peer_nic0, peer_nic1}, cfg, local_snap.generation, t0, 120000);
      assert(peer_hello.has_value());

      std::vector<Bytes> sent_controls;
      PunchRuntimeOptions opts;
      opts.offer = true;
      opts.epoch = local_snap.generation;
      opts.deadline_ms = t0 + 120000;
      opts.log_id = linear_linear_mode ? 2 : 1;
      opts.v2_enabled = true;
      opts.standalone = true;
      opts.selected_local_ip = host_ip;
      opts.snapshots = {local_snap};
      opts.control_sender = [&](const Bytes& b) {
        sent_controls.push_back(b);
        return true;
      };

      // Use a simulated answerer PunchNegotiation to complete Hello -> Prepare
      // -> Ready -> Start cleanly.
      PunchNegotiation::Hooks ans_hooks;
      std::vector<Bytes> ans_controls;
      ans_hooks.send = [&](const Bytes& b) { ans_controls.push_back(b); };
      ans_hooks.plan = [&](const Json& local_h, const Json& remote_h) {
        return MakePunchPlanV2(remote_h, local_h, 0, 0);
      };
      ans_hooks.prepare = [](const Json&) { return true; };
      ans_hooks.poll_prepare = []() {
        return PunchNegotiation::Preparation::Ready;
      };
      ans_hooks.start = [](const Id&, const Json&, int64_t) {};
      ans_hooks.stop = [](const std::string&) {};
      ans_hooks.random_round = [](Id& r) {
        r.fill(0x42);
        return true;
      };
      PunchNegotiation peer_neg(false, gen, keys, std::move(ans_hooks));

      const uint64_t deadline_us = static_cast<uint64_t>(opts.deadline_ms) * 1000u;
      nice_agent_punch_set_standalone(agent, stream_id, 1, TRUE, deadline_us);

      PunchRuntime rt(agent, stream_id, cfg, keys, gen, std::move(opts));
      assert(rt.Begin(t0));
      assert(peer_neg.Begin(*peer_hello, t0, t0 + 120000));

      int64_t now = t0;
      auto pump = [&](int64_t ts) {
        rt.Tick(ts);
        peer_neg.Tick(ts);
        for (int pass = 0; pass < 4; ++pass) {
          auto to_peer = std::move(sent_controls);
          sent_controls.clear();
          for (const auto& m : to_peer) peer_neg.Receive(m.data(), m.size(), ts);
          auto to_rt = std::move(ans_controls);
          ans_controls.clear();
          for (const auto& m : to_rt) rt.Control(m.data(), m.size(), ts);
          rt.Tick(ts);
          peer_neg.Tick(ts);
        }
      };
      for (int step = 0; step < 8; ++step) {
        now += 20;
        pump(now);
      }

      const PunchStrategy expected_initial =
          linear_linear_mode ? PunchStrategy::LinearLinear
                             : PunchStrategy::ConeLinear;
      const PunchStrategy expected_fallback =
          linear_linear_mode ? PunchStrategy::RandomRandom
                             : PunchStrategy::ConeRandom;
      assert(rt.strategy() == expected_initial);
      assert(rt.in_linear_phase());

      if (!linear_linear_mode) {
        // Tick 40 times at 10ms intervals (1 token/tick at 100 pps, burst=4).
        // Bug 6 check: cursor MUST advance 1:1 with actual probes_tx (0 dropped
        // slots!) and linear 12-port waves complete (>= 2 waves in ~320ms).
        for (int tick = 0; tick < 40; ++tick) {
          now += 10;
          rt.Tick(now);
        }
        assert(rt.probes_tx() >= 30u);
        assert(rt.v2_cursor() == rt.probes_tx());
        assert(rt.anchor_waves_completed() >= 2u);
      }

      // Advance past 5000ms linear fallback threshold.
      const int64_t fallback_ts = rt.epoch_started_ms() + 5050;
      now = fallback_ts;
      rt.Tick(now);

      // Bug 3 check A: strategy_ downgraded, epoch_started_ms_ reset to now,
      // anchor_waves_completed_ reset to 0, in_linear_phase_ == false.
      assert(!rt.in_linear_phase());
      assert(rt.strategy() == expected_fallback);
      assert(rt.epoch_started_ms() == fallback_ts);
      assert(rt.anchor_waves_completed() == 0u);
      assert(rt.Diagnostics(now).strategy ==
             PunchStrategyName(expected_fallback));

      // Bug 3 check B: 3.5s later (past the original 8s mark, inside the fresh
      // 8s epoch) it MUST still be on the same fallback epoch (not rotated!).
      now = fallback_ts + 3500;
      rt.Tick(now);
      assert(rt.epoch_started_ms() == fallback_ts);
      assert(rt.strategy() == expected_fallback);

      // Bug 3 check C: advance through epochs so it rotates to pair 1 and back
      // to pair 0; remembered linear_fallback_pairs_ MUST keep pair 0 out of
      // linear phase and downgraded to expected_fallback!
      for (int ep = 0; ep < 5; ++ep) {
        now = rt.epoch_started_ms() + 8050;
        rt.Tick(now);
        assert(!rt.in_linear_phase());
        if (!linear_linear_mode) {
          assert(rt.strategy() == PunchStrategy::ConeRandom);
        } else {
          // Pair 0 (remembered LinearLinear fallback) -> RandomRandom;
          // Pair 1 (local Linear vs peer NIC1 Random) -> LinearRandom.
          const PunchStrategy expected_ep_strat =
              (ep % 2 == 0) ? PunchStrategy::LinearRandom
                            : PunchStrategy::RandomRandom;
          assert(rt.strategy() == expected_ep_strat);
        }
      }

      rt.Stop("test-done", false, true, false);
    };

    run_scenario(/*linear_linear_mode=*/false);
    run_scenario(/*linear_linear_mode=*/true);

    g_object_unref(agent);
    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
  }
}

void TestSecP102ForgedHelloAndReplayRejected() {
  Key key_tx{};
  Key key_wrong{};
  Id gen{};
  Id wrong_gen{};
  for (size_t i = 0; i < key_tx.size(); ++i) {
    key_tx[i] = static_cast<uint8_t>(0x31 + i);
    key_wrong[i] = static_cast<uint8_t>(0x71 + i);
  }
  for (size_t i = 0; i < gen.size(); ++i) {
    gen[i] = static_cast<uint8_t>(0x11 + i);
    wrong_gen[i] = static_cast<uint8_t>(0x22 + i);
  }

  const int64_t now_ms = 20000;
  const auto snap = MakeSnap(1, "192.168.1.10", 51000, "f1", "198.51.100.10",
                             {{"192.0.2.1", 51000}, {"192.0.2.2", 51000}},
                             now_ms);
  const auto hello =
      PunchHelloV2({snap}, MakeV2Config(), 1, now_ms, 180000, snap.local_ip);
  assert(hello.has_value());

  Packet pkt;
  pkt.kind = Kind::Hello;
  pkt.generation = gen;
  pkt.sequence = 1;
  pkt.payload = ControlPayload(Kind::Hello, *hello);
  assert(!pkt.payload.empty());

  const Bytes encoded = Encode(pkt, key_tx);
  assert(encoded.size() > kHeaderSize + kTagSize);
  assert(IsMagic(encoded.data(), encoded.size()));
  assert(encoded[5] == static_cast<uint8_t>(Kind::Hello));

  // Valid packet passes constant-time HMAC verification.
  const auto decoded =
      Decode(encoded.data(), encoded.size(), key_tx, Domain::Control, gen);
  assert(decoded.has_value() && decoded->kind == Kind::Hello);

  // Forged Hello with valid magic/kind header but corrupted HMAC tag MUST be
  // rejected by Decode so no pre-auth state mutation can occur.
  Bytes bad_tag = encoded;
  bad_tag.back() ^= 0x01;
  assert(IsMagic(bad_tag.data(), bad_tag.size()));
  assert(bad_tag[5] == static_cast<uint8_t>(Kind::Hello));
  assert(!Decode(bad_tag.data(), bad_tag.size(), key_tx, Domain::Control, gen)
              .has_value());

  // Forged Hello with completely zeroed HMAC tag MUST be rejected.
  Bytes zero_tag = encoded;
  for (size_t i = zero_tag.size() - kTagSize; i < zero_tag.size(); ++i) {
    zero_tag[i] = 0;
  }
  assert(IsMagic(zero_tag.data(), zero_tag.size()));
  assert(!Decode(zero_tag.data(), zero_tag.size(), key_tx, Domain::Control, gen)
              .has_value());

  // Wrong session key, wrong domain, or wrong generation ID MUST be rejected.
  assert(!Decode(encoded.data(), encoded.size(), key_wrong, Domain::Control,
                 gen)
              .has_value());
  assert(!Decode(encoded.data(), encoded.size(), key_tx, Domain::Probe, gen)
              .has_value());
  assert(!Decode(encoded.data(), encoded.size(), key_tx, Domain::Control,
                 wrong_gen)
              .has_value());

  std::cout << "[PASS] TestSecP102ForgedHelloAndReplayRejected\n";
}

}  // namespace

int main() {
  TestFiveNatClassification();
  TestAllNineNatMatrixAndRoleSwap();
  TestMultiNicVpnDeterministicPairing();
  TestLinearPredictionAndStandaloneKeysAndSignalingCodec();
  TestMultiEgressIpFilterTcpAndCrossSocketCursor();
  TestPortAllocationBandAndStratifiedSampling();
  TestProtocolSyncMsAndTcpLinearStep();
  TestNegotiationRttMeasurementAndSync();
  TestLowTtlAndSymSymConfigParsing();
  TestPunchSignalingCandidateValidation();
  TestEnterpriseSingleStunAndCrossSocketFallback();
  TestPrflxDeltaPortPrediction();
  TestDualStackIpv6DoesNotStarveIpv4();
  TestGoldenNeighborhoodAndMultiNicPairRotation();
  TestObservedAddrCodecAndBackwardCompat();
  TestPhase2RealWorldHardening();
  TestPunchV2SecurityIpFiltering();
  TestFastUpgradeSingleStunPenaltyPbaBlockAndLegacyCompat();
  TestHighDensityWeightedEgressWaveRerollAimdAndStickiness();
  TestConnectedTransientMultiNicPrflxAndUniformDecay();
  TestLinearFallbackStateResetSymmetricStickinessAndTokenBucketPrecheck();
  TestSecP102ForgedHelloAndReplayRejected();
  std::cout << "punch_v2_engine_test: ALL PASSED\n";
  return 0;
}
