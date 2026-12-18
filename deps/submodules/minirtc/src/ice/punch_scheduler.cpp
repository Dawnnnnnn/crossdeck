#include "punch_scheduler.h"

#include <openssl/rand.h>

#include <algorithm>
#include <tuple>

#include "nat_traversal.h"

namespace minirtc {
using namespace punch;

const char* PunchStrategyName(PunchStrategy s) {
  switch (s) {
    case PunchStrategy::NoneAny:
      return "none-any";
    case PunchStrategy::DirectIpv6:
      return "direct-ipv6";
    case PunchStrategy::ConeLinear:
      return "cone-linear";
    case PunchStrategy::ConeRandom:
      return "cone-random";
    case PunchStrategy::ConeCone:
      return "cone-cone";
    case PunchStrategy::LinearLinear:
      return "linear-linear";
    case PunchStrategy::LinearRandom:
      return "linear-random";
    case PunchStrategy::RandomRandom:
      return "random-random";
    case PunchStrategy::None:
    default:
      return "none";
  }
}

PunchStrategy ParsePunchStrategy(const std::string& name) {
  if (name == "none-any") return PunchStrategy::NoneAny;
  if (name == "direct-ipv6") return PunchStrategy::DirectIpv6;
  if (name == "cone-linear") return PunchStrategy::ConeLinear;
  if (name == "cone-random") return PunchStrategy::ConeRandom;
  if (name == "cone-cone") return PunchStrategy::ConeCone;
  if (name == "linear-linear") return PunchStrategy::LinearLinear;
  if (name == "linear-random") return PunchStrategy::LinearRandom;
  if (name == "random-random") return PunchStrategy::RandomRandom;
  return PunchStrategy::None;
}

uint32_t StrategyNatPenalty(PunchStrategy s) {
  switch (s) {
    case PunchStrategy::NoneAny:
      return 0;
    case PunchStrategy::DirectIpv6:
      return 5;
    case PunchStrategy::ConeLinear:
      return 10;
    case PunchStrategy::ConeRandom:
      return 20;
    case PunchStrategy::ConeCone:
      return 30;
    case PunchStrategy::LinearLinear:
      return 40;
    case PunchStrategy::LinearRandom:
      return 50;
    case PunchStrategy::RandomRandom:
      return 60;
    case PunchStrategy::None:
    default:
      return 1000;
  }
}

NatMappingAnalysis AnalyzePunchSnapshot(const PunchMappingSnapshot& s,
                                        uint64_t gen, int64_t now, uint32_t age,
                                        bool allow_ipv6) {
  NatMappingAnalysis empty;
  if (!s.socket || !gen || s.generation != gen || !s.local_port ||
      s.component != 1 || s.foundation.empty())
    return empty;
  const uint8_t family = DetectIpFamily(s.local_ip);
  if (family == 0 || (family == 6 && !allow_ipv6)) return empty;
  // Global IPv6 direct socket without STUN samples is directly reachable (firewall pinhole only).
  if (family == 6 && s.samples.empty() && IsGlobalIpv6ForPunch(s.local_ip)) {
    NatMappingAnalysis v6;
    v6.mapping = "endpoint-independent";
    v6.port_pattern = "stable";
    v6.nat_type = NatType::None;
    v6.samples = 1;
    return v6;
  }
  if (s.samples.empty() || s.samples.size() > 32) return empty;
  std::vector<NatMappingSample> fresh;
  fresh.reserve(s.samples.size());
  std::string mapped_ip;
  for (const auto& sample : s.samples) {
    if (sample.socket != s.socket || sample.generation != gen ||
        sample.received_ms > now || now - sample.received_ms > age ||
        !IsPublicAddressForPunch(sample.server_ip) || !sample.server_port ||
        !IsPublicAddressForPunch(sample.mapped_ip) || !sample.mapped_port ||
        DetectIpFamily(sample.mapped_ip) != family)
      continue;
    if (!mapped_ip.empty() && mapped_ip != sample.mapped_ip) {
      // Multi-homed NAT egress IP: keep samples for destination-dependent detection.
    } else {
      mapped_ip = sample.mapped_ip;
    }
    fresh.push_back({sample.server_ip, sample.server_port, sample.mapped_ip,
                     sample.mapped_port, sample.sequence});
  }
  auto analysis = AnalyzeNatMappings(std::move(fresh), s.local_ip, s.local_port);
  // Cross-socket port increment/decrement confirmation (Gap 3):
  // If same-socket probing saw symmetric/destination-dependent NAT with too few
  // samples, multi-egress noise, or only 1 reachable STUN server in an
  // enterprise firewall, promote to LinearSymmetric when cross-socket
  // extra-bind testing confirmed a consistent monotonic port step.
  if (s.cross_socket_linear_confirmed && s.cross_socket_step != 0 &&
      std::abs(s.cross_socket_step) <= 1024 && analysis.samples >= 1 &&
      (analysis.nat_type == NatType::Unknown ||
       analysis.nat_type == NatType::RandomSymmetric ||
       (analysis.nat_type == NatType::LinearSymmetric &&
        analysis.port_step == 0))) {
    analysis.nat_type = NatType::LinearSymmetric;
    analysis.port_step = s.cross_socket_step;
    analysis.port_jitter = std::max(0, std::min(64, s.cross_socket_jitter));
    analysis.mapping = "destination-dependent";
    analysis.port_pattern = "cross-socket-linear";
  } else if (analysis.nat_type == NatType::Unknown && analysis.samples >= 1 &&
             s.single_sample_fallback) {
    // Enterprise firewall blocked all but 1 STUN server and cross-socket step
    // did not prove linearity: participate conservatively as RandomSymmetric
    // so Punch v2 can still coordinate with a Cone/Linear peer instead of
    // silently skipping hole-punching altogether.
    analysis.nat_type = NatType::RandomSymmetric;
    analysis.mapping = "single-sample-conservative";
    analysis.port_pattern = "unknown";
  }
  return analysis;
}

std::vector<PunchCandidateGroup> CollectPunchCandidateGroups(
    const std::vector<PunchMappingSnapshot>& snapshots,
    const std::string& selected_local_ip, uint64_t gen, int64_t now,
    uint32_t age, bool allow_ipv6, size_t max_groups) {
  struct RankedGroup {
    int affinity;
    uint32_t cost;
    int nat_rank;
    int64_t freshness;
    PunchCandidateGroup group;
  };
  std::vector<RankedGroup> ranked;
  for (const auto& s : snapshots) {
    const auto analysis = AnalyzePunchSnapshot(s, gen, now, age, allow_ipv6);
    if (analysis.nat_type == NatType::Unknown) continue;
    const uint8_t family = DetectIpFamily(s.local_ip);
    std::string mapped_ip = s.local_ip;
    uint16_t mapped_port = s.local_port;
    int64_t newest_ms = now;
    if (!s.samples.empty()) {
      auto ordered = s.samples;
      ordered.erase(
          std::remove_if(ordered.begin(), ordered.end(),
                         [&](const auto& sample) {
                           return sample.socket != s.socket ||
                                  sample.generation != gen ||
                                  sample.received_ms > now ||
                                  now - sample.received_ms > age ||
                                  !IsPublicAddressForPunch(sample.mapped_ip) ||
                                  !sample.mapped_port ||
                                  DetectIpFamily(sample.mapped_ip) != family;
                         }),
          ordered.end());
      if (!ordered.empty()) {
        std::stable_sort(ordered.begin(), ordered.end(),
                         [](const auto& a, const auto& b) {
                           return a.sequence < b.sequence;
                         });
        // Use the most recent observed port on the dominant classified egress IP
        // (important for ECMP multi-egress NAT pools classified per egress IP).
        const auto* chosen_sample = &ordered.back();
        if (!analysis.dominant_mapped_ip.empty()) {
          for (auto it = ordered.rbegin(); it != ordered.rend(); ++it) {
            if (it->mapped_ip == analysis.dominant_mapped_ip) {
              chosen_sample = &(*it);
              break;
            }
          }
        }
        mapped_ip = chosen_sample->mapped_ip;
        mapped_port = chosen_sample->mapped_port;
        newest_ms = chosen_sample->received_ms;
      }
    }
    if (analysis.nat_type == NatType::LinearSymmetric &&
        s.fresh_mapped_port != 0) {
      mapped_port = s.fresh_mapped_port;
    }
    if (!IsPublicAddressForPunch(mapped_ip) || !mapped_port) continue;
    PunchCandidateGroup g;
    g.socket = s.socket;
    g.local_ip = s.local_ip;
    g.local_port = s.local_port;
    g.foundation = s.foundation;
    g.mapped_ip = mapped_ip;
    g.mapped_port = mapped_port;
    g.nat_type = analysis.nat_type;
    g.nat_filter = s.nat_filter;
    g.port_step = analysis.port_step;
    g.port_jitter = analysis.port_jitter;
    g.addr_family = family;
    g.nic_cost = s.nic_cost;
    // Penalize severely firewalled single-STUN NICs (only 1 STUN server
    // reachable across all probes) so healthy secondary/VPN NICs outrank them.
    if (s.single_sample_fallback &&
        analysis.mapping == "single-sample-conservative" &&
        g.nic_cost < 150u) {
      g.nic_cost += 90u;
    }
    g.ipv6_verified = (family == 6) ? (s.ipv6_verified || !s.samples.empty())
                                    : false;
    // Collect up to 15 distinct multi-egress public IPs (16 total ECMP pool).
    std::set<std::string> seen_ips{mapped_ip};
    auto add_extra_ip = [&](const std::string& ip) {
      if (g.extra_ips.size() >= 15) return;
      if (ip.empty() || !IsPublicAddressForPunch(ip) ||
          DetectIpFamily(ip) != family)
        return;
      if (seen_ips.insert(ip).second) g.extra_ips.push_back(ip);
    };
    for (const auto& sample : s.samples) {
      if (sample.socket == s.socket && sample.generation == gen &&
          sample.received_ms <= now && now - sample.received_ms <= age) {
        add_extra_ip(sample.mapped_ip);
      }
    }
    for (const auto& extra : s.extra_ips) add_extra_ip(extra);
    const int affinity = (!selected_local_ip.empty() && s.local_ip == selected_local_ip) ? 0 : 1;
    const int nat_rank = static_cast<int>(analysis.nat_type);
    ranked.push_back({affinity, g.nic_cost, nat_rank, -newest_ms, std::move(g)});
  }
  std::sort(ranked.begin(), ranked.end(),
            [](const RankedGroup& a, const RankedGroup& b) {
              return std::tie(a.cost, a.nat_rank, a.affinity, a.freshness,
                              a.group.addr_family, a.group.local_ip,
                              a.group.local_port, a.group.socket) <
                     std::tie(b.cost, b.nat_rank, b.affinity, b.freshness,
                              b.group.addr_family, b.group.local_ip,
                              b.group.local_port, b.group.socket);
            });
  std::vector<PunchCandidateGroup> deduped;
  std::set<std::tuple<std::string, uint8_t, NatType>> dedup;
  for (auto& item : ranked) {
    // Keep at most one representative per (local_ip, family, nat_type)
    if (!dedup.emplace(item.group.local_ip, item.group.addr_family,
                       item.group.nat_type)
             .second)
      continue;
    deduped.push_back(std::move(item.group));
  }
  if (deduped.size() <= max_groups || max_groups <= 1) {
    if (deduped.size() > max_groups) deduped.resize(max_groups);
    return deduped;
  }
  // Dual-stack fairness (RFC 8305 / ICE): never allow multiple IPv6 temporary
  // addresses on the same host (NatType::None, rank 0) to evict IPv4 candidates
  // when advertising up to max_groups candidates to a potentially IPv4-only peer.
  std::vector<size_t> v4_indices;
  std::vector<size_t> v6_indices;
  for (size_t i = 0; i < deduped.size(); ++i) {
    if (deduped[i].addr_family == 6) {
      v6_indices.push_back(i);
    } else {
      v4_indices.push_back(i);
    }
  }
  if (v4_indices.empty() || v6_indices.empty()) {
    deduped.resize(max_groups);
    return deduped;
  }
  const size_t v6_reserve =
      std::min(v6_indices.size(), std::max<size_t>(1, max_groups / 2));
  const size_t v4_take = std::min(v4_indices.size(), max_groups - v6_reserve);
  const size_t v6_take = std::min(v6_indices.size(), max_groups - v4_take);
  std::vector<size_t> chosen_indices;
  chosen_indices.reserve(v4_take + v6_take);
  for (size_t i = 0; i < v4_take; ++i) chosen_indices.push_back(v4_indices[i]);
  for (size_t i = 0; i < v6_take; ++i) chosen_indices.push_back(v6_indices[i]);
  std::sort(chosen_indices.begin(), chosen_indices.end());
  std::vector<PunchCandidateGroup> out;
  out.reserve(chosen_indices.size());
  for (size_t idx : chosen_indices) {
    out.push_back(std::move(deduped[idx]));
  }
  return out;
}

namespace {
std::pair<PunchStrategy, bool> ClassifyPairStrategy(const PunchCandidateGroup& offer,
                                                    const PunchCandidateGroup& answer) {
  if (offer.addr_family != answer.addr_family)
    return {PunchStrategy::None, true};
  if (offer.addr_family == 6) {
    return {PunchStrategy::DirectIpv6, true};
  }
  const auto a = offer.nat_type;
  const auto b = answer.nat_type;
  if (a == NatType::Unknown || b == NatType::Unknown)
    return {PunchStrategy::None, true};
  if (a == NatType::None && b == NatType::None)
    return {PunchStrategy::NoneAny, true};
  if (a == NatType::None) return {PunchStrategy::NoneAny, true};
  if (b == NatType::None) return {PunchStrategy::NoneAny, false};
  if (a == NatType::Cone && b == NatType::Cone)
    return {PunchStrategy::ConeCone, true};
  if (a == NatType::Cone && b == NatType::LinearSymmetric)
    return {PunchStrategy::ConeLinear, true};
  if (a == NatType::LinearSymmetric && b == NatType::Cone)
    return {PunchStrategy::ConeLinear, false};
  if (a == NatType::Cone && b == NatType::RandomSymmetric)
    return {PunchStrategy::ConeRandom, true};
  if (a == NatType::RandomSymmetric && b == NatType::Cone)
    return {PunchStrategy::ConeRandom, false};
  if (a == NatType::LinearSymmetric && b == NatType::LinearSymmetric)
    return {PunchStrategy::LinearLinear, true};
  if (a == NatType::LinearSymmetric && b == NatType::RandomSymmetric)
    return {PunchStrategy::LinearRandom, true};
  if (a == NatType::RandomSymmetric && b == NatType::LinearSymmetric)
    return {PunchStrategy::LinearRandom, false};
  return {PunchStrategy::RandomRandom, true};
}
}  // namespace

std::vector<RankedPunchPair> RankPunchPairs(
    const std::vector<PunchCandidateGroup>& offer_groups,
    const std::vector<PunchCandidateGroup>& answer_groups, bool allow_ipv6) {
  std::vector<RankedPunchPair> pairs;
  for (const auto& og : offer_groups) {
    if (og.addr_family == 6 && !allow_ipv6) continue;
    for (const auto& ag : answer_groups) {
      if (ag.addr_family != og.addr_family) continue;
      const auto [strategy, offer_is_anchor] = ClassifyPairStrategy(og, ag);
      if (strategy == PunchStrategy::None) continue;
      const uint32_t score =
          (og.nic_cost + ag.nic_cost) * 100u + StrategyNatPenalty(strategy);
      pairs.push_back({og, ag, strategy, offer_is_anchor, score});
    }
  }
  std::sort(pairs.begin(), pairs.end(),
            [](const RankedPunchPair& a, const RankedPunchPair& b) {
              return std::tie(a.score, a.offer.mapped_ip, a.offer.mapped_port,
                              a.answer.mapped_ip, a.answer.mapped_port,
                              a.offer.local_ip, a.offer.local_port,
                              a.answer.local_ip, a.answer.local_port) <
                     std::tie(b.score, b.offer.mapped_ip, b.offer.mapped_port,
                              b.answer.mapped_ip, b.answer.mapped_port,
                              b.offer.local_ip, b.offer.local_port,
                              b.answer.local_ip, b.answer.local_port);
            });
  return pairs;
}

PunchMapping ClassifyPunchMapping(const PunchMappingSnapshot& s, uint64_t gen,
                                  int64_t now, uint32_t age) {
  if (!s.socket || !gen || s.generation != gen || !s.local_port ||
      !ValidIpv4(s.local_ip) || s.component != 1 || s.foundation.empty() ||
      s.samples.size() < 2 || s.samples.size() > 32)
    return PunchMapping::Unknown;
  std::set<std::string> servers;
  std::set<uint16_t> ports;
  std::string ip;
  for (const auto& sample : s.samples) {
    if (sample.socket != s.socket || sample.generation != gen ||
        sample.received_ms > now || now - sample.received_ms > age ||
        !IsPublicIpv4ForPrediction(sample.server_ip) || !sample.server_port ||
        !IsPublicIpv4ForPrediction(sample.mapped_ip) || !sample.mapped_port)
      return PunchMapping::Unknown;
    if (!ip.empty() && ip != sample.mapped_ip) return PunchMapping::Unknown;
    ip = sample.mapped_ip;
    servers.insert(sample.server_ip);
    ports.insert(sample.mapped_port);
  }
  if (servers.size() < 2) return PunchMapping::Unknown;
  return ports.size() == 1 ? PunchMapping::StableObserved
                           : PunchMapping::DependentObserved;
}
std::optional<PunchMappingSnapshot> SelectPunchMapping(
    const std::vector<PunchMappingSnapshot>& snapshots,
    const std::string& selected_ip, uint16_t selected_port, uint64_t gen,
    int64_t now, uint32_t age) {
  using Rank = std::tuple<int, int, int64_t, std::string, uint16_t, std::string,
                          uint64_t>;
  std::optional<Rank> best;
  std::optional<PunchMappingSnapshot> chosen;
  for (auto snapshot : snapshots) {
    snapshot.samples.erase(
        std::remove_if(
            snapshot.samples.begin(), snapshot.samples.end(),
            [&](const auto& sample) { return now - sample.received_ms > age; }),
        snapshot.samples.end());
    const auto mapping = ClassifyPunchMapping(snapshot, gen, now, age);
    if (mapping == PunchMapping::Unknown) continue;
    const bool same_ip = snapshot.local_ip == selected_ip;
    const int path =
        same_ip ? (snapshot.local_port == selected_port ? 0 : 1) : 2;
    const auto oldest =
        std::min_element(snapshot.samples.begin(), snapshot.samples.end(),
                         [](const auto& a, const auto& b) {
                           return a.received_ms < b.received_ms;
                         });
    // Route affinity wins over mapping class. Within that preference, a stable
    // mapping can anchor a dependent peer; fresher samples leave more time to
    // finish. Identity only breaks otherwise equivalent ties, never picks the
    // interface before route affinity as map iteration used to do.
    const Rank rank{path,
                    mapping == PunchMapping::StableObserved ? 0 : 1,
                    -oldest->received_ms,
                    snapshot.local_ip,
                    snapshot.local_port,
                    snapshot.foundation,
                    snapshot.socket};
    if (!best || rank < *best) {
      best = rank;
      chosen = std::move(snapshot);
    }
  }
  return chosen;
}
Json PunchBudgetJson(const PunchConfig& c) {
  return {{"pool_size", c.sockets()},
          {"target_port_count", c.target_port_count},
          {"probe_pps", c.probe_pps},
          {"burst_packets", c.burst_packets},
          {"pool_probe_rounds", c.pool_probe_rounds},
          {"round_duration_ms", c.round_duration_ms},
          {"ice_finish_reserve_ms", c.ice_finish_reserve_ms},
          {"probe_packet_budget", c.probe_packet_budget},
          {"control_packet_budget", c.control_packet_budget},
          {"promoted_endpoint_limit", c.promoted_endpoint_limit}};
}
Json PunchV2BudgetJson(const PunchConfig& c) {
  return {{"pool", c.v2_pool_size},
          {"cc_sock", c.v2_cone_cone_sockets},
          {"cc_port", c.v2_cone_cone_ports},
          {"ll_sock", c.v2_linear_linear_sockets},
          {"sym_port", c.v2_sym_sym_ports},
          {"ports", c.v2_target_port_count},
          {"lin", c.v2_linear_port_count},
          {"pps", c.v2_probe_pps},
          {"dur", c.v2_total_duration_ms},
          {"epoch", c.v2_epoch_duration_ms},
          {"rot", c.v2_pool_rotate_ms},
          {"reroll", c.v2_port_reroll_ms},
          {"fb", c.v2_linear_fallback_ms},
          {"stag", c.v2_stagger_delay_ms},
          {"swap", c.v2_cone_cone_swap_epochs},
          {"ver", c.v2_verify_timeout_ms},
          {"sver", c.v2_sym_verify_timeout_ms},
          {"pkts", c.v2_probe_packet_budget},
          {"ctrl", c.v2_control_packet_budget},
          {"prom", c.v2_promoted_endpoint_limit}};
}
std::optional<Json> PunchHelloV2(
    const std::vector<PunchMappingSnapshot>& snapshots, const PunchConfig& c,
    uint64_t gen, int64_t now, int64_t remaining,
    const std::string& selected_local_ip,
    const PunchTcpHelloInfo* tcp_info, bool local_udp_blocked) {
  if (!c.v2_enabled() || !c.Validate() || remaining <= 0 || remaining > 300000)
    return {};
  const auto groups = CollectPunchCandidateGroups(
      snapshots, selected_local_ip, gen, now, c.v2_mapping_sample_max_age_ms,
      c.allow_ipv6, 4);
  if (groups.empty()) {
    const bool has_valid_tcp =
        tcp_info && tcp_info->valid() && ValidIp(tcp_info->ip);
    if (!has_valid_tcp && !local_udp_blocked) return {};
    const std::string base_ip =
        has_valid_tcp
            ? tcp_info->ip
            : ((!selected_local_ip.empty() && ValidIp(selected_local_ip))
                   ? selected_local_ip
                   : std::string("127.0.0.1"));
    const uint16_t base_port = has_valid_tcp ? tcp_info->port : uint16_t{1};
    Json hello = {{"base",
                   {{"ip", base_ip},
                    {"port", base_port},
                    {"socket", static_cast<uint64_t>(1)},
                    {"foundation", has_valid_tcp ? "tcp-only" : "udp-blocked"},
                    {"component", 1}}},
                  {"samples", Json::array()},
                  {"budget", PunchBudgetJson(c)},
                  {"v2_budget", PunchV2BudgetJson(c)},
                  {"remaining_ms", remaining},
                  {"mode", "enhanced-v2"},
                  {"candidates", Json::array()}};
    if (local_udp_blocked) {
      hello["udp_blocked"] = true;
    }
    if (has_valid_tcp) {
      Json tcp = {{"ip", tcp_info->ip},
                  {"port", tcp_info->port},
                  {"nat", TcpNatTypeName(tcp_info->nat_type)}};
      if (tcp_info->port_step != 0 && tcp_info->port_step >= -64 &&
          tcp_info->port_step <= 64) {
        tcp["step"] = tcp_info->port_step;
      }
      if (!tcp_info->extra_ips.empty()) {
        Json extras = Json::array();
        for (const auto& eip : tcp_info->extra_ips) {
          if (extras.size() >= 15) break;
          if (ValidIp(eip) && eip != tcp_info->ip) extras.push_back(eip);
        }
        if (!extras.empty()) tcp["extra_ips"] = std::move(extras);
      }
      hello["tcp"] = std::move(tcp);
    }
    if (ControlPayload(Kind::Hello, hello).empty() && hello.contains("tcp")) {
      hello["tcp"].erase("extra_ips");
    }
    if (ControlPayload(Kind::Hello, hello).empty()) return {};
    return hello;
  }
  const auto& primary = groups.front();
  const PunchMappingSnapshot* primary_snap = nullptr;
  for (const auto& s : snapshots) {
    if (s.socket == primary.socket && s.local_ip == primary.local_ip &&
        s.local_port == primary.local_port) {
      primary_snap = &s;
      break;
    }
  }
  Json samples = Json::array();
  if (primary_snap && !primary_snap->samples.empty()) {
    auto ordered = primary_snap->samples;
    ordered.erase(
        std::remove_if(ordered.begin(), ordered.end(),
                       [&](const auto& v) {
                         return v.received_ms > now ||
                                now - v.received_ms >
                                    c.v2_mapping_sample_max_age_ms ||
                                !IsPublicAddressForPunch(v.server_ip) ||
                                !IsPublicAddressForPunch(v.mapped_ip) ||
                                !v.server_port || !v.mapped_port;
                       }),
        ordered.end());
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const auto& a, const auto& b) {
                       return a.sequence < b.sequence;
                     });
    // Keep up to 4 chronologically ordered samples (preserves linear step proof while staying compact).
    for (const auto& v : ordered) {
      if (samples.size() >= 4) break;
      samples.push_back({{"server", v.server_ip},
                         {"server_port", v.server_port},
                         {"ip", v.mapped_ip},
                         {"port", v.mapped_port},
                         {"age_ms", now - v.received_ms},
                         {"sequence", v.sequence}});
    }
  }
  Json candidates = Json::array();
  for (const auto& g : groups) {
    Json entry = {{"ip", g.mapped_ip},
                  {"port", g.mapped_port},
                  {"local_ip", g.local_ip},
                  {"local_port", g.local_port},
                  {"socket", g.socket},
                  {"foundation", g.foundation},
                  {"nat", NatTypeName(g.nat_type)},
                  {"step", g.port_step},
                  {"jitter", g.port_jitter},
                  {"family", g.addr_family},
                  {"cost", g.nic_cost}};
    if (!g.extra_ips.empty()) {
      Json extras = Json::array();
      for (const auto& eip : g.extra_ips) {
        if (extras.size() >= 15) break;
        extras.push_back(eip);
      }
      entry["extra_ips"] = std::move(extras);
    }
    if (g.nat_filter != NatFilterType::Unknown) {
      entry["filter"] = NatFilterTypeName(g.nat_filter);
    }
    candidates.push_back(std::move(entry));
  }
  Json hello = {{"base",
                 {{"ip", primary.local_ip},
                  {"port", primary.local_port},
                  {"socket", primary.socket},
                  {"foundation", primary.foundation},
                  {"component", 1}}},
                {"samples", samples},
                {"budget", PunchBudgetJson(c)},
                {"v2_budget", PunchV2BudgetJson(c)},
                {"remaining_ms", remaining},
                {"mode", "enhanced-v2"},
                {"candidates", candidates}};
  if (local_udp_blocked) {
    hello["udp_blocked"] = true;
  }
  if (tcp_info && tcp_info->valid() && ValidIp(tcp_info->ip)) {
    Json tcp = {{"ip", tcp_info->ip},
                {"port", tcp_info->port},
                {"nat", TcpNatTypeName(tcp_info->nat_type)}};
    if (tcp_info->port_step != 0 && tcp_info->port_step >= -64 &&
        tcp_info->port_step <= 64) {
      tcp["step"] = tcp_info->port_step;
    }
    if (!tcp_info->extra_ips.empty()) {
      Json extras = Json::array();
      for (const auto& eip : tcp_info->extra_ips) {
        if (extras.size() >= 15) break;
        if (ValidIp(eip) && eip != tcp_info->ip) extras.push_back(eip);
      }
      if (!extras.empty()) tcp["extra_ips"] = std::move(extras);
    }
    hello["tcp"] = std::move(tcp);
  }
  if (ControlPayload(Kind::Hello, hello).empty()) {
    // Trim optional metadata gracefully if close to control MTU cap while
    // preserving at least one candidate per present address family (IPv4/IPv6)
    // and as many ECMP extra_ips as fit (trimming legacy samples down to 0
    // first since candidates already carry the primary mapped endpoint).
    while (!hello["samples"].empty() &&
           ControlPayload(Kind::Hello, hello).empty())
      hello["samples"].erase(hello["samples"].end() - 1);
    for (size_t cap : {size_t{12}, size_t{8}, size_t{3}}) {
      if (!ControlPayload(Kind::Hello, hello).empty()) break;
      for (auto& cand : hello["candidates"]) {
        if (cand.contains("extra_ips") && cand["extra_ips"].is_array() &&
            cand["extra_ips"].size() > cap) {
          cand["extra_ips"].erase(cand["extra_ips"].begin() +
                                      static_cast<std::ptrdiff_t>(cap),
                                  cand["extra_ips"].end());
        }
      }
      if (hello.contains("tcp") && hello["tcp"].contains("extra_ips") &&
          hello["tcp"]["extra_ips"].is_array() &&
          hello["tcp"]["extra_ips"].size() > cap) {
        hello["tcp"]["extra_ips"].erase(
            hello["tcp"]["extra_ips"].begin() +
                static_cast<std::ptrdiff_t>(cap),
            hello["tcp"]["extra_ips"].end());
      }
    }
    while (hello["candidates"].size() > 1 &&
           ControlPayload(Kind::Hello, hello).empty()) {
      size_t v4_cnt = 0;
      size_t v6_cnt = 0;
      for (const auto& cand : hello["candidates"]) {
        if (cand.value("family", 4) == 6) {
          ++v6_cnt;
        } else {
          ++v4_cnt;
        }
      }
      int drop_idx = -1;
      for (int i = static_cast<int>(hello["candidates"].size()) - 1; i >= 0;
           --i) {
        const int fam = hello["candidates"][static_cast<size_t>(i)].value("family", 4);
        if ((fam == 6 && v6_cnt > 1) || (fam != 6 && v4_cnt > 1)) {
          drop_idx = i;
          break;
        }
      }
      if (drop_idx < 0) break;
      hello["candidates"].erase(hello["candidates"].begin() + drop_idx);
    }
    if (ControlPayload(Kind::Hello, hello).empty()) {
      for (auto& cand : hello["candidates"]) cand.erase("extra_ips");
    }
    if (ControlPayload(Kind::Hello, hello).empty() && hello.contains("tcp")) {
      hello["tcp"].erase("extra_ips");
    }
    if (ControlPayload(Kind::Hello, hello).empty()) {
      hello.erase("tcp");
    }
    while (hello["candidates"].size() > 1 &&
           ControlPayload(Kind::Hello, hello).empty()) {
      hello["candidates"].erase(hello["candidates"].end() - 1);
    }
    if (ControlPayload(Kind::Hello, hello).empty()) return {};
  }
  return hello;
}
std::optional<Json> PunchHello(const PunchMappingSnapshot& s,
                               const PunchConfig& c, uint64_t gen, int64_t now,
                               int64_t remaining, bool retry) {
  if (!c.enabled() || !c.Validate() || remaining <= 0 || remaining > 30000 ||
      ClassifyPunchMapping(s, gen, now, c.mapping_sample_max_age_ms) ==
          PunchMapping::Unknown)
    return {};
  Json samples = Json::array();
  // At most three distinct destinations keep HELLO below the datagram cap.
  // Preserve contradictory ports in preference to duplicate stable samples.
  auto ordered = s.samples;
  std::stable_sort(
      ordered.begin(), ordered.end(),
      [](const auto& a, const auto& b) { return a.sequence < b.sequence; });
  std::vector<PunchMappingSample> selected{ordered.front()};
  for (const auto& v : ordered)
    if (v.mapped_port != selected.front().mapped_port) {
      selected.push_back(v);
      break;
    }
  for (const auto& v : ordered) {
    if (selected.size() >= 3) break;
    if (std::none_of(selected.begin(), selected.end(),
                     [&](const auto& x) { return x.server_ip == v.server_ip; }))
      selected.push_back(v);
  }
  for (const auto& v : selected)
    samples.push_back({{"server", v.server_ip},
                       {"server_port", v.server_port},
                       {"ip", v.mapped_ip},
                       {"port", v.mapped_port},
                       {"age_ms", now - v.received_ms},
                       {"sequence", v.sequence}});
  Json hello = {{"base",
                 {{"ip", s.local_ip},
                  {"port", s.local_port},
                  {"socket", s.socket},
                  {"foundation", s.foundation},
                  {"component", s.component}}},
                {"samples", samples},
                {"budget", PunchBudgetJson(c)},
                {"remaining_ms", remaining},
                {"mode", retry ? "pool-wide-retry" : "pool-wide"}};
  if (ControlPayload(Kind::Hello, hello).empty()) return {};
  return hello;
}
namespace {
PunchMapping ClassifyHello(const Json& h) {
  PunchMappingSnapshot s;
  s.socket = h["base"]["socket"].get<uint64_t>();
  s.generation = 1;
  s.local_ip = h["base"]["ip"];
  s.local_port = h["base"]["port"];
  s.foundation = h["base"]["foundation"];
  for (const auto& v : h["samples"])
    s.samples.push_back({s.socket, 1, v["server"], v["ip"], v["server_port"],
                         v["port"], 15000 - v["age_ms"].get<int64_t>(),
                         v["sequence"]});
  return ClassifyPunchMapping(s, 1, 15000);
}
}  // namespace
std::optional<Json> MakePunchPlan(const Json& offer, const Json& answer,
                                  bool allow_stable_pair) {
  if (ControlPayload(Kind::Hello, offer).empty() ||
      ControlPayload(Kind::Hello, answer).empty() ||
      offer["mode"] != answer["mode"])
    return {};
  const auto a = ClassifyHello(offer), b = ClassifyHello(answer);
  const bool stable_pair =
      allow_stable_pair && offer["mode"] == "pool-wide-retry" &&
      a == PunchMapping::StableObserved && b == PunchMapping::StableObserved;
  bool anchor_offer;
  if (stable_pair ||
      (a == PunchMapping::StableObserved &&
       b == PunchMapping::DependentObserved))
    anchor_offer = true;
  else if (b == PunchMapping::StableObserved &&
           a == PunchMapping::DependentObserved)
    anchor_offer = false;
  else
    return {};
  auto budget = offer["budget"];
  for (auto it = budget.begin(); it != budget.end(); ++it) {
    const auto x = it.value().get<uint32_t>(),
               y = answer["budget"][it.key()].get<uint32_t>();
    it.value() =
        it.key() == "ice_finish_reserve_ms" ? std::max(x, y) : std::min(x, y);
  }
  const auto remaining = std::min(offer["remaining_ms"].get<uint32_t>(),
                                  answer["remaining_ms"].get<uint32_t>());
  const auto reserve = budget["ice_finish_reserve_ms"].get<uint32_t>();
  // Leave room for bounded control retries/allocation; local clocks still own
  // the actual finish deadline, so this is not permission to extend a window.
  if (remaining <= reserve + 3000) return {};
  const auto duration = std::min(budget["round_duration_ms"].get<uint32_t>(),
                                 remaining - reserve - 3000);
  const auto& anchor = anchor_offer ? offer : answer;
  const auto& pool = anchor_offer ? answer : offer;
  Json plan = {{"anchor", anchor_offer ? "offer" : "answer"},
               {"anchor_endpoint",
                {{"ip", anchor["samples"][0]["ip"]},
                 {"port", anchor["samples"][0]["port"]}}},
               {"peer_ip", pool["samples"][0]["ip"]},
               {"budget", budget},
               {"duration_ms", duration},
               {"offer_hello", Digest(ControlPayload(Kind::Hello, offer))},
               {"answer_hello", Digest(ControlPayload(Kind::Hello, answer))}};
  if (stable_pair) plan["max_attempts"] = 1;
  return ControlPayload(Kind::Prepare, plan).empty()
             ? std::nullopt
             : std::optional<Json>(plan);
}
namespace {
std::vector<PunchCandidateGroup> ParseHelloGroups(const Json& h) {
  std::set<std::string> stun_verified_v6_ips;
  if (h.contains("samples") && h["samples"].is_array()) {
    for (const auto& s : h["samples"]) {
      if (s.contains("ip") && s["ip"].is_string()) {
        const std::string sip = s["ip"].get<std::string>();
        if (DetectIpFamily(sip) == 6 && IsGlobalIpv6ForPunch(sip)) {
          stun_verified_v6_ips.insert(sip);
        }
      }
    }
  }
  std::vector<PunchCandidateGroup> groups;
  for (const auto& c : h["candidates"]) {
    PunchCandidateGroup g;
    g.mapped_ip = c["ip"].get<std::string>();
    g.mapped_port = c["port"].get<uint16_t>();
    g.local_ip = c["local_ip"].get<std::string>();
    g.local_port = c["local_port"].get<uint16_t>();
    g.addr_family = c["family"].get<uint8_t>();
    if (!IsPublicAddressForPunch(g.mapped_ip) ||
        DetectIpFamily(g.mapped_ip) != g.addr_family ||
        IsDisallowedSpecialIp(g.local_ip)) {
      continue;
    }
    g.socket = c["socket"].get<uint64_t>();
    g.foundation = c["foundation"].get<std::string>();
    g.nat_type = ParseNatType(c["nat"].get<std::string>());
    if (c.contains("filter") && c["filter"].is_string()) {
      g.nat_filter = ParseNatFilterType(c["filter"].get<std::string>());
    }
    if (c.contains("extra_ips") && c["extra_ips"].is_array()) {
      for (const auto& eip : c["extra_ips"]) {
        if (eip.is_string() && g.extra_ips.size() < 15) {
          const auto extra = eip.get<std::string>();
          if (IsPublicAddressForPunch(extra) &&
              DetectIpFamily(extra) == g.addr_family &&
              extra != g.mapped_ip &&
              std::find(g.extra_ips.begin(), g.extra_ips.end(), extra) ==
                  g.extra_ips.end()) {
            g.extra_ips.push_back(extra);
          }
        }
      }
    }
    g.port_step = c["step"].get<int>();
    g.port_jitter = c["jitter"].get<int>();
    g.nic_cost = c["cost"].get<uint32_t>();
    g.ipv6_verified =
        (g.addr_family == 6 && stun_verified_v6_ips.count(g.mapped_ip) > 0);
    groups.push_back(std::move(g));
  }
  return groups;
}
}  // namespace

