#include <cassert>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "ice_utils.h"
#include "nat_traversal.h"
#include "punch_config.h"
#include "punch_coordinator.h"
#include "punch_protocol.h"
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
  assert((*p_cr)["pool_size"] == 150 && (*p_cr)["target_port_count"] == 500);
  assert((*p_cr)["pool_rotate_ms"] == 6000 && (*p_cr)["stagger_ms"] == 2000);

  // 5. Linear <-> Linear (Symmetric <-> Symmetric!)
  auto p_ll = MakePunchPlanV2(h_lin_a, h_lin_b);
  assert(p_ll && (*p_ll)["strategy"] == "linear-linear");
  assert((*p_ll)["dual_pool"] == true && (*p_ll)["allow_new_remote"] == true);
  assert((*p_ll)["offer_role"] == "dual-linear" && (*p_ll)["answer_role"] == "dual-linear");
  assert((*p_ll)["pool_size"] == 30);

  // 6. Linear <-> Random (Symmetric <-> Symmetric!)
  auto p_lr = MakePunchPlanV2(h_lin_a, h_rand_b);
  assert(p_lr && (*p_lr)["strategy"] == "linear-random");
  assert((*p_lr)["dual_pool"] == true && (*p_lr)["allow_new_remote"] == true);
  assert((*p_lr)["pool_size"] == 100 && (*p_lr)["target_port_count"] == 100);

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

  // Negative schema checks: reject >3 extra_ips or invalid filter names
  Json bad_hello = *h_offer;
  bad_hello["candidates"][0]["extra_ips"] = {"198.51.100.1", "198.51.100.2",
                                             "198.51.100.3", "198.51.100.4"};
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

}  // namespace

int main() {
  TestFiveNatClassification();
  TestAllNineNatMatrixAndRoleSwap();
  TestMultiNicVpnDeterministicPairing();
  TestLinearPredictionAndStandaloneKeysAndSignalingCodec();
  TestMultiEgressIpFilterTcpAndCrossSocketCursor();
  std::cout << "punch_v2_engine_test: ALL PASSED\n";
  return 0;
}
