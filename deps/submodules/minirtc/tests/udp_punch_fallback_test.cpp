#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "ice_agent.h"
#include "ice_utils.h"
#include "network_change_monitor.h"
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

namespace minirtc {

// White-box test harness driving real IceAgent::HandlePunchPacket(),
// PunchTickStatic(), PunchNegotiation, real DTLS-exported keys, and libnice.
struct IceAgentTestPeer {
  struct DtlsPair {
    SSL_CTX* client_ctx = nullptr;
    SSL_CTX* server_ctx = nullptr;
    SSL* client_ssl = nullptr;
    SSL* server_ssl = nullptr;

    DtlsPair() = default;
    DtlsPair(const DtlsPair&) = delete;
    DtlsPair& operator=(const DtlsPair&) = delete;
    DtlsPair(DtlsPair&& other) noexcept
        : client_ctx(other.client_ctx),
          server_ctx(other.server_ctx),
          client_ssl(other.client_ssl),
          server_ssl(other.server_ssl) {
      other.client_ctx = nullptr;
      other.server_ctx = nullptr;
      other.client_ssl = nullptr;
      other.server_ssl = nullptr;
    }
    DtlsPair& operator=(DtlsPair&& other) noexcept {
      if (this != &other) {
        Reset();
        client_ctx = other.client_ctx;
        server_ctx = other.server_ctx;
        client_ssl = other.client_ssl;
        server_ssl = other.server_ssl;
        other.client_ctx = nullptr;
        other.server_ctx = nullptr;
        other.client_ssl = nullptr;
        other.server_ssl = nullptr;
      }
      return *this;
    }

    void Reset() {
      if (client_ssl) SSL_free(client_ssl);
      if (server_ssl) SSL_free(server_ssl);
      if (client_ctx) SSL_CTX_free(client_ctx);
      if (server_ctx) SSL_CTX_free(server_ctx);
      client_ssl = nullptr;
      server_ssl = nullptr;
      client_ctx = nullptr;
      server_ctx = nullptr;
    }

    ~DtlsPair() { Reset(); }
  };

  static void MakeSelfSignedCert(EVP_PKEY*& out_pkey, X509*& out_cert) {
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    assert(pctx != nullptr);
    assert(EVP_PKEY_keygen_init(pctx) == 1);
    assert(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx, NID_X9_62_prime256v1) ==
           1);
    out_pkey = nullptr;
    assert(EVP_PKEY_keygen(pctx, &out_pkey) == 1);
    EVP_PKEY_CTX_free(pctx);

    out_cert = X509_new();
    assert(out_cert != nullptr);
    assert(X509_set_version(out_cert, 2) == 1);
    ASN1_INTEGER_set(X509_get_serialNumber(out_cert), 1);
    X509_gmtime_adj(X509_get_notBefore(out_cert), -60);
    X509_gmtime_adj(X509_get_notAfter(out_cert), 3600);
    assert(X509_set_pubkey(out_cert, out_pkey) == 1);
    X509_NAME* name = X509_get_subject_name(out_cert);
    X509_NAME_add_entry_by_txt(
        name, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>("minirtc-test"), -1, -1, 0);
    X509_set_issuer_name(out_cert, name);
    assert(X509_sign(out_cert, out_pkey, EVP_sha256()) > 0);
  }

  static void PumpDtls(SSL* src, BIO* src_net, SSL* dst, BIO* dst_net) {
    uint8_t buf[4096];
    int n = 0;
    while ((n = BIO_read(src_net, buf, sizeof(buf))) > 0) {
      assert(BIO_write(dst_net, buf, n) == n);
    }
    (void)src;
    (void)dst;
  }

  static DtlsPair PerformInMemoryDtlsHandshake() {
    DtlsPair pair;
    pair.client_ctx = SSL_CTX_new(DTLS_client_method());
    pair.server_ctx = SSL_CTX_new(DTLS_server_method());
    assert(pair.client_ctx && pair.server_ctx);
    EVP_PKEY* pkey = nullptr;
    X509* cert = nullptr;
    MakeSelfSignedCert(pkey, cert);
    assert(SSL_CTX_use_certificate(pair.server_ctx, cert) == 1);
    assert(SSL_CTX_use_PrivateKey(pair.server_ctx, pkey) == 1);
    assert(SSL_CTX_use_certificate(pair.client_ctx, cert) == 1);
    assert(SSL_CTX_use_PrivateKey(pair.client_ctx, pkey) == 1);
    X509_free(cert);
    EVP_PKEY_free(pkey);

    pair.client_ssl = SSL_new(pair.client_ctx);
    pair.server_ssl = SSL_new(pair.server_ctx);
    assert(pair.client_ssl && pair.server_ssl);

    BIO* c_int = nullptr;
    BIO* c_net = nullptr;
    BIO* s_int = nullptr;
    BIO* s_net = nullptr;
    assert(BIO_new_bio_pair(&c_int, 0, &c_net, 0) == 1);
    assert(BIO_new_bio_pair(&s_int, 0, &s_net, 0) == 1);
    SSL_set_bio(pair.client_ssl, c_int, c_int);
    SSL_set_bio(pair.server_ssl, s_int, s_int);
    SSL_set_connect_state(pair.client_ssl);
    SSL_set_accept_state(pair.server_ssl);

    for (int step = 0; step < 64 && (!SSL_is_init_finished(pair.client_ssl) ||
                                     !SSL_is_init_finished(pair.server_ssl));
         ++step) {
      if (!SSL_is_init_finished(pair.client_ssl)) {
        SSL_do_handshake(pair.client_ssl);
      }
      PumpDtls(pair.client_ssl, c_net, pair.server_ssl, s_net);
      if (!SSL_is_init_finished(pair.server_ssl)) {
        SSL_do_handshake(pair.server_ssl);
      }
      PumpDtls(pair.server_ssl, s_net, pair.client_ssl, c_net);
    }
    assert(SSL_is_init_finished(pair.client_ssl));
    assert(SSL_is_init_finished(pair.server_ssl));
    BIO_free(c_net);
    BIO_free(s_net);
    return pair;
  }

