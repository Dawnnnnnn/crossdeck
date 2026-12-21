#include <iostream>
#include <queue>
#include <string>
#include <vector>

#include "ice_utils.h"
#include "punch_config.h"
#include "punch_coordinator.h"
#include "punch_protocol.h"
#include "punch_scheduler.h"

// Keep test assertions active after the library headers use the build's NDEBUG.
#undef NDEBUG
#include <cassert>

namespace {

using namespace minirtc;
using namespace minirtc::punch;

PunchConfig MakeConfig() {
  PunchConfig c;
  c.mode = PunchMode::PoolWide;
  return c;
}

PunchMappingSnapshot MakeSnapshot(uint64_t socket, const std::string& local_ip,
                                  uint16_t local_port,
                                  const std::string& foundation,
                                  const std::string& mapped_ip,
                                  const std::vector<std::pair<std::string, uint16_t>>& server_ports,
                                  int64_t now_ms) {
  PunchMappingSnapshot s;
  s.socket = socket;
  s.generation = 1;
  s.local_ip = local_ip;
  s.local_port = local_port;
  s.foundation = foundation;
  s.component = 1;
  uint32_t seq = 1;
  for (const auto& [server_ip, mapped_port] : server_ports) {
    s.samples.push_back(
        {socket, 1, server_ip, mapped_ip, 3478, mapped_port, now_ms - 200, seq++});
  }
  return s;
}

void TestSdpCapabilities() {
  const std::string full =
      "v=0\r\n"
      "a=x-minirtc-udp-punch:1\r\n"
      "a=x-minirtc-udp-punch-retry:1\r\n"
      "a=x-minirtc-udp-punch-stable-pair:1\r\n";
  assert(SupportsUdpPunch(full));
  assert(SupportsUdpPunchRetry(full));
  assert(SupportsUdpPunchStablePair(full));

  // Missing retry disables fallback.
  const std::string no_retry =
      "v=0\r\n"
      "a=x-minirtc-udp-punch:1\r\n"
      "a=x-minirtc-udp-punch-stable-pair:1\r\n";
  assert(!SupportsUdpPunchStablePair(no_retry));

  // Duplicate or unknown version disables fallback.
  const std::string dup =
      full + "a=x-minirtc-udp-punch-stable-pair:1\r\n";
  assert(!SupportsUdpPunchStablePair(dup));
  const std::string bad_ver =
      "a=x-minirtc-udp-punch:1\r\n"
      "a=x-minirtc-udp-punch-retry:1\r\n"
      "a=x-minirtc-udp-punch-stable-pair:2\r\n";
  assert(!SupportsUdpPunchStablePair(bad_ver));

  const std::string preserved = PreserveUdpPunchCapability(full, "v=0\n");
  assert(SupportsUdpPunch(preserved));
  assert(SupportsUdpPunchRetry(preserved));
  assert(SupportsUdpPunchStablePair(preserved));
}

void TestClassificationAndSelection() {
  const int64_t now = 10000;
  auto single = MakeSnapshot(1, "10.0.0.20", 52697, "f1", "203.0.113.20",
                             {{"192.0.2.1", 52697}}, now);
  auto stable = MakeSnapshot(2, "192.168.1.10", 58670, "f2", "198.51.100.10",
                             {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto dependent = MakeSnapshot(3, "10.0.0.20", 64245, "f3", "203.0.113.20",
                                {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);

  assert(ClassifyPunchMapping(single, 1, now) == PunchMapping::Unknown);
  assert(ClassifyPunchMapping(stable, 1, now) == PunchMapping::StableObserved);
  assert(ClassifyPunchMapping(dependent, 1, now) == PunchMapping::DependentObserved);
  assert(!SelectPunchMapping({single}, "10.0.0.20", 52697, 1, now));
}

void TestPlanMatrix() {
  const int64_t now = 10000;
  const auto cfg = MakeConfig();
  auto offer_stable = MakeSnapshot(1, "192.168.1.10", 58670, "f1", "198.51.100.10",
                                   {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto answer_stable = MakeSnapshot(2, "10.0.0.20", 52697, "f2", "203.0.113.20",
                                    {{"192.0.2.1", 52697}, {"192.0.2.2", 52697}}, now);
  auto offer_dep = MakeSnapshot(5, "192.168.1.10", 64245, "f5", "198.51.100.10",
                                {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);
  auto answer_dep = MakeSnapshot(3, "10.0.0.20", 64245, "f3", "203.0.113.20",
                                 {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);
  auto answer_single = MakeSnapshot(4, "10.0.0.20", 52697, "f4", "203.0.113.20",
                                    {{"192.0.2.1", 52697}}, now);

  const auto stable_a = PunchHello(offer_stable, cfg, 1, now, 25000, true);
  const auto stable_b = PunchHello(answer_stable, cfg, 1, now, 25000, true);
  const auto dep_a = PunchHello(offer_dep, cfg, 1, now, 25000, true);
  const auto dep_b = PunchHello(answer_dep, cfg, 1, now, 25000, true);
  assert(stable_a && stable_b && dep_a && dep_b);
  assert((*stable_a)["mode"] == "pool-wide-retry");
  assert(!MakePunchPlan(*stable_a, *stable_b));

  const auto plan_ss = MakePunchPlan(*stable_a, *stable_b, true);
  assert(plan_ss && (*plan_ss)["max_attempts"] == 1);
  assert((*plan_ss)["anchor"] == "offer");
  assert((*plan_ss)["anchor_endpoint"]["ip"] == "198.51.100.10");
  assert((*plan_ss)["anchor_endpoint"]["port"] == 58670);
  assert((*plan_ss)["peer_ip"] == "203.0.113.20");

  const auto plan_sd = MakePunchPlan(*stable_a, *dep_b, true);
  const auto plan_ds = MakePunchPlan(*dep_a, *stable_b, true);
  assert(plan_sd && (*plan_sd)["anchor"] == "offer");
  assert(plan_ds && (*plan_ds)["anchor"] == "answer");
  assert(plan_sd == MakePunchPlan(*stable_a, *dep_b));
  assert(plan_ds == MakePunchPlan(*dep_a, *stable_b));
  assert(!MakePunchPlan(*dep_a, *dep_b, true));
  assert(!PunchHello(answer_single, cfg, 1, now, 25000, true));
}

void TestNegotiationHandshakeStableStable() {
  const int64_t now = 10000;
  const int64_t deadline = now + 25000;
  const auto cfg = MakeConfig();
  auto offer_snap = MakeSnapshot(1, "192.168.1.10", 58670, "f1", "198.51.100.10",
                                 {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto answer_snap = MakeSnapshot(2, "10.0.0.20", 52697, "f2", "203.0.113.20",
                                  {{"192.0.2.1", 52697}, {"192.0.2.2", 52697}}, now);

  auto offer_hello = PunchHello(offer_snap, cfg, 1, now, 25000, true);
  auto answer_hello = PunchHello(answer_snap, cfg, 1, now, 25000, true);
  assert(offer_hello && answer_hello);

  Keys keys{};
  for (size_t i = 0; i < 32; ++i) {
    keys.offer_control[i] = static_cast<uint8_t>(i + 1);
    keys.answer_control[i] = static_cast<uint8_t>(i + 33);
    keys.offer_probe[i] = static_cast<uint8_t>(i + 65);
    keys.answer_probe[i] = static_cast<uint8_t>(i + 97);
  }
  const Id gen = GenerationId(GenerationContext("ufragA", "ufragB"));

  std::queue<Bytes> to_answer, to_offer;
  bool offer_started = false, answer_started = false;
  std::string offer_anchor, answer_anchor;

  PunchNegotiation::Hooks offer_hooks;
  offer_hooks.send = [&](const Bytes& b) { to_answer.push(b); };
  offer_hooks.plan = [](const Json& l, const Json& r) { return MakePunchPlan(l, r, true); };
  offer_hooks.prepare = [&](const Json& p) {
    offer_anchor = p["anchor"].get<std::string>();
    return true;
  };
  offer_hooks.start = [&](const Id&, const Json&, int64_t) { offer_started = true; };
  offer_hooks.random_round = [](Id& r) {
    r.fill(0x42);
    return true;
  };

  PunchNegotiation::Hooks answer_hooks;
  answer_hooks.send = [&](const Bytes& b) { to_offer.push(b); };
  answer_hooks.plan = [](const Json& l, const Json& r) { return MakePunchPlan(r, l, true); };
  answer_hooks.prepare = [&](const Json& p) {
    answer_anchor = p["anchor"].get<std::string>();
    return true;
  };
  answer_hooks.start = [&](const Id&, const Json&, int64_t) { answer_started = true; };
  answer_hooks.random_round = [](Id& r) {
    r.fill(0x24);
    return true;
  };

  PunchNegotiation offer_neg(true, gen, keys, std::move(offer_hooks));
  PunchNegotiation answer_neg(false, gen, keys, std::move(answer_hooks));
  assert(offer_neg.Begin(*offer_hello, now, deadline));
  assert(answer_neg.Begin(*answer_hello, now, deadline));

  for (int64_t t = now; t < deadline && !(offer_started && answer_started); t += 10) {
    offer_neg.Tick(t);
    answer_neg.Tick(t);
    while (!to_answer.empty()) {
      auto pkt = std::move(to_answer.front());
      to_answer.pop();
      answer_neg.Receive(pkt.data(), pkt.size(), t);
    }
    while (!to_offer.empty()) {
      auto pkt = std::move(to_offer.front());
      to_offer.pop();
      offer_neg.Receive(pkt.data(), pkt.size(), t);
    }
  }

  assert(offer_started && answer_started);
  assert(offer_anchor == "offer" && answer_anchor == "offer");
}

void TestMultiNicPromotionAndRebindSnapshotRefresh() {
  const int64_t now = 20000;
  PunchConfig cfg;
  cfg.mode = PunchMode::EnhancedV2;

  // D3: Full-Tunnel VPN promotion — reachable VPN tunnel (nic_cost=0) must
  // outrank penalized dead physical NIC (nic_cost=250).
  auto dead_phys = MakeSnapshot(10, "10.1.0.2", 51000, "f-eth", "198.51.100.1",
                                {{"192.0.2.1", 51000}, {"192.0.2.2", 51000}},
                                now);
  dead_phys.nic_kind = NicKind::Wired;
  dead_phys.nic_cost = 250;

  auto live_vpn = MakeSnapshot(11, "10.200.0.2", 52000, "f-tun", "203.0.113.55",
                               {{"192.0.2.1", 52000}, {"192.0.2.2", 52000}},
                               now);
  live_vpn.nic_kind = NicKind::VpnOverlay;
  live_vpn.nic_cost = 0;

  auto peer_cone = MakeSnapshot(12, "10.9.0.2", 53000, "f-peer", "203.0.113.99",
                                {{"192.0.2.1", 53000}, {"192.0.2.2", 53000}},
                                now);

  const auto offer_groups = CollectPunchCandidateGroups(
      {dead_phys, live_vpn}, "", 1, now, 60000, false, 4);
  const auto answer_groups =
      CollectPunchCandidateGroups({peer_cone}, "", 1, now, 60000, false, 4);
  const auto ranked = RankPunchPairs(offer_groups, answer_groups, false);
  assert(!ranked.empty());
  assert(ranked.front().offer.local_ip == "10.200.0.2");
  assert(ranked.front().offer.mapped_ip == "203.0.113.55");

  // D6: Secondary parallel UPnP snapshot (nic_cost + 80) must NOT outrank
  // live STUN snapshot on the same interface.
  auto live_stun = MakeSnapshot(20, "192.168.1.10", 54000, "f-wifi",
                                "203.0.113.70",
                                {{"192.0.2.1", 54000}, {"192.0.2.2", 54000}},
                                now);
  live_stun.nic_kind = NicKind::Wifi;
  live_stun.nic_cost = NicKindCost(NicKind::Wifi);

  auto upnp_secondary = MakeSnapshot(
      21, "192.168.1.10", 54000, "f-wifi", "203.0.113.70",
      {{"192.0.2.251", 54999}, {"192.0.2.252", 54999}}, now);
  upnp_secondary.nic_kind = NicKind::Wifi;
  upnp_secondary.nic_cost = NicKindCost(NicKind::Wifi) + 80;

  const auto upnp_groups = CollectPunchCandidateGroups(
      {upnp_secondary, live_stun}, "192.168.1.10", 1, now, 60000, false, 4);
  const auto ranked_upnp = RankPunchPairs(upnp_groups, answer_groups, false);
  assert(!ranked_upnp.empty());
  assert(ranked_upnp.front().offer.mapped_port == 54000);

  // B2/E4: Mid-session CGNAT port rebinding refreshes generation & mapped port
  // and advertises the brand-new external port in PunchHelloV2.
  auto rebound = MakeSnapshot(30, "10.2.0.5", 48000, "f-5g", "203.0.113.88",
                              {{"192.0.2.1", 58123}, {"192.0.2.2", 58123}},
                              now + 5000);
  rebound.generation = 2;
  for (auto& s : rebound.samples) s.generation = 2;
  const auto hello =
      PunchHelloV2({rebound}, cfg, 2, now + 5000, 30000, "10.2.0.5");
  assert(hello.has_value());
  const auto parsed = ParseHelloCandidateGroups(*hello);
  assert(parsed.size() == 1);
  assert(parsed[0].mapped_ip == "203.0.113.88");
  assert(parsed[0].mapped_port == 58123);
}

void TestNegotiationFastRetransmitAndNegotiationTimeout() {
  const int64_t now = 50000;
  const int64_t deadline = now + 25000;
  const auto cfg = MakeConfig();
  auto offer_snap = MakeSnapshot(1, "192.168.1.10", 58670, "f1", "198.51.100.10",
                                 {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto answer_snap = MakeSnapshot(2, "10.0.0.20", 64245, "f2", "203.0.113.20",
                                  {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);

  auto offer_hello = PunchHello(offer_snap, cfg, 1, now, 25000, true);
  auto answer_hello = PunchHello(answer_snap, cfg, 1, now, 25000, true);
  assert(offer_hello && answer_hello);

  Keys keys{};
  for (size_t i = 0; i < 32; ++i) {
    keys.offer_control[i] = static_cast<uint8_t>(i + 11);
    keys.answer_control[i] = static_cast<uint8_t>(i + 43);
    keys.offer_probe[i] = static_cast<uint8_t>(i + 75);
    keys.answer_probe[i] = static_cast<uint8_t>(i + 107);
  }
  const Id gen = GenerationId(GenerationContext("ufragNegA", "ufragNegB"));

  std::vector<std::pair<int64_t, Bytes>> offer_tx;
  std::vector<Bytes> answer_tx;
  std::string offer_stop_reason;
  int64_t offer_stop_time = 0;

  PunchNegotiation::Hooks offer_hooks;
  int64_t cur_t = now;
  offer_hooks.send = [&](const Bytes& b) { offer_tx.emplace_back(cur_t, b); };
  offer_hooks.plan = [](const Json& l, const Json& r) {
    return MakePunchPlan(l, r, true);
  };
  offer_hooks.prepare = [](const Json&) { return true; };
  offer_hooks.stop = [&](const std::string& r) {
    offer_stop_reason = r;
    offer_stop_time = cur_t;
  };
  offer_hooks.random_round = [](Id& r) {
    r.fill(0x5A);
    return true;
  };

  PunchNegotiation::Hooks answer_hooks;
  answer_hooks.send = [&](const Bytes& b) { answer_tx.push_back(b); };
  answer_hooks.plan = [](const Json& l, const Json& r) {
    return MakePunchPlan(r, l, true);
  };
  answer_hooks.prepare = [](const Json&) { return true; };
  answer_hooks.random_round = [](Id& r) {
    r.fill(0xA5);
    return true;
  };

  PunchNegotiation offer_neg(true, gen, keys, std::move(offer_hooks));
  PunchNegotiation answer_neg(false, gen, keys, std::move(answer_hooks));
  assert(offer_neg.Begin(*offer_hello, now, deadline));
  assert(answer_neg.Begin(*answer_hello, now, deadline));

  // Deliver answer's initial HELLO so offer advances to PREPARE; then drop all
  // subsequent packets from answer to simulate congested TURN dropping READY.
  assert(!answer_tx.empty());
  offer_neg.Receive(answer_tx.front().data(), answer_tx.front().size(), now);
  const size_t prepare_start_idx = offer_tx.size();
  size_t prepare_frames_within_1s = 0;

  for (int64_t t = now; t <= now + 7000 && offer_stop_reason.empty(); t += 10) {
    cur_t = t;
    offer_neg.Tick(t);
  }

  // Verify accelerated early retransmits happened within first 1s and stop
  // fired as "negotiation-timeout" (~5.8s, well before 8.5s legacy timeout).
  Bytes wire_cancel;
  for (size_t i = prepare_start_idx; i < offer_tx.size(); ++i) {
    const auto dec = Decode(offer_tx[i].second.data(), offer_tx[i].second.size(),
                            keys.offer_control, Domain::Control, gen);
    assert(dec.has_value());
    if (dec->kind == Kind::Prepare && offer_tx[i].first - now <= 1000) {
      ++prepare_frames_within_1s;
    }
    if (dec->kind == Kind::Cancel) {
      wire_cancel = offer_tx[i].second;
    }
  }
  assert(prepare_frames_within_1s >= 3);
  assert(offer_stop_reason == "negotiation-timeout");
  assert(offer_stop_time - now >= 5000 && offer_stop_time - now <= 6200);
  assert(!offer_neg.entered_probing());
  // Wire Cancel payload must remain strictly legacy-compatible ("timeout").
  assert(!wire_cancel.empty());
  const auto cancel_dec = Decode(wire_cancel.data(), wire_cancel.size(),
                                 keys.offer_control, Domain::Control, gen);
  assert(cancel_dec.has_value() && cancel_dec->kind == Kind::Cancel);
  const auto cancel_json = ParseControl(Kind::Cancel, cancel_dec->payload);
  assert(cancel_json.has_value() && (*cancel_json)["reason"] == "timeout");
}

void TestHelloNegotiationTimeoutBreaksSilentDeadlock() {
  const int64_t now = 90000;
  const auto cfg = MakeConfig();
  auto offer_snap = MakeSnapshot(1, "192.168.1.10", 58670, "f1", "198.51.100.10",
                                 {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto answer_snap = MakeSnapshot(2, "10.0.0.20", 64245, "f2", "203.0.113.20",
                                  {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);
  auto offer_hello = PunchHello(offer_snap, cfg, 1, now, 25000, true);
  auto answer_hello = PunchHello(answer_snap, cfg, 1, now, 25000, true);
  assert(offer_hello && answer_hello);

  Keys keys{};
  for (size_t i = 0; i < 32; ++i) {
    keys.offer_control[i] = static_cast<uint8_t>(i + 21);
    keys.answer_control[i] = static_cast<uint8_t>(i + 53);
    keys.offer_probe[i] = static_cast<uint8_t>(i + 85);
    keys.answer_probe[i] = static_cast<uint8_t>(i + 117);
  }
  const Id gen = GenerationId(GenerationContext("ufragHelloA", "ufragHelloB"));

  // A. Offer receiving zero packets under congested TURN must emit bounded slow
  //    HELLO keepalives past 4.2s and stop with "negotiation-timeout" at ~10s
  //    instead of deadlocking silently until the 25s/180s deadline.
  {
    std::vector<int64_t> tx_times;
    std::string stop_reason;
    int64_t stop_time = 0;
    int64_t cur_t = now;

    PunchNegotiation::Hooks hooks;
    hooks.send = [&](const Bytes&) { tx_times.push_back(cur_t); };
    hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlan(l, r, true);
    };
    hooks.prepare = [](const Json&) { return true; };
    hooks.stop = [&](const std::string& r) {
      stop_reason = r;
      stop_time = cur_t;
    };
    hooks.random_round = [](Id& r) {
      r.fill(0x77);
      return true;
    };

    PunchNegotiation offer_neg(true, gen, keys, std::move(hooks));
    assert(offer_neg.Begin(*offer_hello, now, now + 25000));
    for (int64_t t = now; t <= now + 15000 && stop_reason.empty(); t += 10) {
      cur_t = t;
      offer_neg.Tick(t);
    }
    assert(stop_reason == "negotiation-timeout");
    assert(stop_time - now >= 9800 && stop_time - now <= 10500);
    // Slow keepalive HELLOs must continue beyond the initial 4.2s fast ladder.
    assert(!tx_times.empty() && tx_times.back() - now >= 6000);
  }

  // B. Late peer joining at T+5.5s (after initial fast HELLO ladder finished)
  //    must still converge via the slow HELLO keepalives.
  {
    std::queue<Bytes> to_answer, to_offer;
    bool offer_started = false, answer_started = false;
    bool answer_begun = false;

    PunchNegotiation::Hooks o_hooks;
    o_hooks.send = [&](const Bytes& b) {
      if (answer_begun) to_answer.push(b);
    };
    o_hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlan(l, r, true);
    };
    o_hooks.prepare = [](const Json&) { return true; };
    o_hooks.start = [&](const Id&, const Json&, int64_t) {
      offer_started = true;
    };
    o_hooks.random_round = [](Id& r) {
      r.fill(0x66);
      return true;
    };

    PunchNegotiation::Hooks a_hooks;
    a_hooks.send = [&](const Bytes& b) { to_offer.push(b); };
    a_hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlan(r, l, true);
    };
    a_hooks.prepare = [](const Json&) { return true; };
    a_hooks.start = [&](const Id&, const Json&, int64_t) {
      answer_started = true;
    };
    a_hooks.random_round = [](Id& r) {
      r.fill(0x99);
      return true;
    };

    PunchNegotiation offer_neg(true, gen, keys, std::move(o_hooks));
    PunchNegotiation answer_neg(false, gen, keys, std::move(a_hooks));
    assert(offer_neg.Begin(*offer_hello, now, now + 25000));
    for (int64_t t = now; t <= now + 10000 && !(offer_started && answer_started);
         t += 10) {
      if (!answer_begun && t >= now + 5500) {
        answer_begun = true;
        assert(answer_neg.Begin(*answer_hello, t, t + 25000));
      }
      offer_neg.Tick(t);
      if (answer_begun) answer_neg.Tick(t);
      while (!to_answer.empty()) {
        auto p = std::move(to_answer.front());
        to_answer.pop();
        answer_neg.Receive(p.data(), p.size(), t);
      }
      while (!to_offer.empty()) {
        auto p = std::move(to_offer.front());
        to_offer.pop();
        offer_neg.Receive(p.data(), p.size(), t);
      }
    }
    assert(offer_started && answer_started);
  }

  // C. Answer receives Offer's HELLO, then congested TURN drops Offer's
  //    PREPARE -> Answer must exit with "negotiation-timeout" (~10s), not hang.
  {
    std::vector<Bytes> offer_tx;
    std::string ans_stop_reason;
    int64_t ans_stop_time = 0;
    int64_t cur_t = now;

    PunchNegotiation::Hooks o_hooks;
    o_hooks.send = [&](const Bytes& b) { offer_tx.push_back(b); };
    o_hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlan(l, r, true);
    };
    o_hooks.prepare = [](const Json&) { return true; };
    o_hooks.random_round = [](Id& r) {
      r.fill(0x33);
      return true;
    };

    PunchNegotiation::Hooks a_hooks;
    a_hooks.send = [](const Bytes&) {};
    a_hooks.plan = [](const Json& l, const Json& r) {
      return MakePunchPlan(r, l, true);
    };
    a_hooks.prepare = [](const Json&) { return true; };
    a_hooks.stop = [&](const std::string& r) {
      ans_stop_reason = r;
      ans_stop_time = cur_t;
    };
    a_hooks.random_round = [](Id& r) {
      r.fill(0x44);
      return true;
    };

    PunchNegotiation offer_neg(true, gen, keys, std::move(o_hooks));
    PunchNegotiation answer_neg(false, gen, keys, std::move(a_hooks));
    assert(offer_neg.Begin(*offer_hello, now, now + 25000));
    assert(answer_neg.Begin(*answer_hello, now, now + 25000));
    assert(!offer_tx.empty());
    answer_neg.Receive(offer_tx.front().data(), offer_tx.front().size(),
                       now + 1000);
    for (int64_t t = now; t <= now + 15000 && ans_stop_reason.empty();
         t += 10) {
      cur_t = t;
      answer_neg.Tick(t);
    }
    assert(ans_stop_reason == "negotiation-timeout");
    assert(ans_stop_time - now >= 9800 && ans_stop_time - now <= 10500);
  }
}

}  // namespace

int main() {
  TestSdpCapabilities();
  TestClassificationAndSelection();
  TestPlanMatrix();
  TestNegotiationHandshakeStableStable();
  TestMultiNicPromotionAndRebindSnapshotRefresh();
  TestNegotiationFastRetransmitAndNegotiationTimeout();
  TestHelloNegotiationTimeoutBreaksSilentDeadlock();
  std::cout << "udp_punch_fallback_test: ALL PASSED\n";
  return 0;
}
