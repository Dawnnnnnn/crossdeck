/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PATH_INTELLIGENCE_H_
#define _PATH_INTELLIGENCE_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "nat_traversal.h"
#include "stun_probe.h"

namespace minirtc {

// ---------------------------------------------------------------------------
// 1. Endpoint Stability Tracker
// ---------------------------------------------------------------------------

struct TrackedEndpoint {
  std::string ip;
  uint16_t port = 0;
  std::string source;  // e.g. "stun", "portmap", "static-hint"
};

class EndpointStabilityTracker {
 public:
  static constexpr int64_t kDefaultLifetimeMs = 310000;  // 5m10s
  static constexpr size_t kDefaultMaxPortsPerIp = 6;

  explicit EndpointStabilityTracker(
      int64_t lifetime_ms = kDefaultLifetimeMs,
      size_t max_ports_per_ip = kDefaultMaxPortsPerIp);

  // Extends still-present endpoints, evicts expired entries, inserts new
  // entries (evicting oldest if IP exceeds max_ports_per_ip), and returns
  // the merged active endpoint list (current + retained non-expired).
  std::vector<TrackedEndpoint> Update(
      const std::vector<TrackedEndpoint>& current, int64_t now_ms);
  void Clear();
  size_t Size() const;

 private:
  struct Entry {
    TrackedEndpoint endpoint;
    int64_t expires_at_ms = 0;
    uint64_t seq = 0;
  };

  int64_t lifetime_ms_;
  size_t max_ports_per_ip_;
  mutable std::mutex mu_;
  std::map<std::string, std::vector<Entry>> by_ip_;
  uint64_t seq_counter_ = 0;
};

// ---------------------------------------------------------------------------
// 2. Multi-Dimensional Path Quality Scorer
// ---------------------------------------------------------------------------

enum class AddressScope : uint8_t {
  Public = 0,
  Private = 1,
  LinkLocal = 2,
  Loopback = 3,
};

AddressScope ClassifyAddressScope(const std::string& ip);

struct PathCandidateQuality {
  std::string ip;
  uint16_t port = 0;
  bool is_relay = false;
  bool is_tcp = false;      // Direct TCP_SO vs Direct UDP
  uint8_t addr_family = 4;  // 4 or 6
  double rtt_ms = -1.0;     // Measured RTT; <= 0 means unknown
  uint32_t wire_mtu = 1200;
};

// Returns true if candidate `a` is meaningfully better than current `b`.
bool IsBetterPath(const PathCandidateQuality& a,
                  const PathCandidateQuality& b);

// ---------------------------------------------------------------------------
// 3. Path MTU Discovery
// ---------------------------------------------------------------------------

// Cross-platform DF (Don't Fragment) socket option setter.
bool SetSocketDontFragment(intptr_t sock_fd, bool is_ipv6, bool enable);

class PathMtuProber {
 public:
  static constexpr uint32_t kSafeBaselineMtu = 1200;
  static constexpr uint32_t kBlackholeFallbackMtu = 1100;
  static constexpr uint32_t kMinPayloadMtu = 1024;
  static constexpr uint32_t kBlackholeConsecutiveTimeouts = 3;
  static const std::vector<uint32_t>& StandardProbeSizes();

  explicit PathMtuProber(
      uint32_t baseline_mtu = kSafeBaselineMtu,
      std::vector<uint32_t> probe_sizes = StandardProbeSizes());

  // Returns next MTU sizes to probe (up to max_batch) respecting
  // cooldown/retries.
  std::vector<uint32_t> NextProbes(int64_t now_ms, size_t max_batch = 3);
  // Returns confirmed_mtu_ when a periodic blackhole verification probe is due.
  uint32_t NextBlackholeCheckProbe(int64_t now_ms,
                                   int64_t interval_ms = 10000);
  void OnProbeSent(uint32_t wire_mtu, uint32_t probe_id, int64_t now_ms);
  // Returns true if confirmed_mtu increased.
  bool OnProbeAcked(uint32_t probe_id, int64_t now_ms);
  // EMSGSIZE immediate ceiling clamp; also lowers confirmed_mtu if needed.
  void OnProbeErrorMsgSize(uint32_t wire_mtu);
  // Records result of a probe at current confirmed_mtu_; 3 consecutive
  // timeouts trigger safe blackhole step-down (<= 1200 / 1100). Returns true
  // if confirmed_mtu_ was reduced.
  bool RecordCurrentMtuProbeResult(bool acked);
  // Expires timed-out probes; returns true if blackhole fallback lowered MTU.
  bool OnTick(int64_t now_ms);
  void Reset();

  uint32_t confirmed_mtu() const { return confirmed_mtu_; }
  bool blackhole_detected() const { return blackhole_detected_; }
  uint32_t consecutive_blackhole_timeouts() const {
    return consecutive_blackhole_timeouts_;
  }
  // Safe DTLS/RTP payload MTU subtracting IP/UDP/overhead margin.
  uint32_t recommended_payload_mtu(bool is_ipv6 = false) const;
  bool completed() const;

 private:
  static constexpr uint32_t kMaxRetriesPerSize = 3;
  static constexpr int64_t kProbeTimeoutMs = 1500;
  static constexpr int64_t kRetryCooldownMs = 500;

  struct SizeState {
    uint32_t wire_mtu = 0;
    uint32_t attempts = 0;
    bool in_flight = false;
    bool acked = false;
    bool failed = false;
    int64_t last_sent_ms = -1;
  };

  struct InFlightProbe {
    uint32_t wire_mtu = 0;
    int64_t sent_ms = 0;
  };

  void InitStates();
  void RefreshInFlightFlags();