  struct Harness {
    std::unique_ptr<IceAgent> receiver;
    DtlsPair dtls;
    GMainContext* ctx = nullptr;
    NiceAgent* nice = nullptr;
    guint stream_id = 0;
    std::string local_ufrag;
    std::string local_pwd;
    std::string remote_ufrag = "remUfrag01";
    std::string remote_pwd = "remPassword0123456789abcd";
    punch::Keys inband_keys{};
    punch::Id inband_gen{};
    punch::Keys standalone_keys{};
    punch::Id standalone_gen{};

    Harness() {
      IceServerConfiguration cfg;
      receiver = std::make_unique<IceAgent>(
          /*offer_peer=*/false, /*use_trickle_ice=*/true,
          /*use_reliable_ice=*/false, MiniRtcTurnAutoUdpTcp,
          /*enable_srtp=*/true, cfg);

      ctx = g_main_context_new();
      assert(ctx != nullptr);
      assert(g_main_context_acquire(ctx) == TRUE);
      nice = nice_agent_new(ctx, NICE_COMPATIBILITY_RFC5245);
      assert(nice != nullptr);
      g_object_set(nice, "upnp", FALSE, "controlling-mode", FALSE, nullptr);

      NiceAddress loopback{};
      nice_address_init(&loopback);
      assert(nice_address_set_from_string(&loopback, "127.0.0.1") == TRUE);
      nice_agent_add_local_address(nice, &loopback);

      stream_id = nice_agent_add_stream(nice, 1);
      assert(stream_id != 0);
      assert(nice_agent_gather_candidates(nice, stream_id) == TRUE);

      gchar* lu = nullptr;
      gchar* lp = nullptr;
      assert(nice_agent_get_local_credentials(nice, stream_id, &lu, &lp) ==
             TRUE);
      local_ufrag = lu;
      local_pwd = lp;
      g_free(lu);
      g_free(lp);

      assert(nice_agent_set_remote_credentials(nice, stream_id,
                                               remote_ufrag.c_str(),
                                               remote_pwd.c_str()) == TRUE);

      GSList* locals = nice_agent_get_local_candidates(nice, stream_id, 1);
      assert(locals != nullptr);
      const auto* local_cand = static_cast<NiceCandidate*>(locals->data);
      const std::string local_foundation = local_cand->foundation;
      const uint16_t local_port = nice_address_get_port(&local_cand->addr);
      g_slist_free_full(locals,
                        reinterpret_cast<GDestroyNotify>(nice_candidate_free));

      NiceCandidate* remote_relay =
          nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
      remote_relay->component_id = 1;
      remote_relay->stream_id = stream_id;
      remote_relay->transport = NICE_CANDIDATE_TRANSPORT_UDP;
      remote_relay->priority = 16777215;
      std::snprintf(remote_relay->foundation, sizeof(remote_relay->foundation),
                    "rrelay1");
      nice_address_init(&remote_relay->addr);
      assert(nice_address_set_from_string(&remote_relay->addr,
                                          "198.51.100.10") == TRUE);
      nice_address_set_port(&remote_relay->addr, 3478);
      GSList* rlist = g_slist_append(nullptr, remote_relay);
      assert(nice_agent_set_remote_candidates(nice, stream_id, 1, rlist) == 1);
      g_slist_free_full(rlist,
                        reinterpret_cast<GDestroyNotify>(nice_candidate_free));

      assert(nice_agent_set_selected_pair(nice, stream_id, 1,
                                          local_foundation.c_str(),
                                          "rrelay1") == TRUE);
      NiceCandidate* sel_l = nullptr;
      NiceCandidate* sel_r = nullptr;
      assert(nice_agent_get_selected_pair(nice, stream_id, 1, &sel_l, &sel_r) ==
                 TRUE &&
             sel_l && sel_r && sel_r->type == NICE_CANDIDATE_TYPE_RELAYED);

      dtls = PerformInMemoryDtlsHandshake();

      receiver->gcontext_.store(ctx);
      receiver->agent_.store(nice);
      receiver->stream_id_ = stream_id;
      receiver->n_components_ = 1;
      receiver->nice_inited_.store(true);
      receiver->ssl_ = dtls.server_ssl;
      dtls.server_ssl = nullptr;
      receiver->ssl_ctx_ = dtls.server_ctx;
      dtls.server_ctx = nullptr;
      receiver->dtls_peer_verified_.store(true);
      receiver->dtls_handshake_done_.store(true);
      receiver->punch_remote_ufrag_ = remote_ufrag;
      receiver->punch_remote_pwd_ = remote_pwd;
      receiver->punch_remote_supported_.store(true);
      receiver->punch_retry_supported_.store(true);
      receiver->punch_stable_pair_supported_.store(true);
      receiver->punch_v2_supported_.store(true);
      receiver->punch_standalone_supported_.store(true);
      receiver->has_udp_relay_.store(true);
      receiver->punch_relay_ready_ms_.store(1000);
      receiver->punch_attempted_ = true;
      receiver->punch_mapping_updated_ = true;

      const int64_t snap_now = g_get_monotonic_time() / 1000;
      PunchMappingSnapshot snap;
      snap.socket = 1;
      snap.generation = 1;
      snap.local_ip = "127.0.0.1";
      snap.local_port = local_port;
      snap.foundation = local_foundation;
      snap.component = 1;
      snap.samples.push_back(
          {1, 1, "192.0.2.1", "203.0.113.50", 3478, 52000, snap_now, 1});
      snap.samples.push_back(
          {1, 1, "192.0.2.2", "203.0.113.50", 3478, 52000, snap_now, 2});
      receiver->punch_snapshots_["127.0.0.1:" + std::to_string(local_port)] =
          snap;

      assert(receiver->ExportPunchKeys(inband_keys, inband_gen));
      assert(receiver->ExportStandalonePunchKeys(standalone_keys,
                                                 standalone_gen));
    }

