/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PUNCH_SCHEDULER_H_
#define _PUNCH_SCHEDULER_H_

#include <algorithm>
#include <set>

#include "nat_traversal.h"
#include "punch_config.h"
#include "punch_protocol.h"
#include "stun_probe.h"

namespace minirtc {
struct PunchMappingSample {
  uint64_t socket = 0, generation = 0;
  std::string server_ip, mapped_ip;
  uint16_t server_port = 0, mapped_port = 0;
  int64_t received_ms = 0;
  uint32_t sequence = 0;
};
struct PunchMappingSnapshot {
  uint64_t socket = 0, generation = 0;
  std::string local_ip, foundation;
  uint16_t local_port = 0;
  uint32_t component = 1;
  std::vector<PunchMappingSample> samples;
  // v2 metadata (default-initialized for full v1 compatibility)
  NicKind nic_kind = NicKind::Unknown;
  uint32_t nic_cost = 30;
  uint8_t addr_family = 4;
  NatFilterType nat_filter = NatFilterType::Unknown;
  bool cross_socket_linear_confirmed = false;
  int cross_socket_step = 0;
  int cross_socket_jitter = 0;
  bool single_sample_fallback = false;
  uint16_t fresh_mapped_port = 0;
  std::vector<std::string> extra_ips;
  bool ipv6_verified = false;
};

struct PunchTcpHelloInfo {
  TcpNatType nat_type = TcpNatType::Unknown;
  std::string ip;
  uint16_t port = 0;
  std::vector<std::string> extra_ips;
  int32_t port_step = 0;
  bool valid() const { return !ip.empty() && port != 0; }
};
enum class PunchMapping { Unknown, StableObserved, DependentObserved };

enum class PunchStrategy : uint8_t {
  None = 0,
  NoneAny = 1,
  DirectIpv6 = 2,
  ConeLinear = 3,
  ConeRandom = 4,
  ConeCone = 5,
  LinearLinear = 6,
  LinearRandom = 7,
  RandomRandom = 8,
};

const char* PunchStrategyName(PunchStrategy s);
PunchStrategy ParsePunchStrategy(const std::string& name);
uint32_t StrategyNatPenalty(PunchStrategy s);

struct PunchCandidateGroup {
  uint64_t socket = 0;
  std::string local_ip, foundation;
  uint16_t local_port = 0;
  std::string mapped_ip;
  uint16_t mapped_port = 0;
  NatType nat_type = NatType::Unknown;
  NatFilterType nat_filter = NatFilterType::Unknown;
  int port_step = 0;
  int port_jitter = 0;
  uint8_t addr_family = 4;
  uint32_t nic_cost = 30;
  std::vector<std::string> extra_ips;
  bool ipv6_verified = false;
};

struct RankedPunchPair {
  PunchCandidateGroup offer;
  PunchCandidateGroup answer;
  PunchStrategy strategy = PunchStrategy::None;
  bool offer_is_anchor = true;
  uint32_t score = 0;
};

PunchMapping ClassifyPunchMapping(const PunchMappingSnapshot&,
                                  uint64_t generation, int64_t now_ms,
                                  uint32_t max_age_ms = 15000);
NatMappingAnalysis AnalyzePunchSnapshot(const PunchMappingSnapshot&,
                                        uint64_t generation, int64_t now_ms,
                                        uint32_t max_age_ms = 60000,
                                        bool allow_ipv6 = true);
// Prefer the selected ICE base, then another UDP base on the same local IP.
// With no usable observation on that path, prefer a stable mapping. Expired
// samples are removed from the returned copy; source observations stay intact.
std::optional<PunchMappingSnapshot> SelectPunchMapping(
    const std::vector<PunchMappingSnapshot>& snapshots,
    const std::string& selected_local_ip, uint16_t selected_local_port,
    uint64_t generation, int64_t now_ms, uint32_t max_age_ms = 15000);
// Select up to max_groups best snapshots across NICs/address families for v2 multi-NIC pairing.
std::vector<PunchCandidateGroup> CollectPunchCandidateGroups(
    const std::vector<PunchMappingSnapshot>& snapshots,
    const std::string& selected_local_ip, uint64_t generation, int64_t now_ms,
    uint32_t max_age_ms = 60000, bool allow_ipv6 = true,
    size_t max_groups = 4);
// Deterministic multi-NIC & NAT-pair ranking for zero-extra-signaling agreement.
std::vector<RankedPunchPair> RankPunchPairs(
    const std::vector<PunchCandidateGroup>& offer_groups,
    const std::vector<PunchCandidateGroup>& answer_groups,
    bool allow_ipv6 = true);
// Extract parsed v2 candidate groups from a validated PunchHelloV2 payload.
std::vector<PunchCandidateGroup> ParseHelloCandidateGroups(
    const punch::Json& hello);
punch::Json PunchBudgetJson(const PunchConfig&);
punch::Json PunchV2BudgetJson(const PunchConfig&);
std::optional<punch::Json> PunchHello(const PunchMappingSnapshot&,
                                      const PunchConfig&, uint64_t generation,
                                      int64_t now_ms, int64_t remaining_ms,
                                      bool retry = false);
std::optional<punch::Json> PunchHelloV2(
    const std::vector<PunchMappingSnapshot>& snapshots, const PunchConfig&,
    uint64_t generation, int64_t now_ms, int64_t remaining_ms,
    const std::string& selected_local_ip = {},
    const PunchTcpHelloInfo* tcp_info = nullptr,
    bool local_udp_blocked = false);
// Inputs are already schema/authentication checked. Agreement is deterministic
// from both HELLOs; each endpoint still enforces its own actual deadline.
std::optional<punch::Json> MakePunchPlan(const punch::Json& offer,
                                         const punch::Json& answer,
                                         bool allow_stable_pair = false);
std::optional<punch::Json> MakePunchPlanV2(const punch::Json& offer,
                                           const punch::Json& answer,
                                           size_t pair_index = 0,
                                           uint32_t epoch_index = 0);
using PunchRandom = std::function<bool(uint32_t&)>;
enum class PortAllocationBand : uint8_t {
  Unknown = 0,
  CgnatPba = 1,        // Observed samples clustered within <= 4096 port span (ISP PBA block)
  LinuxEphemeral = 2,  // All observed samples in [32768, 60999]
  IanaEphemeral = 3,   // All observed samples in [49152, 65535]
  FullRange = 4,       // Spread across [1024, 65535]
};
const char* PortAllocationBandName(PortAllocationBand band);
PortAllocationBand InferPortAllocationBand(
    const std::vector<uint16_t>& observed_ports,
    uint16_t* out_center = nullptr,
    uint16_t* out_span = nullptr);
// Uniform sampling without replacement from unexcluded ports in 1024..65535;
// return the randomly chosen subset in ascending order for probe scheduling.
std::vector<uint16_t> SamplePunchPorts(size_t count,
                                       const std::set<uint16_t>& exclude,
                                       const PunchRandom& random);
// Stratified adaptive sampling prioritizing observed CGNAT PBA clusters and
// OS/NAT ephemeral port bands before falling back to full range [1024, 65535].
// Preserves priority ordering (Tier 1 cluster -> Tier 2 band -> Tier 3 full).
std::vector<uint16_t> SamplePunchPortsStratified(
    size_t count,
    const std::vector<uint16_t>& observed_ports,
    const std::set<uint16_t>& exclude,
    const PunchRandom& random,
    PortAllocationBand* out_band = nullptr);
// Sample ports uniformly without replacement from the 256-port and 512-port
// power-of-two aligned CGNAT PBA blocks containing `base_port`.
std::vector<uint16_t> SampleAlignedPbaBlockPorts(
    uint16_t base_port, size_t block256_count, size_t block512_count,
    const std::set<uint16_t>& exclude, const PunchRandom& random);
// Linear port prediction for LinearSymmetric NATs: last + k * step (+ jitter neighbors).
std::vector<uint16_t> GenerateLinearPredictedPorts(
    uint16_t base_port, int step, int jitter, size_t count,
    const std::set<uint16_t>& exclude);
// Priority neighborhood around observed SRFLX/PRFLX ports (+1..+32, -1..-8)
// to catch quasi-linear & multi-egress enterprise NAT offsets before random spraying.
std::vector<uint16_t> BuildGoldenNeighborhoodPorts(
    const std::vector<uint16_t>& base_ports,
    const std::set<uint16_t>& exclude, size_t max_ports = 80);
bool SecurePunchRandom(uint32_t& value);
struct PunchDeadlines {
  int64_t probe = 0, finish = 0;
};
PunchDeadlines MakePunchDeadlines(int64_t now_ms, int64_t original_deadline_ms,
                                  uint32_t duration_ms, uint32_t reserve_ms);
PunchDeadlines MakePunchDeadlinesV2(int64_t now_ms,
                                    int64_t original_deadline_ms,
                                    uint32_t duration_ms, uint32_t reserve_ms);
class PunchTokenBucket {
 public:
  PunchTokenBucket(uint32_t rate, uint32_t burst, int64_t now_ms);
  bool Available(int64_t now_ms);
  bool CanSpend(int64_t now_ms) const {
    if (now_ms < last_) return false;
    const auto elapsed =
        std::min<int64_t>(now_ms - last_, 1000 * int64_t(burst_));
    const int64_t projected = std::min<int64_t>(
        int64_t(burst_) * 1000,
        tokens_ + elapsed * static_cast<int64_t>(rate_));
    return projected >= 1000;
  }
  bool Take(int64_t now_ms);
  void SetRate(uint32_t rate) {
    if (rate > 0) rate_ = rate;
  }
  uint32_t rate() const { return rate_; }