  uint32_t baseline_mtu_ = kSafeBaselineMtu;
  uint32_t confirmed_mtu_ = kSafeBaselineMtu;
  uint32_t ceiling_mtu_ = UINT32_MAX;
  uint32_t consecutive_blackhole_timeouts_ = 0;
  bool blackhole_detected_ = false;
  int64_t last_blackhole_check_ms_ = -1;
  std::vector<uint32_t> probe_sizes_;
  std::vector<SizeState> sizes_;
  std::unordered_map<uint32_t, InFlightProbe> in_flight_probes_;
};

// ---------------------------------------------------------------------------
// 4. NAT Mapping Lifetime Gradient Prober
// ---------------------------------------------------------------------------

class NatLifetimeProber {
 public:
  static const std::vector<uint32_t>& DefaultIntervalsSec();

  explicit NatLifetimeProber(
      std::vector<uint32_t> intervals_ms = {8000, 12000, 15000, 20000, 30000,
                                            60000});

  void Start(int64_t now_ms);
  // Returns true when it is time to send the current gradient keepalive probe.
  bool ShouldSendProbe(int64_t now_ms) const;
  // Returns true when an in-flight probe has waited >= timeout_ms without ACK.
  bool IsProbeTimedOut(int64_t now_ms, int64_t timeout_ms = 2500) const;
  void OnProbeSent(int64_t now_ms);
  void OnProbeAcked(int64_t now_ms);    // Advances to next longer interval
  void OnProbeTimeout(int64_t now_ms);  // Locks observed_max_alive_ms & finishes
  void Reset();

  bool active() const {
    return state_ == State::Waiting || state_ == State::InFlight;
  }
  bool in_flight() const { return state_ == State::InFlight; }
  bool finished() const { return state_ == State::Finished; }
  uint32_t observed_alive_ms() const { return last_alive_ms_; }
  // Recommended keepalive interval (70% of observed alive window, clamped to
  // [8s, 45s]).
  uint32_t recommended_keepalive_ms() const;

 private:
  enum class State : uint8_t {
    Idle = 0,
    Waiting = 1,
    InFlight = 2,
    Finished = 3,
  };

  std::vector<uint32_t> intervals_ms_;
  State state_ = State::Idle;
  size_t current_idx_ = 0;
  int64_t wait_start_ms_ = 0;
  int64_t probe_sent_ms_ = 0;
  uint32_t last_alive_ms_ = 0;
};

// Detects OS sleep/wake or process suspend/resume from monotonic & wall clock
// tick deltas.
bool DetectSystemSleepWake(int64_t delta_mono_ms, int64_t delta_wall_ms,
                           int64_t mono_jump_threshold_ms = 3500,
                           int64_t clock_skew_threshold_ms = 3000);

// ---------------------------------------------------------------------------
// 5. Static Port Forward Heuristic Helper
// ---------------------------------------------------------------------------

std::optional<StunMappedAddress> BuildStaticPortForwardHint(
    NatType nat_type, const std::string& mapped_ip, uint16_t mapped_port,
    uint16_t fixed_local_port);

// ---------------------------------------------------------------------------
// 6. Gateway-Fingerprinted Persistent NAT Profile Cache
// ---------------------------------------------------------------------------
// Persists hashed gateway topology traits (NAT type, step, filter, NAT hop
// depth, working STUN ordering, and observed public egress IP pool) so repeat
// connections on the same WiFi/enterprise network skip cold-start guesswork
// without storing any credentials, device IDs, or peer endpoints.

struct NatGatewayProfile {
  std::string fingerprint;
  std::string nat_type;    // "none" / "cone" / "linear-symmetric" / "random-symmetric"
  std::string nat_filter;  // "full-cone" / "restricted" / "port-restricted"
  int32_t port_step = 0;
  int32_t port_jitter = 0;
  std::string port_band;
  bool double_nat = false;
  uint8_t detected_nat_hops = 0;  // 0 = unknown, >= 1 = measured NAT hops
  std::vector<std::string> known_egress_ips;      // Up to 16 public IPv4s
  std::vector<std::string> working_stun_servers;  // Up to 4 "host:port"
  std::string preferred_local_ip;                 // Last local IPv4 NIC that achieved P2P
  std::string preferred_egress_ip;                // Last public IPv4 egress that achieved P2P
  int64_t updated_at_ms = 0;
  uint32_t hit_count = 0;

  bool empty() const { return fingerprint.empty(); }
};

std::string ComputeGatewayFingerprint(
    const std::string& local_ip, const std::string& gateway_ip,
    const std::vector<std::string>& local_interfaces = {});

// Reorders `servers` placing known-working servers from `profile` first while
// preserving every original endpoint in deterministic order.
std::vector<StunEndpoint> PrioritizeStunByProfile(
    const std::vector<StunEndpoint>& servers,
    const std::optional<NatGatewayProfile>& profile);

class NatProfileCache {
 public:
  static constexpr int64_t kDefaultTtlMs = 7LL * 24 * 60 * 60 * 1000;
  static constexpr int64_t kEgressPoolFreshMs = 24LL * 60 * 60 * 1000;
  static constexpr size_t kMaxProfiles = 32;

  static NatProfileCache& Shared();

  explicit NatProfileCache(std::string override_file_path = {});

  std::optional<NatGatewayProfile> Lookup(const std::string& fingerprint,
                                          int64_t now_ms);
  void MergeAndStore(const NatGatewayProfile& update, int64_t now_ms);
  void Clear();
  size_t Size() const;

 private:
  std::string ResolveFilePath() const;
  void LoadLocked(int64_t now_ms);
  void SaveLocked() const;
  void PruneLocked(int64_t now_ms);

  std::string override_file_path_;
  mutable std::mutex mu_;
  bool loaded_ = false;
  std::map<std::string, NatGatewayProfile> entries_;
};

}  // namespace minirtc

#endif
