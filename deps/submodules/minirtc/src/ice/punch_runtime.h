/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PUNCH_RUNTIME_H_
#define _PUNCH_RUNTIME_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "nice/agent.h"
#include "punch_budget.h"
#include "punch_coordinator.h"
#include "punch_firewall.h"

namespace minirtc {

struct PunchDiagnostics {
  std::string local_nat_type;
  std::string remote_nat_type;
  int32_t local_nat_step = 0;
  int32_t remote_nat_step = 0;
  std::string local_nat_filter;
  std::string remote_nat_filter;
  std::string strategy;
  std::string stage = "idle";
  uint32_t epoch = 0;
  uint32_t elapsed_ms = 0;
  bool firewall_blocked = false;
  bool standalone = false;
  uint32_t multi_egress_ip_count = 0;
  bool fullcone_short_circuit_used = false;
  uint32_t rewrite_replies_sent = 0;
  uint32_t low_ttl_prewarm_packets = 0;
  uint32_t rtt_sync_ms = 0;
  std::string port_band_hint;
  uint32_t inband_addr_echo_rx = 0;
  std::string inband_observed_endpoint;
  bool local_udp_blocked = false;
  bool peer_udp_blocked = false;
};

struct PunchRuntimeOptions {
  bool offer = false;
  uint64_t epoch = 1;
  int64_t deadline_ms = 0;
  uint64_t log_id = 0;
  bool retry_enabled = false;
  bool allow_stable_pair = false;
  bool v2_enabled = false;
  bool standalone = false;
  bool double_nat_detected = false;
  uint8_t detected_nat_hops = 0;  // 0 = unknown; >= 1 = ICMP TTL-calibrated hops
  std::string selected_local_ip;
  std::vector<PunchMappingSnapshot> snapshots;
  // Optional local TCP STUN mapping info carried inside v2 HELLO.
  PunchTcpHelloInfo local_tcp_info;
  // Optional callback invoked when peer's v2 HELLO carries TCP mapping info.
  std::function<void(const PunchTcpHelloInfo&)> on_remote_tcp_info;
  // Optional hook to refresh the linear prediction base port right before
  // starting linear probing or advancing an epoch.
  std::function<std::optional<uint16_t>()> refresh_base_port_hook;
  // Optional callback invoked when the runtime stops (except from destructor).
  std::function<void(const std::string& reason)> on_stopped;
  // Optional out-of-band control packet sender (e.g. signaling channel for
  // standalone no-TURN mode). When empty, control packets use nice_agent_send.
  std::function<bool(const punch::Bytes&)> control_sender;
  // Optional callback invoked when peer echoes our authenticated public
  // endpoint inside an encrypted Kind::ObservedAddr packet (DPI-resistant).
  std::function<void(uint64_t socket_id, const std::string& public_ip,
                     uint16_t public_port)>
      on_inband_observed_addr;
  // C1: Local UDP blocked flag (serialized in v2 HELLO only when true) and
  // callback invoked when peer reports udp_blocked == true.
  bool local_udp_blocked = false;
  std::function<void(bool)> on_remote_udp_blocked;
  // C2: Optional configured STUN/TURN endpoints for family-matched firewall probe.
  std::vector<FirewallProbeTarget> firewall_probe_targets;
  // Mid-session dead direct-pair recovery: ignore the initial selected direct
  // pair snapshot until a fresh replacement direct pair is promoted.
  bool ignore_existing_direct_pair = false;
  // True once a verified DTLS/relay path is already established so transient
  // NICE_COMPONENT_STATE_CONNECTED during direct recheck never stalls prepare.
  bool relay_established = false;
  // Optional cached preferred local IPv4 NIC from NatProfileCache for 2-epoch
  // stickiness on multi-NIC hosts.
  std::string preferred_local_ip;
  // Monotonically increasing per-session starting control sequence number
  // (e.g., 1, 1001, 2001, ...) so each re-punch round produces a distinct
  // authenticated Hello header/HMAC and defeats cross-round replay.
  uint32_t initial_control_sequence = 1;
  // Minimum acceptable remote HELLO sequence number (transport watermark from
  // prior rounds) so an active runtime rejects superseded-round HELLO replays
  // without poisoning remote_hello_. Strict `<` keeps legacy seq=1 peers valid.
  uint32_t min_remote_hello_seq = 0;
};

// Owned by IceAgent; constructed/used/stopped only on its Nice main context.
// Holds opaque backend handles, never owns or reads a socket independently.
class PunchRuntime {
 public:
  PunchRuntime(NiceAgent*, guint stream, bool offer, uint64_t epoch,
               const PunchConfig&, const punch::Keys&, punch::Id,
               PunchMappingSnapshot snapshot, int64_t deadline_ms,
               uint64_t log_id, bool retry_enabled = false,
               bool allow_stable_pair = false);
  PunchRuntime(NiceAgent*, guint stream, const PunchConfig&,
               const punch::Keys&, punch::Id, PunchRuntimeOptions options);
  ~PunchRuntime();