    ~Harness() {
      if (receiver) {
        receiver->StopPunch();
        receiver->CleanupDtls();
        receiver->destroyed_.store(true);
        receiver->agent_.store(nullptr);
        receiver->gcontext_.store(nullptr);
        receiver.reset();
      }
      if (nice) {
        g_object_unref(nice);
        nice = nullptr;
      }
      if (ctx) {
        g_main_context_release(ctx);
        g_main_context_unref(ctx);
        ctx = nullptr;
      }
    }

    // Generate a real wire Hello packet through PunchNegotiation with the
    // exact requested starting sequence number and remaining_ms.
    static punch::Bytes BuildPeerHello(const punch::Keys& keys,
                                       const punch::Id& gen,
                                       uint32_t initial_seq,
                                       int64_t remaining_ms) {
      PunchConfig cfg;
      cfg.mode = PunchMode::EnhancedV2;
      const int64_t now = 100000;
      PunchMappingSnapshot peer_snap;
      peer_snap.socket = 7;
      peer_snap.generation = 1;
      peer_snap.local_ip = "192.168.1.34";
      peer_snap.local_port = 41588;
      peer_snap.foundation = "fpeer";
      peer_snap.component = 1;
      peer_snap.samples.push_back(
          {7, 1, "192.0.2.1", "120.4.29.1", 3478, 41588, now - 100, 1});
      peer_snap.samples.push_back(
          {7, 1, "192.0.2.2", "120.4.29.1", 3478, 41588, now - 100, 2});

      const auto hello_json = PunchHelloV2({peer_snap}, cfg, 1, now,
                                           remaining_ms, peer_snap.local_ip);
      assert(hello_json.has_value());

      punch::Bytes emitted;
      PunchNegotiation::Hooks hooks;
      hooks.send = [&](const punch::Bytes& pkt) {
        if (emitted.empty()) emitted = pkt;
      };
      hooks.plan = [](const punch::Json& l, const punch::Json& r) {
        return MakePunchPlanV2(l, r, 0, 0);
      };
      hooks.prepare = [](const punch::Json&) { return true; };
      hooks.random_round = [](punch::Id& r) {
        r.fill(0x11);
        return true;
      };
      PunchNegotiation offer_neg(/*offer=*/true, gen, keys, std::move(hooks),
                                 initial_seq);
      assert(offer_neg.Begin(*hello_json, now, now + remaining_ms));
      assert(!emitted.empty());
      const auto dec = punch::Decode(emitted.data(), emitted.size(),
                                     keys.offer_control, punch::Domain::Control,
                                     gen);
      assert(dec.has_value() && dec->kind == punch::Kind::Hello &&
             dec->sequence == initial_seq);
      return emitted;
    }

    void EndActiveRound(int64_t stop_ms) {
      receiver->StopPunch();
      receiver->last_punch_stop_ms_ = stop_ms;
      receiver->punch_attempted_ = true;
    }
  };

  static void RunMultiRoundAndReplayRegression() {
    // 1. 5 consecutive re-punch rounds in one session through real
    //    IceAgent::HandlePunchPacket() + PunchNegotiation:
    //    - in-band rounds 1..3 with IDENTICAL remaining_ms=179990
    //    - standalone rounds 4..5 with IDENTICAL remaining_ms=180000
    //    Interleaved with old-round replay (seq=1 after seq=1001) and forged
    //    HMAC Hellos -> 5/5 legitimate rounds accepted, 100% attacks rejected.
    {
      Harness h;
      int64_t t = g_get_monotonic_time() / 1000 + 10000;
      uint64_t expected_epoch = h.receiver->punch_epoch_;
      assert(expected_epoch == 1);

      const auto h1_inband =
          Harness::BuildPeerHello(h.inband_keys, h.inband_gen, 1, 179990);
      const auto h2_inband =
          Harness::BuildPeerHello(h.inband_keys, h.inband_gen, 1001, 179990);
      const auto h3_inband =
          Harness::BuildPeerHello(h.inband_keys, h.inband_gen, 2001, 179990);
      const auto h4_standalone = Harness::BuildPeerHello(
          h.standalone_keys, h.standalone_gen, 3001, 180000);
      const auto h5_standalone = Harness::BuildPeerHello(
          h.standalone_keys, h.standalone_gen, 4001, 180000);

      // Round 1 (in-band, seq=1, remaining_ms=179990)
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->HandlePunchPacket(h1_inband.data(), h1_inband.size(),
                                    /*standalone_transport=*/false, t);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->inband_hello_replay_.highest_seq == 1);
      assert(h.receiver->punch_source_ != nullptr);
      h.EndActiveRound(t);

      // Round 2 (in-band, seq=1001, IDENTICAL remaining_ms=179990)
      t += 3000;
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->HandlePunchPacket(h2_inband.data(), h2_inband.size(),
                                    /*standalone_transport=*/false, t);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->inband_hello_replay_.highest_seq == 1001);
      assert(h.receiver->punch_source_ != nullptr);
      h.EndActiveRound(t);