 private:
  uint32_t rate_, burst_;
  int64_t tokens_, last_;
};
class PunchProbeBudget {
 public:
  static uint32_t ProbeLimit(const PunchConfig& c, uint32_t ack_reserve) {
    return c.probe_packet_budget -
           std::min(ack_reserve, c.probe_packet_budget / 8);
  }
  // Reserve ACK capacity inside each attempt's existing packet limit. The
  // retry mode permits at most two such limits; rate tokens never reset.
  PunchProbeBudget(const PunchConfig& c, int64_t now_ms, bool retry = false,
                   uint32_t ack_reserve = 0)
      : bucket_(c.probe_pps, c.burst_packets, now_ms),
        limit_(c.probe_packet_budget),
        probe_limit_(ProbeLimit(c, ack_reserve)),
        max_rounds_(retry ? 2 : 1) {}
  PunchProbeBudget(uint32_t pps, uint32_t burst, uint32_t total_budget,
                   int64_t now_ms, uint32_t max_rounds = 1,
                   uint32_t ack_reserve = 32)
      : bucket_(pps, burst, now_ms),
        limit_(total_budget),
        probe_limit_(total_budget - std::min(ack_reserve, total_budget / 8)),
        max_rounds_(max_rounds) {}
  bool Take(int64_t now_ms, bool ack = false) {
    if (!Ready(now_ms, ack) || !bucket_.Take(now_ms)) return false;
    ++attempts_;
    if (!ack) ++probes_;
    return true;
  }
  bool Ready(int64_t now_ms, bool ack = false) {
    return attempts_ < limit_ && (ack || probes_ < probe_limit_) &&
           bucket_.Available(now_ms);
  }
  bool CanSpend(int64_t now_ms, bool ack = false) const {
    return attempts_ < limit_ && (ack || probes_ < probe_limit_) &&
           bucket_.CanSpend(now_ms);
  }
  bool exhausted() const {
    return attempts_ >= limit_ || probes_ >= probe_limit_;
  }
  bool NextAttempt() {
    if (round_ >= max_rounds_) return false;
    ++round_;
    attempts_ = probes_ = 0;
    return true;
  }
  uint32_t probe_limit() const { return probe_limit_; }
  void SetRate(uint32_t pps) { bucket_.SetRate(pps); }
  uint32_t rate() const { return bucket_.rate(); }

 private:
  PunchTokenBucket bucket_;
  uint32_t attempts_ = 0, probes_ = 0, limit_, probe_limit_;
  uint32_t round_ = 1, max_rounds_;
};
// Peek/Commit permits ACKs to consume the shared budget before scheduled
// probes.
class PunchRoundRobin {
 public:
  PunchRoundRobin(size_t count, uint32_t rounds, int64_t start_ms)
      : count_(count), rounds_(rounds), round_start_(start_ms) {}
  std::optional<size_t> Peek(int64_t now_ms);
  void Commit(int64_t now_ms);
  bool done() const { return !count_ || round_ >= rounds_; }

 private:
  size_t count_, index_ = 0;
  uint32_t rounds_, round_ = 0;
  int64_t round_start_;
};
}  // namespace minirtc

#endif
