/*
 * @Author: DI JUNKUN
 * @Date: 2025-09-16
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ICE_AGENT_H_
#define _ICE_AGENT_H_

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "api/transport/ecn_marking.h"
#include "direct_ice_policy.h"
#include "dtls_handshake_timer.h"
#include "glib.h"
#include "ice_path_cache.h"
#include "ice_server_config.h"
#include "minirtc_types.h"
#include "nat_traversal.h"
#include "nice/agent.h"
#include "path_intelligence.h"
#include "port_mapping.h"
#include "punch_config.h"
#include "punch_protocol.h"
#include "punch_runtime.h"
#include "stun_fallback.h"
#include "stun_probe.h"
#include "tcp_punch.h"

namespace minirtc {

class NetworkChangeMonitor;

struct IceP2pDiagnostics {
  std::string local_nat_type;
  std::string remote_nat_type;
  int32_t local_nat_step = 0;
  int32_t remote_nat_step = 0;
  std::string local_nat_filter;
  std::string tcp_nat_type;
  std::string p2p_transport;
  std::string punch_strategy;
  std::string punch_stage;
  uint32_t punch_epoch = 0;
  uint32_t punch_elapsed_ms = 0;
  bool punch_firewall_blocked = false;
  std::string port_mapping_protocol;
  std::string port_mapping_endpoint;
  uint32_t port_mapping_renew_count = 0;
  uint32_t multi_egress_ip_count = 0;
  bool captive_portal_detected = false;
  uint32_t path_mtu = 1200;
  uint32_t roam_rebind_count = 0;
  bool port_mapping_injected = false;
  uint32_t low_ttl_prewarm_packets = 0;
  uint32_t punch_rtt_sync_ms = 0;
  std::string port_band_hint;
  int8_t hairpin_supported = -1;  // -1=unknown, 0=unsupported, 1=supported
  uint32_t hotplug_interfaces_added = 0;
  int32_t tcp_nat_step = 0;
  bool nat_profile_cache_hit = false;
  uint8_t detected_nat_hops = 0;
  uint32_t inband_addr_echo_rx = 0;
  std::string inband_observed_endpoint;
};

typedef enum {
  ICE_STATE_DISCONNECTED,
  ICE_STATE_GATHERING,
  ICE_STATE_CONNECTING,
  ICE_STATE_CONNECTED,
  ICE_STATE_READY,
  ICE_STATE_FAILED,
  ICE_STATE_NOT_INITIALIZED,
  ICE_STATE_DESTROYED,
  ICE_STATE_NULLPTR,
  ICE_STATE_LAST
} ICE_STATE;

using nice_cb_state_changed_t = void (*)(NiceAgent* agent, guint stream_id,
                                         guint component_id,
                                         NiceComponentState state,
                                         gpointer data);
using nice_cb_new_candidate_t = void (*)(NiceAgent* agent,
                                         NiceCandidate* candidate, gpointer data);
using nice_cb_new_selected_pair_t = void (*)(NiceAgent* agent, guint stream_id,
                                             guint component_id,
                                             const char* lfoundation,
                                             const char* rfoundation,
                                             gpointer data);
using nice_cb_gathering_done_t = void (*)(NiceAgent* agent, guint stream_id,
                                          gpointer data);
using nice_cb_recv_t = void (*)(NiceAgent* agent, guint stream_id,
                                guint component_id, guint size, gchar* buffer,
                                gpointer data);
using nice_cb_recv_ex_t = void (*)(NiceAgent* agent, guint stream_id,
                                   guint component_id, guint size,
                                   gchar* buffer, webrtc::EcnMarking ecn,
                                   gpointer data);
// Return zero on success or the SRTP setup error to fail this transport.
using nice_cb_dtls_done_t = int (*)(gpointer data);

typedef struct {
  void* user_ptr_1_;
  void* user_ptr_2_;
} UserPtrSt;

class IceAgent {
  friend struct IceAgentTestPeer;

 public:
  void SetDirectErrorCallback(
      std::function<void(MiniRtcDirectError)> callback) {
    direct_error_ = std::move(callback);
  }

  IceAgent(bool offer_peer, bool use_trickle_ice, bool use_reliable_ice,
           MiniRtcTurnMode turn_mode, bool enable_srtp,
           const IceServerConfiguration& ice_config,
           const DirectIcePolicy& direct_policy = {},
           IcePathCache::Peers peers = {});
  ~IceAgent();

  int CreateIceAgent(nice_cb_state_changed_t on_state_changed,
                     nice_cb_new_candidate_t on_new_candidate,
                     nice_cb_gathering_done_t on_gathering_done,
                     nice_cb_new_selected_pair_t on_new_selected_pair,
                     nice_cb_recv_t on_recv,
                     nice_cb_dtls_done_t on_cb_dtls_done, void* user_ptr);

  void SetRecvWithEcnCallback(nice_cb_recv_ex_t on_recv_ex) {
    on_recv_ex_ = on_recv_ex;
  }

  static webrtc::EcnMarking DecodeIpEcnBits(uint8_t tos_or_tclass) {
    switch (tos_or_tclass & 0x03u) {
      case 0x01u:
        return webrtc::EcnMarking::kEct1;
      case 0x02u:
        return webrtc::EcnMarking::kEct0;
      case 0x03u:
        return webrtc::EcnMarking::kCe;
      default:
        return webrtc::EcnMarking::kNotEct;
    }
  }

  static webrtc::EcnMarking ExtractEcnFromExtraData(
      NiceMessageExtraData* exdata);

  // Experimental L4S ECN socket marking/reception is opt-in only via
  // MINIRTC_ENABLE_EXPERIMENTAL_ECN=1. Default wire behavior is DSCP AF41
  // Not-ECT (0x88) with nice_agent_attach_recv.
  static bool IsExperimentalEcnEnabled();
  static void ConfigureSocketInteractiveQos(intptr_t sock_fd, bool is_ipv6,
                                            bool is_tcp = false);

  uint64_t EcnEct1RxCount() const {
    return ecn_ect1_rx_.load(std::memory_order_relaxed);
  }
  uint64_t EcnEct0RxCount() const {
    return ecn_ect0_rx_.load(std::memory_order_relaxed);
  }
  uint64_t EcnCeRxCount() const {
    return ecn_ce_rx_.load(std::memory_order_relaxed);
  }

  int DestroyIceAgent();
  void StopSending();

  std::string GenerateLocalSdp();
  std::string AppendFingerprintLine(const std::string& sdp);
  std::string GetLocalStreamSdp(uint32_t stream_id);
  int SetRemoteSdp(const std::string& remote_sdp);
  int AddRemoteCandidate(const std::string& candidate_sdp);
  int SetRemoteCandidateGatheringDone();
  bool CanGatherBeforeAnswer() const;
  int GatherCandidates(bool before_answer = false);
  ICE_STATE GetIceState();

  int Send(const char* data, size_t size);

  int StartDtls(bool is_client);

  bool IsDtlsHandshakeDone() const { return dtls_handshake_done_; }

  bool ExportSrtpKeys(std::vector<uint8_t>& local_key,
                      std::vector<uint8_t>& local_salt,
                      std::vector<uint8_t>& remote_key,
                      std::vector<uint8_t>& remote_salt,
                      bool local_is_client_sender) const;

  void SetPunchSignalingSender(
      std::function<void(const std::string&)> sender);
  void SetNetworkChangedCallback(std::function<void()> callback);
  void OnPunchSignalingControl(const std::string& wire_candidate);
  void SetManualForceRelay(bool forced);
  bool IsForceRelayLocked() const;
  bool IsControlling() const { return controlling_; }
  int SetRelayFallbackMode(uint8_t mode, bool manual_force = false);
  int RestartP2pPunch(bool force = true);
  void OnExternalNetworkChanged(bool has_active_network,
                                bool from_transport = false);
  void NoteInboundControlActivity();
  void MaybeEvaluateBetterDirectPath(double current_rtt_ms);
  bool HasUdpRelayCandidate() const { return has_udp_relay_.load(); }
  bool HasTcpTlsRelayCandidate() const { return has_tcp_tls_relay_.load(); }
  IceP2pDiagnostics GetP2pDiagnostics() const;

  static bool ShouldTriggerMidSessionRebind(bool ext_ip_changed,
                                            bool local_nic_lost,
                                            int64_t rx_silence_ms,
                                            int64_t min_silence_ms = 5000,
                                            int64_t hard_stall_ms = 12000);

  // Pure policy helpers used by IceAgent and covered directly by unit tests.
  static size_t ApplyCachedEgressPoolToSnapshot(
      PunchMappingSnapshot& snap, const NatGatewayProfile& profile,
      int64_t now_unix_ms, size_t v4_nic_count, size_t max_cached_inject = 6);
  static bool ShouldRunWideStunFanout(
      const ConcurrentStunProbeResult& initial_res, size_t udp_server_count,
      const std::optional<NatGatewayProfile>& cached_profile,
      int64_t now_unix_ms, const std::string& nic_local_ip, size_t nic_count);
  static bool ShouldPromoteCrossSocketLinear(
      const CrossSocketStepResult& step_res, bool single_stun,
      const ConcurrentStunProbeResult* conc, const PunchMappingSnapshot& snap,
      const std::optional<NatGatewayProfile>& cached_profile = std::nullopt);
  static bool IsConfirmedStableConeSnapshot(
      const PunchMappingSnapshot& snap, const std::string& probe_mapped_ip);
  static bool HasFreshLibniceUdpStunSample(
      const std::map<std::string, PunchMappingSnapshot>& snapshots,
      int64_t now_mono_ms, int64_t max_age_ms = 60000);
  static bool ShouldMarkLocalUdpBlocked(bool aux_any_udp_ok,
                                        bool has_live_udp_stun_evidence);
  // In-band PMTU/keepalive HMAC-SHA256 helpers (16-byte truncated tag,
  // constant-time verification via CRYPTO_memcmp). Exposed for unit testing.
  static bool DerivePmtuAuthKeysFromPunch(const punch::Keys& punch_keys,
                                          const punch::Id& generation,
                                          bool offer_peer,
                                          punch::Key& tx_key,
                                          punch::Key& rx_key);
  static bool AppendPmtuAuthTag(std::vector<uint8_t>& packet,
                                const punch::Key& key);
  static bool VerifyPmtuAuthTag(const uint8_t* data, size_t len,
                                size_t min_body_len, const punch::Key& key);

 public:
  bool use_trickle_ice_ = true;
  bool use_reliable_ice_ = false;
  MiniRtcTurnMode turn_mode_ = MiniRtcTurnDisabled;
  bool enable_srtp_ = true;

  IceServerConfiguration ice_config_;
  DirectIcePolicy direct_policy_;
  std::function<void(MiniRtcDirectError)> direct_error_;

  bool has_video_stream_ = true;
  uint32_t n_video_streams_ = 1;
  std::string video_stream_sdp_;
  bool has_audio_stream_ = true;
  uint32_t n_audio_streams_ = 1;
  std::string audio_stream_sdp_;
  bool has_data_stream_ = true;
  uint32_t n_data_streams_ = 1;
  std::string data_stream_sdp_;

 public:
  std::thread nice_thread_;
  std::atomic<NiceAgent*> agent_{nullptr};
  std::atomic<GMainContext*> gcontext_{nullptr};
  std::atomic<GMainLoop*> gloop_{nullptr};
  std::atomic<bool> nice_inited_{false};
  std::atomic<bool> init_failed_{false};
  std::mutex init_mutex_;
  std::condition_variable init_cv_;
  bool init_done_ = false;
  int init_status_ = -1;

  gboolean exit_nice_thread_ = false;
  bool controlling_ = false;
  uint32_t stream_id_ = 0;
  uint32_t n_components_ = 1;
  std::string local_sdp_ = "";
  ICE_STATE state_ = ICE_STATE_LAST;
  std::atomic<bool> destroyed_{false};
  std::atomic<bool> agent_closed_{false};
  std::atomic<bool> send_disabled_{false};

  nice_cb_state_changed_t on_state_changed_{};
  nice_cb_new_selected_pair_t on_new_selected_pair_{};
  nice_cb_new_candidate_t on_new_candidate_{};
  nice_cb_gathering_done_t on_gathering_done_{};
  nice_cb_recv_t on_recv_{};
  nice_cb_recv_ex_t on_recv_ex_{};
  nice_cb_dtls_done_t on_cb_dtls_done_{};
  void* user_ptr_{};
  std::atomic<uint64_t> ecn_ect1_rx_{0};
  std::atomic<uint64_t> ecn_ect0_rx_{0};
  std::atomic<uint64_t> ecn_ce_rx_{0};

  UserPtrSt user_prt_st_{};

  FILE* file_in_ = nullptr;
  FILE* file_out_ = nullptr;

 private:
  const IcePathCache::Peers peers_;
  IcePathHistory path_history_;
  std::optional<IcePathCache::Entry> last_direct_path_;
  bool history_hint_used_ = false;
  GSource* history_source_ = nullptr;
  std::future<void> history_write_;
  void CancelHistoryCheckpoint();
  void ScheduleHistoryCheckpoint();
  uint64_t network_epoch_ = 0;
  std::atomic<int64_t> gather_start_ms_{0};
  int64_t gather_wall_ms_ = 0;
  int64_t direct_ready_ms_ = -1;
  bool ApplyPathHint();
  // The signaling worker starts gathering once and releases TURN on Answer.
  bool awaiting_answer_ = false;
  guint registered_turn_ = 0;
  guint backup_turn_ = 0;
  GSource* backup_source_ = nullptr;  // Owned by the Nice context.
  void ScheduleBackupTurn();
  void ConfigureSocketBuffers();
  void RememberDirectPath();
  void DispatchIceCallback(std::function<void()> callback);
  static void OnIceCheckStatusStatic(NiceAgent*, guint stream_id,
                                     guint component_id, const gchar* status,
                                     gpointer data);
  static void OnStunMappingStatic(NiceAgent* agent, NiceCandidate* sample,
                                  const gchar* server_ip, guint server_port,
                                  guint sequence, gpointer data);
  void ProbePredictedRemoteCandidates();
  int64_t relay_selected_ms_ = 0;
  static void OnNiceSelectedPairStatic(NiceAgent*, guint, guint, const char*,
                                       const char*, gpointer);
  std::atomic<bool> p2p_enhancement_enabled_{false};
  std::mutex nat_mutex_;
  std::map<std::string, std::vector<NatMappingSample>> nat_samples_;
  std::mutex prediction_mutex_;
  RemotePortPredictor port_predictor_;

  // dtls
  SSL_CTX* ssl_ctx_ = nullptr;
  SSL* ssl_ = nullptr;
  BIO* bio_ = nullptr;
  EVP_PKEY* dtls_pkey_ = nullptr;
  X509* dtls_cert_ = nullptr;
  std::string dtls_fingerprint_;
  std::atomic<bool> dtls_started_{false};
  std::atomic<bool> dtls_handshake_done_{false};
  std::atomic<bool> dtls_peer_verified_{false};
  std::atomic<bool> dtls_failed_{false};
  // A peer that never answers the DTLS handshake used to leave the session
  // hanging in CONNECTED forever, so the deadline fails it instead.
  static constexpr int64_t kDtlsHandshakeTimeoutMs = 20000;
  DtlsHandshakeTimer dtls_timer_;
  gint64 dtls_rtt_us_ = 0;
  std::atomic<bool> relay_retry_enabled_{false};
  void FailDtlsHandshake(
      MiniRtcDirectError error = MiniRtcDirectDtlsHandshakeFailed);
  std::atomic<bool> remote_standard_srtp_key_layout_{false};
  std::string remote_fingerprint_;
  std::string punch_remote_ufrag_;
  std::string punch_remote_pwd_;
  const PunchConfig punch_config_ = ProcessPunchConfig();
  const bool punch_offer_peer_;
  std::atomic<bool> punch_remote_supported_{false};
  std::atomic<bool> punch_retry_supported_{false};
  std::atomic<bool> punch_stable_pair_supported_{false};
  std::atomic<bool> punch_v2_supported_{false};
  std::atomic<bool> punch_standalone_supported_{false};
  std::atomic<bool> late_check_supported_{false};
  std::atomic<bool> has_udp_relay_{false};
  std::atomic<bool> has_tcp_tls_relay_{false};
  std::atomic<uint8_t> relay_fallback_mode_{0};
  std::atomic<bool> manual_force_relay_{false};
  std::atomic<uint64_t> upgrade_probe_epoch_{0};
  std::atomic<int64_t> upgrade_protection_until_ms_{0};
  GSource* late_check_source_ = nullptr;
  unsigned late_check_slot_ = 0;
  void ScheduleLateCheck();
  void CancelLateCheck();
  static gboolean LateCheckStatic(gpointer data);
  std::atomic<bool> punch_negotiated_once_{false};
  std::map<std::string, PunchMappingSnapshot> punch_snapshots_;
  uint64_t punch_epoch_ = 1, punch_snapshot_id_ = 0;
  std::unique_ptr<PunchRuntime> punch_runtime_;
  GSource* punch_source_ = nullptr;
  gulong punch_packet_handler_ = 0;
  std::atomic<int64_t> punch_relay_ready_ms_{0};
  int64_t punch_original_deadline_ms_ = 0;
  int64_t punch_standalone_armed_ms_ = 0;
  bool punch_mapping_updated_ = false;
  bool punch_attempted_ = false;
  bool punch_standalone_active_ = false;
  bool punch_ineligible_retry_pending_ = false;
  uint32_t punch_ineligible_retries_ = 0;
  bool punch_signaling_fallback_pending_ = false;
  uint32_t punch_signaling_fallback_retries_ = 0;
  size_t punch_launched_v4_nic_count_ = 0;
  std::set<std::string> punch_launched_egress_ips_;
  bool punch_new_egress_refresh_pending_ = false;
  uint32_t punch_egress_upgrade_retries_ = 0;
  std::atomic<bool> punch_active_{false};
  std::atomic<uint64_t> punch_log_id_{0};
  bool punch_early_control_seen_ = false;
  std::function<void(const std::string&)> punch_signaling_sender_;
  std::vector<punch::Bytes> pending_signaling_controls_;
  std::vector<punch::Bytes> pending_inband_controls_;
  struct ConsumedHelloEntry {
    std::string digest;
    int64_t consumed_ms = 0;
  };
  struct HelloReplayState {
    uint32_t highest_seq = 0;
    std::unordered_map<std::string, int64_t> digests;
    std::deque<ConsumedHelloEntry> order;

    void Clear() {
      highest_seq = 0;
      digests.clear();
      order.clear();
    }
  };
  uint32_t next_punch_control_seq_ = 1;
  HelloReplayState inband_hello_replay_;
  HelloReplayState standalone_hello_replay_;
  int64_t last_punch_stop_ms_ = 0;
  mutable std::mutex p2p_diag_mutex_;
  IceP2pDiagnostics cached_p2p_diag_;
  std::unique_ptr<PortMappingClient> port_mapping_client_;
  std::optional<PortMappingLease> port_mapping_lease_;
  std::string port_mapping_local_ip_;
  std::atomic<bool> port_mapping_started_{false};
  std::vector<StunEndpoint> udp_stun_endpoints_;
  std::vector<StunEndpoint> tcp_stun_endpoints_;
  std::atomic<bool> aux_probe_started_{false};
  std::atomic<bool> aux_probe_done_{true};
  std::atomic<bool> aux_stun_egress_ready_{true};
  std::atomic<bool> aux_probe_cancelled_{false};
  std::mutex aux_thread_mutex_;
  std::thread aux_probe_thread_;
  std::atomic<uint16_t> fresh_mapped_port_{0};
  std::atomic<uint16_t> fixed_host_udp_port_{0};
  std::atomic<bool> double_nat_detected_{false};
  std::atomic<uint8_t> detected_nat_hops_{0};
  std::atomic<bool> aux_udp_stun_ok_{true};
  std::atomic<bool> udp_stun_confirmed_{false};
  std::atomic<bool> local_udp_blocked_{false};
  std::atomic<bool> peer_udp_blocked_{false};
  std::atomic<bool> ipv6_stun_verified_{false};
  int64_t udp_blocked_tcp_trigger_ms_ = 0;
  bool advertised_tcp_info_in_punch_ = false;
  std::map<std::string, uint16_t> fresh_mapped_ports_by_ip_;
  std::map<std::string, std::pair<std::string, uint16_t>>
      last_known_ext_by_ip_;
  std::map<std::string, std::vector<std::string>> aux_extra_ips_by_ip_;
  std::optional<std::tuple<std::string, uint16_t, PortMappingLease>>
      pending_port_mapping_;
  std::mutex nat_profile_mutex_;
  std::string gateway_fingerprint_;
  std::optional<NatGatewayProfile> cached_nat_profile_;
  std::mutex tcp_punch_mutex_;
  TcpStunProbeResult local_tcp_stun_;
  std::optional<PunchTcpHelloInfo> remote_tcp_info_;
  std::unique_ptr<TcpPunchEngine> tcp_punch_engine_;
  std::atomic<bool> tcp_punch_attempted_{false};
  std::atomic<bool> tcp_punch_running_{false};
  EndpointStabilityTracker endpoint_tracker_;
  PathMtuProber path_mtu_prober_;
  NatLifetimeProber nat_lifetime_prober_;
  std::atomic<uint32_t> confirmed_payload_mtu_{1132};
  bool pmtu_auth_negotiated_ = false;
  bool pmtu_keys_ready_ = false;
  punch::Key pmtu_tx_key_{};
  punch::Key pmtu_rx_key_{};
  uint32_t next_pmtu_probe_id_ = 1;
  uint16_t next_keepalive_seq_ = 1;
  int64_t last_keepalive_sent_ms_ = 0;
  std::atomic<int64_t> last_app_tx_ms_{0};
  std::atomic<int64_t> last_app_rx_ms_{0};
  std::atomic<uint64_t> app_tx_count_{0};
  std::atomic<uint64_t> app_rx_count_{0};
  bool on_direct_p2p_ = false;
  std::atomic<bool> on_direct_p2p_atomic_{false};
  int64_t last_p2p_rx_ms_ = 0;
  int64_t last_direct_selected_ms_ = 0;
  std::atomic<int64_t> last_p2p_control_rx_ms_{0};
  int64_t last_external_net_change_ms_ = 0;
  std::string active_direct_pair_key_;
  std::map<std::string, double> verified_direct_pair_rtts_;
  std::atomic<bool> rebind_probe_in_flight_{false};
  std::mutex rebind_thread_mutex_;
  std::thread rebind_probe_thread_;
  int64_t last_rebind_check_ms_ = 0;
  int64_t last_rebind_recovery_ms_ = 0;
  bool rebind_mbb_pending_ = false;
  int64_t rebind_mbb_start_ms_ = 0;
  bool repunch_override_direct_ = false;
  bool repunch_pending_ = false;
  std::string repunch_pending_reason_;
  bool repunch_pending_force_mbb_ = false;
  int64_t repunch_pending_triggered_ms_ = 0;
  uint64_t repunch_pending_probe_epoch_ = 0;
  std::atomic<int64_t> recovery_protection_until_ms_{0};
  std::mutex net_change_cb_mutex_;
  std::function<void()> on_network_changed_;
  std::unique_ptr<NetworkChangeMonitor> network_change_monitor_;
  GSource* roam_watch_source_ = nullptr;
  std::string local_ip_fingerprint_;
  int64_t last_roam_rebind_ms_ = 0;
  int64_t last_roam_mono_ms_ = 0;
  int64_t last_roam_wall_ms_ = 0;
  int64_t last_wake_recovery_ms_ = 0;
  int64_t last_better_path_eval_ms_ = 0;
  std::atomic<uint32_t> roam_rebind_count_{0};
  std::atomic<int8_t> hairpin_state_{-1};
  std::atomic<uint32_t> last_punch_control_rtt_ms_{0};
  std::atomic<uint32_t> hotplug_interfaces_added_{0};
  void TryStartPortMapping(const std::string& local_ip, uint16_t local_port);
  void InjectPortMappedEndpoint(const std::string& local_ip,
                                uint16_t local_port,
                                const PortMappingLease& lease);
  void MaybeFlushPendingPortMapping();
  void StartAuxNatProbes(const std::string& local_ip, uint16_t reference_port,
                         NatType observed_nat);
  void StartAuxNatProbesMultiNic(const std::vector<std::string>& local_ips,
                                 uint16_t reference_port,
                                 NatType observed_nat);
  void StartRoamWatch();
  void StopRoamWatch();
  static gboolean RoamWatchTickStatic(gpointer data);
  void OnSystemWakeDetected(int64_t now_mono_ms, int64_t delta_mono_ms,
                            int64_t delta_wall_ms);
  void OnNetworkInterfaceChanged(const std::string& new_fingerprint,
                                 int64_t now_ms);
  void HandleNetworkChangeOnIceContext(const std::string& new_fingerprint,
                                       int64_t now_ms,
                                       const std::string& reason);
  bool IsDirectP2pHealthyOnIceContext(int64_t now_ms,
                                      int64_t max_silence_ms = 4000) const;
  void NotifyRouteMonitorNetworkChanged();
  void TickNatLifetimeAndKeepalive(int64_t now_ms);
  void CheckMidSessionRebind(int64_t now_ms);
  void TriggerFreshStunAndRepunch(const std::string& reason,
                                  bool force_mbb_relay_bridge,
                                  int64_t triggered_at_ms = 0,
                                  uint64_t probe_epoch = 0);
  void LaunchRepunchWithCurrentSnapshots(const std::string& reason,
                                         bool force_standalone = false);
  void NotifyAuxEgressDiscovered(
      size_t reachable_v4_nics,
      const std::vector<std::string>& discovered_public_ips);
  void JoinAuxProbeThread();
  void JoinRebindProbeThread();
  void SetComponentSocketsDontFragment(bool enable);
  void TickPathMtuProber(int64_t now_ms);
  bool DerivePmtuAuthKeys();
  bool HandleInBandPmtuPacket(const uint8_t* data, size_t len);
  void HandlePunchPacket(const uint8_t* raw, size_t size,
                         bool standalone_transport, int64_t now_ms);
  static void PruneExpiredHelloDigests(HelloReplayState& state, int64_t now_ms);
  void RememberConsumedHello(uint32_t seq, const std::string& digest,
                             bool standalone_transport, int64_t now_ms);
  bool IsHelloReplayRejected(uint32_t seq, const std::string& digest,
                             bool standalone_transport, int64_t now_ms);
  void ArmUdpBlockedTcpFallback(int64_t now_ms, bool immediate);
  void MaybeTickUdpBlockedTcpFallback(int64_t now_ms);
  void MaybeStartTcpPunchFallback();
  void RefreshCachedPunchDiagnosticsLocked();
  // Only the owning Nice/DTLS context can export. No keys before fingerprint
  // verification; output is cleared even on failure.
  bool ExportPunchKeys(punch::Keys& keys, punch::Id& generation) const;
  bool ExportStandalonePunchKeys(punch::Keys& keys, punch::Id& generation) const;
  bool CanAdvertiseUdpPunch() const;
  bool ShouldStartStandalonePunch() const;
  void AppendGlobalIpv6Snapshots(std::vector<PunchMappingSnapshot>& out,
                                 int64_t now_ms);

  punch::Bytes PunchGenerationContext(const std::string& remote_ufrag) const;
  void MaybeStartPunch();
  void MaybeStartDtls();
  void StopPunch();
  static gboolean PunchTickStatic(gpointer data);
  static void OnPunchPacketStatic(NiceAgent*, guint, guint, guint64, guint64,
                                  NiceCandidate*, GBytes*, gpointer);

  static void OnNiceRecvStatic(NiceAgent* agent, guint stream_id,
                               guint component_id, guint size, gchar* buffer,
                               gpointer data);
  static void OnNiceRecvExStatic(NiceAgent* agent, guint stream_id,
                                 guint component_id, guint size, gchar* buffer,
                                 NiceMessageExtraData* exdata, gpointer data);
  static void OnNiceStateChangedStatic(NiceAgent* agent, guint stream_id,
                                       guint component_id,
                                       NiceComponentState state, gpointer data);
  static gboolean CloseNiceAgentStatic(gpointer data);
  static void OnNiceAgentClosedStatic(GObject* source, GAsyncResult* result,
                                      gpointer data);
  static void OnNewRemoteCandidateStatic(NiceAgent* agent,
                                         NiceCandidate* candidate,
                                         gpointer data);
  void OnNiceStateChanged(guint stream_id, guint component_id,
                          NiceComponentState state);
  void OnNiceRecv(NiceAgent* agent, guint stream_id, guint component_id,
                  guint size, gchar* buffer,
                  webrtc::EcnMarking ecn = webrtc::EcnMarking::kNotEct);

  static bool IsDtlsRecord(const uint8_t* data, size_t len);

  static BIO_METHOD* BIO_s_nice();
  static int bio_nice_write(BIO* b, const char* buf, int len);
  static int bio_nice_read(BIO* b, char* buf, int len);
  static int bio_nice_new(BIO* b);
  static int bio_nice_free(BIO* b);
  static long bio_nice_ctrl(BIO* b, int cmd, long num, void* ptr);

  void GenerateDtlsCertificate(int days_valid = 365 * 30);
  std::string ComputeFingerprint(X509* cert);
  bool CanRetryRelay() const;
  bool ShouldUseDtls() const;

  std::mutex dtls_mutex_;
  std::mutex destroy_mutex_;
  std::mutex send_mutex_;
  std::queue<std::vector<uint8_t>> dtls_incoming_;

  void CleanupDtls();
  bool CompleteDtlsHandshake();
};

}  // namespace minirtc

#endif