      // Interleaved attack A: replay of superseded legitimate Round 1 Hello
      // (seq=1 < highest_seq=1001), even AFTER 20s (> 15s TTL), MUST be
      // permanently rejected without touching relay_fallback_mode_ or epoch!
      t += 20000;
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->HandlePunchPacket(h1_inband.data(), h1_inband.size(),
                                    /*standalone_transport=*/false, t);
      assert(h.receiver->punch_epoch_ == expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->punch_source_ == nullptr);

      // Interleaved attack B: forged HMAC on Round 3 Hello (seq=2001) and
      // forged HMAC with high seq=999999 MUST be rejected without mutating
      // relay_fallback_mode_, punch_epoch_, or highest_seq.
      punch::Bytes forged_h3 = h3_inband;
      forged_h3.back() ^= 0x55;
      t += 3000;
      h.receiver->HandlePunchPacket(forged_h3.data(), forged_h3.size(),
                                    /*standalone_transport=*/false, t);
      assert(h.receiver->punch_epoch_ == expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->inband_hello_replay_.highest_seq == 1001);
      assert(h.receiver->punch_source_ == nullptr);

      punch::Bytes forged_high =
          Harness::BuildPeerHello(h.inband_keys, h.inband_gen, 999999, 179990);
      forged_high[forged_high.size() - 2] ^= 0xFF;
      h.receiver->HandlePunchPacket(forged_high.data(), forged_high.size(),
                                    /*standalone_transport=*/false, t);
      assert(h.receiver->punch_epoch_ == expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->inband_hello_replay_.highest_seq == 1001);
      assert(h.receiver->punch_source_ == nullptr);