  bool Begin(int64_t now_ms);
  bool Tick(int64_t now_ms);
  void Control(const uint8_t*, size_t, int64_t now_ms);
  void Direct(uint64_t epoch, uint64_t handle, const NiceCandidate*,
              const uint8_t*, size_t, int64_t now_ms);
  void Stop(const std::string& reason, bool notify = true,
            bool prune_checks = true, bool invoke_stopped_cb = true);

  // Thread-safe snapshot of current NAT & hole-punching diagnostics.
  PunchDiagnostics Diagnostics(int64_t now_ms) const;
  uint32_t control_rtt_ms() const {
    return negotiation_ ? negotiation_->control_rtt_ms() : 0u;
  }
  uint32_t remote_hello_sequence() const {
    return negotiation_ ? negotiation_->remote_hello_sequence() : 0u;
  }
  const std::string& remote_hello_digest() const {
    static const std::string kEmpty;
    return negotiation_ ? negotiation_->remote_hello_digest() : kEmpty;
  }
  void SetLocalUdpBlocked(bool blocked);
  bool local_udp_blocked() const;
  bool peer_udp_blocked() const;
  bool stopped() const { return stopped_; }
  uint32_t probes_tx() const { return probes_tx_; }
  uint32_t probes_rx() const { return probes_rx_; }
  uint32_t promoted() const { return promoted_; }
  int64_t started_at_ms() const { return started_at_ms_; }
  PunchStrategy strategy() const { return strategy_; }
  bool in_linear_phase() const { return in_linear_phase_; }
  int64_t epoch_started_ms() const { return epoch_started_ms_; }
  uint32_t anchor_waves_completed() const { return anchor_waves_completed_; }
  size_t v2_cursor() const { return v2_cursor_; }
  bool ObserveRemotePrflxIp(const std::string& ip);

  // Pure scheduling & guard helpers used by PunchRuntime and covered directly
  // by unit tests.
  struct AnchorTargetSlot {
    size_t ip_index = 0;
    size_t port_index = 0;
    bool primary_wave_completed = false;
  };
  static AnchorTargetSlot SelectAnchorWeightedTarget(
      size_t ip_count, size_t port_count, size_t& weighted_slot,
      size_t& primary_port_cursor, size_t& secondary_cursor,
      bool uniform_mode = false);
  static bool ShouldWaitPrepareConnectedState(
      bool standalone, bool relay_established, NiceComponentState state,
      int64_t now_ms, int64_t& wait_start_ms);
  static size_t MergeDiscoveredPeerIps(
      std::vector<std::string>& peer_ips,
      const std::vector<std::string>& prflx_ips,
      const std::vector<std::string>& srflx_ips,
      const std::vector<std::string>& tcp_ips,
      const std::set<std::string>& other_nic_public_ips, uint8_t peer_family,
      bool remote_is_multi_nic, bool allow_tcp_ips, size_t max_ips = 16);
  static int64_t ComputeAnchorWaveRerollDelayMs(uint32_t control_rtt_ms);
  static uint32_t ComputeNextAimdPps(uint32_t current_pps, uint32_t target_pps,
                                     uint32_t consecutive_send_errors,
                                     uint32_t rx_delta);
  static bool ShouldHoldPreferredPairOnEpoch(size_t pair_index,
                                             PunchStrategy strategy,
                                             uint32_t epochs_spent_on_pair,
                                             bool is_preferred_nic);
  static bool IsSymmetricPreferredPair0(
      const std::vector<RankedPunchPair>& ranked);
  static PunchStrategy FallbackStrategyAfterLinear(PunchStrategy current);