std::vector<PunchCandidateGroup> ParseHelloCandidateGroups(const Json& h) {
  if (!IsV2Hello(h)) return {};
  return ParseHelloGroups(h);
}

std::optional<Json> MakePunchPlanV2(const Json& offer, const Json& answer,
                                    size_t pair_index, uint32_t epoch_index) {
  if (!IsV2Hello(offer) || !IsV2Hello(answer) ||
      ControlPayload(Kind::Hello, offer).empty() ||
      ControlPayload(Kind::Hello, answer).empty())
    return {};
  const auto offer_groups = ParseHelloGroups(offer);
  const auto answer_groups = ParseHelloGroups(answer);
  const auto ranked = RankPunchPairs(offer_groups, answer_groups, true);
  if (ranked.empty()) return {};
  const auto& chosen = ranked[pair_index % ranked.size()];

  auto budget = offer["budget"];
  for (auto it = budget.begin(); it != budget.end(); ++it) {
    const auto x = it.value().get<uint32_t>();
    const auto y = answer["budget"][it.key()].get<uint32_t>();
    it.value() =
        it.key() == "ice_finish_reserve_ms" ? std::max(x, y) : std::min(x, y);
  }
  const auto min_v2 = [&](const char* key) {
    return std::min(offer["v2_budget"][key].get<uint32_t>(),
                    answer["v2_budget"][key].get<uint32_t>());
  };
  const auto remaining = std::min(offer["remaining_ms"].get<uint32_t>(),
                                  answer["remaining_ms"].get<uint32_t>());
  const auto reserve = budget["ice_finish_reserve_ms"].get<uint32_t>();
  if (remaining <= reserve + 1000) return {};
  const auto duration = std::min(min_v2("dur"), remaining - reserve);
  const uint32_t swap_epochs = min_v2("swap");

  std::string anchor = "offer";
  std::string offer_role = "anchor";
  std::string answer_role = "pool";
  bool dual_pool = false;
  bool allow_new_remote = false;
  uint32_t pool_size = min_v2("pool");
  uint32_t target_ports = min_v2("ports");
  uint32_t linear_ports = min_v2("lin");
  uint32_t pool_rotate_ms = min_v2("rot");
  uint32_t port_reroll_ms = min_v2("reroll");
  uint32_t stagger_ms = min_v2("stag");
  uint32_t verify_timeout_ms = min_v2("ver");
  uint32_t epoch_ms = min_v2("epoch");

  bool has_ipv4_pair = false;
  for (const auto& rp : ranked) {
    if (rp.offer.addr_family == 4) {
      has_ipv4_pair = true;
      break;
    }
  }

  switch (chosen.strategy) {
    case PunchStrategy::DirectIpv6:
      anchor = chosen.offer_is_anchor ? "offer" : "answer";
      offer_role = "direct";
      answer_role = "direct";
      dual_pool = false;
      allow_new_remote = true;
      pool_size = 1;
      target_ports = 1;
      linear_ports = 0;
      stagger_ms = 0;
      // Happy-Eyeballs dual-stack protection (D1): never starve IPv4 for 20s
      // behind an unverified global IPv6 candidate blackhole. Keep wire
      // epoch_ms >= 2000 for strict backward compatibility with older peers'
      // Kind::Prepare schema [2000, 60000]; PunchRuntime locally caps
      // unverified DirectIpv6 lead epoch at 1500ms in Tick().
      if (!chosen.offer.ipv6_verified || !chosen.answer.ipv6_verified) {
        epoch_ms = std::min<uint32_t>(epoch_ms, 2000u);
      } else if (has_ipv4_pair) {
        epoch_ms = std::min<uint32_t>(epoch_ms, 3000u);
      }
      break;
    case PunchStrategy::NoneAny:
      anchor = chosen.offer_is_anchor ? "offer" : "answer";
      offer_role = "direct";
      answer_role = "direct";
      dual_pool = false;
      allow_new_remote = true;
      pool_size = 1;
      target_ports = 1;
      linear_ports = 0;
      stagger_ms = 0;
      break;
    case PunchStrategy::ConeLinear:
      anchor = chosen.offer_is_anchor ? "offer" : "answer";
      offer_role = chosen.offer_is_anchor ? "anchor" : "pool";
      answer_role = chosen.offer_is_anchor ? "pool" : "anchor";
      dual_pool = false;
      allow_new_remote = true;
      pool_size = min_v2("pool");
      target_ports = min_v2("ports");
      linear_ports = min_v2("lin");
      break;
    case PunchStrategy::ConeRandom:
      anchor = chosen.offer_is_anchor ? "offer" : "answer";
      offer_role = chosen.offer_is_anchor ? "anchor" : "pool";
      answer_role = chosen.offer_is_anchor ? "pool" : "anchor";
      dual_pool = false;
      allow_new_remote = true;
      pool_size = min_v2("pool");
      target_ports = min_v2("ports");
      linear_ports = 0;
      break;
    case PunchStrategy::ConeCone: {
      // Complementary roles swap every `swap_epochs` epochs (default 5 epochs = 100s).
      const bool swapped = ((epoch_index / swap_epochs) & 1u) != 0;
      const bool offer_anchor = !swapped;
      anchor = offer_anchor ? "offer" : "answer";
      offer_role = offer_anchor ? "anchor" : "pool";
      answer_role = offer_anchor ? "pool" : "anchor";
      dual_pool = false;
      allow_new_remote = true;
      pool_size = min_v2("cc_sock");
      target_ports = min_v2("cc_port");
      linear_ports = 0;
      pool_rotate_ms = min_v2("epoch");
      port_reroll_ms = std::max<uint32_t>(5000, min_v2("epoch") / 2);
      stagger_ms = 0;
      break;
    }
    case PunchStrategy::LinearLinear:
      anchor = "dual";
      offer_role = "dual-linear";
      answer_role = "dual-linear";
      dual_pool = true;
      allow_new_remote = true;
      pool_size = min_v2("ll_sock");
      target_ports = min_v2("sym_port");
      // Provide wider predicted target window for sliding-window cross-matrix
      // (+/- [0..W] offsets) to absorb background NAT port drift.
      linear_ports = std::min<uint32_t>(
          256u, std::max<uint32_t>(min_v2("ll_sock") + 16u, min_v2("lin")));
      stagger_ms = 0;
      verify_timeout_ms = min_v2("sver");
      break;
    case PunchStrategy::LinearRandom: {
      // Asymmetric Linear <-> Random roles (A1):
      // - Random side ("dual-linear") runs multi-socket burst against Linear
      //   peer's base + k*step +/- jitter prediction window.
      // - Linear side ("dual-random") probes Random peer's observed ports +
      //   adjacent golden neighborhood + stratified birthday band.
      anchor = "dual";
      const bool offer_is_linear = chosen.offer_is_anchor;
      offer_role = offer_is_linear ? "dual-random" : "dual-linear";
      answer_role = offer_is_linear ? "dual-linear" : "dual-random";
      dual_pool = true;
      allow_new_remote = true;
      pool_size = min_v2("sym_port");
      target_ports = min_v2("sym_port");
      linear_ports = std::min<uint32_t>(256u, std::max<uint32_t>(min_v2("lin"), 64u));
      stagger_ms = 0;
      verify_timeout_ms = min_v2("sver");
      break;
    }
    case PunchStrategy::RandomRandom:
      anchor = "dual";
      offer_role = "dual-random";
      answer_role = "dual-random";
      dual_pool = true;
      allow_new_remote = true;
      pool_size = min_v2("sym_port");
      target_ports = min_v2("sym_port");
      linear_ports = 0;
      stagger_ms = 0;
      verify_timeout_ms = min_v2("sver");
      break;
    case PunchStrategy::None:
    default:
      return {};
  }

  const auto& anchor_group =
      (anchor == "answer") ? chosen.answer : chosen.offer;
  const auto& peer_group = (anchor == "answer") ? chosen.offer : chosen.answer;

  Json plan = {
      {"strategy", PunchStrategyName(chosen.strategy)},
      {"anchor", anchor},
      {"anchor_endpoint",
       {{"ip", anchor_group.mapped_ip}, {"port", anchor_group.mapped_port}}},
      {"peer_ip", peer_group.mapped_ip},
      {"offer_endpoint",
       {{"ip", chosen.offer.mapped_ip}, {"port", chosen.offer.mapped_port}}},
      {"answer_endpoint",
       {{"ip", chosen.answer.mapped_ip}, {"port", chosen.answer.mapped_port}}},
      {"offer_local",
       {{"ip", chosen.offer.local_ip}, {"port", chosen.offer.local_port}}},
      {"answer_local",
       {{"ip", chosen.answer.local_ip}, {"port", chosen.answer.local_port}}},
      {"offer_role", offer_role},
      {"answer_role", answer_role},
      {"dual_pool", dual_pool},
      {"allow_new_remote", allow_new_remote},
      {"offer_port_step", chosen.offer.port_step},
      {"answer_port_step", chosen.answer.port_step},
      {"offer_port_jitter", chosen.offer.port_jitter},
      {"answer_port_jitter", chosen.answer.port_jitter},
      {"pool_size", pool_size},
      {"target_port_count", target_ports},
      {"linear_port_count", linear_ports},
      {"probe_pps", min_v2("pps")},
      {"epoch_ms", epoch_ms},
      {"pool_rotate_ms", pool_rotate_ms},
      {"port_reroll_ms", port_reroll_ms},
      {"linear_fallback_ms", min_v2("fb")},
      {"stagger_ms", stagger_ms},
      {"swap_epochs", swap_epochs},
      {"verify_timeout_ms", verify_timeout_ms},
      {"probe_packet_budget", min_v2("pkts")},
      {"promoted_endpoint_limit", min_v2("prom")},
      {"addr_family", chosen.offer.addr_family},
      {"reserve_ms", reserve},
      {"burst", budget["burst_packets"].get<uint32_t>()},
      {"duration_ms", duration},
      {"offer_hello", Digest(ControlPayload(Kind::Hello, offer))},
      {"answer_hello", Digest(ControlPayload(Kind::Hello, answer))}};
  if (!chosen.offer.extra_ips.empty()) {
    plan["offer_extra_ips"] = chosen.offer.extra_ips;
  }
  if (!chosen.answer.extra_ips.empty()) {
    plan["answer_extra_ips"] = chosen.answer.extra_ips;
  }
  if (chosen.offer.nat_filter != NatFilterType::Unknown) {
    plan["offer_filter"] = NatFilterTypeName(chosen.offer.nat_filter);
  }
  if (chosen.answer.nat_filter != NatFilterType::Unknown) {
    plan["answer_filter"] = NatFilterTypeName(chosen.answer.nat_filter);
  }
  if (ControlPayload(Kind::Prepare, plan).empty()) {
    for (size_t cap : {size_t{12}, size_t{8}, size_t{3}}) {
      if (!ControlPayload(Kind::Prepare, plan).empty()) break;
      for (const char* k : {"offer_extra_ips", "answer_extra_ips"}) {
        if (plan.contains(k) && plan[k].is_array() && plan[k].size() > cap) {
          plan[k].erase(plan[k].begin() + static_cast<std::ptrdiff_t>(cap),
                        plan[k].end());
        }
      }
    }
    if (ControlPayload(Kind::Prepare, plan).empty()) {
      plan.erase("offer_extra_ips");
      plan.erase("answer_extra_ips");
    }
  }
  return ControlPayload(Kind::Prepare, plan).empty()
             ? std::nullopt
             : std::optional<Json>(plan);
}
std::vector<uint16_t> GenerateLinearPredictedPorts(
    uint16_t base_port, int step, int jitter, size_t count,
    const std::set<uint16_t>& exclude) {
  std::vector<uint16_t> out;
  if (!base_port || !count) return out;
  const int effective_step = (step != 0 && std::abs(step) <= 1024) ? step : 1;
  std::set<uint16_t> seen = exclude;
  auto push_if_valid = [&](int64_t port) {
    if (out.size() >= count) return;
    const uint16_t p = WrapPredictedPort(port, 1024, 65535);
    if (seen.insert(p).second) out.push_back(p);
  };
  for (size_t k = 1; k <= count * 2 && out.size() < count; ++k) {
    const int64_t predicted = static_cast<int64_t>(base_port) +
                              static_cast<int64_t>(effective_step) *
                                  static_cast<int64_t>(k);
    push_if_valid(predicted);
    // When quasi-linear jitter was observed, include tight neighbors around early predictions.
    if (jitter > 0 && k <= 12) {
      for (int j = 1; j <= jitter && out.size() < count; ++j) {
        push_if_valid(predicted + j);
        push_if_valid(predicted - j);
      }
    }
  }
  return out;
}
std::vector<uint16_t> BuildGoldenNeighborhoodPorts(
    const std::vector<uint16_t>& base_ports,
    const std::set<uint16_t>& exclude, size_t max_ports) {
  std::vector<uint16_t> out;
  if (base_ports.empty() || max_ports == 0) return out;
  std::vector<uint16_t> unique_bases;
  for (uint16_t p : base_ports) {
    if (p < 1024) continue;
    if (std::find(unique_bases.begin(), unique_bases.end(), p) ==
        unique_bases.end()) {
      unique_bases.push_back(p);
      if (unique_bases.size() >= 4) break;
    }
  }
  if (unique_bases.empty()) return out;
  std::set<uint16_t> seen = exclude;
  auto emit_offset = [&](int offset) {
    for (uint16_t base : unique_bases) {
      if (out.size() >= max_ports) return;
      const uint16_t port =
          WrapPredictedPort(static_cast<int64_t>(base) + offset, 1024, 65535);
      if (seen.insert(port).second) {
        out.push_back(port);
      }
    }
  };
  // Wave 1: highest-probability small offsets (+1..+8 and -1..-2).
  static constexpr int kWave1[] = {1, 2, 3, 4, -1, 5, 6, 7, 8, -2};
  for (int off : kWave1) {
    emit_offset(off);
    if (out.size() >= max_ports) return out;
  }
  // Wave 2: wider forward drift (+9..+32) and backward drift (-3..-8).
  for (int off = 9; off <= 32 && out.size() < max_ports; ++off) {
    emit_offset(off);
  }
  for (int off = -3; off >= -8 && out.size() < max_ports; --off) {
    emit_offset(off);
  }
  return out;
}