      // Round 3 (in-band, seq=2001, IDENTICAL remaining_ms=179990)
      t += 3000;
      h.receiver->HandlePunchPacket(h3_inband.data(), h3_inband.size(),
                                    /*standalone_transport=*/false, t);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->inband_hello_replay_.highest_seq == 2001);
      assert(h.receiver->punch_source_ != nullptr);
      h.EndActiveRound(t);

      // Round 4 (standalone, seq=3001, remaining_ms=180000)
      t += 3000;
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->HandlePunchPacket(h4_standalone.data(), h4_standalone.size(),
                                    /*standalone_transport=*/true, t);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 3001);
      assert(h.receiver->punch_source_ != nullptr);
      h.EndActiveRound(t);

      // Cross-transport / forged standalone attack rejected.
      t += 3000;
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      punch::Bytes forged_h5 = h5_standalone;
      forged_h5.back() ^= 0xAA;
      h.receiver->HandlePunchPacket(forged_h5.data(), forged_h5.size(),
                                    /*standalone_transport=*/true, t);
      h.receiver->HandlePunchPacket(h3_inband.data(), h3_inband.size(),
                                    /*standalone_transport=*/true, t);
      assert(h.receiver->punch_epoch_ == expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 3001);
      assert(h.receiver->punch_source_ == nullptr);

      // Round 5 (standalone, seq=4001, IDENTICAL remaining_ms=180000)
      t += 3000;
      h.receiver->HandlePunchPacket(h5_standalone.data(), h5_standalone.size(),
                                    /*standalone_transport=*/true, t);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 4001);
      assert(h.receiver->punch_source_ != nullptr);
      h.EndActiveRound(t);

      // Superseded standalone Round 4 Hello (seq=3001 < 4001) permanently
      // rejected even past 15s TTL.
      t += 20000;
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->HandlePunchPacket(h4_standalone.data(), h4_standalone.size(),
                                    /*standalone_transport=*/true, t);
      assert(h.receiver->punch_epoch_ == expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->punch_source_ == nullptr);

      // All 5/5 legitimate re-punch rounds succeeded (epoch 1 -> 6).
      assert(expected_epoch == 6);
    }

    // 2. Sender-side monotonic +1000 starting sequence across rounds in
    //    IceAgent::PunchTickStatic() and reset on CleanupDtls().
    {
      Harness h;
      std::vector<uint32_t> sent_hello_seqs;
      h.receiver->SetPunchSignalingSender([&](const std::string& wire) {
        const auto raw = punch::DecodeSignalingControlCandidate(wire);
        assert(raw.has_value());
        const auto dec = punch::Decode(raw->data(), raw->size(),
                                       h.standalone_keys.answer_control,
                                       punch::Domain::Control,
                                       h.standalone_gen);
        assert(dec.has_value());
        if (dec->kind == punch::Kind::Hello) {
          sent_hello_seqs.push_back(dec->sequence);
        }
      });

      for (int round = 0; round < 3; ++round) {
        h.receiver->LaunchRepunchWithCurrentSnapshots(
            "test-seq-stride", /*force_standalone=*/true);
        // Satisfy kStandalonePunchDelayMs so PunchTickStatic constructs
        // PunchRuntime and emits the round's initial Hello immediately.
        h.receiver->punch_standalone_armed_ms_ =
            g_get_monotonic_time() / 1000 - 5000;
        IceAgent::PunchTickStatic(h.receiver.get());
        assert(h.receiver->punch_runtime_ != nullptr);
        h.EndActiveRound(g_get_monotonic_time() / 1000);
      }

      assert(sent_hello_seqs.size() == 3);
      assert(sent_hello_seqs[0] == 1);
      assert(sent_hello_seqs[1] == 1001);
      assert(sent_hello_seqs[2] == 2001);
      assert(h.receiver->next_punch_control_seq_ == 3001);

      h.receiver->CleanupDtls();
      assert(h.receiver->next_punch_control_seq_ == 1);
      assert(h.receiver->inband_hello_replay_.highest_seq == 0);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 0);
    }

    // 3. Legacy peer compatibility (always sending fixed seq=1 with identical
    //    wire bytes): exact-byte replay rejected within 15s TTL, legitimate
    //    new re-punch permitted once >= 15s TTL has elapsed (both in-band and
    //    standalone transports).
    for (const bool standalone : {false, true}) {
      Harness h;
      int64_t t = g_get_monotonic_time() / 1000 + 20000;
      uint64_t expected_epoch = h.receiver->punch_epoch_;

      const auto legacy_hello =
          standalone
              ? Harness::BuildPeerHello(h.standalone_keys, h.standalone_gen, 1,
                                        180000)
              : Harness::BuildPeerHello(h.inband_keys, h.inband_gen, 1, 179990);

      // Initial round at t: accepted.
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->HandlePunchPacket(legacy_hello.data(), legacy_hello.size(),
                                    standalone, t);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      h.EndActiveRound(t);

      // Same-byte replay at +5s (< 15s TTL, > 2s rate limit): rejected.
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->HandlePunchPacket(legacy_hello.data(), legacy_hello.size(),
                                    standalone, t + 5000);
      assert(h.receiver->punch_epoch_ == expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->punch_source_ == nullptr);

      // Same-byte replay at +14999ms (1ms before TTL expiry): still rejected.
      h.receiver->HandlePunchPacket(legacy_hello.data(), legacy_hello.size(),
                                    standalone, t + 14999);
      assert(h.receiver->punch_epoch_ == expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->punch_source_ == nullptr);

      // Legitimate new re-punch at exact +15000ms TTL expiry: accepted!
      h.receiver->HandlePunchPacket(legacy_hello.data(), legacy_hello.size(),
                                    standalone, t + 15000);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->punch_source_ != nullptr);
      h.EndActiveRound(t + 15000);

      // Immediate replay at +18000ms (only +3s after refreshed entry): rejected!
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->HandlePunchPacket(legacy_hello.data(), legacy_hello.size(),
                                    standalone, t + 18000);
      assert(h.receiver->punch_epoch_ == expected_epoch);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->punch_source_ == nullptr);
    }

    // 4. Active PunchRuntime fast-path cross-round watermark protection:
    //    While Round 3 is active (highest_seq=1001 from Round 2, no remote
    //    Hello received yet), a delayed/replayed Round 1 Hello (seq=1) MUST be
    //    silently dropped instead of poisoning remote_hello_ and causing the
    //    genuine Round 3 Hello (seq=2001, different remaining_ms) to fail with
    //    Stop("conflict"). Also verify legacy seq=1 peers still pass an active
    //    runtime whose min_remote_hello_seq==1 (1 < 1 is false).
    {
      Harness h;
      h.receiver->SetPunchSignalingSender([](const std::string&) {});
      int64_t t = g_get_monotonic_time() / 1000 + 30000;
      uint64_t expected_epoch = h.receiver->punch_epoch_;

      const auto h1_s = Harness::BuildPeerHello(
          h.standalone_keys, h.standalone_gen, 1, 179000);
      const auto h2_s = Harness::BuildPeerHello(
          h.standalone_keys, h.standalone_gen, 1001, 179500);
      const auto h3_s = Harness::BuildPeerHello(
          h.standalone_keys, h.standalone_gen, 2001, 180000);

      // Rounds 1 & 2 establish standalone_hello_replay_.highest_seq = 1001.
      h.receiver->HandlePunchPacket(h1_s.data(), h1_s.size(),
                                    /*standalone_transport=*/true, t);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 1);
      h.EndActiveRound(t);

      t += 3000;
      h.receiver->HandlePunchPacket(h2_s.data(), h2_s.size(),
                                    /*standalone_transport=*/true, t);
      assert(h.receiver->punch_epoch_ == ++expected_epoch);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 1001);
      h.EndActiveRound(t);
      h.receiver->pending_signaling_controls_.clear();

      // Local starts Round 3 directly: punch_runtime_ is active on standalone
      // transport with remote_hello_sequence() == 0 and watermark == 1001.
      t += 3000;
      h.receiver->LaunchRepunchWithCurrentSnapshots(
          "test-active-watermark", /*force_standalone=*/true);
      h.receiver->punch_standalone_armed_ms_ =
          g_get_monotonic_time() / 1000 - 5000;
      IceAgent::PunchTickStatic(h.receiver.get());
      assert(h.receiver->punch_runtime_ != nullptr);
      assert(h.receiver->punch_standalone_active_);
      assert(!h.receiver->punch_runtime_->stopped());
      assert(h.receiver->punch_runtime_->remote_hello_sequence() == 0);

      // Delayed/replayed Round 1 Hello (seq=1 < 1001) enters active fast-path:
      // MUST be dropped without poisoning remote_hello_ or stopping runtime.
      h.receiver->HandlePunchPacket(h1_s.data(), h1_s.size(),
                                    /*standalone_transport=*/true, t);
      assert(h.receiver->punch_runtime_ != nullptr);
      assert(!h.receiver->punch_runtime_->stopped());
      assert(h.receiver->punch_runtime_->remote_hello_sequence() == 0);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 1001);

      // Genuine Round 3 Hello (seq=2001, different remaining_ms=180000) MUST
      // be accepted cleanly (no conflict!) and advance highest_seq to 2001.
      h.receiver->HandlePunchPacket(h3_s.data(), h3_s.size(),
                                    /*standalone_transport=*/true, t + 50);
      assert(h.receiver->punch_runtime_ != nullptr);
      assert(!h.receiver->punch_runtime_->stopped());
      assert(h.receiver->punch_runtime_->remote_hello_sequence() == 2001);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 2001);
      h.EndActiveRound(t + 50);
    }
    {
      // Legacy seq=1 peer entering active PunchRuntime with watermark == 1.
      Harness h;
      h.receiver->SetPunchSignalingSender([](const std::string&) {});
      int64_t t = g_get_monotonic_time() / 1000 + 40000;
      const auto legacy_s = Harness::BuildPeerHello(
          h.standalone_keys, h.standalone_gen, 1, 180000);
      h.receiver->HandlePunchPacket(legacy_s.data(), legacy_s.size(),
                                    /*standalone_transport=*/true, t);
      assert(h.receiver->standalone_hello_replay_.highest_seq == 1);
      h.EndActiveRound(t);
      h.receiver->pending_signaling_controls_.clear();

      h.receiver->LaunchRepunchWithCurrentSnapshots(
          "test-legacy-active-runtime", /*force_standalone=*/true);
      h.receiver->punch_standalone_armed_ms_ =
          g_get_monotonic_time() / 1000 - 5000;
      IceAgent::PunchTickStatic(h.receiver.get());
      assert(h.receiver->punch_runtime_ != nullptr);
      assert(h.receiver->punch_runtime_->remote_hello_sequence() == 0);

      h.receiver->HandlePunchPacket(legacy_s.data(), legacy_s.size(),
                                    /*standalone_transport=*/true, t + 20000);
      assert(h.receiver->punch_runtime_ != nullptr);
      assert(!h.receiver->punch_runtime_->stopped());
      assert(h.receiver->punch_runtime_->remote_hello_sequence() == 1);
      h.EndActiveRound(t + 20000);
    }
  }

  static void RunV186ResilienceRegressions() {
    // 1. ShouldTriggerMidSessionRebind: >= 5000ms silence required; never
    //    rebind solely on different ephemeral probe ports (unchanged public IP
    //    + live NIC + silence < 12000ms).
    assert(!IceAgent::ShouldTriggerMidSessionRebind(true, true, 0));
    assert(!IceAgent::ShouldTriggerMidSessionRebind(true, true, 2000));
    assert(!IceAgent::ShouldTriggerMidSessionRebind(true, true, 4999));
    assert(!IceAgent::ShouldTriggerMidSessionRebind(false, false, 5000));
    assert(!IceAgent::ShouldTriggerMidSessionRebind(false, false, 11999));
    assert(IceAgent::ShouldTriggerMidSessionRebind(true, false, 5000));
    assert(IceAgent::ShouldTriggerMidSessionRebind(false, true, 5000));
    assert(IceAgent::ShouldTriggerMidSessionRebind(false, false, 12000));

    // Helper to add a direct remote HOST candidate and select it on Harness.
    auto select_direct_pair = [](Harness& h) {
      GSList* locals =
          nice_agent_get_local_candidates(h.nice, h.stream_id, 1);
      assert(locals != nullptr);
      const std::string local_foundation =
          static_cast<NiceCandidate*>(locals->data)->foundation;
      g_slist_free_full(locals,
                        reinterpret_cast<GDestroyNotify>(nice_candidate_free));

      NiceCandidate* remote_host =
          nice_candidate_new(NICE_CANDIDATE_TYPE_HOST);
      remote_host->component_id = 1;
      remote_host->stream_id = h.stream_id;
      remote_host->transport = NICE_CANDIDATE_TRANSPORT_UDP;
      remote_host->priority = 2130706431u;
      std::snprintf(remote_host->foundation, sizeof(remote_host->foundation),
                    "rhost1");
      nice_address_init(&remote_host->addr);
      assert(nice_address_set_from_string(&remote_host->addr, "127.0.0.1") ==
             TRUE);
      nice_address_set_port(&remote_host->addr, 45678);
      GSList* rlist = g_slist_append(nullptr, remote_host);
      assert(nice_agent_set_remote_candidates(h.nice, h.stream_id, 1, rlist) ==
             1);
      g_slist_free_full(rlist,
                        reinterpret_cast<GDestroyNotify>(nice_candidate_free));

      assert(nice_agent_set_selected_pair(
                 h.nice, h.stream_id, 1, local_foundation.c_str(), "rhost1") ==
             TRUE);
      return local_foundation;
    };

    // 2. peer-inband-mbb-bridge MUST NOT kick a healthy direct P2P session back
    //    to Relay on a stale/in-flight PunchHello; and Controlled side must not
    //    enter MBB relay fallback even when direct silence > 4s.
    {
      Harness h;
      h.receiver->controlling_ = true;
      select_direct_pair(h);
      const int64_t now_ms = g_get_monotonic_time() / 1000;
      h.receiver->on_direct_p2p_ = true;
      h.receiver->on_direct_p2p_atomic_.store(true, std::memory_order_release);
      h.receiver->last_p2p_rx_ms_ = now_ms - 1000;
      h.receiver->last_direct_selected_ms_ = now_ms - 10000;
      const uint64_t epoch_before = h.receiver->punch_epoch_;
      const auto hello1 =
          Harness::BuildPeerHello(h.inband_keys, h.inband_gen, 1, 179990);
      h.receiver->HandlePunchPacket(hello1.data(), hello1.size(),
                                    /*standalone_transport=*/false, now_ms);
      assert(!h.receiver->rebind_mbb_pending_);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->punch_epoch_ == epoch_before);
      assert(h.receiver->on_direct_p2p_);

      // Also verify control activity (SRTCP/keepalive) keeps direct P2P healthy
      // even when media RX timestamp is old.
      h.receiver->last_p2p_rx_ms_ = now_ms - 9000;
      h.receiver->NoteInboundControlActivity();
      const auto hello2 =
          Harness::BuildPeerHello(h.inband_keys, h.inband_gen, 1001, 179990);
      h.receiver->HandlePunchPacket(hello2.data(), hello2.size(),
                                    /*standalone_transport=*/false, now_ms + 50);
      assert(!h.receiver->rebind_mbb_pending_);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->punch_epoch_ == epoch_before);

      // Unhealthy direct P2P on Controlled peer must use standalone repunch,
      // NOT nice_agent_set_relay_fallback / MBB relay bridge.
      h.receiver->controlling_ = false;
      h.receiver->last_p2p_rx_ms_ = now_ms - 9000;
      h.receiver->last_direct_selected_ms_ = now_ms - 9000;
      h.receiver->last_p2p_control_rx_ms_.store(0, std::memory_order_release);
      const auto hello3 =
          Harness::BuildPeerHello(h.inband_keys, h.inband_gen, 2001, 179990);
      h.receiver->HandlePunchPacket(hello3.data(), hello3.size(),
                                    /*standalone_transport=*/false,
                                    now_ms + 3000);
      assert(!h.receiver->rebind_mbb_pending_);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->punch_epoch_ == epoch_before + 1);
      h.EndActiveRound(now_ms + 3000);
    }

    // 3. Controlled peer SetRelayFallbackMode(1/2) auto-degrade must NOT lock
    //    relay_fallback_mode_ to non-zero; manual ForceRelay still locks/unlocks.
    {
      Harness h;
      assert(!h.receiver->IsControlling());
      assert(h.receiver->SetRelayFallbackMode(1, /*manual_force=*/false) == 0);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(!h.receiver->IsForceRelayLocked());

      assert(h.receiver->SetRelayFallbackMode(2, /*manual_force=*/false) == 0);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(!h.receiver->IsForceRelayLocked());

      assert(h.receiver->SetRelayFallbackMode(1, /*manual_force=*/true) == 0);
      assert(h.receiver->IsForceRelayLocked());
      assert(h.receiver->relay_fallback_mode_.load() == 1);

      assert(h.receiver->SetRelayFallbackMode(0, /*manual_force=*/false) == 0);
      assert(!h.receiver->IsForceRelayLocked());
      assert(h.receiver->relay_fallback_mode_.load() == 0);
    }

    // 4. OnNiceSelectedPairStatic selecting a direct pair clears
    //    relay_fallback_mode_ = 0 and records last_direct_selected_ms_.
    {
      Harness h;
      const std::string local_foundation = select_direct_pair(h);
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      IceAgent::OnNiceSelectedPairStatic(h.nice, h.stream_id, 1,
                                         local_foundation.c_str(), "rhost1",
                                         h.receiver.get());
      assert(h.receiver->on_direct_p2p_);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->last_direct_selected_ms_ > 0);
    }

    // 5. RestartP2pPunch falls back cleanly to nice_agent_recheck_direct when
    //    !punch_remote_supported_, and protects active upgrade probes against
    //    concurrent RelayUdp -> RelayTcpTls SetRelayFallbackMode(2).
    {
      Harness h;
      h.receiver->controlling_ = true;
      h.receiver->punch_remote_supported_.store(false,
                                                std::memory_order_release);
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      assert(h.receiver->RestartP2pPunch(/*force=*/false) == 0);
      assert(h.receiver->relay_fallback_mode_.load() == 0);

      // Re-enable punch_remote_supported_ and verify concurrent
      // SetRelayFallbackMode(2) during active upgrade protection does not
      // clobber relay_fallback_mode_ or kill the upgrade probe.
      h.receiver->punch_remote_supported_.store(true,
                                                std::memory_order_release);
      const uint64_t epoch_before = h.receiver->punch_epoch_;
      assert(h.receiver->RestartP2pPunch(/*force=*/false) == 0);
      assert(h.receiver->punch_epoch_ == epoch_before + 1);
      assert(h.receiver->upgrade_protection_until_ms_.load() > 0);
      assert(h.receiver->SetRelayFallbackMode(2, /*manual_force=*/false) == 0);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->punch_source_ != nullptr);
      h.EndActiveRound(g_get_monotonic_time() / 1000);
    }

    // 6. OnExternalNetworkChanged:
    //    - Auto + degraded Relay -> notifies monitor, clears relay_fallback_mode_
    //      and launches silent Make-Before-Break re-punch.
    //    - ForceRelay -> keeps relay locked and NEVER auto-upgrades.
    //    - Healthy direct P2P on surviving local IP -> refreshes candidates
    //      only without disrupting direct path or triggering re-punch.
    {
      Harness h;
      h.receiver->controlling_ = true;
      int monitor_cb_count = 0;
      h.receiver->SetNetworkChangedCallback([&]() { ++monitor_cb_count; });

      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      const uint64_t epoch_before = h.receiver->punch_epoch_;
      h.receiver->OnExternalNetworkChanged(/*has_active_network=*/true,
                                           /*from_transport=*/false);
      assert(monitor_cb_count == 1);
      assert(h.receiver->relay_fallback_mode_.load() == 0);
      assert(h.receiver->punch_epoch_ == epoch_before + 1);
      h.EndActiveRound(g_get_monotonic_time() / 1000);

      // ForceRelay locked: must NOT clear fallback or re-punch.
      h.receiver->SetManualForceRelay(true);
      h.receiver->relay_fallback_mode_.store(1, std::memory_order_release);
      h.receiver->last_external_net_change_ms_ = 0;
      const uint64_t epoch_force = h.receiver->punch_epoch_;
      h.receiver->OnExternalNetworkChanged(/*has_active_network=*/true,
                                           /*from_transport=*/true);
      assert(h.receiver->relay_fallback_mode_.load() == 1);
      assert(h.receiver->punch_epoch_ == epoch_force);

      // Unlock ForceRelay and select healthy direct P2P on surviving 127.0.0.1:
      // must NOT trigger re-punch or disrupt direct path.
      h.receiver->SetManualForceRelay(false);
      h.receiver->relay_fallback_mode_.store(0, std::memory_order_release);
      select_direct_pair(h);
      const int64_t now_ms = g_get_monotonic_time() / 1000;
      h.receiver->on_direct_p2p_ = true;
      h.receiver->on_direct_p2p_atomic_.store(true, std::memory_order_release);
      h.receiver->last_p2p_rx_ms_ = now_ms - 500;
      h.receiver->last_direct_selected_ms_ = now_ms - 500;
      const uint64_t epoch_direct = h.receiver->punch_epoch_;
      h.receiver->HandleNetworkChangeOnIceContext("127.0.0.1", now_ms,
                                                  "test-healthy-direct");
      assert(h.receiver->on_direct_p2p_);
      assert(h.receiver->punch_epoch_ == epoch_direct);
    }
  }
};

}  // namespace minirtc