 private:
  void InitNegotiation();
  bool Prepare(const punch::Json&);
  bool PrepareV2(const punch::Json&);
  std::vector<std::string> CollectLocalIps() const;
  PunchNegotiation::Preparation PrepareBatch();
  void Start(const punch::Id&, int64_t now_ms);
  void Drain();
  bool StartRetry(int64_t now_ms);
  bool Emit(uint64_t, const NiceAddress&, const punch::Bytes&, int64_t,
            bool ack);
  bool EmitWithTtl(uint64_t handle, const NiceAddress& to,
                   const punch::Bytes& bytes, int64_t now, bool ack, int ttl);
  bool SupportsLowTtl() const;
  std::vector<uint16_t> ActivePeerObservedPorts() const;
  std::vector<uint16_t> SampleV2Ports(size_t count);
  std::vector<uint16_t> SampleV2AnchorPorts(bool is_reroll = false);
  bool RotateV2CandidatePair(int64_t now_ms);
  bool Promote(uint64_t);
  bool PromotePeer(uint64_t, const NiceAddress& remote);
  bool DirectSelected();
  guint QueryBaseInterface();
  bool BaseAlive(bool refresh_interface = false);
  void TriggerLinearFallback(int64_t now_ms);
  void RotateEphemeralPool(int64_t now_ms);
  void RerollRandomPorts(int64_t now_ms);
  void AdvanceV2Epoch(int64_t now_ms, bool swap_cone_roles);
  void OpenIncrementalV2Sockets(int64_t now_ms);
  void RefreshDiagnosticsStage(const std::string& stage);
  void StartFirewallProbeIfEnabled();
  void RecordOutstanding(const std::string& nonce, uint64_t handle,
                         const NiceAddress& destination, int64_t now_ms);
  void EvictExpiredOutstanding(int64_t now_ms);
  void UpdateAimdPacing(int64_t now_ms, bool send_ok);
  std::vector<uint16_t> BuildLinearRandomTargetPorts();
  void RefreshLinearLinearWindow(int64_t now_ms, bool advance_cursor);

  struct Endpoint {
    uint64_t id = 0;
    NiceAddress bound{};
    bool extra = false;
    bool promoted = false;
  };
  struct Outstanding {
    uint64_t handle = 0;
    NiceAddress destination{};
    int64_t sent_ms = 0;
  };
  struct Ack {
    uint64_t handle = 0;
    NiceAddress to{};
    punch::Bytes bytes;
  };

  uint32_t prepare_socket_count_ = 0;
  int64_t last_interface_query_us_ = 0;
  bool base_interface_alive_ = false;
  NiceAgent* agent_;
  guint stream_;
  bool offer_ = false;
  bool pool_ = false;
  bool stopped_ = false;
  bool draining_ = false;
  const bool retry_enabled_ = false;
  const bool allow_stable_pair_ = false;
  const bool v2_enabled_ = false;
  const bool standalone_ = false;
  const bool relay_established_ = false;
  const bool double_nat_detected_ = false;
  const uint8_t detected_nat_hops_ = 0;
  bool v2_plan_ = false;
  bool stable_pair_ = false;
  uint32_t attempt_ = 0;
  uint64_t epoch_ = 1;
  const uint64_t log_id_ = 0;
  const uint32_t initial_control_sequence_ = 1;
  const uint32_t min_remote_hello_seq_ = 0;
  uint32_t control_tx_ = 0, control_rx_ = 0, control_tx_errors_ = 0;
  uint32_t control_tx_bytes_ = 0;
  uint32_t probes_tx_ = 0, probes_rx_ = 0, acks_tx_ = 0, acks_matched_ = 0;
  uint32_t direct_rx_ = 0, send_errors_ = 0, promotion_failures_ = 0;
  const PunchConfig local_config_;
  PunchConfig agreed_;
  punch::Keys keys_;
  punch::Id generation_{}, round_{};
  std::string selected_local_ip_;
  std::string preferred_local_ip_;
  PunchMappingSnapshot snapshot_;
  std::vector<PunchMappingSnapshot> snapshots_;
  PunchTcpHelloInfo local_tcp_info_;
  std::function<void(const PunchTcpHelloInfo&)> on_remote_tcp_info_;
  std::function<std::optional<uint16_t>()> refresh_base_port_hook_;
  std::function<void(const std::string&)> on_stopped_;
  std::function<bool(const punch::Bytes&)> control_sender_;
  std::function<void(uint64_t, const std::string&, uint16_t)>
      on_inband_observed_addr_;
  std::atomic<bool> local_udp_blocked_{false};
  std::atomic<bool> peer_udp_blocked_{false};
  std::function<void(bool)> on_remote_udp_blocked_;
  std::vector<FirewallProbeTarget> firewall_probe_targets_;
  uint32_t inband_addr_echo_rx_ = 0;
  std::set<std::string> echoed_observed_endpoints_;
  int64_t original_deadline_ = 0;
  int64_t remote_snapshot_deadline_ = 0;
  int64_t started_at_ms_ = 0;
  guint base_interface_ = 0;
  PunchDeadlines deadlines_;
  NiceAddress base_{}, anchor_{}, peer_endpoint_{};
  std::string base_foundation_;
  std::string peer_ip_;
  std::vector<std::string> peer_ips_;
  std::set<std::string> other_nic_public_ips_;
  int64_t prepare_connected_wait_start_ms_ = 0;
  std::vector<Endpoint> endpoints_;
  std::vector<uint16_t> ports_;
  std::set<uint16_t> excluded_ports_;
  std::set<uint16_t> known_remote_ports_;
  std::vector<uint16_t> peer_observed_ports_;
  std::map<std::string, std::vector<uint16_t>> peer_observed_ports_by_ip_;
  std::set<uint16_t> anchor_reroll_excluded_;
  std::map<std::string, Outstanding> outstanding_;
  std::deque<std::pair<std::string, int64_t>> outstanding_order_;
  std::deque<Ack> acks_;
  std::map<uint32_t, Ack> ack_cache_;
  punch::ReplayWindow probe_replay_;
  uint32_t sequence_ = 1, promoted_ = 0;
  std::unique_ptr<PunchRoundLease> lease_;
  std::unique_ptr<PunchProbeBudget> budget_;
  std::unique_ptr<PunchRoundRobin> schedule_;
  std::unique_ptr<PunchNegotiation> negotiation_;