bool SecurePunchRandom(uint32_t& value) {
  return RAND_bytes(reinterpret_cast<unsigned char*>(&value), sizeof(value)) ==
         1;
}
std::vector<uint16_t> SamplePunchPorts(size_t count,
                                       const std::set<uint16_t>& exclude,
                                       const PunchRandom& random) {
  if (!count || count > 1024 || !random) return {};
  std::vector<uint16_t> ports;
  for (uint32_t p = 1024; p <= 65535; ++p)
    if (!exclude.count(static_cast<uint16_t>(p)))
      ports.push_back(static_cast<uint16_t>(p));
  if (count > ports.size()) return {};
  for (size_t i = 0; i < count; ++i) {
    const uint64_t bound = ports.size() - i, range = uint64_t{1} << 32;
    const uint64_t limit = range - range % bound;
    uint32_t value = 0;
    bool accepted = false;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
      if (!random(value)) return {};
      if (value < limit) {
        accepted = true;
        break;
      }
    }
    if (!accepted) return {};
    std::swap(ports[i], ports[i + value % bound]);
  }
  ports.resize(count);
  // Sort only the sampled subset: preserve random coverage of the full range
  // while probing its discrete ports in ascending order.
  std::sort(ports.begin(), ports.end());
  return ports;
}
const char* PortAllocationBandName(PortAllocationBand band) {
  switch (band) {
    case PortAllocationBand::CgnatPba:
      return "cgnat-pba";
    case PortAllocationBand::LinuxEphemeral:
      return "linux-ephemeral";
    case PortAllocationBand::IanaEphemeral:
      return "iana-ephemeral";
    case PortAllocationBand::FullRange:
      return "full-range";
    case PortAllocationBand::Unknown:
    default:
      return "unknown";
  }
}
PortAllocationBand InferPortAllocationBand(
    const std::vector<uint16_t>& observed_ports, uint16_t* out_center,
    uint16_t* out_span) {
  std::set<uint16_t> unique_ports;
  for (uint16_t p : observed_ports) {
    if (p >= 1024) unique_ports.insert(p);
  }
  if (unique_ports.empty()) {
    if (out_center) *out_center = 0;
    if (out_span) *out_span = 0;
    return PortAllocationBand::Unknown;
  }
  const uint16_t min_p = *unique_ports.begin();
  const uint16_t max_p = *unique_ports.rbegin();
  const uint16_t span = static_cast<uint16_t>(max_p - min_p);
  uint64_t sum = 0;
  for (uint16_t p : unique_ports) sum += p;
  const uint16_t avg = static_cast<uint16_t>(sum / unique_ports.size());
  if (unique_ports.size() >= 2 && span <= 4096) {
    if (out_center) {
      *out_center =
          static_cast<uint16_t>((uint32_t(min_p) + uint32_t(max_p)) / 2u);
    }
    if (out_span) *out_span = span;
    return PortAllocationBand::CgnatPba;
  }
  if (out_center) *out_center = avg;
  if (out_span) *out_span = span;
  if (min_p >= 49152) {
    return PortAllocationBand::IanaEphemeral;
  }
  if (min_p >= 32768 && max_p <= 60999) {
    return PortAllocationBand::LinuxEphemeral;
  }
  return PortAllocationBand::FullRange;
}
namespace {
bool SampleFromPortRange(uint16_t lo, uint16_t hi, size_t want,
                         std::set<uint16_t>& used, const PunchRandom& random,
                         std::vector<uint16_t>& out) {
  if (!want || lo > hi) return true;
  const uint16_t clamped_lo = std::max<uint16_t>(1024, lo);
  if (clamped_lo > hi) return true;
  std::vector<uint16_t> pool;
  pool.reserve(static_cast<size_t>(hi - clamped_lo) + 1u);
  for (uint32_t p = clamped_lo; p <= hi; ++p) {
    const auto port = static_cast<uint16_t>(p);
    if (!used.count(port)) pool.push_back(port);
  }
  const size_t take = std::min(want, pool.size());
  for (size_t i = 0; i < take; ++i) {
    const uint64_t bound = pool.size() - i;
    const uint64_t range = uint64_t{1} << 32;
    const uint64_t limit = range - range % bound;
    uint32_t value = 0;
    bool accepted = false;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
      if (!random(value)) return false;
      if (value < limit) {
        accepted = true;
        break;
      }
    }
    if (!accepted) return false;
    std::swap(pool[i], pool[i + value % bound]);
    out.push_back(pool[i]);
    used.insert(pool[i]);
  }
  return true;
}
}  // namespace
std::vector<uint16_t> SamplePunchPortsStratified(
    size_t count, const std::vector<uint16_t>& observed_ports,
    const std::set<uint16_t>& exclude, const PunchRandom& random,
    PortAllocationBand* out_band) {
  if (!count || count > 1024 || !random) {
    if (out_band) *out_band = PortAllocationBand::Unknown;
    return {};
  }
  if (observed_ports.empty()) {
    if (out_band) *out_band = PortAllocationBand::FullRange;
    return SamplePunchPorts(count, exclude, random);
  }
  uint16_t center = 0;
  uint16_t span = 0;
  const PortAllocationBand band =
      InferPortAllocationBand(observed_ports, &center, &span);
  if (band == PortAllocationBand::Unknown) {
    if (out_band) *out_band = PortAllocationBand::FullRange;
    return SamplePunchPorts(count, exclude, random);
  }
  if (out_band) *out_band = band;

  auto clamp_port = [](int32_t p) -> uint16_t {
    return static_cast<uint16_t>(
        std::max<int32_t>(1024, std::min<int32_t>(65535, p)));
  };

  std::set<uint16_t> used = exclude;
  std::vector<uint16_t> out;
  out.reserve(count);

  // Tier 1 (CGNAT PBA / Local Cluster): placed first so probes hit high-density
  // ISP PBA windows before expanding to wider ephemeral/full bands.
  if (band == PortAllocationBand::CgnatPba) {
    const size_t tier1_budget = std::min(count, (count * 60 + 50) / 100);
    const size_t tight_budget = (tier1_budget + 1) / 2;
    const size_t before_t1 = out.size();
    if (!SampleFromPortRange(clamp_port(int32_t(center) - 256),
                             clamp_port(int32_t(center) + 256), tight_budget,
                             used, random, out))
      return {};
    const int32_t pba_radius = std::max<int32_t>(512, span);
    const size_t rem_pba =
        (out.size() - before_t1 < tier1_budget)
            ? (tier1_budget - (out.size() - before_t1))
            : 0;
    if (!SampleFromPortRange(clamp_port(int32_t(center) - pba_radius),
                             clamp_port(int32_t(center) + pba_radius), rem_pba,
                             used, random, out))
      return {};
    const int32_t wide_radius = std::max<int32_t>(1024, span);
    const size_t rem_wide =
        (out.size() - before_t1 < tier1_budget)
            ? (tier1_budget - (out.size() - before_t1))
            : 0;
    if (!SampleFromPortRange(clamp_port(int32_t(center) - wide_radius),
                             clamp_port(int32_t(center) + wide_radius),
                             rem_wide, used, random, out))
      return {};
  } else {
    const size_t tier1_budget = std::min(count, (count * 30 + 50) / 100);
    if (!SampleFromPortRange(clamp_port(int32_t(center) - 1024),
                             clamp_port(int32_t(center) + 1024), tier1_budget,
                             used, random, out))
      return {};
  }

  // Tier 2 (OS/NAT Ephemeral Band)
  if (out.size() < count) {
    const size_t remaining = count - out.size();
    if (band == PortAllocationBand::LinuxEphemeral ||
        (band == PortAllocationBand::CgnatPba && center >= 32768 &&
         center <= 60999)) {
      const size_t pct = (band == PortAllocationBand::LinuxEphemeral) ? 50 : 25;
      const size_t tier2_budget = std::min(remaining, (count * pct) / 100);
      if (!SampleFromPortRange(32768, 60999, tier2_budget, used, random, out))
        return {};
    } else if (band == PortAllocationBand::IanaEphemeral ||
               (band == PortAllocationBand::CgnatPba && center >= 49152)) {
      const size_t pct = (band == PortAllocationBand::IanaEphemeral) ? 50 : 25;
      const size_t tier2_budget = std::min(remaining, (count * pct) / 100);
      if (!SampleFromPortRange(49152, 65535, tier2_budget, used, random, out))
        return {};
    }
  }

  // Tier 3 (Full Range Fallback)
  if (out.size() < count) {
    const size_t remaining = count - out.size();
    if (!SampleFromPortRange(1024, 65535, remaining, used, random, out))
      return {};
  }

  if (out.size() != count) return {};
  return out;
}
std::vector<uint16_t> SampleAlignedPbaBlockPorts(
    uint16_t base_port, size_t block256_count, size_t block512_count,
    const std::set<uint16_t>& exclude, const PunchRandom& random) {
  if (base_port < 1024 || (!block256_count && !block512_count) || !random) {
    return {};
  }
  std::set<uint16_t> used = exclude;
  std::vector<uint16_t> out;
  out.reserve(block256_count + block512_count);
  if (block256_count > 0) {
    const uint32_t aligned256 = static_cast<uint32_t>(base_port) & ~255u;
    const uint16_t lo256 = static_cast<uint16_t>(std::max<uint32_t>(1024u, aligned256));
    const uint16_t hi256 = static_cast<uint16_t>(std::min<uint32_t>(65535u, aligned256 + 255u));
    if (!SampleFromPortRange(lo256, hi256, block256_count, used, random, out)) {
      return {};
    }
  }
  if (block512_count > 0) {
    const uint32_t aligned512 = static_cast<uint32_t>(base_port) & ~511u;
    const uint16_t lo512 = static_cast<uint16_t>(std::max<uint32_t>(1024u, aligned512));
    const uint16_t hi512 = static_cast<uint16_t>(std::min<uint32_t>(65535u, aligned512 + 511u));
    if (!SampleFromPortRange(lo512, hi512, block512_count, used, random, out)) {
      return {};
    }
  }
  return out;
}
PunchDeadlines MakePunchDeadlines(int64_t now, int64_t original,
                                  uint32_t duration, uint32_t reserve) {
  if (now < 0 || original <= now || original - now <= reserve || !duration ||
      duration > 15000 || reserve < 3000 || reserve > 15000)
    return {};
  const auto probe =
      now + std::min<int64_t>(duration, original - now - reserve);
  return {probe, std::min<int64_t>(original, probe + reserve)};
}
PunchDeadlines MakePunchDeadlinesV2(int64_t now, int64_t original,
                                    uint32_t duration, uint32_t reserve) {
  if (now < 0 || original <= now || original - now <= reserve || !duration ||
      duration > 300000 || reserve < 1000 || reserve > 15000)
    return {};
  const auto probe =
      now + std::min<int64_t>(duration, original - now - reserve);
  return {probe, std::min<int64_t>(original, probe + reserve)};
}
PunchTokenBucket::PunchTokenBucket(uint32_t rate, uint32_t burst, int64_t now)
    : rate_(rate), burst_(burst), tokens_(int64_t(burst) * 1000), last_(now) {}
bool PunchTokenBucket::Available(int64_t now) {
  if (now < last_) return false;
  const auto elapsed = std::min<int64_t>(now - last_, 1000 * int64_t(burst_));
  tokens_ =
      std::min<int64_t>(int64_t(burst_) * 1000, tokens_ + elapsed * rate_);
  last_ = now;
  return tokens_ >= 1000;
}
bool PunchTokenBucket::Take(int64_t now) {
  if (!Available(now)) return false;
  tokens_ -= 1000;
  return true;
}
std::optional<size_t> PunchRoundRobin::Peek(int64_t now) {
  if (done() || now < round_start_) return {};
  return index_;
}
void PunchRoundRobin::Commit(int64_t now) {
  if (!Peek(now)) return;
  if (index_ == 0) round_start_ = now;
  if (++index_ == count_) {
    index_ = 0;
    ++round_;
    round_start_ = std::max(round_start_ + 1000, now);
  }
}
}  // namespace minirtc