namespace {

void TestNetworkChangeMonitorDebounceAndLifecycle() {
  using minirtc::NetworkChangeMonitor;

  // 1. Debounce coalescing & fast clean shutdown.
  {
    NetworkChangeMonitor monitor(/*debounce_ms=*/60);
    std::mutex mu;
    std::condition_variable cv;
    int callback_count = 0;
    const bool started = monitor.Start([&]() {
      {
        std::lock_guard<std::mutex> lk(mu);
        ++callback_count;
      }
      cv.notify_all();
    });
    assert(started);
    assert(monitor.IsRunning());

    // Burst of 5 raw events inside 25ms must coalesce into exactly 1 callback.
    for (int i = 0; i < 5; ++i) {
      monitor.NotifyRawEventForTesting();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    {
      std::unique_lock<std::mutex> lk(mu);
      assert(cv.wait_for(lk, std::chrono::milliseconds(1500),
                         [&]() { return callback_count >= 1; }));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    {
      std::lock_guard<std::mutex> lk(mu);
      assert(callback_count == 1);
    }

    // Separate event after quiet window triggers a second callback.
    monitor.NotifyRawEventForTesting();
    {
      std::unique_lock<std::mutex> lk(mu);
      assert(cv.wait_for(lk, std::chrono::milliseconds(1500),
                         [&]() { return callback_count >= 2; }));
    }

    const auto stop_begin = std::chrono::steady_clock::now();
    monitor.Stop();
    monitor.Stop();  // Idempotent.
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - stop_begin)
                             .count();
    assert(!monitor.IsRunning());
    assert(stop_ms < 1000);
  }

  // 2. Environment disable switch prevents starting background watcher.
  {
#ifdef _WIN32
    _putenv_s("MINIRTC_DISABLE_OS_NET_MONITOR", "1");
#else
    setenv("MINIRTC_DISABLE_OS_NET_MONITOR", "1", 1);
#endif
    NetworkChangeMonitor disabled_monitor(50);
    assert(!disabled_monitor.Start([]() {}));
    assert(!disabled_monitor.IsRunning());
#ifdef _WIN32
    _putenv_s("MINIRTC_DISABLE_OS_NET_MONITOR", "");
#else
    unsetenv("MINIRTC_DISABLE_OS_NET_MONITOR");
#endif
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
  minirtc::IceAgentTestPeer::RunMultiRoundAndReplayRegression();
  minirtc::IceAgentTestPeer::RunV186ResilienceRegressions();
  TestNetworkChangeMonitorDebounceAndLifecycle();
  std::cout << "udp_punch_fallback_test: ALL PASSED\n";
  return 0;
}