  // v2 strategy runtime state
  PunchStrategy strategy_ = PunchStrategy::None;
  std::string local_role_;  // "direct", "anchor", "pool", "dual-linear", "dual-random"
  bool dual_pool_ = false;
  bool allow_new_remote_ = false;
  bool in_linear_phase_ = false;
  int peer_port_step_ = 0;
  int peer_port_jitter_ = 0;
  uint32_t v2_pool_size_ = 300;
  uint32_t v2_target_port_count_ = 640;
  uint32_t v2_linear_port_count_ = 50;
  uint32_t v2_probe_pps_ = 360;
  uint32_t v2_epoch_ms_ = 8000;
  uint32_t v2_pool_rotate_ms_ = 5000;
  uint32_t v2_port_reroll_ms_ = 5000;
  uint32_t v2_linear_fallback_ms_ = 5000;
  uint32_t v2_stagger_ms_ = 250;
  uint32_t v2_swap_epochs_ = 5;
  uint32_t v2_verify_timeout_ms_ = 5000;
  uint32_t v2_probe_packet_budget_ = 30000;
  uint32_t v2_promoted_limit_ = 8;
  uint32_t v2_epoch_index_ = 0;
  uint32_t v2_pair_epochs_spent_ = 0;
  size_t v2_pair_index_ = 0;
  std::set<std::string> linear_fallback_pairs_;
  uint32_t dynamic_peer_ips_learned_ = 0;
  punch::Json local_hello_;
  punch::Json remote_hello_;
  uint32_t v2_desired_sockets_ = 1;
  uint32_t v2_pool_target_sockets_ = 1;
  uint32_t v2_dual_round_offset_ = 0;
  uint32_t v2_linear_round_ = 0;
  size_t v2_linear_cross_wave_ = 0;
  size_t v2_pba_core_ports_ = 0;
  size_t v2_cursor_ = 0;
  size_t anchor_weighted_slot_ = 0;
  size_t anchor_primary_port_cursor_ = 0;
  size_t anchor_secondary_cursor_ = 0;
  uint32_t anchor_waves_completed_ = 0;
  int64_t anchor_wave_completed_at_ms_ = 0;
  bool anchor_uniform_egress_logged_ = false;
  uint32_t current_aimd_pps_ = 360;
  uint32_t consecutive_send_errors_ = 0;
  uint32_t aimd_probes_mark_ = 0;
  uint32_t aimd_rx_mark_ = 0;
  int64_t last_aimd_check_ms_ = 0;
  bool local_ipv6_verified_ = false;
  bool has_ipv4_fallback_pair_ = false;
  bool ipv6_blackholed_ = false;
  bool ignore_existing_direct_pair_ = false;
  bool has_ignored_direct_pair_ = false;
  NiceAddress ignored_direct_local_{};
  NiceAddress ignored_direct_remote_{};
  NatFilterType local_nat_filter_ = NatFilterType::Unknown;
  NatFilterType peer_nat_filter_ = NatFilterType::Unknown;
  bool fullcone_probe_active_ = false;
  uint32_t fullcone_probe_window_ms_ = 250;
  int64_t fullcone_probe_start_ms_ = 0;
  int64_t last_fullcone_probe_ms_ = 0;
  uint32_t rewrite_replies_sent_ = 0;
  size_t prewarm_remaining_ = 0;
  size_t prewarm_total_ = 0;
  int64_t prewarm_deadline_ms_ = 0;
  uint32_t low_ttl_prewarm_packets_ = 0;
  int64_t probe_start_at_ms_ = 0;
  int64_t phase_started_ms_ = 0;
  int64_t epoch_started_ms_ = 0;
  int64_t last_pool_rotate_ms_ = 0;
  int64_t last_port_reroll_ms_ = 0;
  int64_t last_direct_probe_ms_ = 0;
  int64_t first_promoted_ms_ = 0;

  // Firewall / NAT table exhaustion circuit breaker
  std::unique_ptr<PunchFirewallProbe> firewall_probe_;
  std::atomic<bool> firewall_blocked_atomic_{false};

  // Thread-safe diagnostics snapshot
  mutable std::mutex diag_mutex_;
  PunchDiagnostics diag_;
};

}  // namespace minirtc

#endif
