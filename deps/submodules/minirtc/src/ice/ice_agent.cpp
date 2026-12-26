#include "ice_agent.h"

#include <glib.h>
#include <openssl/crypto.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "ice_server_resolver.h"
#include "ice_utils.h"
#include "log.h"
#include "network_change_monitor.h"
#include "network_proxy.h"
#include "nice/interfaces.h"
#include "nice/punch.h"
#include "punch_budget.h"
#include "punch_firewall.h"

// Keep g_networking_init's Windows resolver macros out of public headers.
#include <gio/gnetworking.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

// #define SAVE_IO_STREAM

namespace minirtc {

namespace {

constexpr int64_t kPunchTriggerDelayMs = 250;
constexpr int64_t kStandalonePunchDelayMs = 1500;
constexpr guint kBackupTurnDelayMs = 150;
constexpr guint kHistoryCheckpointDelayMs = 2000;
constexpr guint kRoamWatchIntervalMs = 1000;
constexpr int64_t kRoamDebounceMs = 2500;
constexpr int64_t kBetterPathEvalIntervalMs = 60000;
constexpr int64_t kB2RxStallCheckMs = 5000;
constexpr int64_t kB2HardStallThresholdMs = 12000;
constexpr int64_t kDirectP2pHealthySilenceMs = 4000;
constexpr int64_t kUpgradeProbeProtectionMs = 10000;
constexpr int64_t kUdpBlockedTcpParallelDelayMs = 1500;
constexpr uint8_t kPmtuMagic[4] = {0xf3, 0x4d, 0x54, 0x55};
constexpr uint8_t kPmtuTypeProbe = 1;
constexpr uint8_t kPmtuTypeAck = 2;
constexpr uint8_t kPmtuTypeKeepaliveProbe = 3;
constexpr uint8_t kPmtuTypeKeepaliveAck = 4;
constexpr uint8_t kPmtuFlagAuth = 0x01;
constexpr size_t kPmtuAuthTagLen = 16;
constexpr size_t kMaxConsumedHelloDigests = 64;
constexpr int64_t kConsumedHelloDigestTtlMs = 15000;
constexpr uint32_t kPunchControlSeqStride = 1000;

int LastSocketErrorCode() {
#ifdef _WIN32
  return WSAGetLastError();
#else
  return errno;
#endif
}

void ClearSocketErrorCode() {
#ifdef _WIN32
  WSASetLastError(0);
#else
  errno = 0;
#endif
}

// Best-effort interactive video traffic class marking (DSCP AF41 = 34 << 2 =
// 0x88, Not-ECT; macOS/iOS WMM AC_VI via SO_NET_SERVICE_TYPE). Experimental
// L4S ECT(1) marking (0x89) and ancillary IP_RECVTOS / IPV6_RECVTCLASS
// reception are strictly opt-in via MINIRTC_ENABLE_EXPERIMENTAL_ECN=1 on UDP
// sockets only, never on TCP sockets. Failures are silently ignored so
// ICE/STUN/TURN connectivity is never disrupted.
void ConfigureTcpSocketNoDelay(intptr_t sock_fd) {
#if defined(_WIN32)
  const SOCKET s = static_cast<SOCKET>(sock_fd);
  if (s == INVALID_SOCKET) return;
  const int saved_err = WSAGetLastError();
#ifdef TCP_NODELAY
  int nodelay = 1;
  (void)::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&nodelay),
                     static_cast<int>(sizeof(nodelay)));
#endif
  WSASetLastError(saved_err);
#else
  if (sock_fd < 0) return;
  const int s = static_cast<int>(sock_fd);
  const int saved_errno = errno;
#ifdef TCP_NODELAY
  int nodelay = 1;
  (void)::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nodelay,
                     static_cast<socklen_t>(sizeof(nodelay)));
#endif
  errno = saved_errno;
#endif
}

bool IsMsgSizeSocketError(int err) {
#ifdef _WIN32
  return err == WSAEMSGSIZE;
#else
  return err == EMSGSIZE;
#endif
}

bool IsRfc2544ProxyIpv4(const std::string& ip) {
  in_addr v4{};
  if (inet_pton(AF_INET, ip.c_str(), &v4) != 1) return false;
  const uint32_t h = ntohl(v4.s_addr);
  const uint8_t b0 = static_cast<uint8_t>((h >> 24) & 0xFFu);
  const uint8_t b1 = static_cast<uint8_t>((h >> 16) & 0xFFu);
  return b0 == 198u && (b1 == 18u || b1 == 19u);
}

std::vector<std::string> CollectActiveLocalIpv4s(NiceAgent* agent,
                                                 guint stream_id) {
  std::vector<std::string> ips;
  auto maybe_add = [&](const char* raw) {
    if (!raw || raw[0] == '\0') return;
    const std::string s(raw);
    if (DetectIpFamily(s) != 4) return;
    if (s.rfind("127.", 0) == 0 || s.rfind("169.254.", 0) == 0 ||
        s == "0.0.0.0" || IsRfc2544ProxyIpv4(s))
      return;
    if (std::find(ips.begin(), ips.end(), s) == ips.end()) {
      ips.push_back(s);
    }
  };
  GList* list = nice_interfaces_get_local_ips(FALSE);
  for (GList* it = list; it; it = it->next) {
    maybe_add(static_cast<const char*>(it->data));
  }
  g_list_free_full(list, g_free);
  if (agent && stream_id) {
    GSList* locals = nice_agent_get_local_candidates(agent, stream_id, 1);
    for (GSList* it = locals; it; it = it->next) {
      const auto* c = static_cast<const NiceCandidate*>(it->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          c->transport == NICE_CANDIDATE_TRANSPORT_UDP &&
          nice_address_ip_version(&c->addr) == 4) {
        char buf[NICE_ADDRESS_STRING_LEN] = {};
        nice_address_to_string(&c->addr, buf);
        maybe_add(buf);
      }
    }
    g_slist_free_full(locals,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  }
  return ips;
}

std::string FormatDirectPairKey(const NiceAddress& local,
                                const NiceAddress& remote) {
  char lip[NICE_ADDRESS_STRING_LEN] = {};
  char rip[NICE_ADDRESS_STRING_LEN] = {};
  nice_address_to_string(&local, lip);
  nice_address_to_string(&remote, rip);
  return std::string(lip) + ":" + std::to_string(nice_address_get_port(&local)) +
         "->" + rip + ":" + std::to_string(nice_address_get_port(&remote));
}

void ResetDirectRecheckIfSupported(NiceAgent* agent, guint stream_id) {
#ifdef NICE_AGENT_HAS_RESET_DIRECT_RECHECK
  if (agent && stream_id) {
    nice_agent_reset_direct_recheck(agent, stream_id);
  }
#else
  (void)agent;
  (void)stream_id;
#endif
}

template <typename T, typename = void>
struct HasIpv6VerifiedField : std::false_type {};
template <typename T>
struct HasIpv6VerifiedField<
    T, std::void_t<decltype(std::declval<T&>().ipv6_verified)>>
    : std::true_type {};

template <typename T>
void SetSnapshotIpv6Verified(T& snap, bool verified) {
  if constexpr (HasIpv6VerifiedField<T>::value) {
    snap.ipv6_verified = verified;
  } else {
    (void)snap;
    (void)verified;
  }
}

template <typename T, typename = void>
struct HasLocalUdpBlockedOption : std::false_type {};
template <typename T>
struct HasLocalUdpBlockedOption<
    T, std::void_t<decltype(std::declval<T&>().local_udp_blocked),
                   decltype(std::declval<T&>().on_remote_udp_blocked)>>
    : std::true_type {};

template <typename T, typename Callback>
void SetOptionsUdpBlocked(T& opts, bool local_blocked, Callback&& cb) {
  if constexpr (HasLocalUdpBlockedOption<T>::value) {
    opts.local_udp_blocked = local_blocked;
    opts.on_remote_udp_blocked = std::forward<Callback>(cb);
  } else {
    (void)opts;
    (void)local_blocked;
    (void)cb;
  }
}

template <typename T, typename = void>
struct HasFirewallProbeTargetsOption : std::false_type {};
template <typename T>
struct HasFirewallProbeTargetsOption<
    T, std::void_t<decltype(std::declval<T&>().firewall_probe_targets)>>
    : std::true_type {};

template <typename T>
void SetOptionsFirewallTargets(T& opts,
                               const std::vector<StunEndpoint>& endpoints) {
  if constexpr (HasFirewallProbeTargetsOption<T>::value) {
    for (const auto& ep : endpoints) {
      if (ep.host.empty() || ep.port == 0) continue;
      opts.firewall_probe_targets.push_back({ep.host, ep.port});
      if (opts.firewall_probe_targets.size() >= 4) break;
    }
  } else {
    (void)opts;
    (void)endpoints;
  }
}

template <typename T, typename = void>
struct HasIgnoreExistingDirectOption : std::false_type {};
template <typename T>
struct HasIgnoreExistingDirectOption<
    T, std::void_t<decltype(std::declval<T&>().ignore_existing_direct_pair)>>
    : std::true_type {};

template <typename T>
void SetOptionsIgnoreExistingDirectPair(T& opts, bool ignore) {
  if constexpr (HasIgnoreExistingDirectOption<T>::value) {
    opts.ignore_existing_direct_pair = ignore;
  } else {
    (void)opts;
    (void)ignore;
  }
}

std::string ComputeLocalIpFingerprint() {
  GList* ips = nice_interfaces_get_local_ips(FALSE);
  std::vector<std::string> sorted;
  for (GList* item = ips; item; item = item->next) {
    const auto* ip = static_cast<const gchar*>(item->data);
    if (ip && *ip) sorted.emplace_back(ip);
  }
  g_list_free_full(ips, g_free);
  std::sort(sorted.begin(), sorted.end());
  sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
  std::string out;
  for (const auto& ip : sorted) {
    if (!out.empty()) out.push_back(',');
    out += ip;
  }
  return out;
}

bool IpInFingerprint(const std::string& ip, const std::string& fp) {
  if (ip.empty() || fp.empty()) return false;
  size_t pos = 0;
  while (pos <= fp.size()) {
    const size_t comma = fp.find(',', pos);
    const size_t len = (comma == std::string::npos) ? (fp.size() - pos)
                                                    : (comma - pos);
    if (len == ip.size() && fp.compare(pos, len, ip) == 0) return true;
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  return false;
}

NicKind ClassifyLocalIpNicKind(const std::string& ip) {
  if (ip.empty()) return NicKind::Unknown;
#if defined(_WIN32)
  ULONG buf_len = 16384;
  std::vector<uint8_t> buf(buf_len);
  auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  if (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                          GAA_FLAG_SKIP_DNS_SERVER,
                           nullptr, addrs, &buf_len) == ERROR_BUFFER_OVERFLOW) {
    buf.resize(buf_len);
    addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  }
  if (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                          GAA_FLAG_SKIP_DNS_SERVER,
                           nullptr, addrs, &buf_len) == NO_ERROR) {
    for (auto* a = addrs; a; a = a->Next) {
      for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
        if (!u->Address.lpSockaddr) continue;
        char text[INET6_ADDRSTRLEN] = {};
        if (u->Address.lpSockaddr->sa_family == AF_INET) {
          auto* s4 = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
          inet_ntop(AF_INET, &s4->sin_addr, text, sizeof(text));
        } else if (u->Address.lpSockaddr->sa_family == AF_INET6) {
          auto* s6 = reinterpret_cast<sockaddr_in6*>(u->Address.lpSockaddr);
          inet_ntop(AF_INET6, &s6->sin6_addr, text, sizeof(text));
        }
        if (ip == text) {
          if (a->IfType == IF_TYPE_TUNNEL || a->IfType == IF_TYPE_PPP ||
              a->IfType == IF_TYPE_PROP_VIRTUAL)
            return NicKind::VpnOverlay;
          if (a->IfType == IF_TYPE_IEEE80211) return NicKind::Wifi;
          if (a->IfType == IF_TYPE_WWANPP || a->IfType == IF_TYPE_WWANPP2)
            return NicKind::Cellular;
          if (a->IfType == IF_TYPE_ETHERNET_CSMACD) return NicKind::Wired;
          return NicKind::Unknown;
        }
      }
    }
  }
#elif defined(__APPLE__) || defined(__linux__)
  ifaddrs* ifa = nullptr;
  if (getifaddrs(&ifa) == 0 && ifa) {
    NicKind found = NicKind::Unknown;
    for (ifaddrs* it = ifa; it; it = it->ifa_next) {
      if (!it->ifa_addr || !it->ifa_name) continue;
      char text[INET6_ADDRSTRLEN] = {};
      if (it->ifa_addr->sa_family == AF_INET) {
        auto* s4 = reinterpret_cast<sockaddr_in*>(it->ifa_addr);
        inet_ntop(AF_INET, &s4->sin_addr, text, sizeof(text));
      } else if (it->ifa_addr->sa_family == AF_INET6) {
        auto* s6 = reinterpret_cast<sockaddr_in6*>(it->ifa_addr);
        inet_ntop(AF_INET6, &s6->sin6_addr, text, sizeof(text));
      }
      if (ip == text) {
        found = ClassifyNicKindByName(it->ifa_name);
        if (found == NicKind::Unknown &&
            std::string_view(it->ifa_name).rfind("en", 0) == 0) {
          // On macOS, en0 is typically Wi-Fi on laptops or Wired on desktops; treat as Wifi baseline.
          found = NicKind::Wifi;
        }
        break;
      }
    }
    freeifaddrs(ifa);
    return found;
  }
#endif
  return NicKind::Unknown;
}

bool SameDirectPath(const NiceDirectPath& a, const NiceDirectPath& b) {
  return a.remote_type == b.remote_type && nice_address_equal(&a.base, &b.base) &&
         nice_address_equal(&a.remote, &b.remote);
}

bool EnabledByDefault(const char* name) {
  const char* value = std::getenv(name);
  return !value || std::string_view(value) == "1";
}

bool LateChecksEnabled() {
  static const bool enabled = EnabledByDefault("MINIRTC_ICE_LATE_CHECKS");
  return enabled;
}

struct UdpPortRange {
  uint16_t first;
  uint16_t last;
};

std::optional<UdpPortRange> ParseUdpPortRange(std::string_view text) {
  const auto parse_port = [](std::string_view part, uint16_t& port) {
    if (part.empty()) return false;
    const char* end = part.data() + part.size();
    const auto result = std::from_chars(part.data(), end, port);
    return result.ec == std::errc{} && result.ptr == end && port != 0;
  };
  const auto dash = text.find('-');
  UdpPortRange ports{};
  if (!parse_port(text.substr(0, dash), ports.first)) return std::nullopt;
  ports.last = ports.first;
  if (dash != text.npos && !parse_port(text.substr(dash + 1), ports.last))
    return std::nullopt;
  if (ports.first > ports.last) return std::nullopt;
  return ports;
}

uint64_t PreferUnscopedLocalAddresses(NiceAgent* agent, bool cache_paths) {
  // Signaled candidates do not identify the peer's local interface/zone.
  // Link-local pairs can pass initial checks but lose the reverse data or
  // consent path on multi-interface hosts. Keep scoped IPv6 in direct_policy;
  // ordinary signaling uses IPv4/global/ULA addresses when they are available.
  GList* interfaces = nice_interfaces_get_local_ips(FALSE);
  std::vector<NiceAddress> addresses;
  std::vector<std::string> network;
  size_t link_local_count = 0;
  for (GList* item = interfaces; item; item = item->next) {
    NiceAddress address{};
    if (!nice_address_set_from_string(&address, static_cast<const char*>(item->data))) continue;
    if (cache_paths) network.emplace_back(static_cast<const char*>(item->data));
    if (nice_address_ip_version(&address) == 6 && nice_address_is_linklocal(&address)) {
      ++link_local_count;
    } else {
      addresses.push_back(address);
    }
  }
  g_list_free_full(interfaces, g_free);
  const uint64_t epoch =
      cache_paths ? IcePathCache::Shared().ObserveNetwork(std::move(network)) : 0;
  // Preserve the existing gather behavior on link-local-only networks.
  if (!link_local_count || addresses.empty()) return epoch;
  for (auto& address : addresses) nice_agent_add_local_address(agent, &address);
  LOG_INFO("ICE local address policy: excluded {} IPv6 link-local addresses; retained {} addresses",
           link_local_count, addresses.size());
  return epoch;
}

bool AddTurnRelay(NiceAgent* agent, guint stream_id, const std::string& address,
                  guint port, const std::string& username,
                  const std::string& password, NiceRelayType type) {
  const gboolean accepted = nice_agent_set_relay_info(
      agent, stream_id, NICE_COMPONENT_TYPE_RTP, address.c_str(), port,
      username.c_str(), password.c_str(), type);
  const char* transport = type == NICE_RELAY_TYPE_TURN_TLS ? "TLS" : type == NICE_RELAY_TYPE_TURN_UDP ? "UDP" : "TCP";

  if (accepted) {
    LOG_DEBUG("Registered TURN/{} relay [{}:{}]", transport, address, port);
    return true;
  }

  LOG_WARN("libnice rejected TURN/{} relay", transport);
  LOG_DEBUG("Rejected TURN/{} relay [{}:{}]", transport, address, port);
  return false;
}

}  // namespace

auto log_openssl_errors = []() {
  unsigned long e;
  while ((e = ERR_get_error()) != 0) {
    char buf[256];
    ERR_error_string_n(e, buf, sizeof(buf));
    LOG_ERROR("OpenSSL: {}", buf);
  }
};

static int DtlsVerifyCallback(X509_STORE_CTX* ctx, void* arg) {
  // always return true for self-signed certificate
  return 1;
}

IceAgent::IceAgent(bool offer_peer, bool use_trickle_ice, bool use_reliable_ice,
                   MiniRtcTurnMode turn_mode, bool enable_srtp,
                   const IceServerConfiguration& ice_config,
                   const DirectIcePolicy& direct_policy,
                   IcePathCache::Peers peers)
    : use_trickle_ice_(use_trickle_ice),
      use_reliable_ice_(use_reliable_ice),
      turn_mode_(turn_mode),
      enable_srtp_(enable_srtp),
      ice_config_(ice_config),
      direct_policy_(direct_policy),
      controlling_(offer_peer),
      peers_(std::move(peers)),
      punch_offer_peer_(offer_peer) {}

IceAgent::~IceAgent() {
  if (!destroyed_.load()) {
    DestroyIceAgent();
  }

  CleanupDtls();

  NiceAgent* agent = agent_.exchange(nullptr);
  if (agent != nullptr) {
    g_object_unref(agent);
  }

#ifdef SAVE_IO_STREAM
  if (file_in_) {
    fflush(file_in_);
    fclose(file_in_);
    file_in_ = nullptr;
  }

  if (file_out_) {
    fflush(file_out_);
    fclose(file_out_);
    file_out_ = nullptr;
  }
#endif
}

int IceAgent::CreateIceAgent(nice_cb_state_changed_t on_state_changed,
                             nice_cb_new_candidate_t on_new_candidate,
                             nice_cb_gathering_done_t on_gathering_done,
                             nice_cb_new_selected_pair_t on_new_selected_pair,
                             nice_cb_recv_t on_recv,
                             nice_cb_dtls_done_t on_cb_dtls_done,
                             void* user_ptr) {
  if (!direct_policy_.enabled() && !ice_config_.Fresh()) return -1;
  if (direct_policy_.enabled() &&
      (!IsDirectAddressPair(direct_policy_.local_address,
                            direct_policy_.remote_address) ||
       use_reliable_ice_ || turn_mode_ != MiniRtcTurnDisabled ||
       !enable_srtp_))
    return -1;
  if (nice_thread_.joinable() || nice_inited_) {
    LOG_ERROR("Nice agent has already been created");
    return -1;
  }

  std::optional<UdpPortRange> host_udp_ports;
  if (direct_policy_.enabled() && !controlling_) {
    if (const char* value = std::getenv("MINIRTC_DIRECT_UDP_PORT_RANGE")) {
      host_udp_ports = ParseUdpPortRange(value);
      if (!host_udp_ports) {
        LOG_ERROR("Invalid MINIRTC_DIRECT_UDP_PORT_RANGE: expected a port or "
                  "an inclusive range between 1 and 65535");
        if (direct_error_) direct_error_(MiniRtcDirectNetworkPolicyFailed);
        return -1;
      }
    }
  }

  {
    std::lock_guard<std::mutex> lk(init_mutex_);
    init_done_ = false;
    init_status_ = -1;
  }

  destroyed_.store(false);
  nice_inited_.store(false);
  init_failed_.store(false);
  agent_closed_.store(false);
  send_disabled_.store(false);
  p2p_enhancement_enabled_.store(false);
  relay_selected_ms_ = 0;
  network_epoch_ = 0;
  path_history_ = {};
  last_direct_path_.reset();
  history_hint_used_ = false;
  gather_start_ms_ = 0;
  gather_wall_ms_ = 0;
  awaiting_answer_ = false;
  registered_turn_ = backup_turn_ = 0;
  direct_ready_ms_ = -1;
  punch_log_id_ = 0;
  punch_early_control_seen_ = false;
  punch_remote_supported_ = false;
  punch_retry_supported_ = false;
  punch_stable_pair_supported_ = false;
  punch_v2_supported_ = false;
  punch_standalone_supported_ = false;
  late_check_supported_ = false;
  has_udp_relay_ = false;
  has_tcp_tls_relay_ = false;
  relay_fallback_mode_ = 0;
  late_check_slot_ = 0;
  punch_negotiated_once_ = false;
  punch_mapping_updated_ = false;
  punch_attempted_ = false;
  punch_standalone_active_ = false;
  punch_ineligible_retry_pending_ = false;
  punch_ineligible_retries_ = 0;
  punch_signaling_fallback_pending_ = false;
  punch_signaling_fallback_retries_ = 0;
  punch_launched_v4_nic_count_ = 0;
  punch_launched_egress_ips_.clear();
  punch_new_egress_refresh_pending_ = false;
  punch_egress_upgrade_retries_ = 0;
  aux_stun_egress_ready_.store(true, std::memory_order_release);
  punch_active_.store(false, std::memory_order_release);
  tcp_punch_running_.store(false, std::memory_order_release);
  on_direct_p2p_ = false;
  on_direct_p2p_atomic_.store(false, std::memory_order_release);
  punch_relay_ready_ms_ = 0;
  punch_original_deadline_ms_ = 0;
  punch_standalone_armed_ms_ = 0;
  punch_remote_pwd_.clear();
  pending_signaling_controls_.clear();
  pending_inband_controls_.clear();
  last_punch_stop_ms_ = 0;
  rebind_mbb_pending_ = false;
  rebind_mbb_start_ms_ = 0;
  repunch_override_direct_ = false;
  repunch_pending_ = false;
  repunch_pending_reason_.clear();
  repunch_pending_force_mbb_ = false;
  repunch_pending_triggered_ms_ = 0;
  recovery_protection_until_ms_.store(0, std::memory_order_release);
  port_mapping_started_.store(false);
  {
    std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
    cached_p2p_diag_ = {};
  }
  ++punch_epoch_;  // Invalidates all observation/handle work from an earlier
                   // Create.
  {
    std::lock_guard<std::mutex> lock(nat_mutex_);
    nat_samples_.clear();
    punch_snapshots_.clear();
    aux_extra_ips_by_ip_.clear();
  }
  {
    std::lock_guard<std::mutex> lock(prediction_mutex_);
    port_predictor_ = RemotePortPredictor{};
  }
  stream_id_ = 0;
  agent_.store(nullptr);
  gcontext_.store(nullptr);
  gloop_.store(nullptr);

  on_state_changed_ = on_state_changed;
  on_new_selected_pair_ = on_new_selected_pair;
  on_new_candidate_ = on_new_candidate;
  on_gathering_done_ = on_gathering_done;
  on_recv_ = on_recv;
  on_cb_dtls_done_ = on_cb_dtls_done;
  user_ptr_ = user_ptr;

  g_networking_init();
  exit_nice_thread_ = false;

  nice_thread_ = std::thread([this, host_udp_ports]() {
    auto notify_init = [this](int status) {
      {
        std::lock_guard<std::mutex> lk(init_mutex_);
        init_status_ = status;
        init_done_ = true;
      }
      init_cv_.notify_one();
    };

    GMainContext* context = g_main_context_new();
    gcontext_.store(context);
    if (context == nullptr) {
      LOG_ERROR("Failed to create glib main context");
      init_failed_.store(true);
      notify_init(-1);
      exit_nice_thread_ = true;
      return;
    }

    // Keep all sources and asynchronous callbacks for this NiceAgent on its
    // own context. Using a nullptr context here would make every IceAgent
    // share GLib's global-default context across their worker threads.
    // GMainLoop* loop = g_main_loop_new(nullptr, false);
    g_main_context_push_thread_default(context);

    GMainLoop* loop = g_main_loop_new(context, false);
    gloop_.store(loop);
    if (loop == nullptr) {
      LOG_ERROR("Failed to create glib main loop");
      init_failed_.store(true);
      g_main_context_pop_thread_default(context);
      g_main_context_unref(context);
      gcontext_.store(nullptr);
      notify_init(-1);
      exit_nice_thread_ = true;
      return;
    }

    // Use regular nomination from the start: libnice rejects late TCP
    // candidates if aggressive UDP checks have already started. Background
    // upgrades are enabled separately after negotiating the MiniRTC extension.
    // Require ongoing peer responses so silent disconnects trigger the
    // terminal connection callback and release session resources.
    NiceAgentOption agent_options = static_cast<NiceAgentOption>(
        NICE_AGENT_OPTION_REGULAR_NOMINATION |
        NICE_AGENT_OPTION_SUPPORT_RENOMINATION |
        NICE_AGENT_OPTION_CONSENT_FRESHNESS |
        (use_trickle_ice_ ? NICE_AGENT_OPTION_ICE_TRICKLE
                          : NICE_AGENT_OPTION_NONE) |
        (use_reliable_ice_ ? NICE_AGENT_OPTION_RELIABLE
                           : NICE_AGENT_OPTION_NONE));
    NiceAgent* agent = nice_agent_new_full(g_main_loop_get_context(loop),
                                           NICE_COMPATIBILITY_RFC5245,
                                           agent_options);
    agent_.store(agent);

    LOG_INFO(
        "Nice agent init with [trickle ice|{}], [reliable mode|{}], "
        "[nomination|regular], [renomination|true], "
        "[consent freshness|true], [turn mode|{}]",
        use_trickle_ice_, use_reliable_ice_, MiniRtcTurnModeName(turn_mode_));

    if (agent == nullptr) {
      LOG_ERROR("Failed to create agent_");
      init_failed_.store(true);
      g_main_loop_unref(loop);
      gloop_.store(nullptr);
      g_main_context_pop_thread_default(context);
      g_main_context_unref(context);
      gcontext_.store(nullptr);
      notify_init(-1);
      exit_nice_thread_ = true;
      return;
    }

    if (direct_policy_.enabled()) {
      const bool supports_policy =
          g_object_class_find_property(G_OBJECT_GET_CLASS(agent),
                                       "direct-peer-address") != nullptr &&
          (ParseDirectAddress(direct_policy_.local_address)->is_v4() ||
           g_object_class_find_property(G_OBJECT_GET_CLASS(agent),
                                        "direct-peer-ipv6") != nullptr);
      NiceAddress local{};
      const bool valid = nice_address_set_from_string(
          &local, direct_policy_.local_address.c_str());
      if (!supports_policy || !valid ||
          !nice_agent_add_local_address(agent, &local)) {
        LOG_ERROR("Direct ICE requires the peer-address policy extension");
        g_object_unref(agent);
        agent_.store(nullptr);
        g_main_loop_unref(loop);
        gloop_.store(nullptr);
        g_main_context_pop_thread_default(context);
        g_main_context_unref(context);
        gcontext_.store(nullptr);
        init_failed_ = true;
        notify_init(-1);
        exit_nice_thread_ = true;
        return;
      }
      g_object_set(agent, "ice-udp", TRUE, "ice-tcp", FALSE, "upnp", FALSE,
                   "direct-peer-address", direct_policy_.remote_address.c_str(),
                   nullptr);
    } else {
      const bool cache_paths =
          EnabledByDefault("MINIRTC_ICE_PATH_CACHE") &&
          !peers_.local.empty() && !peers_.remote.empty() &&
          !ice_config_.proxy && !use_reliable_ice_ &&
          !MiniRtcIsRelayOnly(turn_mode_);
      network_epoch_ = PreferUnscopedLocalAddresses(agent, cache_paths);
    }

    // Allow room for multi-interface candidates and promoted punch sockets.
    g_object_set(agent, "max-connectivity-checks", 512u, nullptr);

    if (g_object_class_find_property(G_OBJECT_GET_CLASS(agent),
                                     "relay-upgrade-timeout") == nullptr) {
      LOG_WARN("libnice has no relay upgrade extension; rebuild dependencies");
    }

    std::vector<StunEndpoint> stun_endpoints;
    std::vector<std::string> turn_hosts;
    for (const auto& server : ice_config_.servers) {
      if (!server.turn) {
        stun_endpoints.push_back({server.host, server.port});
      } else {
        turn_hosts.push_back(server.host);
      }
    }
    if (!direct_policy_.enabled() && !MiniRtcIsRelayOnly(turn_mode_)) {
      // Gap 6: expand any "txt:<domain>" DNS TXT dynamic STUN entries before
      // augmenting with domestic low-latency fallback STUN servers.
      stun_endpoints = ExpandStunEndpointSpecs(stun_endpoints, 1200);
      const bool allow_fallback =
          !ice_config_.proxy && StunFallbackEnabledByEnvironment();
      const auto augmented = AugmentStunServers(stun_endpoints, turn_hosts,
                                                allow_fallback, 6, 16);
      if (augmented.added_fallback > 0) {
        LOG_INFO(
            "ICE STUN fallback augmented endpoints: configured_distinct={} "
            "added={} total={} turn_isolated={}",
            augmented.configured_distinct, augmented.added_fallback,
            augmented.endpoints.size(), augmented.turn_isolated);
      }
      stun_endpoints = augmented.endpoints;
      udp_stun_endpoints_ = stun_endpoints;
      // Prioritize configured STUN/TURN servers for TCP STUN probing before
      // public fallback servers: enterprise firewalls that block third-party
      // STUN TCP:3478 still allow TCP to the configured relay/STUN endpoint.
      // When allow_fallback is false (e.g. MINIRTC_STUN_FALLBACK=0 or proxy
      // mode), zero third-party TCP STUN endpoints are added.
      tcp_stun_endpoints_ = BuildTcpStunEndpointsFromServers(
          ice_config_.servers, allow_fallback);
    }
    if (!direct_policy_.enabled() && !stun_endpoints.empty() &&
        !MiniRtcIsRelayOnly(turn_mode_)) {
      if (g_object_class_find_property(G_OBJECT_GET_CLASS(agent),
                                       "stun-servers")) {
        std::string endpoints;
        for (const auto& endpoint : stun_endpoints) {
          if (!endpoints.empty()) endpoints += ',';
          endpoints += endpoint.ToString();
        }
        g_object_set(agent, "stun-servers", endpoints.c_str(), nullptr);
        g_signal_connect(agent, "stun-mapping", G_CALLBACK(OnStunMappingStatic),
                         this);
        LOG_DEBUG("ICE same-socket STUN endpoints [{}]", endpoints);
      } else {
        const auto& endpoint = stun_endpoints.front();
        g_object_set(agent, "stun-server", endpoint.host.c_str(),
                     "stun-server-port", static_cast<guint>(endpoint.port),
                     nullptr);
        LOG_WARN(
            "libnice lacks multi-STUN support; using first endpoint; rebuild "
            "dependencies");
      }
    }
    g_object_set(agent, "controlling-mode", controlling_, nullptr);
    // Always disable libnice's built-in GUPnP mapping so it never races with
    // PortMappingClient or injects unvalidated private/fake UPnP candidates.
    g_object_set(agent, "upnp", FALSE, nullptr);
    LOG_DEBUG("ICE libnice built-in UPnP disabled (managed by PortMappingClient)");

    g_signal_connect(agent, "candidate-gathering-done",
                     G_CALLBACK(on_gathering_done_), user_ptr_);
    g_signal_connect(agent, "new-selected-pair",
                     G_CALLBACK(OnNiceSelectedPairStatic), this);
    g_signal_connect(agent, "new-candidate-full", G_CALLBACK(on_new_candidate_),
                     user_ptr_);
    g_signal_connect(agent, "component-state-changed",
                     G_CALLBACK(&IceAgent::OnNiceStateChangedStatic), this);
    if (g_signal_lookup("ice-check-status", G_OBJECT_TYPE(agent))) {
      g_signal_connect(agent, "ice-check-status",
                       G_CALLBACK(OnIceCheckStatusStatic), this);
    } else {
      LOG_WARN("libnice lacks ICE readiness diagnostics; rebuild dependencies");
    }
    if (g_signal_lookup("new-remote-candidate-full", G_OBJECT_TYPE(agent))) {
      g_signal_connect(agent, "new-remote-candidate-full",
                       G_CALLBACK(OnNewRemoteCandidateStatic), this);
    }

    stream_id_ = nice_agent_add_stream(agent, n_components_);
    if (stream_id_ == 0) {
      LOG_ERROR("Failed to add stream");
      init_failed_.store(true);
      g_object_unref(agent);
      agent_.store(nullptr);
      g_main_loop_unref(loop);
      gloop_.store(nullptr);
      g_main_context_pop_thread_default(context);
      g_main_context_unref(context);
      gcontext_.store(nullptr);
      notify_init(-1);
      exit_nice_thread_ = true;
      return;
    }

    if (host_udp_ports) {
      nice_agent_set_port_range(agent, stream_id_, NICE_COMPONENT_TYPE_RTP,
                                host_udp_ports->first, host_udp_ports->last);
      if (host_udp_ports->first == host_udp_ports->last) {
        fixed_host_udp_port_.store(host_udp_ports->first,
                                   std::memory_order_release);
      }
      LOG_INFO("Direct host ICE UDP port range: {}-{}", host_udp_ports->first,
               host_udp_ports->last);
    }

    if (has_video_stream_) {
      nice_agent_set_stream_name(agent, stream_id_, "video");
    }

    if (const auto& proxy = ice_config_.proxy) {
      LOG_INFO("ICE relay-only via {} proxy, port {}", proxy->socks5 ? "SOCKS5" : "HTTP", proxy->port);
      const auto addresses = ResolveTurnServerAddresses(proxy->host);
      // An unresolved proxy must fail closed; libnice also enforces this.
      g_object_set(agent, "proxy-type", proxy->socks5 ? NICE_PROXY_TYPE_SOCKS5 : NICE_PROXY_TYPE_HTTP,
                   "proxy-ip", addresses.empty() ? "" : addresses.front().c_str(),
                   "proxy-port", static_cast<guint>(proxy->port),
                   "proxy-username", proxy->username.empty() ? nullptr : proxy->username.c_str(),
                   "proxy-password", proxy->password.empty() ? nullptr : proxy->password.c_str(), nullptr);
    }
    const bool rank_paths = network_epoch_ && !peers_.scope.empty() &&
                            EnabledByDefault("MINIRTC_ICE_PATH_HISTORY") &&
                            EnabledByDefault("MINIRTC_ICE_HISTORY_RANK");
    if (turn_mode_ != MiniRtcTurnDisabled) {
      bool udp_v4 = false, udp_v6 = false;
      guint bit = 1;
      for (const auto& server :
           ResolveTurnServerEndpoints(ice_config_, turn_mode_)) {
        const auto type =
            server.tls ? NICE_RELAY_TYPE_TURN_TLS : server.tcp ? NICE_RELAY_TYPE_TURN_TCP : NICE_RELAY_TYPE_TURN_UDP;
        if (!AddTurnRelay(agent, stream_id_, server.host, server.port,
                          server.username, server.password, type))
          continue;
        if (type == NICE_RELAY_TYPE_TURN_UDP) {
          has_udp_relay_.store(true);
        } else {
          has_tcp_tls_relay_.store(true);
        }
        registered_turn_ |= bit;
        // Preserve the first UDP endpoint of each family, and every TCP/TLS
        // fallback. libnice assigns slot numbers in registration order.
        if (type == NICE_RELAY_TYPE_TURN_UDP) {
          bool& have_primary =
              server.host.find(':') == std::string::npos ? udp_v4 : udp_v6;
          if (have_primary) backup_turn_ |= bit;
          have_primary = true;
        }
        bit <<= 1;
        if (rank_paths) path_history_.ObserveRoute(server.host, server.port);
      }

      if (!registered_turn_ || !ice_config_.Fresh()) {
        LOG_WARN("No TURN endpoint could be registered from signaling configuration");
        if (MiniRtcIsRelayOnly(turn_mode_) || !ice_config_.Fresh()) {
          init_failed_.store(true);
          g_object_unref(agent);
          agent_.store(nullptr);
          g_main_loop_unref(loop);
          gloop_.store(nullptr);
          g_main_context_pop_thread_default(context);
          g_main_context_unref(context);
          gcontext_.store(nullptr);
          notify_init(-1);
          exit_nice_thread_ = true;
          return;
        }
      }
    }

    if (rank_paths) {
      for (const auto& endpoint : stun_endpoints)
        path_history_.ObserveRoute(endpoint.host, endpoint.port);
    }

    if (MiniRtcIsRelayOnly(turn_mode_)) {
      g_object_set(agent, "force-relay", true, NULL);
    }

    if (IsExperimentalEcnEnabled()) {
      nice_agent_attach_recv_ex(agent, stream_id_, NICE_COMPONENT_TYPE_RTP,
                                g_main_loop_get_context(loop),
                                &IceAgent::OnNiceRecvExStatic, this, nullptr);
    } else {
      nice_agent_attach_recv(agent, stream_id_, NICE_COMPONENT_TYPE_RTP,
                             g_main_loop_get_context(loop),
                             &IceAgent::OnNiceRecvStatic, this);
    }
    StartRoamWatch();

    nice_inited_.store(true);
    init_failed_.store(false);
    notify_init(0);
    g_main_loop_run(loop);
    g_main_context_pop_thread_default(context);
    exit_nice_thread_ = true;
  });

  {
    std::unique_lock<std::mutex> lk(init_mutex_);
    init_cv_.wait(lk, [this]() { return init_done_; });
  }

  if (init_status_ != 0 || init_failed_.load()) {
    if (nice_thread_.joinable()) {
      nice_thread_.join();
    }
    LOG_ERROR("Nice agent initialization failed");
    return -1;
  }

#ifdef SAVE_IO_STREAM
  std::string in_file_name =
      "ice_in_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)) +
      ".rtp";
  std::string out_file_name =
      "ice_out_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)) +
      ".rtp";
  file_in_ = fopen(in_file_name.c_str(), "w+b");
  if (!file_in_) {
    LOG_WARN("Fail to open ice_in.rtp");
  }
  file_out_ = fopen(out_file_name.c_str(), "w+b");
  if (!file_out_) {
    LOG_WARN("Fail to open ice_out.rtp");
  }
#endif

  GenerateDtlsCertificate();
  // LOG_INFO("Generated DTLS fingerprint: {}", dtls_fingerprint_);

  LOG_DEBUG("Nice agent init finish");
  return 0;
}

gboolean IceAgent::CloseNiceAgentStatic(gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  NiceAgent* agent = self->agent_.load();
  if (self->backup_source_) {
    g_source_destroy(self->backup_source_);
    g_source_unref(self->backup_source_);
    self->backup_source_ = nullptr;
  }
  self->CancelHistoryCheckpoint();
  // A long, healthy session is still recent at disconnect.
  self->RememberDirectPath();
  if (self->network_epoch_ && self->dtls_peer_verified_ && !self->dtls_failed_ &&
      self->relay_selected_ms_ && !self->last_direct_path_) {
    IcePathCache::Shared().Forget(self->peers_, self->network_epoch_,
                                  self->gather_wall_ms_);
  }
  // Only count a miss after an actual check and a usable authenticated
  // session. Short cancellations and handshake failures are inconclusive.
  if (self->network_epoch_ && self->dtls_peer_verified_ && !self->dtls_failed_ &&
      agent && self->stream_id_ &&
      (self->last_direct_path_ ||
       g_get_monotonic_time() / 1000 - self->gather_start_ms_.load() >= 30000) &&
      nice_agent_get_component_state(agent, self->stream_id_, 1) ==
          NICE_COMPONENT_STATE_READY) {
    self->history_hint_used_ =
        nice_agent_used_path_hint(agent, self->stream_id_, 1);
  }
  self->StopPunch();
  self->CancelLateCheck();
  self->StopRoamWatch();
  self->dtls_timer_.Stop();

  if (self->nice_inited_.load() && agent != nullptr &&
      self->stream_id_ != 0) {
    // close_async must run while this agent's thread-default context is still
    // being iterated. The completion callback removes the stream only after
    // libnice has released remote resources such as TURN allocations.
    nice_agent_close_async(agent, &IceAgent::OnNiceAgentClosedStatic, self);
  } else {
    self->agent_closed_.store(true);
    GMainLoop* loop = self->gloop_.load();
    if (loop != nullptr) {
      g_main_loop_quit(loop);
    }
  }

  return G_SOURCE_REMOVE;
}

void IceAgent::OnNiceAgentClosedStatic(
    GObject* source, [[maybe_unused]] GAsyncResult* result, gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  NiceAgent* agent = NICE_AGENT(source);

  if (self->stream_id_ != 0) {
    nice_agent_remove_stream(agent, self->stream_id_);
    self->stream_id_ = 0;
  }

  self->agent_closed_.store(true);
  LOG_DEBUG("Nice agent closed");

  GMainLoop* loop = self->gloop_.load();
  if (loop != nullptr) {
    g_main_loop_quit(loop);
  }
}

int IceAgent::DestroyIceAgent() {
  std::lock_guard<std::mutex> destroy_lock(destroy_mutex_);

  StopSending();
  if (destroyed_.exchange(true)) {
    return 0;
  }

  aux_probe_cancelled_.store(true, std::memory_order_release);
  {
    std::unique_ptr<NetworkChangeMonitor> net_monitor;
    {
      std::lock_guard<std::mutex> lock(net_change_cb_mutex_);
      net_monitor = std::move(network_change_monitor_);
      on_network_changed_ = nullptr;
    }
    if (net_monitor) {
      net_monitor->Stop();
    }
  }
  if (tcp_punch_engine_) {
    tcp_punch_engine_->Stop();
    tcp_punch_running_.store(false, std::memory_order_release);
  }
  JoinAuxProbeThread();
  JoinRebindProbeThread();
  tcp_punch_engine_.reset();

  if (port_mapping_client_) {
    port_mapping_client_->Cancel();
    std::optional<PortMappingLease> lease;
    std::string local_ip;
    {
      std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
      lease = port_mapping_lease_;
      port_mapping_lease_.reset();
      local_ip = port_mapping_local_ip_;
    }
    if (lease && lease->valid()) {
      port_mapping_client_->ReleaseMapping(*lease, local_ip);
    }
    port_mapping_client_.reset();
  }

  NiceAgent* agent = agent_.load();
  GMainContext* context = gcontext_.load();
  GMainLoop* loop = gloop_.load();

  if (context != nullptr && loop != nullptr && nice_thread_.joinable()) {
    g_main_context_invoke(context, &IceAgent::CloseNiceAgentStatic, this);
  } else if (loop != nullptr) {
    g_main_loop_quit(loop);
  }

  if (nice_thread_.joinable()) {
    nice_thread_.join();
  }

  // Re-join probe worker threads AFTER nice_thread_ has exited so no worker
  // spawned during the shutdown window can outlive DestroyIceAgent().
  JoinAuxProbeThread();
  JoinRebindProbeThread();
  {
    std::unique_ptr<NetworkChangeMonitor> net_monitor;
    {
      std::lock_guard<std::mutex> lock(net_change_cb_mutex_);
      net_monitor = std::move(network_change_monitor_);
      on_network_changed_ = nullptr;
    }
    if (net_monitor) {
      net_monitor->Stop();
    }
  }

  // Serialize the final update with the mobile checkpoint outside the ICE loop.
  if (history_write_.valid()) {
    history_write_.wait();
    history_write_ = {};
  }
  if (network_epoch_ && (last_direct_path_ || history_hint_used_)) {
    path_history_.Finish(peers_, network_epoch_, last_direct_path_,
                         history_hint_used_, g_get_real_time() / 1000);
  }

  // Destroy the agent while its private context is still alive so any
  // remaining libnice sources are detached before the context is released.
  {
    std::lock_guard<std::mutex> send_lock(send_mutex_);
    if (agent != nullptr) {
      g_object_unref(agent);
      agent_.store(nullptr);
    }
  }

  if (loop != nullptr) {
    g_main_loop_unref(loop);
    gloop_.store(nullptr);
  }

  if (context != nullptr) {
    g_main_context_unref(context);
    gcontext_.store(nullptr);
  }

  {
    std::lock_guard<std::mutex> lk(init_mutex_);
    init_done_ = false;
    init_status_ = -1;
  }
  nice_inited_.store(false);
  init_failed_.store(false);
  stream_id_ = 0;

  CleanupDtls();

  LOG_DEBUG("Destroy nice agent success");
  return 0;
}

std::string IceAgent::GenerateLocalSdp() {
  if (!nice_inited_) {
    LOG_ERROR("Nice agent has not been initialized");
    return "";
  }

  if (nullptr == agent_) {
    LOG_ERROR("Nice agent is nullptr");
    return "";
  }

  if (destroyed_) {
    LOG_ERROR("Nice agent is destroyed");
    return "";
  }

  gchar* video_sdp_gstr = nice_agent_generate_local_sdp(agent_);
  video_stream_sdp_ = video_sdp_gstr;
  g_free(video_sdp_gstr);

  audio_stream_sdp_ = video_stream_sdp_;
  data_stream_sdp_ = video_stream_sdp_;
  local_sdp_ = video_stream_sdp_;

  if (has_audio_stream_) {
    std::string to_replace = "video";
    std::string replacement = "audio";
    size_t pos = 0;
    while ((pos = audio_stream_sdp_.find(to_replace, pos)) !=
           std::string::npos) {
      audio_stream_sdp_.replace(pos, to_replace.length(), replacement);
      pos += replacement.length();
    }
    local_sdp_ += audio_stream_sdp_;
  }

  if (has_data_stream_) {
    std::string to_replace = "video";
    std::string replacement = "data";
    size_t pos = 0;
    while ((pos = data_stream_sdp_.find(to_replace, pos)) !=
           std::string::npos) {
      data_stream_sdp_.replace(pos, to_replace.length(), replacement);
      pos += replacement.length();
    }
    local_sdp_ += data_stream_sdp_;
  }

  if (CanRetryRelay()) {
    local_sdp_ += std::string(kRelayRetryAttribute) + "\r\n";
  }
  if (!use_reliable_ice_ && !MiniRtcIsRelayOnly(turn_mode_) &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(agent_.load()),
                                   "relay-upgrade-timeout") != nullptr) {
    local_sdp_ += std::string(kRelayUpgradeAttribute) + "\r\n";
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(agent_.load()),
                                     "stun-servers") != nullptr) {
      local_sdp_ += std::string(kP2pEnhancementAttribute) + "\r\n";
    }
  }
  if (CanAdvertiseUdpPunch()) {
    local_sdp_ += std::string(kUdpPunchAttribute) + "\r\n" +
                  kUdpPunchRetryAttribute + "\r\n" +
                  kUdpPunchStablePairAttribute + "\r\n";
    if (punch_config_.v2_enabled() && nice_agent_punch_get_v2_abi() >= 2) {
      local_sdp_ += std::string(kUdpPunchV2Attribute) + "\r\n";
      if (punch_config_.allow_standalone) {
        local_sdp_ += std::string(kUdpPunchStandaloneAttribute) + "\r\n";
      }
    }
    local_sdp_ += std::string(kUdpPunchFingerprintAttribute) + "sha-256 " +
                  dtls_fingerprint_ + "\r\n";
    if (!ice_config_.proxy && LateChecksEnabled())
      local_sdp_ += std::string(kLateCheckAttribute) + "\r\n";
  }
  if (enable_srtp_ || CanAdvertiseUdpPunch()) {
    local_sdp_ += std::string(kPmtuAuthAttribute) + "\r\n";
  }
  return local_sdp_;
}

bool IceAgent::CanAdvertiseUdpPunch() const {
  if (direct_policy_.enabled()) return false;
  auto* agent = agent_.load();
  return agent && !destroyed_ &&
         PunchEligible(punch_config_, PunchPlatformSupported(),
                       nice_agent_punch_get_v1_abi(), use_reliable_ice_,
                       turn_mode_ == MiniRtcTurnAutoUdpTcp, n_components_,
                       turn_mode_ == MiniRtcTurnDisabled) &&
         g_object_class_find_property(G_OBJECT_GET_CLASS(agent),
                                      "relay-upgrade-timeout") &&
         g_object_class_find_property(G_OBJECT_GET_CLASS(agent),
                                      "stun-servers");
}

std::string IceAgent::GetLocalStreamSdp(uint32_t stream_id) {
  if (!nice_inited_) {
    LOG_ERROR("Nice agent has not been initialized");
    return "";
  }

  if (nullptr == agent_) {
    LOG_ERROR("Nice agent is nullptr");
    return "";
  }

  if (destroyed_) {
    LOG_ERROR("Nice agent is destroyed");
    return "";
  }

  gchar* stream_sdp =
      nice_agent_generate_local_stream_sdp(agent_, stream_id, true);
  if (stream_sdp == nullptr) {
    LOG_ERROR("Failed to generate local stream sdp");
    return "";
  }
  local_sdp_ = stream_sdp;
  g_free(stream_sdp);
  return local_sdp_;
}

int IceAgent::SetRemoteSdp(const std::string& remote_sdp) {
  if (!nice_inited_) {
    LOG_ERROR("Nice agent has not been initialized");
    return -1;
  }

  if (nullptr == agent_) {
    LOG_ERROR("Nice agent is nullptr");
    return -1;
  }

  if (destroyed_) {
    LOG_ERROR("Nice agent is destroyed");
    return -1;
  }

  const std::string remote_ufrag = GetIceUsername(remote_sdp);
  const std::string remote_pwd = GetIcePassword(remote_sdp);
  if (remote_ufrag.empty() ||
      (!punch_remote_ufrag_.empty() && punch_remote_ufrag_ != remote_ufrag)) {
    return -1;
  }
  if (!remote_pwd.empty()) punch_remote_pwd_ = remote_pwd;
  const auto fingerprints = SplitIceFingerprint(remote_sdp);
  if (!fingerprints || fingerprints->sdp.empty()) return -1;
  const auto& fingerprint = fingerprints->fingerprint.empty()
                                ? fingerprints->punch_fingerprint
                                : fingerprints->fingerprint;
  if (!remote_fingerprint_.empty() && remote_fingerprint_ != fingerprint)
    return -1;
  const bool standard_srtp_key_layout =
      HasIceAttribute(remote_sdp, kSrtpKeyLayoutAttribute);
  if (!punch_remote_ufrag_.empty() &&
      remote_standard_srtp_key_layout_ != standard_srtp_key_layout) {
    LOG_ERROR("Changed SRTP key layout requires a new ICE transport");
    return -1;
  }
  remote_fingerprint_ = fingerprint;
  remote_standard_srtp_key_layout_ = standard_srtp_key_layout;
  pmtu_auth_negotiated_ = SupportsPmtuAuth(remote_sdp);
  // Never silently downgrade an SRTP-enabled agent to plaintext RTP when the
  // remote SDP omits the standard DTLS media fingerprint.
  if (enable_srtp_ && fingerprints->fingerprint.empty()) {
    LOG_ERROR("Rejecting remote SDP missing required DTLS fingerprint");
    return -1;
  }
  // Both peers must agree to keep checking after the first regular nomination.
  // An unmodified peer continues to use the standard libnice behavior.
  relay_retry_enabled_ = CanRetryRelay() && SupportsRelayRetry(remote_sdp);
  nice_agent_set_relay_retry(agent_, stream_id_, NICE_COMPONENT_TYPE_RTP,
                             relay_retry_enabled_.load());
  const bool has_upgrade_extension =
      g_object_class_find_property(G_OBJECT_GET_CLASS(agent_.load()),
                                   "relay-upgrade-timeout") != nullptr;
  const bool upgrade = !direct_policy_.enabled() && has_upgrade_extension &&
                       !use_reliable_ice_ && SupportsRelayUpgrade(remote_sdp) &&
                       !MiniRtcIsRelayOnly(turn_mode_);
  p2p_enhancement_enabled_.store(
      upgrade && SupportsP2pEnhancement(remote_sdp) &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(agent_.load()),
                                   "stun-servers"));
  // Hash the ordered ICE generation so both peers can correlate diagnostics.
  const auto generation =
      punch::GenerationId(PunchGenerationContext(remote_ufrag));
  uint64_t log_id = 0;
  for (size_t i = 0; i < sizeof(log_id); ++i)
    log_id = (log_id << 8) | generation[i];
  punch_log_id_ = log_id;
  const bool local_punch = CanAdvertiseUdpPunch();
  const bool peer_punch = SupportsUdpPunch(remote_sdp);
  const bool peer_v2 = SupportsUdpPunchV2(remote_sdp);
  const bool peer_standalone = SupportsUdpPunchStandalone(remote_sdp);
  // Parsing candidates can make ICE READY on its context immediately. Publish
  // the independent DTLS requirement before that callback can run.
  const bool standalone_eligible =
      local_punch && peer_punch && peer_v2 && peer_standalone &&
      punch_config_.v2_enabled() && punch_config_.allow_standalone &&
      nice_agent_punch_get_v2_abi() >= 2 && !ice_config_.proxy;
  punch_remote_supported_ =
      local_punch && peer_punch &&
      ((upgrade && !remote_fingerprint_.empty() &&
        (enable_srtp_ || !fingerprints->punch_fingerprint.empty())) ||
       standalone_eligible);
  punch_retry_supported_ =
      punch_remote_supported_ && SupportsUdpPunchRetry(remote_sdp);
  punch_stable_pair_supported_ =
      punch_retry_supported_ && SupportsUdpPunchStablePair(remote_sdp);
  punch_v2_supported_ = punch_remote_supported_ && punch_config_.v2_enabled() &&
                        peer_v2 && nice_agent_punch_get_v2_abi() >= 2;
  punch_standalone_supported_ = standalone_eligible;
  late_check_supported_ = punch_remote_supported_ && !ice_config_.proxy &&
                          LateChecksEnabled() && SupportsLateCheck(remote_sdp);
  const guint upgrade_window_ms =
      !upgrade ? 0u
               : (punch_v2_supported_.load()
                      ? static_cast<guint>(punch_config_.v2_total_duration_ms)
                      : 30000u);
  if (has_upgrade_extension) {
    g_object_set(agent_.load(), "relay-upgrade-timeout", upgrade_window_ms,
                 nullptr);
  }
  LOG_DEBUG(
      "ICE punch session={:016x} event=negotiated sdp_role={} "
      "upgrade_window_ms={} peer_upgrade={} forced_relay={} reliable={} "
      "local_support={} peer_support={} enabled={} v2={} standalone={} "
      "retry={} stable_pair={} late_check={}",
      log_id, punch_offer_peer_ ? "offer" : "answer", upgrade_window_ms,
      SupportsRelayUpgrade(remote_sdp), MiniRtcIsRelayOnly(turn_mode_),
      use_reliable_ice_, local_punch, peer_punch,
      punch_remote_supported_.load(), punch_v2_supported_.load(),
      punch_standalone_supported_.load(), punch_retry_supported_.load(),
      punch_stable_pair_supported_.load(), late_check_supported_.load());
  int ret = nice_agent_parse_remote_sdp(agent_, fingerprints->sdp.c_str());
  if (ret >= 0) {
    if (punch_remote_ufrag_.empty()) punch_remote_ufrag_ = remote_ufrag;
    if (punch_remote_supported_) punch_negotiated_once_ = true;
    ProbePredictedRemoteCandidates();
    if (punch_standalone_supported_) {
      DispatchIceCallback([this] { MaybeStartPunch(); });
    }
    return 0;
  } else {
    punch_remote_supported_ = false;
    punch_retry_supported_ = false;
    punch_stable_pair_supported_ = false;
    punch_v2_supported_ = false;
    punch_standalone_supported_ = false;
    late_check_supported_ = false;
    LOG_ERROR("Failed to parse remote SDP");
    return -1;
  }
}

int IceAgent::AddRemoteCandidate(const std::string& candidate_sdp) {
  if (!nice_inited_ || agent_ == nullptr || destroyed_ || stream_id_ == 0) {
    LOG_ERROR("Cannot add remote candidate to an inactive ICE agent");
    return -1;
  }

  NiceCandidate* candidate = nice_agent_parse_remote_candidate_sdp(
      agent_, stream_id_, candidate_sdp.c_str());
  if (candidate == nullptr) {
    LOG_ERROR("Failed to parse remote ICE candidate");
    return -1;
  }

  if (candidate->component_id != NICE_COMPONENT_TYPE_RTP) {
    LOG_WARN("Reject ICE candidate for unsupported component {}",
             candidate->component_id);
    nice_candidate_free(candidate);
    return -1;
  }

  GSList* candidates = nullptr;
  candidates = g_slist_append(candidates, candidate);
  const int added = nice_agent_set_remote_candidates(
      agent_, stream_id_, candidate->component_id, candidates);
  if (added > 0) {
    char address[NICE_ADDRESS_STRING_LEN] = {};
    nice_address_to_string(&candidate->addr, address);
    LOG_DEBUG("Remote ICE candidate type={} transport={} address={}:{} priority={}",
             nice_candidate_type_to_string(candidate->type),
             nice_candidate_transport_to_string(candidate->transport), address,
             nice_address_get_port(&candidate->addr), candidate->priority);
  }
  g_slist_free(candidates);
  nice_candidate_free(candidate);

  if (added <= 0) {
    LOG_ERROR("libnice rejected remote ICE candidate");
    return -1;
  }

  ProbePredictedRemoteCandidates();
  return 0;
}

void IceAgent::OnStunMappingStatic(NiceAgent*, NiceCandidate* sample,
                                   const gchar* server_ip, guint server_port,
                                   guint sequence, gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  if (!sample || !server_ip || self->destroyed_) return;
  char base[NICE_ADDRESS_STRING_LEN] = {}, mapped[NICE_ADDRESS_STRING_LEN] = {};
  nice_address_to_string(&sample->base_addr, base);
  nice_address_to_string(&sample->addr, mapped);
  const std::string key =
      std::to_string(sample->stream_id) + "/" +
      std::to_string(sample->component_id) + "/" + base + ":" +
      std::to_string(nice_address_get_port(&sample->base_addr));
  NatMappingAnalysis analysis;
  {
    std::lock_guard<std::mutex> lock(self->nat_mutex_);
    if (!self->nat_samples_.count(key) && self->nat_samples_.size() >= 64)
      return;
    auto& samples = self->nat_samples_[key];
    if (samples.size() >= 32) return;
    samples.push_back(
        {server_ip, static_cast<uint16_t>(server_port), mapped,
         static_cast<uint16_t>(nice_address_get_port(&sample->addr)),
         sequence});
    if (self->punch_config_.enabled() && PunchPlatformSupported()) {
      // A real libnice same-socket STUN mapping ALWAYS supersedes any synthetic
      // "nic/" or "fresh/" snapshot (whose samples came from an ephemeral probe
      // socket). Preserve any ECMP extra_ips and VPN promotion cost before
      // erasing the synthetic entry.
      std::vector<std::string> carried_extra_ips;
      bool carried_vpn_promo = false;
      for (auto it = self->punch_snapshots_.begin();
           it != self->punch_snapshots_.end();) {
        const bool is_synth = it->first.rfind("nic/", 0) == 0 ||
                              it->first.rfind("fresh/", 0) == 0;
        if (is_synth && it->second.local_ip == base) {
          if (it->second.nic_cost == 0 &&
              it->second.nic_kind == NicKind::VpnOverlay) {
            carried_vpn_promo = true;
          }
          for (const auto& eip : it->second.extra_ips) {
            if (std::find(carried_extra_ips.begin(), carried_extra_ips.end(),
                          eip) == carried_extra_ips.end() &&
                carried_extra_ips.size() < 15) {
              carried_extra_ips.push_back(eip);
            }
          }
          it = self->punch_snapshots_.erase(it);
        } else {
          ++it;
        }
      }
      auto& snapshot = self->punch_snapshots_[key];
      if (!snapshot.socket) {
        snapshot.socket = ++self->punch_snapshot_id_;
        snapshot.generation = self->punch_epoch_;
        snapshot.local_ip = base;
        snapshot.local_port = nice_address_get_port(&sample->base_addr);
        snapshot.component = sample->component_id;
        snapshot.addr_family = DetectIpFamily(base);
        snapshot.nic_kind = ClassifyLocalIpNicKind(base);
        snapshot.nic_cost =
            carried_vpn_promo ? 0u : NicKindCost(snapshot.nic_kind);
        // The STUN result's foundation describes srflx. Resolve its actual
        // original host foundation, so later base-lifetime checks compare host.
        GSList* candidates = nice_agent_get_local_candidates(
            self->agent_, sample->stream_id, sample->component_id);
        for (auto* i = candidates; i; i = i->next) {
          const auto* c = static_cast<NiceCandidate*>(i->data);
          if (c->type == NICE_CANDIDATE_TYPE_HOST &&
              c->transport == NICE_CANDIDATE_TRANSPORT_UDP &&
              nice_address_equal(&c->addr, &sample->base_addr))
            snapshot.foundation = c->foundation;
        }
        g_slist_free_full(
            candidates, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
      } else if (carried_vpn_promo) {
        snapshot.nic_cost = 0;
      }
      for (const auto& eip : carried_extra_ips) {
        if (eip != mapped &&
            std::find(snapshot.extra_ips.begin(), snapshot.extra_ips.end(),
                      eip) == snapshot.extra_ips.end() &&
            snapshot.extra_ips.size() < 15) {
          snapshot.extra_ips.push_back(eip);
        }
      }
      const auto aux_it = self->aux_extra_ips_by_ip_.find(base);
      if (aux_it != self->aux_extra_ips_by_ip_.end()) {
        for (const auto& eip : aux_it->second) {
          if (eip != mapped &&
              std::find(snapshot.extra_ips.begin(), snapshot.extra_ips.end(),
                        eip) == snapshot.extra_ips.end() &&
              snapshot.extra_ips.size() < 15) {
            snapshot.extra_ips.push_back(eip);
          }
        }
      }
      snapshot.samples.push_back(
          {snapshot.socket, snapshot.generation, server_ip, mapped,
           static_cast<uint16_t>(server_port),
           static_cast<uint16_t>(nice_address_get_port(&sample->addr)),
           g_get_monotonic_time() / 1000, sequence});
      if (snapshot.addr_family == 6) {
        self->ipv6_stun_verified_.store(true, std::memory_order_release);
        SetSnapshotIpv6Verified(snapshot, true);
      } else if (snapshot.addr_family == 4) {
        const bool was_blocked =
            self->local_udp_blocked_.exchange(false, std::memory_order_acq_rel);
        self->aux_udp_stun_ok_.store(true, std::memory_order_release);
        self->udp_stun_confirmed_.store(true, std::memory_order_release);
        if (was_blocked) {
          self->DispatchIceCallback([self] {
            if (!self->destroyed_ && self->punch_runtime_) {
              self->punch_runtime_->SetLocalUdpBlocked(false);
            }
          });
        }
        const uint16_t mport = nice_address_get_port(&sample->addr);
        if (mapped[0] != '\0' && mport != 0) {
          self->last_known_ext_by_ip_[base] = {mapped, mport};
        }
      }
      if (snapshot.samples.size() == 1 &&
          self->aux_probe_done_.load(std::memory_order_acquire)) {
        snapshot.single_sample_fallback = true;
      }
    }
    analysis = AnalyzeNatMappings(
        samples, base, nice_address_get_port(&sample->base_addr));
  }
  if (DetectIpFamily(base) == 4 && IsPublicPortMappingIp(mapped)) {
    self->DispatchIceCallback([self] { self->MaybeFlushPendingPortMapping(); });
  }
  if (analysis.nat_type != NatType::Unknown) {
    std::lock_guard<std::mutex> lock(self->p2p_diag_mutex_);
    self->cached_p2p_diag_.local_nat_type = NatTypeName(analysis.nat_type);
    self->cached_p2p_diag_.local_nat_step = analysis.port_step;
  }
  if (DetectIpFamily(base) == 4 &&
      (!IsPublicIpv4ForPrediction(base) ||
       (mapped[0] != '\0' && std::string_view(base) != mapped))) {
    self->TryStartPortMapping(base, nice_address_get_port(&sample->base_addr));
  }
  if (DetectIpFamily(base) == 4) {
    // Track observed external mapping in EndpointStabilityTracker (5m10s TTL)
    // to prevent transient STUN hiccups from dropping valid public endpoints.
    const int64_t now_ms = g_get_monotonic_time() / 1000;
    const uint16_t mapped_port = nice_address_get_port(&sample->addr);
    self->endpoint_tracker_.Update(
        {{mapped, mapped_port, std::string("stun:") + base}}, now_ms);
    // Static port-forward heuristic: when behind Hard NAT with an
    // explicitly pinned local UDP port, advertise STUN_IP:local_port as a
    // static port-forward candidate for immediate manual-forwarding hits.
    const uint16_t fixed_port =
        self->fixed_host_udp_port_.load(std::memory_order_acquire);
    if (fixed_port != 0) {
      if (const auto hint = BuildStaticPortForwardHint(
              analysis.nat_type, mapped, mapped_port, fixed_port);
          hint && hint->valid()) {
        const std::string base_ip_copy = base;
        const uint16_t base_port = nice_address_get_port(&sample->base_addr);
        self->DispatchIceCallback(
            [self, base_ip_copy, base_port, hint = *hint]() {
              if (self->destroyed_ || !self->agent_ || !self->stream_id_ ||
                  nice_agent_punch_get_v2_abi() < 4)
                return;
              NiceAddress baddr{}, maddr{};
              nice_address_init(&baddr);
              nice_address_init(&maddr);
              if (!nice_address_set_from_string(&baddr, base_ip_copy.c_str()) ||
                  !nice_address_set_from_string(&maddr, hint.ip.c_str()))
                return;
              nice_address_set_port(&baddr, base_port);
              nice_address_set_port(&maddr, hint.port);
              nice_agent_add_portmapped_candidate(
                  self->agent_, self->stream_id_, 1, &baddr, &maddr);
            });
      }
    }
  }
  if (DetectIpFamily(base) == 4 && analysis.samples >= 2) {
    self->StartAuxNatProbes(base, nice_address_get_port(&sample->addr),
                            analysis.nat_type);
  }
  if (self->punch_config_.enabled() &&
      (analysis.samples >= 2 ||
       (analysis.samples == 1 &&
        self->aux_probe_done_.load(std::memory_order_acquire)))) {
    self->DispatchIceCallback([self] {
      self->punch_mapping_updated_ = true;
      if (self->punch_ineligible_retry_pending_ &&
          self->punch_ineligible_retries_ < 1 && !self->punch_runtime_ &&
          !self->punch_source_ && self->dtls_peer_verified_ &&
          self->punch_remote_supported_ &&
          self->relay_fallback_mode_.load(std::memory_order_acquire) == 0) {
        self->punch_ineligible_retry_pending_ = false;
        ++self->punch_ineligible_retries_;
        const int64_t now_ms = g_get_monotonic_time() / 1000;
        ++self->punch_epoch_;
        {
          std::lock_guard<std::mutex> lock(self->nat_mutex_);
          const bool aux_done =
              self->aux_probe_done_.load(std::memory_order_acquire);
          for (auto& [_, snap] : self->punch_snapshots_) {
            snap.generation = self->punch_epoch_;
            if (aux_done && snap.samples.size() == 1) {
              snap.single_sample_fallback = true;
            }
            for (auto& s : snap.samples) {
              s.generation = self->punch_epoch_;
              s.received_ms = now_ms;
            }
          }
        }
        self->punch_attempted_ = false;
        self->punch_standalone_active_ = false;
        LOG_INFO(
            "ICE punch session={:016x} event=ineligible-auto-retry epoch={}",
            self->punch_log_id_.load(), self->punch_epoch_);
      }
      self->MaybeStartPunch();
    });
  }
  LOG_INFO(
      "ICE STUN sample: sequence={} samples={} mapping={} "
      "port_pattern={} step={}",
      sequence, analysis.samples, analysis.mapping, analysis.port_pattern,
      analysis.port_step);
  LOG_DEBUG("ICE STUN sample session={:016x} base={} server={}:{} mapped={}:{}",
            self->punch_log_id_.load(), key, server_ip, server_port, mapped,
            nice_address_get_port(&sample->addr));
}

void IceAgent::ProbePredictedRemoteCandidates() {
  NiceAgent* agent = agent_.load();
  if (!agent || destroyed_ || !p2p_enhancement_enabled_) return;
  NiceCandidate *selected_local = nullptr, *selected_remote = nullptr;
  if (nice_agent_get_selected_pair(agent, stream_id_, NICE_COMPONENT_TYPE_RTP,
                                   &selected_local, &selected_remote) &&
      selected_local && selected_remote &&
      selected_local->type != NICE_CANDIDATE_TYPE_RELAYED &&
      selected_remote->type != NICE_CANDIDATE_TYPE_RELAYED)
    return;

  GSList* remote = nice_agent_get_remote_candidates(agent, stream_id_,
                                                    NICE_COMPONENT_TYPE_RTP);
  std::set<std::string> non_hairpin_local_public_ips;
  if (hairpin_state_.load(std::memory_order_acquire) == 0) {
    GSList* locals = nice_agent_get_local_candidates(agent, stream_id_,
                                                     NICE_COMPONENT_TYPE_RTP);
    for (GSList* item = locals; item; item = item->next) {
      auto* lc = static_cast<NiceCandidate*>(item->data);
      if (lc->type != NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE ||
          lc->transport != NICE_CANDIDATE_TRANSPORT_UDP)
        continue;
      char lip[NICE_ADDRESS_STRING_LEN] = {};
      nice_address_to_string(&lc->addr, lip);
      if (IsPublicIpv4ForPrediction(lip)) {
        non_hairpin_local_public_ips.insert(lip);
      }
    }
    g_slist_free_full(locals,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  }
  GSList* predicted = nullptr;
  std::set<std::string> known_addresses;
  for (GSList* item = remote; item; item = item->next) {
    auto* c = static_cast<NiceCandidate*>(item->data);
    if (c->transport != NICE_CANDIDATE_TRANSPORT_UDP) continue;
    char ip[NICE_ADDRESS_STRING_LEN] = {};
    nice_address_to_string(&c->addr, ip);
    known_addresses.insert(std::string(ip) + ":" +
                           std::to_string(nice_address_get_port(&c->addr)));
  }
  {
    std::lock_guard<std::mutex> lock(prediction_mutex_);
    std::map<std::string, std::vector<NiceCandidate*>> srflx_by_ip;
    for (GSList* item = remote; item; item = item->next) {
      auto* candidate = static_cast<NiceCandidate*>(item->data);
      if (candidate->type != NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE ||
          candidate->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
          strncmp(candidate->foundation, "px-", 3) == 0 ||
          !nice_address_is_valid(&candidate->base_addr) ||
          nice_address_get_port(&candidate->base_addr) == 0)
        continue;
      char ip[NICE_ADDRESS_STRING_LEN] = {}, base[NICE_ADDRESS_STRING_LEN] = {};
      nice_address_to_string(&candidate->addr, ip);
      if (!IsPublicIpv4ForPrediction(ip)) continue;
      if (non_hairpin_local_public_ips.count(ip) != 0) {
        LOG_INFO(
            "ICE peers share same public IP {} behind non-hairpinning NAT; "
            "skipping dead hairpin prediction in favor of direct LAN host "
            "candidates",
            ip);
        continue;
      }
      srflx_by_ip[ip].push_back(candidate);
      if (nice_address_is_valid(&candidate->base_addr))
        nice_address_to_string(&candidate->base_addr, base);
      const std::string group =
          std::string(ip) + "/" + base + ":" +
          std::to_string(nice_address_get_port(&candidate->base_addr));
      const auto ports = port_predictor_.Observe(
          group, nice_address_get_port(&candidate->addr));
      for (uint16_t port : ports) {
        // set_remote_candidates updates existing candidates by address. A
        // hypothesis must never overwrite a real candidate from another group.
        if (!known_addresses
                 .insert(std::string(ip) + ":" + std::to_string(port))
                 .second)
          continue;
        NiceCandidate* hypothesis = nice_candidate_copy(candidate);
        nice_address_set_port(&hypothesis->addr, port);
        g_snprintf(hypothesis->foundation, sizeof(hypothesis->foundation),
                   "px-%u", port);
        // Preserve the normal preference for observed srflx and host
        // candidates.
        if (hypothesis->priority > 256) hypothesis->priority -= 256;
        predicted = g_slist_prepend(predicted, hypothesis);
      }
      if (!ports.empty()) {
        LOG_DEBUG("ICE bounded port prediction group={} new={} total={}/{}",
                 group, ports.size(), port_predictor_.predictions(),
                 RemotePortPredictor::kMaxPredictions);
      }
    }

    // Observe peer-reflexive (PRFLX) remote candidates against advertised
    // SRFLX candidates on the same public IP to catch enterprise linear
    // symmetric NAT offsets (e.g. +1/+2) even when only 1 STUN sample arrived.
    for (GSList* item = remote; item; item = item->next) {
      auto* prflx = static_cast<NiceCandidate*>(item->data);
      if (prflx->type != NICE_CANDIDATE_TYPE_PEER_REFLEXIVE ||
          prflx->transport != NICE_CANDIDATE_TRANSPORT_UDP)
        continue;
      char ip[NICE_ADDRESS_STRING_LEN] = {};
      nice_address_to_string(&prflx->addr, ip);
      if (!IsPublicIpv4ForPrediction(ip) ||
          non_hairpin_local_public_ips.count(ip) != 0)
        continue;
      const auto it = srflx_by_ip.find(ip);
      if (it == srflx_by_ip.end()) continue;
      const uint16_t prflx_port = nice_address_get_port(&prflx->addr);
      NiceCandidate* best_srflx = nullptr;
      int best_abs_delta = 65;
      for (NiceCandidate* sc : it->second) {
        const uint16_t sp = nice_address_get_port(&sc->addr);
        const int ad = std::abs(int(prflx_port) - int(sp));
        if (ad >= 1 && ad < best_abs_delta) {
          best_abs_delta = ad;
          best_srflx = sc;
        }
      }
      if (!best_srflx) continue;
      const uint16_t srflx_port = nice_address_get_port(&best_srflx->addr);
      const auto ports =
          port_predictor_.ObservePeerReflexive(ip, srflx_port, prflx_port);
      size_t added_from_prflx = 0;
      for (uint16_t port : ports) {
        if (!known_addresses
                 .insert(std::string(ip) + ":" + std::to_string(port))
                 .second)
          continue;
        NiceCandidate* hypothesis = nice_candidate_copy(best_srflx);
        nice_address_set_port(&hypothesis->addr, port);
        g_snprintf(hypothesis->foundation, sizeof(hypothesis->foundation),
                   "px-%u", port);
        if (hypothesis->priority > 256) hypothesis->priority -= 256;
        predicted = g_slist_prepend(predicted, hypothesis);
        ++added_from_prflx;
      }
      if (added_from_prflx > 0) {
        LOG_INFO(
            "ICE PRFLX delta prediction: ip={} srflx={} prflx={} delta={} "
            "added={}",
            ip, srflx_port, prflx_port, int(prflx_port) - int(srflx_port),
            added_from_prflx);
      }
    }
  }
  g_slist_free_full(remote,
                    reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  if (predicted) {
    // Normal libnice checks provide pacing, credentials, peer-reflexive
    // learning and nomination. Never send application traffic to an unvalidated
    // guess.
    const int added = nice_agent_set_remote_candidates(
        agent, stream_id_, NICE_COMPONENT_TYPE_RTP, predicted);
    LOG_INFO(
        "ICE added {} predicted remote candidates for authenticated checks",
        added);
    g_slist_free_full(predicted,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  }
}

int IceAgent::SetRemoteCandidateGatheringDone() {
  if (!nice_inited_ || agent_ == nullptr || destroyed_ || stream_id_ == 0) {
    LOG_ERROR("Cannot finish remote gathering on an inactive ICE agent");
    return -1;
  }

  if (!nice_agent_peer_candidate_gathering_done(agent_, stream_id_)) {
    LOG_ERROR("libnice rejected remote candidate-gathering-done");
    return -1;
  }

  LOG_DEBUG("Remote ICE candidate gathering is complete");
  return 0;
}

bool IceAgent::ApplyPathHint() {
  if (!network_epoch_) return false;
  const auto now = gather_wall_ms_;
  auto last = IcePathCache::Shared().Lookup(peers_, network_epoch_, now);
  // Prefer a recent exact match. Beyond five minutes the in-memory entry
  // would only rank checks, so consult local port history first.
  if (!last || IcePathCache::Preference(now - last->last_used_ms) == NICE_PATH_RANK) {
    auto path = path_history_.Lookup(peers_, network_epoch_, now);
    if (path && nice_agent_set_direct_path_hint(
                    agent_, stream_id_, NICE_COMPONENT_TYPE_RTP, &*path,
                    NICE_PATH_HISTORY)) {
      LOG_DEBUG("ICE path history hit reuse_port={}",
                nice_address_get_port(&path->base) != 0);
      return false;
    }
  }
  if (!last) return false;
  if (nice_interfaces_get_if_index_by_addr(&last->path.base) !=
      last->interface_index)
    return false;
  const auto age = now - last->last_used_ms;
  const auto preference = IcePathCache::Preference(age);
  if (nice_agent_set_direct_path_hint(agent_, stream_id_, NICE_COMPONENT_TYPE_RTP,
                                      &last->path, preference)) {
    LOG_DEBUG("ICE reconnect hint age_ms={} reuse_port={} previous_direct_ms={}",
              age, preference >= NICE_PATH_REUSE, last->connected_ms);
    // Disk history, including rank-only matches, never postpones fallback.
    return (preference == NICE_PATH_RECENT || preference == NICE_PATH_REUSE) &&
           last->connected_ms >= 0 && last->connected_ms <= 1000;
  }
  return false;
}

void IceAgent::RememberDirectPath() {
  if (!network_epoch_ || !dtls_peer_verified_ || dtls_failed_ || !agent_)
    return;
  NiceDirectPath path{};
  if (!nice_agent_get_direct_path(agent_, stream_id_, NICE_COMPONENT_TYPE_RTP,
                                  &path))
    return;
  const unsigned index = nice_interfaces_get_if_index_by_addr(&path.base);
  if (!index) return;
  if (direct_ready_ms_ < 0) {
    direct_ready_ms_ = g_get_monotonic_time() / 1000 - gather_start_ms_.load();
    LOG_DEBUG("ICE authenticated direct path ready_ms={}", direct_ready_ms_);
  }
  if (last_direct_path_ && !SameDirectPath(last_direct_path_->path, path))
    CancelHistoryCheckpoint();
  last_direct_path_ = IcePathCache::Entry{
      path, index, direct_ready_ms_, g_get_real_time() / 1000};
  IcePathCache::Shared().Store(peers_, network_epoch_, *last_direct_path_);
  if (kMobileIce && !destroyed_ && !send_disabled_ && !history_source_ &&
      !history_write_.valid() && EnabledByDefault("MINIRTC_ICE_PATH_HISTORY"))
    ScheduleHistoryCheckpoint();
}

void IceAgent::CancelHistoryCheckpoint() {
  if (!history_source_) return;
  g_source_destroy(history_source_);
  g_source_unref(history_source_);
  history_source_ = nullptr;
}

void IceAgent::ScheduleHistoryCheckpoint() {
  // Mobile apps may be suspended without a normal disconnect. Save once
  // while the verified UDP pair is still ready, before the app goes away.
  history_source_ = g_timeout_source_new(kHistoryCheckpointDelayMs);
  g_source_set_callback(
      history_source_,
      [](gpointer data) -> gboolean {
        auto* self = static_cast<IceAgent*>(data);
        g_source_unref(self->history_source_);
        self->history_source_ = nullptr;
        NiceDirectPath path{};
        if (self->destroyed_ || self->send_disabled_ || self->dtls_failed_ ||
            !self->dtls_peer_verified_ || !self->last_direct_path_ ||
            !nice_agent_get_direct_path(self->agent_, self->stream_id_, 1, &path) ||
            !SameDirectPath(self->last_direct_path_->path, path))
          return G_SOURCE_REMOVE;
        // Never wait on storage from the ICE context. The worker owns its
        // snapshot and verifies the network epoch again before writing.
        try {
          self->history_write_ = std::async(
              std::launch::async,
              [history = self->path_history_, peers = self->peers_,
               epoch = self->network_epoch_, entry = *self->last_direct_path_] {
                history.Finish(peers, epoch, entry, /*tried_hint=*/false,
                               g_get_real_time() / 1000, /*checkpoint=*/true);
              });
        } catch (const std::system_error&) {
          LOG_DEBUG("ICE history checkpoint unavailable, saving at disconnect");
        }
        return G_SOURCE_REMOVE;
      },
      this, nullptr);
  g_source_attach(history_source_, gcontext_);
}

bool IceAgent::CanGatherBeforeAnswer() const {
  return controlling_ && use_trickle_ice_ && !use_reliable_ice_ &&
         !MiniRtcIsRelayOnly(turn_mode_) && !ice_config_.proxy &&
         !direct_policy_.enabled() && EnabledByDefault("MINIRTC_ICE_EARLY_GATHER");
}

void IceAgent::ScheduleBackupTurn() {
  if (!backup_turn_) return;
  DispatchIceCallback([this] {
    backup_source_ = g_timeout_source_new(kBackupTurnDelayMs);
    g_source_set_callback(
        backup_source_,
        [](gpointer data) -> gboolean {
          auto* self = static_cast<IceAgent*>(data);
          g_source_unref(self->backup_source_);
          self->backup_source_ = nullptr;
          if (self->destroyed_ || self->send_disabled_) return G_SOURCE_REMOVE;
          NiceDirectPath path{};
          const bool direct =
              self->dtls_peer_verified_ && !self->dtls_failed_ &&
              nice_agent_get_direct_path(self->agent_, self->stream_id_, 1, &path);
          const bool cancel = direct || !self->ice_config_.Fresh();
          nice_agent_set_deferred_turn(self->agent_, self->stream_id_, 0, cancel);
          if (!cancel) self->ConfigureSocketBuffers();
          LOG_DEBUG("ICE backup TURN cancelled={} verified_direct={}", cancel, direct);
          return G_SOURCE_REMOVE;
        },
        this, nullptr);
    g_source_attach(backup_source_, gcontext_);
  });
}

int IceAgent::GatherCandidates(bool before_answer) {
  if (!nice_inited_) {
    LOG_ERROR("Nice agent has not been initialized");
    return -1;
  }

  if (nullptr == agent_) {
    LOG_ERROR("Nice agent is nullptr");
    return -1;
  }

  if (destroyed_) {
    LOG_ERROR("Nice agent is destroyed");
    return -1;
  }

  if (before_answer && !CanGatherBeforeAnswer()) return -1;
  int64_t not_started = 0;
  if (!gather_start_ms_.compare_exchange_strong(
          not_started, g_get_monotonic_time() / 1000)) {
    if (!before_answer && awaiting_answer_) {
      awaiting_answer_ = false;
      if (registered_turn_) {
        const bool expired = !ice_config_.Fresh();
        nice_agent_set_deferred_turn(agent_, stream_id_, expired ? 0 : backup_turn_,
                                     expired);
        ConfigureSocketBuffers();
        if (!expired) ScheduleBackupTurn();
      }
    }
    return 0;
  }
  gather_wall_ms_ = g_get_real_time() / 1000;
  const bool recent_direct = ApplyPathHint();
  if (!recent_direct || !use_trickle_ice_ || use_reliable_ice_ ||
      turn_mode_ != MiniRtcTurnAutoUdpTcp || ice_config_.proxy ||
      !EnabledByDefault("MINIRTC_ICE_STAGE_TURN"))
    backup_turn_ = 0;
  const guint deferred = before_answer ? registered_turn_ : backup_turn_;
  if (deferred)
    nice_agent_set_deferred_turn(agent_, stream_id_, deferred, FALSE);
  if (!nice_agent_gather_candidates(agent_, stream_id_)) {
    if (deferred) nice_agent_set_deferred_turn(agent_, stream_id_, 0, TRUE);
    gather_start_ms_ = 0;
    LOG_ERROR("Failed to start candidate gathering");
    if (direct_policy_.enabled() && direct_error_)
      direct_error_(MiniRtcDirectNetworkPolicyFailed);
    return -1;
  }

  awaiting_answer_ = before_answer;
  ConfigureSocketBuffers();
  if (!before_answer) ScheduleBackupTurn();
  if (!aux_probe_started_.load(std::memory_order_acquire)) {
    const auto active_v4s = CollectActiveLocalIpv4s(agent_, stream_id_);
    StartAuxNatProbesMultiNic(active_v4s, 0, NatType::Unknown);
  }
  return 0;
}

void IceAgent::ConfigureSocketBuffers() {
  // libnice creates the component sockets during gathering. The OS may
  // clamp these requests; keep its existing buffers if a setting is rejected.
  for (guint component = 1; component <= n_components_; ++component) {
    auto* sockets = nice_agent_get_sockets(agent_, stream_id_, component);
    if (!sockets) continue;
    for (guint i = 0; i < sockets->len; ++i) {
      auto* socket = G_SOCKET(g_ptr_array_index(sockets, i));
      const GSocketType sock_type = g_socket_get_socket_type(socket);
      const intptr_t sock_fd = static_cast<intptr_t>(g_socket_get_fd(socket));
      const GSocketFamily fam = g_socket_get_family(socket);
      if (sock_type == G_SOCKET_TYPE_STREAM) {
        ConfigureTcpSocketNoDelay(sock_fd);
        if (fam == G_SOCKET_FAMILY_IPV4 || fam == G_SOCKET_FAMILY_IPV6) {
          ConfigureSocketInteractiveQos(sock_fd, fam == G_SOCKET_FAMILY_IPV6,
                                        /*is_tcp=*/true);
        }
        continue;
      }
      if (sock_type != G_SOCKET_TYPE_DATAGRAM) continue;
      // UDP ICMP Port Unreachable immunity (Windows
      // SIO_UDP_CONNRESET = FALSE; Linux IP_RECVERR = 0) and ensure DF=0 on
      // normal media sockets so PMTUD never causes permanent media blackholes.
      DisableUdpConnReset(sock_fd);
      if (fam == G_SOCKET_FAMILY_IPV4 || fam == G_SOCKET_FAMILY_IPV6) {
        SetSocketDontFragment(sock_fd, fam == G_SOCKET_FAMILY_IPV6, false);
        ConfigureSocketInteractiveQos(sock_fd, fam == G_SOCKET_FAMILY_IPV6,
                                      /*is_tcp=*/false);
      }
      for (int option : {SO_RCVBUF, SO_SNDBUF}) {
        int current = 0;
        // Raise UDP socket buffer ceiling to 7 MiB for burst hole-punching.
        constexpr int target = 7 * 1024 * 1024;
        if (g_socket_get_option(socket, SOL_SOCKET, option, &current, nullptr) &&
            current < target)
          g_socket_set_option(socket, SOL_SOCKET, option, target, nullptr);
      }
    }
    g_ptr_array_unref(sockets);
  }
}

ICE_STATE IceAgent::GetIceState() {
  if (send_disabled_) {
    return ICE_STATE_DESTROYED;
  }
  if (!nice_inited_) {
    return ICE_STATE_NOT_INITIALIZED;
  }
  if (nullptr == agent_) {
    return ICE_STATE_NULLPTR;
  }
  if (destroyed_) {
    return ICE_STATE_DESTROYED;
  }
  state_ = (ICE_STATE)nice_agent_get_component_state(agent_, stream_id_, 1);
  return state_;
}

int IceAgent::Send(const char* data, size_t size) {
  if (!data || size == 0 || size > static_cast<size_t>(G_MAXUINT) ||
      send_disabled_) {
    return -1;
  }

  std::lock_guard<std::mutex> send_lock(send_mutex_);
  if (send_disabled_) {
    return -1;
  }
  if (!nice_inited_) {
    LOG_ERROR("Nice agent has not been initialized");
    return -1;
  }

  NiceAgent* agent = agent_.load();
  if (nullptr == agent) {
    LOG_ERROR("Nice agent is nullptr");
    return -1;
  }

  if (destroyed_) {
    return -1;
  }

  if (agent_closed_) {
    LOG_ERROR("Nice agent is closed");
    return -1;
  }

  const gint ret = nice_agent_send(
      agent, stream_id_, 1, static_cast<guint>(size), data);
  if (ret > 0) {
    last_app_tx_ms_.store(g_get_monotonic_time() / 1000,
                          std::memory_order_relaxed);
    app_tx_count_.fetch_add(1, std::memory_order_relaxed);
  }

#ifdef SAVE_IO_STREAM
  if (file_out_) fwrite(data, 1, size, file_out_);
#endif

  return ret == static_cast<gint>(size) ? 0 : -1;
}

void IceAgent::StopSending() { send_disabled_.store(true); }

void IceAgent::CleanupDtls() {
  dtls_timer_.Stop();
  if (ssl_) {
    SSL_free(ssl_);
    ssl_ = nullptr;
  }
  if (ssl_ctx_) {
    SSL_CTX_free(ssl_ctx_);
    ssl_ctx_ = nullptr;
  }
  bio_ = nullptr;
  dtls_started_ = false;
  relay_retry_enabled_ = false;
  dtls_handshake_done_ = false;
  dtls_peer_verified_ = false;
  dtls_failed_ = false;
  remote_standard_srtp_key_layout_ = false;
  pmtu_auth_negotiated_ = false;
  pmtu_keys_ready_ = false;
  OPENSSL_cleanse(pmtu_tx_key_.data(), pmtu_tx_key_.size());
  OPENSSL_cleanse(pmtu_rx_key_.data(), pmtu_rx_key_.size());
  next_punch_control_seq_ = 1;
  inband_hello_replay_.Clear();
  standalone_hello_replay_.Clear();
  punch_remote_ufrag_.clear();
  remote_fingerprint_.clear();

  {
    std::lock_guard<std::mutex> lk(dtls_mutex_);
    std::queue<std::vector<uint8_t>> empty;
    std::swap(dtls_incoming_, empty);
  }
}

bool IceAgent::IsDtlsRecord(const uint8_t* data, size_t len) {
  if (len < 13) return false;  // DTLS Record Header = 13 bytes
  uint8_t ct = data[0];
  if (ct < 20 || ct > 25) return false;  // 20..25
  // version: 0xFE FF (DTLS1.0), 0xFE FD (DTLS1.2), 0xFE FC (DTLS1.3 draft)
  return (data[1] == 0xFE) &&
         (data[2] == 0xFF || data[2] == 0xFD || data[2] == 0xFC);
}

BIO_METHOD* IceAgent::BIO_s_nice() {
  static BIO_METHOD* m = [] {
    BIO_METHOD* method = BIO_meth_new(BIO_TYPE_SOURCE_SINK, "libnice-bio");
    if (method) {
      BIO_meth_set_write(method, &IceAgent::bio_nice_write);
      BIO_meth_set_read(method, &IceAgent::bio_nice_read);
      BIO_meth_set_create(method, &IceAgent::bio_nice_new);
      BIO_meth_set_destroy(method, &IceAgent::bio_nice_free);
      BIO_meth_set_ctrl(method, &IceAgent::bio_nice_ctrl);
    }
    return method;
  }();
  return m;
}

int IceAgent::bio_nice_write(BIO* b, const char* buf, int len) {
  IceAgent* self = reinterpret_cast<IceAgent*>(BIO_get_data(b));
  if (!self || !buf || len <= 0) return -1;
  BIO_clear_retry_flags(b);
  int r = self->Send(buf, (size_t)len);
  if (r == 0) return len;
  return -1;
}

int IceAgent::bio_nice_read(BIO* b, char* buf, int len) {
  IceAgent* self = reinterpret_cast<IceAgent*>(BIO_get_data(b));
  if (!self || !buf || len <= 0) return -1;
  BIO_clear_retry_flags(b);

  std::lock_guard<std::mutex> lk(self->dtls_mutex_);
  if (self->dtls_incoming_.empty()) {
    BIO_set_retry_read(b);
    return -1;
  }
  auto pkt = std::move(self->dtls_incoming_.front());
  self->dtls_incoming_.pop();

  int copy = std::min<int>(len, (int)pkt.size());
  std::memcpy(buf, pkt.data(), copy);
  return copy;
}

int IceAgent::bio_nice_new(BIO* b) {
  BIO_set_init(b, 1);
  return 1;
}

int IceAgent::bio_nice_free(BIO* b) { return 1; }

long IceAgent::bio_nice_ctrl(BIO* b, int cmd, long num, void* ptr) {
  (void)num;
  (void)ptr;
  switch (cmd) {
    case BIO_CTRL_FLUSH:
      return 1;
    case BIO_CTRL_DGRAM_QUERY_MTU:
    case BIO_CTRL_DGRAM_GET_MTU: {
      auto* self = reinterpret_cast<IceAgent*>(BIO_get_data(b));
      const uint32_t mtu =
          self ? self->confirmed_payload_mtu_.load(std::memory_order_acquire)
               : PathMtuProber::kMinPayloadMtu;
      return static_cast<long>(
          std::max<uint32_t>(PathMtuProber::kMinPayloadMtu, mtu));
    }
    case BIO_CTRL_DGRAM_SET_CONNECTED:
      return 1;
    case BIO_CTRL_PENDING:
    case BIO_CTRL_WPENDING:
      return 0;
    default:
      return 0;
  }
}

bool IceAgent::CanRetryRelay() const {
  return enable_srtp_ && !direct_policy_.enabled() && !use_reliable_ice_ &&
         turn_mode_ != MiniRtcTurnDisabled;
}

int IceAgent::StartDtls(bool is_client) {
  if (dtls_failed_ || send_disabled_ || destroyed_) return -1;
  if (dtls_started_ || !ShouldUseDtls()) return 0;

  SSL_library_init();
  SSL_load_error_strings();
  OpenSSL_add_ssl_algorithms();

  ssl_ctx_ = SSL_CTX_new(DTLS_method());
  if (!ssl_ctx_) {
    LOG_ERROR("SSL_CTX_new failed");
    FailDtlsHandshake();
    return -1;
  }

  if (SSL_CTX_set_min_proto_version(ssl_ctx_, DTLS1_2_VERSION) != 1) {
    LOG_ERROR("SSL_CTX_set_min_proto_version(DTLS1_2_VERSION) failed");
    FailDtlsHandshake();
    return -1;
  }

  static constexpr char kDtlsCipherList[] =
      "ECDHE-ECDSA-AES128-GCM-SHA256:"
      "ECDHE-RSA-AES128-GCM-SHA256:"
      "ECDHE-ECDSA-AES256-GCM-SHA384:"
      "ECDHE-RSA-AES256-GCM-SHA384:"
      "ECDHE-ECDSA-CHACHA20-POLY1305:"
      "ECDHE-RSA-CHACHA20-POLY1305";
  if (SSL_CTX_set_cipher_list(ssl_ctx_, kDtlsCipherList) != 1) {
    LOG_ERROR("SSL_CTX_set_cipher_list failed");
    FailDtlsHandshake();
    return -1;
  }

  if (enable_srtp_ &&
      SSL_CTX_set_tlsext_use_srtp(ssl_ctx_,
                                "SRTP_AEAD_AES_128_GCM") != 0) {
    LOG_ERROR("SSL_CTX_set_tlsext_use_srtp failed");
    FailDtlsHandshake();
    return -1;
  }

  if (!dtls_cert_ || !dtls_pkey_) {
    LOG_ERROR("DTLS cert/key not generated");
    FailDtlsHandshake();
    return -1;
  }
  if (SSL_CTX_use_certificate(ssl_ctx_, dtls_cert_) != 1) {
    LOG_ERROR("use_certificate failed");
    FailDtlsHandshake();
    return -1;
  }
  if (SSL_CTX_use_PrivateKey(ssl_ctx_, dtls_pkey_) != 1) {
    LOG_ERROR("use_private_key failed");
    FailDtlsHandshake();
    return -1;
  }
  if (SSL_CTX_check_private_key(ssl_ctx_) != 1) {
    LOG_ERROR("check_private_key failed");
    FailDtlsHandshake();
    return -1;
  }

  SSL_CTX_set_verify(
      ssl_ctx_, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
  SSL_CTX_set_cert_verify_callback(ssl_ctx_, DtlsVerifyCallback, this);

  ssl_ = SSL_new(ssl_ctx_);
  if (!ssl_) {
    LOG_ERROR("SSL_new failed");
    FailDtlsHandshake();
    return -1;
  }

  SSL_set_app_data(ssl_, this);
  dtls_rtt_us_ =
      nice_agent_get_selected_rtt_us(agent_, stream_id_, NICE_COMPONENT_TYPE_RTP);
  DTLS_set_timer_cb(ssl_, [](SSL* ssl, unsigned int previous) {
    const auto* self = static_cast<IceAgent*>(SSL_get_app_data(ssl));
    return DtlsHandshakeTimer::NextTimeoutUs(previous, self->dtls_rtt_us_);
  });

  bio_ = BIO_new(BIO_s_nice());
  if (!bio_) {
    LOG_ERROR("BIO_new failed");
    FailDtlsHandshake();
    return -1;
  }
  BIO_set_data(bio_, this);
  SSL_set_bio(ssl_, bio_, bio_);

  if (is_client)
    SSL_set_connect_state(ssl_);
  else
    SSL_set_accept_state(ssl_);

  dtls_started_ = true;

  ERR_clear_error();
  int ret = SSL_do_handshake(ssl_);
  if (ret == 1) {
    return CompleteDtlsHandshake() ? 0 : -1;
  }
  int err = SSL_get_error(ssl_, ret);
  if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
    LOG_INFO("DTLS handshake started, initial retransmit={} ms",
             DtlsHandshakeTimer::NextTimeoutUs(0, dtls_rtt_us_) / 1000);
    std::function<void()> on_stall;
    if (controlling_ && relay_retry_enabled_) {
      on_stall = [this] {
        if (!agent_ || destroyed_ || send_disabled_ || dtls_failed_ ||
            dtls_handshake_done_ || !relay_retry_enabled_)
          return;
        if (nice_agent_retry_relay(agent_, stream_id_, NICE_COMPONENT_TYPE_RTP)) {
          LOG_WARN("DTLS stalled, nominating one validated alternate relay");
        } else {
          LOG_DEBUG("DTLS stalled, no eligible relay replacement");
        }
      };
    }
    dtls_timer_.Start(
        ssl_, gcontext_.load(), std::chrono::milliseconds(kDtlsHandshakeTimeoutMs),
        [this](DtlsHandshakeTimer::Failure failure) {
          if (destroyed_ || send_disabled_ || dtls_handshake_done_) return;
          if (failure == DtlsHandshakeTimer::Failure::Deadline) {
            LOG_ERROR("DTLS handshake timed out after {} ms, failing the connection",
                      kDtlsHandshakeTimeoutMs);
          } else {
            LOG_ERROR("DTLS handshake retransmission failed");
            log_openssl_errors();
          }
          FailDtlsHandshake();
        },
        std::move(on_stall));
    return 0;
  }
  LOG_ERROR("DTLS handshake start failed, err={}", err);

  log_openssl_errors();
  FailDtlsHandshake();
  return -1;
}

void IceAgent::FailDtlsHandshake(MiniRtcDirectError error) {
  dtls_timer_.Stop();
  if (dtls_failed_.exchange(true) || destroyed_ || send_disabled_) return;
  dtls_handshake_done_ = false;
  dtls_peer_verified_ = false;
  if (direct_policy_.enabled() && direct_error_) direct_error_(error);
  if (on_state_changed_) {
    on_state_changed_(agent_, stream_id_, 1, NICE_COMPONENT_STATE_FAILED,
                      user_ptr_);
  }
}

void IceAgent::GenerateDtlsCertificate(int days_valid) {
  EVP_PKEY_CTX* keygen_ctx = nullptr;
  EVP_PKEY* pkey = nullptr;
  X509* x509 = nullptr;

  auto fail = [&]() {
    log_openssl_errors();
    if (x509) {
      X509_free(x509);
      x509 = nullptr;
    }
    if (pkey) {
      EVP_PKEY_free(pkey);
      pkey = nullptr;
    }
    if (keygen_ctx) {
      EVP_PKEY_CTX_free(keygen_ctx);
      keygen_ctx = nullptr;
    }
  };

  keygen_ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
  if (!keygen_ctx) {
    LOG_ERROR("EVP_PKEY_CTX_new_id failed");
    fail();
    return;
  }

  if (EVP_PKEY_keygen_init(keygen_ctx) <= 0) {
    LOG_ERROR("EVP_PKEY_keygen_init failed");
    fail();
    return;
  }

  if (EVP_PKEY_CTX_set_rsa_keygen_bits(keygen_ctx, 2048) <= 0) {
    LOG_ERROR("EVP_PKEY_CTX_set_rsa_keygen_bits failed");
    fail();
    return;
  }

  if (EVP_PKEY_keygen(keygen_ctx, &pkey) <= 0) {
    LOG_ERROR("EVP_PKEY_keygen failed");
    fail();
    return;
  }

  x509 = X509_new();
  if (!x509) {
    LOG_ERROR("X509_new failed");
    fail();
    return;
  }

  if (ASN1_INTEGER_set(X509_get_serialNumber(x509), 1) != 1 ||
      X509_gmtime_adj(X509_get_notBefore(x509), 0) == nullptr ||
      X509_gmtime_adj(X509_get_notAfter(x509),
                      (long)60 * 60 * 24 * days_valid) == nullptr ||
      X509_set_pubkey(x509, pkey) != 1) {
    LOG_ERROR("Failed to initialize X509 fields");
    fail();
    return;
  }

  X509_NAME* name = X509_get_subject_name(x509);
  if (!name ||
      X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                 (unsigned char*)"DTLS-SRTP Self-Signed", -1,
                                 -1, 0) != 1 ||
      X509_set_issuer_name(x509, name) != 1) {
    LOG_ERROR("Failed to set X509 subject/issuer");
    fail();
    return;
  }

  if (X509_sign(x509, pkey, EVP_sha256()) <= 0) {
    LOG_ERROR("X509_sign failed");
    fail();
    return;
  }

  std::string fingerprint = ComputeFingerprint(x509);

  if (dtls_pkey_) {
    EVP_PKEY_free(dtls_pkey_);
  }
  if (dtls_cert_) {
    X509_free(dtls_cert_);
  }

  dtls_pkey_ = pkey;
  dtls_cert_ = x509;
  dtls_fingerprint_ = std::move(fingerprint);

  EVP_PKEY_CTX_free(keygen_ctx);
}

std::string IceAgent::AppendFingerprintLine(const std::string& sdp) {
  return sdp + kSrtpKeyLayoutAttribute + "\r\n" +
         "a=fingerprint:sha-256 " + dtls_fingerprint_ + "\r\n";
}

std::string IceAgent::ComputeFingerprint(X509* cert) {
  unsigned int n = 0;
  unsigned char md[EVP_MAX_MD_SIZE];
  if (X509_digest(cert, EVP_sha256(), md, &n) != 1) {
    throw std::runtime_error("Failed to compute DTLS fingerprint");
  }

  std::ostringstream oss;
  for (unsigned int i = 0; i < n; i++) {
    if (i) oss << ":";
    oss << std::uppercase << std::hex << std::setw(2) << std::setfill('0')
        << (int)md[i];
  }
  return oss.str();
}

bool IceAgent::ShouldUseDtls() const {
  return !remote_fingerprint_.empty() &&
         (enable_srtp_ || punch_remote_supported_);
}

bool IceAgent::IsExperimentalEcnEnabled() {
  const char* value = std::getenv("MINIRTC_ENABLE_EXPERIMENTAL_ECN");
  return value && std::string_view(value) == "1";
}

void IceAgent::ConfigureSocketInteractiveQos(intptr_t sock_fd, bool is_ipv6,
                                             bool is_tcp) {
  constexpr int kDscpAf41Tos = 34 << 2;                  // 0x88 (AF41, Not-ECT)
  constexpr int kDscpAf41Ect1Tos = kDscpAf41Tos | 0x01;  // 0x89 (AF41 + ECT(1))
  const bool enable_ecn = !is_tcp && IsExperimentalEcnEnabled();
#if defined(_WIN32)
  const SOCKET s = static_cast<SOCKET>(sock_fd);
  if (s == INVALID_SOCKET) return;
  const int saved_err = WSAGetLastError();
  int dscp_ecn_tos = kDscpAf41Ect1Tos;
  int dscp_tos = kDscpAf41Tos;
  int recv_tos = 1;
  if (!is_ipv6) {
#ifdef IP_TOS
    if (enable_ecn) {
      if (::setsockopt(s, IPPROTO_IP, IP_TOS,
                       reinterpret_cast<const char*>(&dscp_ecn_tos),
                       static_cast<int>(sizeof(dscp_ecn_tos))) != 0) {
        (void)::setsockopt(s, IPPROTO_IP, IP_TOS,
                           reinterpret_cast<const char*>(&dscp_tos),
                           static_cast<int>(sizeof(dscp_tos)));
      }
    } else {
      (void)::setsockopt(s, IPPROTO_IP, IP_TOS,
                         reinterpret_cast<const char*>(&dscp_tos),
                         static_cast<int>(sizeof(dscp_tos)));
    }
#endif
#ifdef IP_RECVTOS
    if (enable_ecn) {
      (void)::setsockopt(s, IPPROTO_IP, IP_RECVTOS,
                         reinterpret_cast<const char*>(&recv_tos),
                         static_cast<int>(sizeof(recv_tos)));
    }
#endif
  } else {
#ifdef IPV6_TCLASS
    if (enable_ecn) {
      if (::setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS,
                       reinterpret_cast<const char*>(&dscp_ecn_tos),
                       static_cast<int>(sizeof(dscp_ecn_tos))) != 0) {
        (void)::setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS,
                           reinterpret_cast<const char*>(&dscp_tos),
                           static_cast<int>(sizeof(dscp_tos)));
      }
    } else {
      (void)::setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS,
                         reinterpret_cast<const char*>(&dscp_tos),
                         static_cast<int>(sizeof(dscp_tos)));
    }
#endif
#ifdef IPV6_RECVTCLASS
    if (enable_ecn) {
      (void)::setsockopt(s, IPPROTO_IPV6, IPV6_RECVTCLASS,
                         reinterpret_cast<const char*>(&recv_tos),
                         static_cast<int>(sizeof(recv_tos)));
    }
#endif
  }
  (void)dscp_ecn_tos;
  (void)dscp_tos;
  (void)recv_tos;
  (void)enable_ecn;
  WSASetLastError(saved_err);
#else
  if (sock_fd < 0) return;
  const int s = static_cast<int>(sock_fd);
  const int saved_errno = errno;
#if defined(__APPLE__) && defined(SO_NET_SERVICE_TYPE) && \
    defined(NET_SERVICE_TYPE_VI)
  int service_type = NET_SERVICE_TYPE_VI;
  (void)::setsockopt(s, SOL_SOCKET, SO_NET_SERVICE_TYPE, &service_type,
                     static_cast<socklen_t>(sizeof(service_type)));
#endif
  int dscp_ecn_tos = kDscpAf41Ect1Tos;
  int dscp_tos = kDscpAf41Tos;
  int recv_tos = 1;
  if (!is_ipv6) {
#ifdef IP_TOS
    if (enable_ecn) {
      if (::setsockopt(s, IPPROTO_IP, IP_TOS, &dscp_ecn_tos,
                       static_cast<socklen_t>(sizeof(dscp_ecn_tos))) != 0) {
        (void)::setsockopt(s, IPPROTO_IP, IP_TOS, &dscp_tos,
                           static_cast<socklen_t>(sizeof(dscp_tos)));
      }
    } else {
      (void)::setsockopt(s, IPPROTO_IP, IP_TOS, &dscp_tos,
                         static_cast<socklen_t>(sizeof(dscp_tos)));
    }
#endif
#ifdef IP_RECVTOS
    if (enable_ecn) {
      (void)::setsockopt(s, IPPROTO_IP, IP_RECVTOS, &recv_tos,
                         static_cast<socklen_t>(sizeof(recv_tos)));
    }
#endif
  } else {
#ifdef IPV6_TCLASS
    if (enable_ecn) {
      if (::setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, &dscp_ecn_tos,
                       static_cast<socklen_t>(sizeof(dscp_ecn_tos))) != 0) {
        (void)::setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, &dscp_tos,
                           static_cast<socklen_t>(sizeof(dscp_tos)));
      }
    } else {
      (void)::setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, &dscp_tos,
                         static_cast<socklen_t>(sizeof(dscp_tos)));
    }
#endif
#ifdef IPV6_RECVTCLASS
    if (enable_ecn) {
      (void)::setsockopt(s, IPPROTO_IPV6, IPV6_RECVTCLASS, &recv_tos,
                         static_cast<socklen_t>(sizeof(recv_tos)));
    }
#endif
  }
  (void)dscp_ecn_tos;
  (void)dscp_tos;
  (void)recv_tos;
  (void)enable_ecn;
  errno = saved_errno;
#endif
}

webrtc::EcnMarking IceAgent::ExtractEcnFromExtraData(
    NiceMessageExtraData* exdata) {
  if (!exdata) return webrtc::EcnMarking::kNotEct;
  GSocketControlMessage* tos_msg = nice_message_extra_data_get_tos(exdata);
  if (!tos_msg) return webrtc::EcnMarking::kNotEct;
  uint8_t tos_byte = 0;
  const gsize sz = g_socket_control_message_get_size(tos_msg);
  if (sz == 1) {
    g_socket_control_message_serialize(tos_msg, &tos_byte);
  } else if (sz == sizeof(int)) {
    int val = 0;
    g_socket_control_message_serialize(tos_msg, &val);
    tos_byte = static_cast<uint8_t>(val & 0xFF);
  } else if (sz == sizeof(uint16_t)) {
    uint16_t val = 0;
    g_socket_control_message_serialize(tos_msg, &val);
    tos_byte = static_cast<uint8_t>(val & 0xFFu);
  } else if (sz > 0 && sz <= 16) {
    uint8_t raw[16]{};
    g_socket_control_message_serialize(tos_msg, raw);
    tos_byte = raw[0];
  }
  g_object_unref(tos_msg);
  return DecodeIpEcnBits(tos_byte);
}

void IceAgent::OnNiceRecvStatic(NiceAgent* agent, guint stream_id,
                                guint component_id, guint size, gchar* buffer,
                                gpointer data) {
  IceAgent* self = reinterpret_cast<IceAgent*>(data);
  if (!self) return;
  self->OnNiceRecv(agent, stream_id, component_id, size, buffer,
                   webrtc::EcnMarking::kNotEct);
}

void IceAgent::OnNiceRecvExStatic(NiceAgent* agent, guint stream_id,
                                  guint component_id, guint size, gchar* buffer,
                                  NiceMessageExtraData* exdata, gpointer data) {
  IceAgent* self = reinterpret_cast<IceAgent*>(data);
  if (!self) return;
  const webrtc::EcnMarking ecn = ExtractEcnFromExtraData(exdata);
  self->OnNiceRecv(agent, stream_id, component_id, size, buffer, ecn);
}

void IceAgent::OnNiceRecv(NiceAgent* agent, guint stream_id, guint component_id,
                          guint size, gchar* buffer, webrtc::EcnMarking ecn) {
#ifdef SAVE_IO_STREAM
  if (file_in_) fwrite(buffer, 1, size, file_in_);
#endif

  if (dtls_failed_ || send_disabled_ || destroyed_) return;
  if (ecn == webrtc::EcnMarking::kEct1) {
    ecn_ect1_rx_.fetch_add(1, std::memory_order_relaxed);
  } else if (ecn == webrtc::EcnMarking::kEct0) {
    ecn_ect0_rx_.fetch_add(1, std::memory_order_relaxed);
  } else if (ecn == webrtc::EcnMarking::kCe) {
    ecn_ce_rx_.fetch_add(1, std::memory_order_relaxed);
  }
  const int64_t recv_now_ms = g_get_monotonic_time() / 1000;
  last_app_rx_ms_.store(recv_now_ms, std::memory_order_relaxed);
  app_rx_count_.fetch_add(1, std::memory_order_relaxed);
  if (size >= 8 && buffer &&
      HandleInBandPmtuPacket(reinterpret_cast<const uint8_t*>(buffer), size)) {
    if (on_direct_p2p_) {
      last_p2p_rx_ms_ = recv_now_ms;
      last_p2p_control_rx_ms_.store(recv_now_ms, std::memory_order_release);
    }
    return;
  }
  if (punch_remote_supported_ && dtls_peer_verified_) MaybeStartPunch();
  if (punch_negotiated_once_ &&
      punch::IsMagic(reinterpret_cast<uint8_t*>(buffer), size)) {
    if (!send_disabled_) {
      const int64_t now_ms = g_get_monotonic_time() / 1000;
      HandlePunchPacket(reinterpret_cast<const uint8_t*>(buffer), size,
                        /*standalone_transport=*/false, now_ms);
    }
    return;  // Includes relay-carried PROBE: never forward to
             // DTLS/SRTP/business.
  }
  if (on_direct_p2p_) {
    last_p2p_rx_ms_ = recv_now_ms;
  }

  const bool looks_dtls =
      IsDtlsRecord(reinterpret_cast<uint8_t*>(buffer), size);
  const bool use_dtls = ShouldUseDtls();
  if (use_dtls && looks_dtls) {
    if (dtls_started_) {
      {
        std::lock_guard<std::mutex> lk(dtls_mutex_);
        dtls_incoming_.push(
            std::vector<uint8_t>((uint8_t*)buffer, (uint8_t*)buffer + size));
      }

      // After local completion, SSL_read still processes a retransmitted
      // peer Finished and resends our final flight if its first copy was lost.
      // DTLS application data is unused here; media travels through SRTP.
      unsigned char unused;
      ERR_clear_error();
      int ret = dtls_handshake_done_ ? SSL_read(ssl_, &unused, sizeof(unused))
                                     : SSL_do_handshake(ssl_);
      if (ret <= 0) {
        int err = SSL_get_error(ssl_, ret);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
          dtls_timer_.Refresh();
          return;
        } else {
          LOG_ERROR("DTLS packet processing failed, err={}", err);
          log_openssl_errors();
          FailDtlsHandshake();
          return;
        }
      }

      if (SSL_is_init_finished(ssl_) && !dtls_handshake_done_)
        CompleteDtlsHandshake();
      return;
    }

    // A ClientHello can race the selected-pair/state callback. Keep a bounded
    // flight for StartDtls() once a usable ICE pair is available.
    if (!remote_fingerprint_.empty() && !send_disabled_ && size <= 2048) {
      std::lock_guard<std::mutex> lock(dtls_mutex_);
      if (dtls_incoming_.size() < 4) {
        dtls_incoming_.emplace(reinterpret_cast<uint8_t*>(buffer),
                               reinterpret_cast<uint8_t*>(buffer) + size);
      }
    }
    return;
  }

  if (!use_dtls && looks_dtls) {
    LOG_WARN("Ignoring DTLS record because DTLS was not negotiated");
    return;
  }

  if (on_recv_ex_) {
    on_recv_ex_(agent, stream_id, component_id, size, buffer, ecn, user_ptr_);
  } else if (on_recv_) {
    on_recv_(agent, stream_id, component_id, size, buffer, user_ptr_);
  }
}

void IceAgent::DispatchIceCallback(std::function<void()> callback) {
  GMainContext* context = gcontext_.load();
  if (!context || destroyed_ || send_disabled_) return;
  if (g_main_context_is_owner(context)) {
    callback();
    return;
  }

  // libnice emits signals on the caller's thread, including calls that add
  // remote candidates. Serialize DTLS state and timer access with OnNiceRecv.
  // DestroyIceAgent joins this context before releasing the agent; abandoned
  // callbacks are deleted when the context's remaining sources are destroyed.
  auto* task = new std::function<void()>(
      [this, callback = std::move(callback)] {
        if (!destroyed_ && !send_disabled_) callback();
      });
  g_main_context_invoke_full(
      context, G_PRIORITY_DEFAULT,
      [](gpointer data) -> gboolean {
        (*static_cast<std::function<void()>*>(data))();
        return G_SOURCE_REMOVE;
      },
      task,
      [](gpointer data) { delete static_cast<std::function<void()>*>(data); });
}

void IceAgent::OnIceCheckStatusStatic(NiceAgent*, guint stream_id,
                                      guint component_id, const gchar* status,
                                      gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  if (!self || !status) return;
  // The libnice signal is queued outside its lock. Copy the text before
  // dispatching because the signal only owns it for the duration of this call.
  self->DispatchIceCallback([self, id = self->punch_log_id_.load(), stream_id,
                             component_id, status = std::string(status)] {
    if (g_str_has_prefix(status.c_str(), "relay-upgrade ")) {
      LOG_DEBUG("ICE readiness stream={} component={} session={:016x}: {}",
                stream_id, component_id, id, status);
    } else {
      LOG_INFO("ICE readiness stream={} component={}: {}", stream_id,
               component_id, status);
    }
    if (status.find("prflx/") != std::string::npos) {
      self->ProbePredictedRemoteCandidates();
    }
  });
}

void IceAgent::OnNewRemoteCandidateStatic(NiceAgent*, NiceCandidate* candidate,
                                          gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  if (!self || !candidate || self->destroyed_) return;
  if (candidate->type != NICE_CANDIDATE_TYPE_PEER_REFLEXIVE ||
      candidate->transport != NICE_CANDIDATE_TRANSPORT_UDP) {
    return;
  }
  char ip_buf[NICE_ADDRESS_STRING_LEN] = {};
  nice_address_to_string(&candidate->addr, ip_buf);
  std::string prflx_ip(ip_buf);
  self->DispatchIceCallback([self, prflx_ip = std::move(prflx_ip)] {
    if (!prflx_ip.empty() && self->punch_runtime_ &&
        !self->punch_runtime_->stopped()) {
      self->punch_runtime_->ObserveRemotePrflxIp(prflx_ip);
    }
    self->ProbePredictedRemoteCandidates();
  });
}

void IceAgent::OnNiceStateChangedStatic(NiceAgent* agent, guint stream_id,
                                        guint component_id,
                                        NiceComponentState state,
                                        gpointer data) {
  auto* self = reinterpret_cast<IceAgent*>(data);
  if (self) {
    self->DispatchIceCallback([self, stream_id, component_id, state] {
      self->OnNiceStateChanged(stream_id, component_id, state);
    });
  }
}

void IceAgent::MaybeStartDtls() {
  if (dtls_started_ || dtls_failed_ || !ShouldUseDtls() || send_disabled_ ||
      destroyed_)
    return;
  const auto state = nice_agent_get_component_state(agent_, stream_id_, 1);
  // Completing direct DTLS opens the application session on both peers.
  // Wait for the local media send path to be ready before replying to DTLS.
  if (state != NICE_COMPONENT_STATE_READY &&
      (direct_policy_.enabled() || state != NICE_COMPONENT_STATE_CONNECTED))
    return;
  NiceCandidate *local = nullptr, *remote = nullptr;
  if (!nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) ||
      !local || !remote)
    return;
  // Managed sessions can authenticate a selected pair while checks finish.
  if (StartDtls(controlling_) != 0) LOG_ERROR("StartDtls failed");
}

void IceAgent::OnNiceStateChanged(guint stream_id, guint component_id,
                                  NiceComponentState state) {
  if (stream_id != stream_id_ || component_id != NICE_COMPONENT_TYPE_RTP) {
    return;
  }
  if (state != NICE_COMPONENT_STATE_READY) CancelHistoryCheckpoint();
  if (state == NICE_COMPONENT_STATE_READY) {
    int64_t no_ready = 0;
    punch_relay_ready_ms_.compare_exchange_strong(
        no_ready, g_get_monotonic_time() / 1000);
    // The backend's deadline query is READY-only. Remember its actual deadline
    // before late candidates can temporarily return ICE to CONNECTED; never
    // derive a fresh window from the time at which READY is restored.
    if (CanAdvertiseUdpPunch() && punch_remote_supported_ &&
        !punch_original_deadline_ms_)
      punch_original_deadline_ms_ =
          nice_agent_punch_get_deadline(agent_, stream_id_, 1) / 1000;
  }
  MaybeStartDtls();
  // Late ICE state changes must not revive a failed DTLS connection.
  if (dtls_failed_) return;
  if (state == NICE_COMPONENT_STATE_FAILED) {
    CancelLateCheck();
    dtls_failed_ = true;
    dtls_timer_.Stop();
  }
  if (state == NICE_COMPONENT_STATE_READY) {
    RememberDirectPath();
    MaybeStartPunch();
  }
  if (on_state_changed_) {
    on_state_changed_(agent_, stream_id, component_id, state, user_ptr_);
  }
}

bool IceAgent::CompleteDtlsHandshake() {
  if (dtls_handshake_done_) return dtls_peer_verified_;
  if (dtls_failed_ || send_disabled_ || destroyed_) return false;
  X509* peer = SSL_get_peer_certificate(ssl_);
  if (!peer) {
    LOG_ERROR("DTLS peer certificate missing");
    FailDtlsHandshake(MiniRtcDirectFingerprintMissing);
    return false;
  }
  const std::string fingerprint = ComputeFingerprint(peer);
  X509_free(peer);
  if (remote_fingerprint_.empty() || fingerprint != remote_fingerprint_) {
    LOG_ERROR("DTLS peer fingerprint mismatch");
    FailDtlsHandshake(MiniRtcDirectFingerprintMismatch);
    return false;
  }
  dtls_peer_verified_ = true;
  dtls_handshake_done_ = true;
  dtls_timer_.Stop();
  if (pmtu_auth_negotiated_) {
    if (!DerivePmtuAuthKeys()) {
      LOG_WARN("Failed deriving in-band PMTU auth keys; PMTU probing disabled");
    }
  }
  LOG_INFO("DTLS peer fingerprint verified");
  if (on_cb_dtls_done_) {
    const int error = on_cb_dtls_done_(user_ptr_);
    if (error) {
      FailDtlsHandshake(static_cast<MiniRtcDirectError>(error));
      return false;
    }
  }
  RememberDirectPath();
  MaybeStartPunch();
  return true;
}

void IceAgent::OnNiceSelectedPairStatic(NiceAgent* agent, guint stream,
                                        guint component, const char* local,
                                        const char* remote, gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  if (!self) return;
  // Signal arguments belong to the emitting thread; retain the foundations
  // until the owning ICE context has consumed the notification.
  self->DispatchIceCallback(
      [self, agent, stream, component, local = std::string(local ? local : ""),
       remote = std::string(remote ? remote : "")] {
        if (stream == self->stream_id_ && component == NICE_COMPONENT_TYPE_RTP) {
          NiceCandidate *selected_local = nullptr, *selected_remote = nullptr;
          if (nice_agent_get_selected_pair(agent, stream, component,
                                           &selected_local, &selected_remote) &&
              selected_local && selected_remote) {
            const bool relay =
                selected_local->type == NICE_CANDIDATE_TYPE_RELAYED ||
                selected_remote->type == NICE_CANDIDATE_TYPE_RELAYED;
            if (!relay) {
              const int64_t pair_now_ms = g_get_monotonic_time() / 1000;
              self->on_direct_p2p_ = true;
              self->on_direct_p2p_atomic_.store(true,
                                                std::memory_order_release);
              self->rebind_mbb_pending_ = false;
              self->repunch_override_direct_ = false;
              self->recovery_protection_until_ms_.store(
                  0, std::memory_order_release);
              self->upgrade_protection_until_ms_.store(
                  0, std::memory_order_release);
              self->last_p2p_rx_ms_ = 0;
              self->last_direct_selected_ms_ = pair_now_ms;
              self->last_p2p_control_rx_ms_.store(0,
                                                  std::memory_order_release);
              if (!self->IsForceRelayLocked()) {
                self->relay_fallback_mode_.store(0, std::memory_order_release);
                nice_agent_set_relay_fallback(agent, stream, component, 0);
              }
              self->active_direct_pair_key_ = FormatDirectPairKey(
                  selected_local->addr, selected_remote->addr);
              self->CancelLateCheck();
              self->RememberDirectPath();
              // Persist the winning local IPv4 NIC and public egress IPv4 in
              // NatProfileCache so reconnects on the same multi-NIC / multi-
              // egress network prioritize them first.
              {
                const NiceAddress& win_addr =
                    nice_address_is_valid(&selected_local->base_addr)
                        ? selected_local->base_addr
                        : selected_local->addr;
                std::string win_local_ip;
                if (nice_address_ip_version(&win_addr) == 4) {
                  char win_ip[NICE_ADDRESS_STRING_LEN] = {};
                  nice_address_to_string(&win_addr, win_ip);
                  if (win_ip[0] != '\0' && punch::ValidIpv4(win_ip) &&
                      std::strncmp(win_ip, "127.", 4) != 0 &&
                      std::strncmp(win_ip, "169.254.", 8) != 0) {
                    win_local_ip = win_ip;
                  }
                }
                std::string win_egress_ip;
                if (nice_address_ip_version(&selected_local->addr) == 4) {
                  char sel_ip[NICE_ADDRESS_STRING_LEN] = {};
                  nice_address_to_string(&selected_local->addr, sel_ip);
                  if (sel_ip[0] != '\0' && IsPublicIpv4ForPrediction(sel_ip)) {
                    win_egress_ip = sel_ip;
                  }
                }
                if (win_egress_ip.empty()) {
                  std::string obs_ep;
                  {
                    std::lock_guard<std::mutex> lock(self->p2p_diag_mutex_);
                    obs_ep = self->cached_p2p_diag_.inband_observed_endpoint;
                  }
                  const size_t colon = obs_ep.rfind(':');
                  if (colon != std::string::npos && colon > 0) {
                    const std::string obs_ip = obs_ep.substr(0, colon);
                    if (IsPublicIpv4ForPrediction(obs_ip)) {
                      win_egress_ip = obs_ip;
                    }
                  }
                }
                if (win_egress_ip.empty() && !win_local_ip.empty()) {
                  std::lock_guard<std::mutex> lock(self->nat_mutex_);
                  const auto it = self->last_known_ext_by_ip_.find(win_local_ip);
                  if (it != self->last_known_ext_by_ip_.end() &&
                      IsPublicIpv4ForPrediction(it->second.first)) {
                    win_egress_ip = it->second.first;
                  }
                }
                if (!win_local_ip.empty() || !win_egress_ip.empty()) {
                  std::string fp;
                  {
                    std::lock_guard<std::mutex> lock(self->nat_profile_mutex_);
                    fp = self->gateway_fingerprint_;
                    if (self->cached_nat_profile_) {
                      if (!win_local_ip.empty()) {
                        self->cached_nat_profile_->preferred_local_ip =
                            win_local_ip;
                      }
                      if (!win_egress_ip.empty()) {
                        self->cached_nat_profile_->preferred_egress_ip =
                            win_egress_ip;
                      }
                    }
                  }
                  if (!fp.empty()) {
                    NatGatewayProfile upd;
                    upd.fingerprint = fp;
                    upd.preferred_local_ip = win_local_ip;
                    upd.preferred_egress_ip = win_egress_ip;
                    const int64_t unix_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now()
                                .time_since_epoch())
                            .count();
                    NatProfileCache::Shared().MergeAndStore(upd, unix_ms);
                  }
                }
              }
              const bool is_tcp_p2p =
                  selected_local->transport == NICE_CANDIDATE_TRANSPORT_TCP_SO ||
                  selected_local->transport ==
                      NICE_CANDIDATE_TRANSPORT_TCP_ACTIVE ||
                  selected_local->transport ==
                      NICE_CANDIDATE_TRANSPORT_TCP_PASSIVE;
              {
                std::lock_guard<std::mutex> lock(self->p2p_diag_mutex_);
                self->cached_p2p_diag_.p2p_transport =
                    is_tcp_p2p ? "TCP" : "UDP";
                if (is_tcp_p2p) {
                  self->cached_p2p_diag_.punch_stage = "tcp-direct";
                }
              }
              if (is_tcp_p2p) {
                LOG_INFO("ICE direct P2P selected over TCP simultaneous open");
              } else {
                const bool is_v6 =
                    nice_address_ip_version(&selected_local->addr) == 6;
                self->path_mtu_prober_.Reset();
                self->SetComponentSocketsDontFragment(false);
                self->confirmed_payload_mtu_.store(
                    self->path_mtu_prober_.recommended_payload_mtu(is_v6),
                    std::memory_order_release);
                {
                  std::lock_guard<std::mutex> lock(self->p2p_diag_mutex_);
                  self->cached_p2p_diag_.path_mtu =
                      self->path_mtu_prober_.confirmed_mtu();
                }
                self->nat_lifetime_prober_.Start(pair_now_ms);
                self->last_keepalive_sent_ms_ = pair_now_ms;
              }
            } else {
              self->on_direct_p2p_ = false;
              self->on_direct_p2p_atomic_.store(false,
                                                std::memory_order_release);
              self->last_p2p_rx_ms_ = 0;
              self->last_direct_selected_ms_ = 0;
              self->last_p2p_control_rx_ms_.store(0,
                                                  std::memory_order_release);
              self->active_direct_pair_key_.clear();
              {
                std::lock_guard<std::mutex> lock(self->p2p_diag_mutex_);
                self->cached_p2p_diag_.p2p_transport.clear();
              }
              self->path_mtu_prober_.Reset();
              self->SetComponentSocketsDontFragment(false);
              self->nat_lifetime_prober_.Reset();
              self->CancelHistoryCheckpoint();
              // Anchor all timers to first relay selection, never to a recheck.
              if (!self->relay_selected_ms_) {
                self->relay_selected_ms_ = g_get_monotonic_time() / 1000;
                self->ScheduleLateCheck();
              }
              if (self->rebind_mbb_pending_) {
                self->rebind_mbb_pending_ = false;
                if (!self->IsForceRelayLocked()) {
                  self->relay_fallback_mode_.store(0,
                                                   std::memory_order_release);
                  nice_agent_set_relay_fallback(agent, stream, 1, 0);
                  ResetDirectRecheckIfSupported(agent, stream);
                  self->recovery_protection_until_ms_.store(
                      g_get_monotonic_time() / 1000 + 8000,
                      std::memory_order_release);
                  self->LaunchRepunchWithCurrentSnapshots("mbb-relay-ready");
                }
              }
            }
          }
          self->MaybeStartDtls();
        }
        if (self->on_new_selected_pair_)
          self->on_new_selected_pair_(agent, stream, component, local.c_str(),
                                      remote.c_str(), self->user_ptr_);
      });
}

void IceAgent::ScheduleLateCheck() {
  if (!late_check_supported_ || late_check_source_ || late_check_slot_ >= 2 ||
      destroyed_ || send_disabled_)
    return;
  // Both peers have the same ordered ICE generation. Spread different
  // sessions out without any synchronization traffic over TURN or signaling.
  const int64_t offset = late_check_slot_ == 0 ? 60000 : 180000;
  const int64_t jitter = punch_log_id_.load() % 5001;
  late_check_source_ = g_timeout_source_new(0);
  g_source_set_ready_time(late_check_source_,
                          (relay_selected_ms_ + offset + jitter) * 1000);
  g_source_set_callback(late_check_source_, LateCheckStatic, this, nullptr);
  g_source_attach(late_check_source_, gcontext_);
}

void IceAgent::CancelLateCheck() {
  if (!late_check_source_) return;
  g_source_destroy(late_check_source_);
  g_source_unref(late_check_source_);
  late_check_source_ = nullptr;
}

gboolean IceAgent::LateCheckStatic(gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  const auto due = g_source_get_ready_time(self->late_check_source_);
  g_source_unref(self->late_check_source_);
  self->late_check_source_ = nullptr;
  const unsigned slot = ++self->late_check_slot_;
  if (!self->late_check_supported_ || !self->dtls_peer_verified_ ||
      self->dtls_failed_ || self->destroyed_ || self->send_disabled_)
    return G_SOURCE_REMOVE;
  // Do not replay missed timers after resume. Leave the original upgrade
  // deadline, punch runtime, TURN allocation and media path untouched.
  const auto now = g_get_monotonic_time();
  const auto session = self->punch_log_id_.load();
  if (now - due <= 5 * G_USEC_PER_SEC &&
      PunchProcessBudget::Shared().ReserveDirectCheck(session, now / 1000)) {
    const auto pairs =
        nice_agent_recheck_direct(self->agent_, self->stream_id_, 1, slot > 1);
    LOG_DEBUG("ICE late check session={:016x} slot={} pairs={}",
              session, slot, pairs);
    (void)pairs;
  } else {
    LOG_DEBUG("ICE late check session={:016x} slot={} skipped=late-or-busy",
              session, slot);
  }
  self->ScheduleLateCheck();
  return G_SOURCE_REMOVE;
}

void IceAgent::SetPunchSignalingSender(
    std::function<void(const std::string&)> sender) {
  punch_signaling_sender_ = std::move(sender);
}

void IceAgent::PruneExpiredHelloDigests(HelloReplayState& state,
                                        int64_t now_ms) {
  while (!state.order.empty() && now_ms >= state.order.front().consumed_ms &&
         now_ms - state.order.front().consumed_ms >=
             kConsumedHelloDigestTtlMs) {
    const auto& front = state.order.front();
    const auto it = state.digests.find(front.digest);
    if (it != state.digests.end() && it->second == front.consumed_ms) {
      state.digests.erase(it);
    }
    state.order.pop_front();
  }
}

void IceAgent::RememberConsumedHello(uint32_t seq, const std::string& digest,
                                     bool standalone_transport,
                                     int64_t now_ms) {
  auto& state = standalone_transport ? standalone_hello_replay_
                                     : inband_hello_replay_;
  PruneExpiredHelloDigests(state, now_ms);
  if (seq > state.highest_seq) {
    state.highest_seq = seq;
  }
  state.digests[digest] = now_ms;
  state.order.push_back(ConsumedHelloEntry{digest, now_ms});
  while (state.order.size() > kMaxConsumedHelloDigests) {
    const auto& front = state.order.front();
    const auto it = state.digests.find(front.digest);
    if (it != state.digests.end() && it->second == front.consumed_ms) {
      state.digests.erase(it);
    }
    state.order.pop_front();
  }
}

bool IceAgent::IsHelloReplayRejected(uint32_t seq, const std::string& digest,
                                     bool standalone_transport,
                                     int64_t now_ms) {
  auto& state = standalone_transport ? standalone_hello_replay_
                                     : inband_hello_replay_;
  if (seq > state.highest_seq) {
    // Strictly newer punch round: allow (subject to HMAC and 2s rate limit);
    // highest_seq advances only once this round is actually accepted.
    return false;
  }
  if (seq < state.highest_seq) {
    // Replay of an older superseded round: permanently reject.
    return true;
  }
  // seq == state.highest_seq: either a late retransmit of the current round
  // or a legacy peer (e.g. v1.8.4) always starting at seq=1. Evict digests
  // older than the 15s TTL (covering the 10s Hello retransmit ladder), reject
  // duplicates within TTL, and permit legitimate new re-punch rounds after TTL.
  PruneExpiredHelloDigests(state, now_ms);
  const auto it = state.digests.find(digest);
  if (it == state.digests.end()) {
    return false;
  }
  if (now_ms >= it->second &&
      now_ms - it->second >= kConsumedHelloDigestTtlMs) {
    state.digests.erase(it);
    return false;
  }
  return true;
}

void IceAgent::HandlePunchPacket(const uint8_t* raw, size_t size,
                                 bool standalone_transport, int64_t now_ms) {
  if (!raw || size == 0 || destroyed_ || send_disabled_) return;

  // When a PunchRuntime is already active on the matching transport, hand the
  // packet straight to PunchRuntime::Control() which performs constant-time
  // HMAC-SHA256 verification and per-round replay protection inside
  // PunchNegotiation::Receive().
  if (punch_runtime_ && punch_standalone_active_ == standalone_transport) {
    const uint32_t prev_hello_seq = punch_runtime_->remote_hello_sequence();
    punch_runtime_->Control(raw, size, now_ms);
    if (punch_runtime_ && prev_hello_seq == 0 &&
        punch_runtime_->remote_hello_sequence() != 0) {
      RememberConsumedHello(punch_runtime_->remote_hello_sequence(),
                            punch_runtime_->remote_hello_digest(),
                            standalone_transport, now_ms);
    }
    return;
  }

  // Verify constant-time HMAC-SHA256, generation ID, and control schema BEFORE
  // mutating any queues, clearing relay_fallback_mode_, setting protection
  // timers, or spawning repunch socket pools.
  punch::Keys keys;
  punch::Id generation{};
  const bool keys_ok =
      standalone_transport
          ? ExportStandalonePunchKeys(keys, generation)
          : (dtls_peer_verified_.load(std::memory_order_acquire) &&
             ExportPunchKeys(keys, generation));
  if (!keys_ok) {
    return;
  }
  const punch::Key& rx_key =
      punch_offer_peer_ ? keys.answer_control : keys.offer_control;
  auto decoded =
      punch::Decode(raw, size, rx_key, punch::Domain::Control, generation);
  if (!decoded) {
    return;
  }

  const bool is_hello = decoded->kind == punch::Kind::Hello;
  std::string hello_digest;
  if (is_hello) {
    hello_digest = punch::Digest(punch::Bytes(raw, raw + size));
    if (IsHelloReplayRejected(decoded->sequence, hello_digest,
                              standalone_transport, now_ms)) {
      return;
    }
  }

  // Cross-mode switch while a runtime is active on the other transport.
  if (punch_runtime_) {
    if (IsForceRelayLocked() || !is_hello || !dtls_peer_verified_ ||
        !punch_remote_supported_ || now_ms - last_rebind_recovery_ms_ < 2000) {
      return;
    }
    if (!standalone_transport) {
      NiceCandidate *local = nullptr, *remote = nullptr;
      const bool is_relay_pair =
          agent_ && stream_id_ &&
          nice_agent_get_selected_pair(agent_, stream_id_, 1, &local,
                                       &remote) &&
          local && remote &&
          (local->type == NICE_CANDIDATE_TYPE_RELAYED ||
           remote->type == NICE_CANDIDATE_TYPE_RELAYED);
      if (!is_relay_pair) return;
      RememberConsumedHello(decoded->sequence, hello_digest,
                            /*standalone_transport=*/false, now_ms);
      pending_inband_controls_.clear();
      pending_inband_controls_.emplace_back(raw, raw + size);
      last_rebind_recovery_ms_ = now_ms;
      relay_fallback_mode_.store(0, std::memory_order_release);
      recovery_protection_until_ms_.store(now_ms + 8000,
                                          std::memory_order_release);
      LOG_INFO(
          "ICE punch session={:016x} event=peer-inband-switch "
          "(switching from standalone to live in-band relay Hello)",
          punch_log_id_.load());
      LaunchRepunchWithCurrentSnapshots("peer-inband-switch",
                                        /*force_standalone=*/false);
    } else {
      RememberConsumedHello(decoded->sequence, hello_digest,
                            /*standalone_transport=*/true, now_ms);
      pending_signaling_controls_.clear();
      pending_signaling_controls_.emplace_back(raw, raw + size);
      last_rebind_recovery_ms_ = now_ms;
      relay_fallback_mode_.store(0, std::memory_order_release);
      recovery_protection_until_ms_.store(now_ms + 8000,
                                          std::memory_order_release);
      LOG_INFO(
          "ICE peer signaling PunchHello arrived while in-band punch was "
          "active; switching to standalone recovery re-punch");
      LaunchRepunchWithCurrentSnapshots("peer-signaling-switch",
                                        /*force_standalone=*/true);
    }
    return;
  }

  // No active PunchRuntime yet: buffer verified control packet.
  auto& pending_queue = standalone_transport ? pending_signaling_controls_
                                             : pending_inband_controls_;
  if (is_hello) {
    pending_queue.clear();
    pending_queue.emplace_back(raw, raw + size);
  } else if (size <= punch::kControlMax && pending_queue.size() < 16) {
    pending_queue.emplace_back(raw, raw + size);
  }

  if (standalone_transport) {
    if (IsForceRelayLocked()) {
      return;
    }
    if (is_hello && dtls_peer_verified_ && punch_remote_supported_ &&
        (on_direct_p2p_ || punch_attempted_ ||
         relay_fallback_mode_.load(std::memory_order_acquire) != 0) &&
        now_ms - last_rebind_recovery_ms_ >= 2000) {
      RememberConsumedHello(decoded->sequence, hello_digest,
                            /*standalone_transport=*/true, now_ms);
      last_rebind_recovery_ms_ = now_ms;
      relay_fallback_mode_.store(0, std::memory_order_release);
      recovery_protection_until_ms_.store(now_ms + 15000,
                                          std::memory_order_release);
      LOG_INFO(
          "ICE peer signaling PunchHello arrived mid-session "
          "(on_direct_p2p={}); joining standalone recovery re-punch",
          on_direct_p2p_);
      LaunchRepunchWithCurrentSnapshots("peer-signaling-recovery",
                                        /*force_standalone=*/true);
      return;
    }
    MaybeStartPunch();
    return;
  }

  if (!punch_early_control_seen_) {
    punch_early_control_seen_ = true;
    LOG_DEBUG("ICE punch session={:016x} event=packet-before-runtime",
              punch_log_id_.load());
  }
  if (dtls_peer_verified_ && punch_remote_supported_ && !punch_source_) {
    NiceCandidate *local = nullptr, *remote = nullptr;
    const bool is_relay_pair =
        agent_ && stream_id_ &&
        nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) &&
        local && remote &&
        (local->type == NICE_CANDIDATE_TYPE_RELAYED ||
         remote->type == NICE_CANDIDATE_TYPE_RELAYED);
    const bool fallback_active =
        relay_fallback_mode_.load(std::memory_order_acquire) != 0;
    const bool relay_ready =
        punch_relay_ready_ms_.load(std::memory_order_acquire) != 0;
    const bool initial_window_ready =
        !punch_attempted_ && !fallback_active && is_relay_pair &&
        (!relay_ready || punch_original_deadline_ms_ > now_ms);
    if (initial_window_ready) {
      bool has_snapshot = false;
      {
        std::lock_guard<std::mutex> lock(nat_mutex_);
        has_snapshot = !punch_snapshots_.empty();
      }
      if (has_snapshot) {
        punch_mapping_updated_ = true;
        MaybeStartPunch();
      }
    } else if (is_hello && relay_ready && !IsForceRelayLocked() &&
               (last_punch_stop_ms_ == 0 ||
                now_ms - last_punch_stop_ms_ >= 1500) &&
               now_ms - last_rebind_recovery_ms_ >= 2000) {
      // Peer initiated an authenticated fresh in-band punch round (e.g. post OS
      // sleep/wake, CGNAT rebind, roam, or periodic upgrade). Never kick a
      // currently healthy direct P2P session back to Relay on a stale/in-flight
      // PunchHello.
      if (!is_relay_pair &&
          IsDirectP2pHealthyOnIceContext(now_ms, kDirectP2pHealthySilenceMs)) {
        RememberConsumedHello(decoded->sequence, hello_digest,
                              /*standalone_transport=*/false, now_ms);
        LOG_INFO(
            "ICE punch session={:016x} event=peer-inband-hello-ignored-healthy-"
            "direct (keeping active direct P2P without relay fallback)",
            punch_log_id_.load());
        return;
      }
      RememberConsumedHello(decoded->sequence, hello_digest,
                            /*standalone_transport=*/false, now_ms);
      last_rebind_recovery_ms_ = now_ms;
      relay_fallback_mode_.store(0, std::memory_order_release);
      recovery_protection_until_ms_.store(now_ms + 8000,
                                          std::memory_order_release);
      if (is_relay_pair) {
        LaunchRepunchWithCurrentSnapshots("peer-inband-recovery",
                                          /*force_standalone=*/false);
      } else if (controlling_ &&
                 (has_udp_relay_.load() || has_tcp_tls_relay_.load())) {
        rebind_mbb_pending_ = true;
        rebind_mbb_start_ms_ = now_ms;
        const uint8_t mode = has_udp_relay_.load() ? 1 : 2;
        nice_agent_set_relay_fallback(agent_, stream_id_, 1, mode);
        LOG_INFO(
            "ICE punch session={:016x} event=peer-inband-mbb-bridge "
            "mode={}",
            punch_log_id_.load(), mode);
      } else {
        LaunchRepunchWithCurrentSnapshots("peer-inband-recovery-direct",
                                          /*force_standalone=*/true);
      }
    }
  }
}

void IceAgent::OnPunchSignalingControl(const std::string& wire_candidate) {
  auto decoded = punch::DecodeSignalingControlCandidate(wire_candidate);
  if (!decoded || decoded->empty()) return;
  DispatchIceCallback([this, bytes = std::move(*decoded)]() mutable {
    if (destroyed_ || send_disabled_) return;
    const int64_t now = g_get_monotonic_time() / 1000;
    HandlePunchPacket(bytes.data(), bytes.size(),
                      /*standalone_transport=*/true, now);
  });
}

void IceAgent::SetNetworkChangedCallback(std::function<void()> callback) {
  std::lock_guard<std::mutex> lock(net_change_cb_mutex_);
  on_network_changed_ = std::move(callback);
}

void IceAgent::NotifyRouteMonitorNetworkChanged() {
  std::function<void()> cb;
  {
    std::lock_guard<std::mutex> lock(net_change_cb_mutex_);
    cb = on_network_changed_;
  }
  if (cb && !destroyed_.load(std::memory_order_acquire)) {
    cb();
  }
}

void IceAgent::SetManualForceRelay(bool forced) {
  manual_force_relay_.store(forced, std::memory_order_release);
  if (forced) {
    upgrade_probe_epoch_.fetch_add(1, std::memory_order_acq_rel);
    upgrade_protection_until_ms_.store(0, std::memory_order_release);
    recovery_protection_until_ms_.store(0, std::memory_order_release);
  }
}

bool IceAgent::IsForceRelayLocked() const {
  return MiniRtcIsRelayOnly(turn_mode_) ||
         manual_force_relay_.load(std::memory_order_acquire);
}

void IceAgent::NoteInboundControlActivity() {
  if (on_direct_p2p_atomic_.load(std::memory_order_acquire)) {
    last_p2p_control_rx_ms_.store(g_get_monotonic_time() / 1000,
                                  std::memory_order_release);
  }
}

bool IceAgent::IsDirectP2pHealthyOnIceContext(int64_t now_ms,
                                              int64_t max_silence_ms) const {
  if (!on_direct_p2p_) return false;
  const int64_t latest_rx_ms = std::max(
      last_p2p_rx_ms_, last_p2p_control_rx_ms_.load(std::memory_order_acquire));
  if (latest_rx_ms > 0 && now_ms - latest_rx_ms <= max_silence_ms) {
    return true;
  }
  if (last_direct_selected_ms_ > 0 &&
      now_ms - last_direct_selected_ms_ <= max_silence_ms) {
    return true;
  }
  return false;
}

bool IceAgent::ShouldTriggerMidSessionRebind(bool ext_ip_changed,
                                             bool local_nic_lost,
                                             int64_t rx_silence_ms,
                                             int64_t min_silence_ms,
                                             int64_t hard_stall_ms) {
  if (rx_silence_ms < min_silence_ms) {
    return false;
  }
  return ext_ip_changed || local_nic_lost || rx_silence_ms >= hard_stall_ms;
}

int IceAgent::SetRelayFallbackMode(uint8_t mode, bool manual_force) {
  if (mode > 2 || destroyed_ || !nice_inited_) return -1;
  if (manual_force) {
    SetManualForceRelay(mode != 0);
  } else if (mode == 0) {
    manual_force_relay_.store(false, std::memory_order_release);
  }

  // On the Controlled peer, auto relay fallback cannot emit Controlling
  // USE-CANDIDATE relay nominations; latching relay_fallback_mode_ to 1/2
  // would only lock out periodic P2P upgrades and direct renomination.
  if (mode != 0 && !manual_force && !controlling_) {
    LOG_INFO(
        "ICE skipping auto relay fallback mode={} on controlled peer to avoid "
        "blocking P2P recovery",
        mode);
    return 0;
  }

  const int64_t now_ms = g_get_monotonic_time() / 1000;
  bool preserve_upgrade_probe = false;
  if (mode != 0 && !manual_force) {
    const int64_t protect_until =
        recovery_protection_until_ms_.load(std::memory_order_acquire);
    if (protect_until > now_ms) {
      LOG_INFO(
          "ICE deferring relay fallback mode={} during active mid-session "
          "recovery ({}ms remaining)",
          mode, protect_until - now_ms);
      return 0;
    }
    const int64_t upgrade_until =
        upgrade_protection_until_ms_.load(std::memory_order_acquire);
    if (upgrade_until > now_ms) {
      if (mode == 2 && !on_direct_p2p_atomic_.load(std::memory_order_acquire)) {
        // Already on Relay and escalating RelayUdp -> RelayTcpTls: allow the
        // transport switch to proceed for resiliency, without killing or
        // swallowing the concurrent P2P upgrade probe.
        preserve_upgrade_probe = true;
      } else {
        LOG_INFO(
            "ICE deferring relay fallback mode={} during active P2P upgrade "
            "probe ({}ms remaining)",
            mode, upgrade_until - now_ms);
        return 0;
      }
    }
  }
  if (!preserve_upgrade_probe) {
    relay_fallback_mode_.store(mode, std::memory_order_release);
  }
  DispatchIceCallback([this, mode, manual_force, preserve_upgrade_probe] {
    if (destroyed_ || !agent_ || !stream_id_) return;
    const int64_t cb_now_ms = g_get_monotonic_time() / 1000;
    if (mode != 0 && !manual_force) {
      if (!controlling_) {
        relay_fallback_mode_.store(0, std::memory_order_release);
        return;
      }
      const int64_t protect_until =
          recovery_protection_until_ms_.load(std::memory_order_acquire);
      if (protect_until > cb_now_ms) {
        relay_fallback_mode_.store(0, std::memory_order_release);
        LOG_INFO(
            "ICE skipping queued relay fallback mode={} during active "
            "mid-session recovery",
            mode);
        return;
      }
      const int64_t upgrade_until =
          upgrade_protection_until_ms_.load(std::memory_order_acquire);
      const bool in_upgrade_window = upgrade_until > cb_now_ms;
      if (in_upgrade_window && (!preserve_upgrade_probe || on_direct_p2p_)) {
        if (!preserve_upgrade_probe) {
          relay_fallback_mode_.store(0, std::memory_order_release);
        }
        LOG_INFO(
            "ICE skipping queued relay fallback mode={} during active P2P "
            "upgrade probe",
            mode);
        return;
      }
      if (!in_upgrade_window && !preserve_upgrade_probe && punch_runtime_) {
        RefreshCachedPunchDiagnosticsLocked();
        punch_runtime_->Stop("route-degraded", /*notify=*/true,
                             /*prune_checks=*/true);
        punch_runtime_.reset();
        last_punch_stop_ms_ = cb_now_ms;
      }
    } else if (mode != 0 && manual_force) {
      if (punch_runtime_) {
        RefreshCachedPunchDiagnosticsLocked();
        punch_runtime_->Stop("force-relay", /*notify=*/true,
                             /*prune_checks=*/true);
        punch_runtime_.reset();
        last_punch_stop_ms_ = cb_now_ms;
      }
    }
    const gboolean ok =
        nice_agent_set_relay_fallback(agent_, stream_id_, 1, mode);
    LOG_INFO("ICE relay fallback mode={} manual={} preserve_upgrade={} "
             "applied={}",
             mode, manual_force, preserve_upgrade_probe, ok ? "true" : "false");
  });
  return 0;
}

int IceAgent::RestartP2pPunch(bool force) {
  if (destroyed_ || !nice_inited_) return -1;
  if (MiniRtcIsRelayOnly(turn_mode_)) return -1;
  if (!force && IsForceRelayLocked()) {
    LOG_DEBUG("ICE P2P upgrade skipped: ForceRelay is active");
    return 0;
  }
  const int64_t now_ms = g_get_monotonic_time() / 1000;
  if (!punch_remote_supported_.load(std::memory_order_acquire)) {
    if (!force && on_direct_p2p_atomic_.load(std::memory_order_acquire)) {
      return 0;
    }
    if (force) {
      manual_force_relay_.store(false, std::memory_order_release);
    }
    const uint64_t probe_epoch =
        upgrade_probe_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    upgrade_protection_until_ms_.store(now_ms + kUpgradeProbeProtectionMs,
                                       std::memory_order_release);
    relay_fallback_mode_.store(0, std::memory_order_release);
    DispatchIceCallback([this, force, probe_epoch] {
      if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
      if (!force && (on_direct_p2p_ || IsForceRelayLocked())) return;
      relay_fallback_mode_.store(0, std::memory_order_release);
      nice_agent_set_relay_fallback(agent_, stream_id_, 1, 0);
      ResetDirectRecheckIfSupported(agent_, stream_id_);
      const guint rechecked =
          nice_agent_recheck_direct(agent_, stream_id_, 1, force ? TRUE : FALSE);
      LOG_INFO(
          "ICE RestartP2pPunch fallback to nice_agent_recheck_direct "
          "(punch_remote_supported=false, force={}, epoch={}, rechecked={})",
          force, probe_epoch, rechecked);
    });
    return 0;
  }
  if (!force) {
    if (on_direct_p2p_atomic_.load(std::memory_order_acquire)) return 0;
    const bool udp_active = punch_active_.load(std::memory_order_acquire);
    const bool tcp_active = tcp_punch_running_.load(std::memory_order_acquire);
    const bool rebind_active =
        rebind_probe_in_flight_.load(std::memory_order_acquire);
    if (udp_active || tcp_active || rebind_active) {
      LOG_DEBUG(
          "ICE periodic P2P upgrade skipped: active probe in progress "
          "(udp={} tcp={} rebind={})",
          udp_active, tcp_active, rebind_active);
      return 1;
    }
  } else {
    manual_force_relay_.store(false, std::memory_order_release);
    relay_fallback_mode_.store(0, std::memory_order_release);
  }
  const uint64_t probe_epoch =
      upgrade_probe_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
  upgrade_protection_until_ms_.store(now_ms + kUpgradeProbeProtectionMs,
                                     std::memory_order_release);
  DispatchIceCallback([this, force, probe_epoch] {
    if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
    if (!force) {
      if (on_direct_p2p_ || IsForceRelayLocked()) return;
      const bool udp_punch_active =
          (punch_runtime_ && !punch_runtime_->stopped()) ||
          punch_source_ != nullptr;
      const bool tcp_punch_active =
          tcp_punch_engine_ && tcp_punch_engine_->running();
      const bool rebind_active =
          rebind_probe_in_flight_.load(std::memory_order_acquire);
      if (udp_punch_active || tcp_punch_active || rebind_active) {
        LOG_DEBUG(
            "ICE periodic P2P upgrade skipped on ICE context: active probe "
            "(udp={} tcp={} rebind={})",
            udp_punch_active, tcp_punch_active, rebind_active);
        return;
      }
      LOG_INFO(
          "ICE route monitor probing P2P upgrade, reason=periodic-upgrade "
          "epoch={}",
          probe_epoch);
      relay_fallback_mode_.store(0, std::memory_order_release);
    }
    nice_agent_set_relay_fallback(agent_, stream_id_, 1, 0);
    ResetDirectRecheckIfSupported(agent_, stream_id_);
    if (!udp_stun_endpoints_.empty() &&
        !aux_probe_cancelled_.load(std::memory_order_acquire) &&
        !direct_policy_.enabled() && !ice_config_.proxy &&
        !MiniRtcIsRelayOnly(turn_mode_)) {
      TriggerFreshStunAndRepunch(force ? "manual-restart" : "periodic-upgrade",
                                 /*force_mbb_relay_bridge=*/false,
                                 g_get_monotonic_time() / 1000, probe_epoch);
      return;
    }
    LaunchRepunchWithCurrentSnapshots(force ? "manual-restart"
                                            : "periodic-upgrade");
  });
  return 0;
}

void IceAgent::JoinAuxProbeThread() {
  std::thread to_join;
  {
    std::lock_guard<std::mutex> lock(aux_thread_mutex_);
    if (aux_probe_thread_.joinable() &&
        aux_probe_thread_.get_id() != std::this_thread::get_id()) {
      to_join = std::move(aux_probe_thread_);
    }
  }
  if (to_join.joinable()) {
    to_join.join();
  }
}

void IceAgent::JoinRebindProbeThread() {
  std::thread to_join;
  {
    std::lock_guard<std::mutex> lock(rebind_thread_mutex_);
    if (rebind_probe_thread_.joinable() &&
        rebind_probe_thread_.get_id() != std::this_thread::get_id()) {
      to_join = std::move(rebind_probe_thread_);
    }
  }
  if (to_join.joinable()) {
    to_join.join();
  }
}

void IceAgent::NotifyAuxEgressDiscovered(
    size_t reachable_v4_nics,
    const std::vector<std::string>& discovered_public_ips) {
  if (!gcontext_ || !g_main_context_is_owner(gcontext_)) return;
  if (destroyed_ || send_disabled_ || on_direct_p2p_) return;
  if (!punch_runtime_ || punch_runtime_->stopped()) return;
  if (punch_egress_upgrade_retries_ >= 1u) return;

  bool found_new_egress = false;
  for (const auto& ip : discovered_public_ips) {
    if (IsPublicIpv4ForPrediction(ip) &&
        punch_launched_egress_ips_.count(ip) == 0) {
      found_new_egress = true;
      break;
    }
  }
  const bool found_new_nic =
      (reachable_v4_nics >= 2u && punch_launched_v4_nic_count_ < 2u);
  if (found_new_egress || found_new_nic) {
    punch_new_egress_refresh_pending_ = true;
    LOG_INFO(
        "ICE punch session={:016x} event=aux-egress-discovered new_egress={} "
        "new_nic={} launched_v4={} reachable_v4={}",
        punch_log_id_.load(), found_new_egress, found_new_nic,
        punch_launched_v4_nic_count_, reachable_v4_nics);
  }
}

void IceAgent::LaunchRepunchWithCurrentSnapshots(const std::string& reason,
                                                 bool force_standalone) {
  if (!gcontext_ || !g_main_context_is_owner(gcontext_)) return;
  if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
  if (IsForceRelayLocked()) return;
  if (relay_fallback_mode_.load(std::memory_order_acquire) != 0) return;

  nice_agent_set_relay_fallback(agent_, stream_id_, 1, 0);
  ResetDirectRecheckIfSupported(agent_, stream_id_);
  StopPunch();
  punch_new_egress_refresh_pending_ = false;
  if (reason != "negotiation-timeout-signaling") {
    punch_signaling_fallback_retries_ = 0;
  }
  ++punch_epoch_;
  const int64_t now_ms = g_get_monotonic_time() / 1000;
  {
    std::lock_guard<std::mutex> lock(nat_mutex_);
    const bool aux_done = aux_probe_done_.load(std::memory_order_acquire);
    for (auto& [_, snap] : punch_snapshots_) {
      snap.generation = punch_epoch_;
      if (aux_done && snap.samples.size() == 1) {
        snap.single_sample_fallback = true;
      }
      for (auto& s : snap.samples) {
        s.generation = punch_epoch_;
        s.received_ms = now_ms;
      }
    }
  }
  punch_attempted_ = false;
  udp_blocked_tcp_trigger_ms_ = 0;
  tcp_punch_attempted_.store(false, std::memory_order_release);
  if (tcp_punch_engine_) {
    tcp_punch_engine_->Stop();
    tcp_punch_running_.store(false, std::memory_order_release);
  }
  punch_mapping_updated_ = true;
  const int64_t window_ms = punch_v2_supported_
                                ? punch_config_.v2_total_duration_ms
                                : 30000;
  punch_original_deadline_ms_ = now_ms + window_ms;
  NiceCandidate *local = nullptr, *remote = nullptr;
  const bool has_dtls_relay =
      dtls_peer_verified_.load() && punch_relay_ready_ms_.load() != 0 &&
      nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) &&
      local && remote &&
      (local->type == NICE_CANDIDATE_TYPE_RELAYED ||
       remote->type == NICE_CANDIDATE_TYPE_RELAYED);
  bool extended_inband = false;
  if (!force_standalone && has_dtls_relay &&
      nice_agent_punch_get_v2_abi() >= 4) {
    extended_inband = nice_agent_punch_extend_deadline(
                          agent_, stream_id_, 1,
                          punch_original_deadline_ms_ * 1000) == TRUE;
  }
  if (!force_standalone && extended_inband) {
    // Prefer the already-verified DTLS/Relay control channel rather than
    // forcing standalone signaling when TURN+DTLS is live.
    punch_standalone_active_ = false;
    repunch_override_direct_ = false;
  } else {
    if (nice_agent_punch_get_v2_abi() >= 4) {
      nice_agent_punch_extend_deadline(agent_, stream_id_, 1,
                                       punch_original_deadline_ms_ * 1000);
    }
    if (nice_agent_punch_get_v2_abi() >= 2) {
      nice_agent_punch_set_standalone(agent_, stream_id_, 1, TRUE,
                                      punch_original_deadline_ms_ * 1000);
      punch_standalone_active_ = true;
      if (on_direct_p2p_ || force_standalone) {
        repunch_override_direct_ = true;
      }
    }
  }
  if (has_dtls_relay && late_check_supported_) {
    const auto rechecked =
        nice_agent_recheck_direct(agent_, stream_id_, 1, FALSE);
    LOG_DEBUG("ICE recheck_direct on {} rechecked_pairs={}", reason, rechecked);
    (void)rechecked;
  }
  LOG_INFO(
      "ICE punch session={:016x} event={} epoch={} window_ms={} standalone={}",
      punch_log_id_.load(), reason, punch_epoch_, window_ms,
      punch_standalone_active_);
  MaybeStartPunch();
}

void IceAgent::TriggerFreshStunAndRepunch(const std::string& reason,
                                          bool force_mbb_relay_bridge,
                                          int64_t triggered_at_ms,
                                          uint64_t probe_epoch) {
  if (!gcontext_ || !g_main_context_is_owner(gcontext_)) return;
  if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
  if (IsForceRelayLocked()) return;
  if (rebind_probe_in_flight_.exchange(true, std::memory_order_acq_rel)) {
    repunch_pending_ = true;
    repunch_pending_reason_ = reason;
    repunch_pending_force_mbb_ =
        repunch_pending_force_mbb_ || force_mbb_relay_bridge;
    repunch_pending_triggered_ms_ = triggered_at_ms;
    if (probe_epoch != 0) {
      repunch_pending_probe_epoch_ = probe_epoch;
    }
    LOG_INFO(
        "ICE {} STUN refresh queued behind in-flight probe (force_mbb={}, "
        "epoch={})",
        reason, repunch_pending_force_mbb_, repunch_pending_probe_epoch_);
    return;
  }

  struct HostCandidateInfo {
    std::string ip;
    uint16_t port = 0;
    std::string foundation;
    std::string srflx_ip;
    uint16_t srflx_port = 0;
  };
  std::vector<HostCandidateInfo> hosts;
  std::vector<std::string> active_ips =
      CollectActiveLocalIpv4s(agent_, stream_id_);
  GSList* locals = nice_agent_get_local_candidates(agent_, stream_id_, 1);
  for (GSList* it = locals; it; it = it->next) {
    const auto* lc = static_cast<NiceCandidate*>(it->data);
    if (lc->type != NICE_CANDIDATE_TYPE_HOST ||
        lc->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
        nice_address_ip_version(&lc->addr) != 4)
      continue;
    char ip_buf[NICE_ADDRESS_STRING_LEN] = {};
    nice_address_to_string(&lc->addr, ip_buf);
    const uint16_t port = nice_address_get_port(&lc->addr);
    if (ip_buf[0] == '\0' || port == 0) continue;
    if (std::find(active_ips.begin(), active_ips.end(), ip_buf) ==
        active_ips.end())
      continue;
    HostCandidateInfo info{
        ip_buf, port, lc->foundation[0] != '\0' ? lc->foundation : "", "", 0};
    for (GSList* si = locals; si; si = si->next) {
      const auto* sc = static_cast<NiceCandidate*>(si->data);
      if (sc->type != NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE ||
          sc->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
          nice_address_ip_version(&sc->addr) != 4 ||
          !nice_address_is_valid(&sc->base_addr) ||
          !nice_address_equal(&sc->base_addr, &lc->addr))
        continue;
      char sip[NICE_ADDRESS_STRING_LEN] = {};
      nice_address_to_string(&sc->addr, sip);
      const uint16_t sport = nice_address_get_port(&sc->addr);
      if (IsPublicPortMappingIp(sip) && sport != 0) {
        info.srflx_ip = sip;
        info.srflx_port = sport;
        break;
      }
    }
    hosts.push_back(std::move(info));
  }
  g_slist_free_full(locals,
                    reinterpret_cast<GDestroyNotify>(nice_candidate_free));

  auto udp_servers = udp_stun_endpoints_;
  std::optional<NatGatewayProfile> cached_profile_copy;
  {
    std::lock_guard<std::mutex> lock(nat_profile_mutex_);
    if (cached_nat_profile_) {
      cached_profile_copy = cached_nat_profile_;
      udp_servers = PrioritizeStunByProfile(udp_servers, cached_nat_profile_);
    }
  }

  // Snapshot already-confirmed real libnice Cone NAT mapped IPs before running
  // background probes so healthy Cone NICs skip redundant cross-socket probes.
  std::map<std::string, std::string> pre_confirmed_cone_ip_by_local;
  {
    std::lock_guard<std::mutex> lock(nat_mutex_);
    for (const auto& [k, snap] : punch_snapshots_) {
      if (snap.addr_family != 4 || snap.samples.empty()) continue;
      const bool is_synth = k.rfind("portmap/", 0) == 0 ||
                            k.rfind("nic/", 0) == 0 ||
                            k.rfind("fresh/", 0) == 0;
      if (is_synth) continue;
      const std::string& mapped_ip = snap.samples.back().mapped_ip;
      if (IsConfirmedStableConeSnapshot(snap, mapped_ip)) {
        pre_confirmed_cone_ip_by_local[snap.local_ip] = mapped_ip;
      }
    }
  }

  JoinRebindProbeThread();
  std::lock_guard<std::mutex> tlock(rebind_thread_mutex_);
  if (destroyed_ || aux_probe_cancelled_.load(std::memory_order_acquire)) {
    rebind_probe_in_flight_.store(false, std::memory_order_release);
    return;
  }
  rebind_probe_thread_ = std::thread(
      [this, reason, force_mbb_relay_bridge, triggered_at_ms, probe_epoch,
       active_ips = std::move(active_ips), hosts = std::move(hosts),
       udp_servers = std::move(udp_servers),
       cached_profile_copy = std::move(cached_profile_copy),
       pre_confirmed_cone_ip_by_local =
           std::move(pre_confirmed_cone_ip_by_local)]() {
        struct InFlightGuard {
          std::atomic<bool>& flag;
          ~InFlightGuard() { flag.store(false, std::memory_order_release); }
        } guard{rebind_probe_in_flight_};

        if (destroyed_ || aux_probe_cancelled_.load(std::memory_order_acquire)) {
          return;
        }

        const size_t nic_count = std::min<size_t>(active_ips.size(), 4u);
        struct NicProbeOutcome {
          std::string ip;
          ConcurrentStunProbeResult conc;
          CrossSocketStepResult step;
        };
        std::vector<NicProbeOutcome> outcomes(nic_count);
        for (size_t i = 0; i < nic_count; ++i) {
          outcomes[i].ip = active_ips[i];
        }

        auto run_one = [&](size_t idx) {
          if (udp_servers.empty() ||
              aux_probe_cancelled_.load(std::memory_order_acquire) ||
              destroyed_)
            return;
          outcomes[idx].conc = ProbeStunConcurrent(
              udp_servers, outcomes[idx].ip, 800, 2, &aux_probe_cancelled_);
          const auto cone_it =
              pre_confirmed_cone_ip_by_local.find(outcomes[idx].ip);
          const bool skip_cross_socket_for_cone =
              cone_it != pre_confirmed_cone_ip_by_local.end() &&
              outcomes[idx].conc.best_mapped.valid() &&
              outcomes[idx].conc.best_mapped.ip == cone_it->second;
          if (outcomes[idx].conc.udp_reachable &&
              !skip_cross_socket_for_cone &&
              (outcomes[idx].conc.mapping_varies_by_dest ||
               outcomes[idx].conc.observations.size() == 1 ||
               !outcomes[idx].conc.extra_ips.empty()) &&
              !aux_probe_cancelled_.load(std::memory_order_acquire) &&
              !destroyed_) {
            outcomes[idx].step = ProbeCrossSocketStep(
                udp_servers, 0, outcomes[idx].ip, 450, &aux_probe_cancelled_);
          }
        };

        if (nic_count == 1) {
          run_one(0);
        } else if (nic_count > 1) {
          std::vector<std::thread> workers;
          workers.reserve(nic_count);
          for (size_t i = 0; i < nic_count; ++i) {
            workers.emplace_back(run_one, i);
          }
          for (auto& w : workers) {
            if (w.joinable()) w.join();
          }
        }

        if (destroyed_ || aux_probe_cancelled_.load(std::memory_order_acquire)) {
          return;
        }

        bool any_udp_ok = false;
        bool any_phys_failed = false;
        for (const auto& o : outcomes) {
          if (o.conc.udp_reachable) {
            any_udp_ok = true;
          } else {
            const NicKind kind = ClassifyLocalIpNicKind(o.ip);
            if (kind != NicKind::VpnOverlay) {
              any_phys_failed = true;
            }
          }
        }

        std::map<std::string, uint16_t> preserved_cone_ports;
        if (any_udp_ok) {
          aux_udp_stun_ok_.store(true, std::memory_order_release);
          udp_stun_confirmed_.store(true, std::memory_order_release);
          local_udp_blocked_.store(false, std::memory_order_release);
          const int64_t ts = g_get_monotonic_time() / 1000;
          std::lock_guard<std::mutex> lock(nat_mutex_);
          // Remove stale snapshots whose IP is no longer active.
          for (auto it = punch_snapshots_.begin();
               it != punch_snapshots_.end();) {
            if (it->second.addr_family == 4 &&
                std::find(active_ips.begin(), active_ips.end(),
                          it->second.local_ip) == active_ips.end()) {
              it = punch_snapshots_.erase(it);
            } else {
              ++it;
            }
          }
          for (const auto& o : outcomes) {
            if (!o.conc.udp_reachable || !o.conc.best_mapped.valid()) continue;

            // Prefer an existing real libnice snapshot over any synthetic entry.
            PunchMappingSnapshot* target_snap = nullptr;
            bool target_is_real_libnice = false;
            for (auto& [k, snap] : punch_snapshots_) {
              if (k.rfind("portmap/", 0) == 0) continue;
              if (snap.addr_family == 4 && snap.local_ip == o.ip) {
                const bool is_synth =
                    k.rfind("nic/", 0) == 0 || k.rfind("fresh/", 0) == 0;
                if (!target_snap || (!is_synth && !target_is_real_libnice)) {
                  target_snap = &snap;
                  target_is_real_libnice = !is_synth;
                }
              }
            }
            const HostCandidateInfo* matched_host = nullptr;
            for (const auto& h : hosts) {
              if (h.ip == o.ip) {
                matched_host = &h;
                break;
              }
            }
            if (!target_snap && matched_host) {
              const std::string key =
                  "fresh/" + matched_host->ip + ":" +
                  std::to_string(matched_host->port);
              auto& snap = punch_snapshots_[key];
              if (!snap.socket) snap.socket = ++punch_snapshot_id_;
              snap.local_ip = matched_host->ip;
              snap.local_port = matched_host->port;
              snap.foundation = matched_host->foundation.empty()
                                    ? "hotplug-v4"
                                    : matched_host->foundation;
              snap.component = 1;
              snap.addr_family = 4;
              snap.nic_kind = ClassifyLocalIpNicKind(matched_host->ip);
              snap.nic_cost = NicKindCost(snap.nic_kind);
              target_snap = &snap;
              target_is_real_libnice = false;
            }
            const bool confirmed_real_cone =
                target_snap && target_is_real_libnice &&
                IsConfirmedStableConeSnapshot(*target_snap,
                                              o.conc.best_mapped.ip);
            const bool is_cone =
                confirmed_real_cone || !o.conc.mapping_varies_by_dest;
            const bool preserve_real_cone_port =
                confirmed_real_cone ||
                (is_cone && target_is_real_libnice && target_snap &&
                 !target_snap->samples.empty() &&
                 target_snap->samples.back().mapped_ip ==
                     o.conc.best_mapped.ip);
            if (!preserve_real_cone_port) {
              fresh_mapped_ports_by_ip_[o.ip] = o.conc.best_mapped.port;
              fresh_mapped_port_.store(o.conc.best_mapped.port,
                                       std::memory_order_release);
              if (!o.step.samples.empty() && o.step.samples.back().valid()) {
                fresh_mapped_ports_by_ip_[o.ip] = o.step.samples.back().port;
                fresh_mapped_port_.store(o.step.samples.back().port,
                                         std::memory_order_release);
              }
            } else {
              fresh_mapped_ports_by_ip_.erase(o.ip);
            }
            uint16_t cone_live_port = 0;
            if (is_cone) {
              if (confirmed_real_cone && target_snap &&
                  !target_snap->samples.empty() &&
                  target_snap->samples.back().mapped_port != 0) {
                cone_live_port = target_snap->samples.back().mapped_port;
              } else if (matched_host && matched_host->srflx_port != 0 &&
                         matched_host->srflx_ip == o.conc.best_mapped.ip) {
                cone_live_port = matched_host->srflx_port;
              } else if (target_snap && target_snap->local_port != 0) {
                cone_live_port = target_snap->local_port;
              } else if (matched_host && matched_host->port != 0) {
                cone_live_port = matched_host->port;
              }
            }
            if (!is_cone ||
                last_known_ext_by_ip_.find(o.ip) ==
                    last_known_ext_by_ip_.end() ||
                last_known_ext_by_ip_[o.ip].first != o.conc.best_mapped.ip) {
              last_known_ext_by_ip_[o.ip] = {
                  o.conc.best_mapped.ip,
                  (is_cone && cone_live_port != 0) ? cone_live_port
                                                   : o.conc.best_mapped.port};
            }
            if (target_snap) {
              if (any_phys_failed) {
                target_snap->nic_cost = 0;
              }
              if (preserve_real_cone_port) {
                // Keep real libnice socket mapped_port intact; NEVER clobber a
                // live Cone anchor socket with a closed ephemeral probe port
                // or promote it to linear-symmetric!
                for (auto& s : target_snap->samples) {
                  s.received_ms = ts;
                }
                target_snap->cross_socket_linear_confirmed = false;
                target_snap->cross_socket_step = 0;
                target_snap->cross_socket_jitter = 0;
                if (!target_snap->samples.empty() &&
                    target_snap->samples.back().mapped_port != 0) {
                  preserved_cone_ports[o.ip] =
                      target_snap->samples.back().mapped_port;
                }
              } else {
                target_snap->samples.clear();
                uint32_t seq = 1;
                for (const auto& obs : o.conc.observations) {
                  if (!obs.mapped.valid()) continue;
                  // On Cone NAT, ProbeStunConcurrent's ephemeral socket is
                  // already closed; advertise the live libnice host/SRFLX port
                  // rather than a dead ephemeral port.
                  const uint16_t mapped_port =
                      (is_cone && cone_live_port != 0) ? cone_live_port
                                                       : obs.mapped.port;
                  target_snap->samples.push_back(
                      {target_snap->socket, target_snap->generation,
                       obs.server_ip.empty() ? obs.server.host : obs.server_ip,
                       obs.mapped.ip, obs.server.port, mapped_port, ts, seq++});
                }
              }
              if (target_snap->samples.size() == 1) {
                target_snap->single_sample_fallback = true;
              }
              const bool single_stun = (o.conc.observations.size() == 1u);
              const bool promote_linear =
                  !preserve_real_cone_port &&
                  ShouldPromoteCrossSocketLinear(o.step, single_stun, &o.conc,
                                                 *target_snap,
                                                 cached_profile_copy);
              if (promote_linear) {
                target_snap->cross_socket_linear_confirmed = true;
                target_snap->cross_socket_step = o.step.port_step;
                target_snap->cross_socket_jitter = o.step.port_jitter;
              }
              auto add_target_extra = [&](const std::string& eip) {
                if (!IsPublicIpv4ForPrediction(eip)) return;
                if (!target_snap->samples.empty() &&
                    target_snap->samples.front().mapped_ip == eip) {
                  return;
                }
                if (std::find(target_snap->extra_ips.begin(),
                              target_snap->extra_ips.end(),
                              eip) == target_snap->extra_ips.end() &&
                    target_snap->extra_ips.size() < 15) {
                  target_snap->extra_ips.push_back(eip);
                }
              };
              for (const auto& sample : o.step.samples) {
                if (sample.valid()) add_target_extra(sample.ip);
              }
              for (const auto& eip : o.conc.extra_ips) {
                add_target_extra(eip);
              }
            }
          }
          LOG_INFO(
              "ICE fresh STUN refresh ({}) complete across {} NIC(s), "
              "any_udp_ok=true",
              reason, nic_count);
        } else {
          LOG_DEBUG(
              "ICE fresh STUN refresh ({}) got 0 UDP responses across {} NIC(s)",
              reason, nic_count);
        }

        std::vector<std::tuple<std::string, uint16_t, std::string, uint16_t>>
            fresh_srflx_to_publish;
        if (any_udp_ok) {
          for (const auto& o : outcomes) {
            if (!o.conc.udp_reachable || !o.conc.best_mapped.valid() ||
                !IsPublicPortMappingIp(o.conc.best_mapped.ip))
              continue;
            const auto cone_port_it = preserved_cone_ports.find(o.ip);
            const bool is_cone =
                (cone_port_it != preserved_cone_ports.end()) ||
                !o.conc.mapping_varies_by_dest;
            for (const auto& h : hosts) {
              if (h.ip == o.ip && h.port != 0) {
                uint16_t pub_port = o.conc.best_mapped.port;
                if (cone_port_it != preserved_cone_ports.end() &&
                    cone_port_it->second != 0) {
                  pub_port = cone_port_it->second;
                } else if (is_cone) {
                  pub_port = (h.srflx_port != 0 &&
                              h.srflx_ip == o.conc.best_mapped.ip)
                                 ? h.srflx_port
                                 : h.port;
                }
                fresh_srflx_to_publish.emplace_back(
                    h.ip, h.port, o.conc.best_mapped.ip, pub_port);
                break;
              }
            }
          }
        }

        // Release in-flight flag before dispatching back to GMainContext so a
        // queued overlapping roam refresh (e.g. eth1 up -> eth0 down) can start
        // immediately on GMainContext without hitting an in-flight race.
        rebind_probe_in_flight_.store(false, std::memory_order_release);
        DispatchIceCallback([this, reason, force_mbb_relay_bridge,
                             triggered_at_ms, probe_epoch,
                             fresh_srflx_to_publish =
                                 std::move(fresh_srflx_to_publish)]() {
          if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
          // Signal fresh post-roam/rebind external IP:port via trickle ICE so
          // the remote peer immediately learns our new public IP (for direct
          // checks AND TURN CreatePermission on peer's alive relay!).
          if (nice_agent_punch_get_v2_abi() >= 4) {
            for (const auto& item : fresh_srflx_to_publish) {
              NiceAddress baddr{}, maddr{};
              nice_address_init(&baddr);
              nice_address_init(&maddr);
              if (nice_address_set_from_string(&baddr,
                                               std::get<0>(item).c_str()) &&
                  nice_address_set_from_string(&maddr,
                                               std::get<2>(item).c_str())) {
                nice_address_set_port(&baddr, std::get<1>(item));
                nice_address_set_port(&maddr, std::get<3>(item));
                nice_agent_add_portmapped_candidate(agent_, stream_id_, 1,
                                                    &baddr, &maddr);
              }
            }
          }
          if (repunch_pending_) {
            const std::string next_reason = std::move(repunch_pending_reason_);
            const bool next_mbb = repunch_pending_force_mbb_;
            const int64_t next_ts = repunch_pending_triggered_ms_;
            const uint64_t next_epoch = repunch_pending_probe_epoch_;
            repunch_pending_ = false;
            repunch_pending_reason_.clear();
            repunch_pending_force_mbb_ = false;
            repunch_pending_triggered_ms_ = 0;
            repunch_pending_probe_epoch_ = 0;
            TriggerFreshStunAndRepunch(next_reason, next_mbb, next_ts,
                                       next_epoch);
            return;
          }
          if (IsForceRelayLocked()) return;
          const int64_t now_ms = g_get_monotonic_time() / 1000;
          const bool protected_upgrade =
              probe_epoch != 0 &&
              probe_epoch ==
                  upgrade_probe_epoch_.load(std::memory_order_acquire) &&
              now_ms <=
                  upgrade_protection_until_ms_.load(std::memory_order_acquire);
          if (relay_fallback_mode_.load(std::memory_order_acquire) != 0) {
            if (!protected_upgrade) return;
            LOG_INFO(
                "ICE {} STUN refresh completed under upgrade protection "
                "(epoch={}); clearing concurrent auto relay fallback mode={}",
                reason, probe_epoch,
                relay_fallback_mode_.load(std::memory_order_acquire));
            relay_fallback_mode_.store(0, std::memory_order_release);
          }
          if (on_direct_p2p_) {
            bool selected_local_alive = false;
            NiceCandidate *sel_local = nullptr, *sel_remote = nullptr;
            if (nice_agent_get_selected_pair(agent_, stream_id_, 1, &sel_local,
                                             &sel_remote) &&
                sel_local && sel_remote &&
                sel_local->type != NICE_CANDIDATE_TYPE_RELAYED &&
                sel_remote->type != NICE_CANDIDATE_TYPE_RELAYED) {
              const auto& sel_base = nice_address_is_valid(&sel_local->base_addr)
                                         ? sel_local->base_addr
                                         : sel_local->addr;
              if (nice_address_is_valid(&sel_base)) {
                char base_ip[NICE_ADDRESS_STRING_LEN] = {};
                nice_address_to_string(&sel_base, base_ip);
                const std::string live_fp = ComputeLocalIpFingerprint();
                selected_local_alive =
                    base_ip[0] != '\0' && IpInFingerprint(base_ip, live_fp);
              }
            }
            const int64_t latest_rx_ms = std::max(
                last_p2p_rx_ms_,
                last_p2p_control_rx_ms_.load(std::memory_order_acquire));
            if (selected_local_alive && triggered_at_ms > 0 &&
                latest_rx_ms >= triggered_at_ms) {
              LOG_INFO(
                  "ICE {} refresh completed while direct P2P is receiving "
                  "fresh traffic on live NIC; keeping active direct path",
                  reason);
              return;
            }
            if (force_mbb_relay_bridge && controlling_ &&
                (has_udp_relay_.load() || has_tcp_tls_relay_.load())) {
              rebind_mbb_pending_ = true;
              rebind_mbb_start_ms_ = now_ms;
              recovery_protection_until_ms_.store(now_ms + 8000,
                                                  std::memory_order_release);
              const uint8_t mode = has_udp_relay_.load() ? 1 : 2;
              nice_agent_set_relay_fallback(agent_, stream_id_, 1, mode);
              LOG_INFO(
                  "ICE {} engaging Make-Before-Break relay bridge (mode={}) "
                  "before re-punch (selected_local_alive={})",
                  reason, mode, selected_local_alive);
              return;
            }
          }
          if (reason == "periodic-upgrade" &&
              ((punch_runtime_ && !punch_runtime_->stopped()) ||
               punch_source_ != nullptr)) {
            LOG_INFO(
                "ICE periodic-upgrade STUN refresh completed while an active "
                "punch round is already running (e.g. peer-inband-recovery); "
                "keeping active punch round intact");
            return;
          }
          LaunchRepunchWithCurrentSnapshots(reason);
        });
      });
}

void IceAgent::TryStartPortMapping(const std::string& local_ip,
                                   uint16_t local_port) {
  if (direct_policy_.enabled() || ice_config_.proxy ||
      MiniRtcIsRelayOnly(turn_mode_) || !local_port || destroyed_)
    return;
  if (port_mapping_started_.exchange(true)) return;
  port_mapping_client_ = std::make_unique<PortMappingClient>();
  {
    std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
    port_mapping_local_ip_ = local_ip;
  }
  port_mapping_client_->MapUdpPortAsync(
      local_ip, local_port, 3600,
      [this, local_ip, local_port](std::optional<PortMappingLease> lease) {
        if (!lease || !lease->valid() || destroyed_) return;
        const std::string proto = PortMappingProtocolName(lease->protocol);
        const std::string endpoint =
            lease->external_ip + ":" + std::to_string(lease->external_port);
        LOG_INFO(
            "ICE port mapping acquired: protocol={} external={} public={} "
            "lifetime={}s",
            proto, endpoint, lease->external_is_public, lease->lifetime_sec);
        if (!lease->external_is_public) {
          double_nat_detected_.store(true, std::memory_order_release);
        }
        {
          std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
          port_mapping_lease_ = *lease;
          cached_p2p_diag_.port_mapping_protocol = proto;
          cached_p2p_diag_.port_mapping_endpoint = endpoint;
        }
        // Inject mapped external endpoint directly
        // into libnice local candidates & v2 punch snapshots as a Cone endpoint.
        InjectPortMappedEndpoint(local_ip, local_port, *lease);
        // Start cancellable background auto-renew loop (50%-80% of lease
        // lifetime) so long remote-desktop sessions keep their router mapping
        // alive indefinitely across PCP / NAT-PMP / UPnP IGD.
        if (!destroyed_ && port_mapping_client_) {
          port_mapping_client_->StartAutoRenew(
              local_ip, local_port, *lease, /*renew_interval_ms=*/0,
              [this, local_ip, local_port](const PortMappingLease& renewed,
                                           uint32_t renew_count) {
                if (destroyed_) return;
                const std::string ep = renewed.external_ip + ":" +
                                       std::to_string(renewed.external_port);
                LOG_DEBUG(
                    "ICE port mapping renewed: protocol={} external={} count={}",
                    PortMappingProtocolName(renewed.protocol), ep, renew_count);
                bool endpoint_changed = false;
                {
                  std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
                  endpoint_changed =
                      !port_mapping_lease_ ||
                      port_mapping_lease_->external_ip != renewed.external_ip ||
                      port_mapping_lease_->external_port !=
                          renewed.external_port;
                  port_mapping_lease_ = renewed;
                  cached_p2p_diag_.port_mapping_protocol =
                      PortMappingProtocolName(renewed.protocol);
                  cached_p2p_diag_.port_mapping_endpoint = ep;
                  cached_p2p_diag_.port_mapping_renew_count = renew_count;
                }
                if (endpoint_changed) {
                  InjectPortMappedEndpoint(local_ip, local_port, renewed);
                }
              });
        }
      });
}

void IceAgent::InjectPortMappedEndpoint(const std::string& local_ip,
                                        uint16_t local_port,
                                        const PortMappingLease& lease) {
  if (destroyed_ || send_disabled_ || !lease.valid()) return;
  // Strictly refuse injecting non-public (RFC1918 / CGNAT / RFC 2544) UPnP
  // external IPs as public SRFLX candidates.
  if (!lease.external_is_public || !IsPublicPortMappingIp(lease.external_ip)) {
    double_nat_detected_.store(true, std::memory_order_release);
    LOG_INFO(
        "ICE port mapping skipped non-public external endpoint {}:{} "
        "(double-NAT/CGNAT)",
        lease.external_ip, lease.external_port);
    return;
  }
  DispatchIceCallback([this, local_ip, local_port, lease]() {
    if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
    // Cross-check UPnP external IP against live STUN public IP(s) so
    // fake-success / stale UPnP routers returning bogus public IPs are
    // rejected and NEVER overwrite or stall real STUN snapshots.
    std::vector<std::string> stun_public_ips;
    {
      std::lock_guard<std::mutex> lock(nat_mutex_);
      for (const auto& [k, snap] : punch_snapshots_) {
        if (k.rfind("portmap/", 0) == 0 || snap.addr_family != 4) continue;
        for (const auto& s : snap.samples) {
          if (IsPublicPortMappingIp(s.mapped_ip) &&
              std::find(stun_public_ips.begin(), stun_public_ips.end(),
                        s.mapped_ip) == stun_public_ips.end()) {
            stun_public_ips.push_back(s.mapped_ip);
          }
        }
      }
      for (const auto& [_, ext] : last_known_ext_by_ip_) {
        if (IsPublicPortMappingIp(ext.first) &&
            std::find(stun_public_ips.begin(), stun_public_ips.end(),
                      ext.first) == stun_public_ips.end()) {
          stun_public_ips.push_back(ext.first);
        }
      }
    }
    if (stun_public_ips.empty() && !udp_stun_endpoints_.empty() &&
        !aux_probe_done_.load(std::memory_order_acquire)) {
      // Defer injection briefly until live STUN returns so we can cross-check
      // the UPnP external IP before publishing any candidate.
      pending_port_mapping_ = std::make_tuple(local_ip, local_port, lease);
      LOG_DEBUG(
          "ICE port mapping deferred until live STUN confirms public IP: "
          "claimed={}:{}",
          lease.external_ip, lease.external_port);
      return;
    }
    if (stun_public_ips.empty()) {
      std::lock_guard<std::mutex> lock(tcp_punch_mutex_);
      if (IsPublicPortMappingIp(local_tcp_stun_.mapped_ip)) {
        stun_public_ips.push_back(local_tcp_stun_.mapped_ip);
      }
    }
    if (!IsPortMappingLeaseSafeForInjection(lease, stun_public_ips)) {
      LOG_WARN(
          "ICE port mapping external IP {} mismatches live STUN public IP(s); "
          "rejecting unverified UPnP mapping",
          lease.external_ip);
      return;
    }

    const int64_t now_ms = g_get_monotonic_time() / 1000;
    endpoint_tracker_.Update(
        {{lease.external_ip, lease.external_port,
          std::string("portmap:") + local_ip}},
        now_ms);
    bool injected = false;
    if (nice_agent_punch_get_v2_abi() >= 4) {
      NiceAddress baddr{}, maddr{};
      nice_address_init(&baddr);
      nice_address_init(&maddr);
      if (nice_address_set_from_string(&baddr, local_ip.c_str()) &&
          nice_address_set_from_string(&maddr, lease.external_ip.c_str())) {
        nice_address_set_port(&baddr, local_port);
        nice_address_set_port(&maddr, lease.external_port);
        injected = nice_agent_add_portmapped_candidate(
                       agent_, stream_id_, 1, &baddr, &maddr) != FALSE;
      }
    }
    if (injected) {
      std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
      cached_p2p_diag_.port_mapping_injected = true;
    }
    // Inject validated UPnP as an ADDITIONAL parallel lower-priority candidate
    // (never overwriting real STUN snapshots and never usurping #1 priority
    // from verified STUN, so fake-success UPnP without DNAT cannot stall P2P).
    if (punch_config_.enabled() && PunchPlatformSupported()) {
      std::string host_foundation;
      GSList* cands = nice_agent_get_local_candidates(agent_, stream_id_, 1);
      for (auto* i = cands; i; i = i->next) {
        const auto* c = static_cast<NiceCandidate*>(i->data);
        if (c->type == NICE_CANDIDATE_TYPE_HOST &&
            c->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
          char ip_buf[NICE_ADDRESS_STRING_LEN] = {};
          nice_address_to_string(&c->addr, ip_buf);
          if (local_ip == ip_buf &&
              nice_address_get_port(&c->addr) == local_port) {
            host_foundation = c->foundation;
            break;
          }
        }
      }
      g_slist_free_full(cands,
                        reinterpret_cast<GDestroyNotify>(nice_candidate_free));
      if (!host_foundation.empty()) {
        const int64_t ts = g_get_monotonic_time() / 1000;
        const std::string key =
            "portmap/" + local_ip + ":" + std::to_string(local_port);
        {
          std::lock_guard<std::mutex> lock(nat_mutex_);
          auto& snap = punch_snapshots_[key];
          if (!snap.socket) snap.socket = ++punch_snapshot_id_;
          snap.generation = punch_epoch_;
          snap.local_ip = local_ip;
          snap.local_port = local_port;
          snap.foundation = host_foundation;
          snap.component = 1;
          snap.addr_family = 4;
          snap.nic_kind = ClassifyLocalIpNicKind(local_ip);
          // Rank strictly behind verified live STUN snapshots in PunchRuntime;
          // standard ICE checks test the injected candidate in parallel.
          snap.nic_cost = NicKindCost(snap.nic_kind) + 80;
          snap.nat_filter = NatFilterType::Unknown;
          snap.samples.clear();
          snap.samples.push_back({snap.socket, snap.generation, "192.0.2.251",
                                  lease.external_ip, 3478, lease.external_port,
                                  ts, 1});
          snap.samples.push_back({snap.socket, snap.generation, "192.0.2.252",
                                  lease.external_ip, 3478, lease.external_port,
                                  ts, 2});
        }
        punch_mapping_updated_ = true;
        MaybeStartPunch();
      }
    }
    LOG_INFO(
        "ICE port mapping candidate injection: injected={} public={} "
        "local={}:{} external={}:{}",
        injected, lease.external_is_public, local_ip, local_port,
        lease.external_ip, lease.external_port);
  });
}

void IceAgent::MaybeFlushPendingPortMapping() {
  if (!gcontext_ || !g_main_context_is_owner(gcontext_)) return;
  if (!pending_port_mapping_) return;
  auto pending = std::move(*pending_port_mapping_);
  pending_port_mapping_.reset();
  InjectPortMappedEndpoint(std::get<0>(pending), std::get<1>(pending),
                           std::get<2>(pending));
}

void IceAgent::StartRoamWatch() {
  if (direct_policy_.enabled() || ice_config_.proxy ||
      MiniRtcIsRelayOnly(turn_mode_) || roam_watch_source_ || !gcontext_)
    return;
  local_ip_fingerprint_ = ComputeLocalIpFingerprint();
  last_roam_mono_ms_ = g_get_monotonic_time() / 1000;
  last_roam_wall_ms_ =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  roam_watch_source_ = g_timeout_source_new(kRoamWatchIntervalMs);
  g_source_set_callback(roam_watch_source_, RoamWatchTickStatic, this, nullptr);
  g_source_attach(roam_watch_source_, gcontext_);

  auto monitor = std::make_unique<NetworkChangeMonitor>(1200);
  if (monitor->Start([this]() {
        this->OnExternalNetworkChanged(/*has_active_network=*/true,
                                       /*from_transport=*/false);
      })) {
    std::lock_guard<std::mutex> lock(net_change_cb_mutex_);
    network_change_monitor_ = std::move(monitor);
  }
}

void IceAgent::StopRoamWatch() {
  if (roam_watch_source_) {
    g_source_destroy(roam_watch_source_);
    g_source_unref(roam_watch_source_);
    roam_watch_source_ = nullptr;
  }
  std::unique_ptr<NetworkChangeMonitor> monitor;
  {
    std::lock_guard<std::mutex> lock(net_change_cb_mutex_);
    monitor = std::move(network_change_monitor_);
  }
  if (monitor) {
    monitor->Stop();
  }
}

gboolean IceAgent::RoamWatchTickStatic(gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  if (!self || self->destroyed_ || self->send_disabled_) return G_SOURCE_REMOVE;
  const int64_t now_ms = g_get_monotonic_time() / 1000;
  const int64_t now_wall_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();

  // 0. OS sleep/wake or process suspend/resume detection (D5).
  if (self->last_roam_mono_ms_ > 0) {
    const int64_t delta_mono = now_ms - self->last_roam_mono_ms_;
    const int64_t delta_wall = now_wall_ms - self->last_roam_wall_ms_;
    if (DetectSystemSleepWake(delta_mono, delta_wall)) {
      self->last_roam_mono_ms_ = now_ms;
      self->last_roam_wall_ms_ = now_wall_ms;
      self->OnSystemWakeDetected(now_ms, delta_mono, delta_wall);
      return G_SOURCE_CONTINUE;
    }
  }
  self->last_roam_mono_ms_ = now_ms;
  self->last_roam_wall_ms_ = now_wall_ms;

  // 1. Network roam detection (WiFi <-> 4G/5G / cable plug-unplug / VPN).
  if (self->gather_start_ms_.load(std::memory_order_acquire) > 0) {
    const std::string fp = ComputeLocalIpFingerprint();
    if (!fp.empty() && !self->local_ip_fingerprint_.empty() &&
        fp != self->local_ip_fingerprint_) {
      bool selected_local_lost = false;
      NiceCandidate *sel_local = nullptr, *sel_remote = nullptr;
      if (self->agent_ && self->stream_id_ &&
          nice_agent_get_selected_pair(self->agent_, self->stream_id_, 1,
                                       &sel_local, &sel_remote) &&
          sel_local) {
        const auto& base = nice_address_is_valid(&sel_local->base_addr)
                               ? sel_local->base_addr
                               : sel_local->addr;
        if (nice_address_is_valid(&base)) {
          char base_ip[NICE_ADDRESS_STRING_LEN] = {};
          nice_address_to_string(&base, base_ip);
          selected_local_lost = !IpInFingerprint(base_ip, fp);
        }
      }
      const int64_t debounce_ms =
          selected_local_lost ? 500 : kRoamDebounceMs;
      if (now_ms - self->last_roam_rebind_ms_ >= debounce_ms) {
        self->OnNetworkInterfaceChanged(fp, now_ms);
      }
    } else if (self->local_ip_fingerprint_.empty() && !fp.empty()) {
      self->local_ip_fingerprint_ = fp;
    }
  }

  // 1b. Drain any queued overlapping STUN refresh (e.g. roam #2 queued while
  // roam #1 or a B2 stall check was in flight and exited early).
  if (self->repunch_pending_ &&
      !self->rebind_probe_in_flight_.load(std::memory_order_acquire)) {
    const std::string next_reason = std::move(self->repunch_pending_reason_);
    const bool next_mbb = self->repunch_pending_force_mbb_;
    const int64_t next_ts = self->repunch_pending_triggered_ms_;
    const uint64_t next_epoch = self->repunch_pending_probe_epoch_;
    self->repunch_pending_ = false;
    self->repunch_pending_reason_.clear();
    self->repunch_pending_force_mbb_ = false;
    self->repunch_pending_triggered_ms_ = 0;
    self->repunch_pending_probe_epoch_ = 0;
    self->TriggerFreshStunAndRepunch(next_reason, next_mbb, next_ts,
                                     next_epoch);
  }

  // 2. Make-Before-Break relay bridge timeout guard (800ms): if local TURN-UDP
  // was also wiped by conntrack -F / WiFi->5G roam, do not stall — clear
  // fallback and immediately launch standalone signaling re-punch!
  if (self->rebind_mbb_pending_ &&
      now_ms - self->rebind_mbb_start_ms_ >= 800) {
    self->rebind_mbb_pending_ = false;
    if (!self->IsForceRelayLocked()) {
      self->relay_fallback_mode_.store(0, std::memory_order_release);
      nice_agent_set_relay_fallback(self->agent_, self->stream_id_, 1, 0);
      self->recovery_protection_until_ms_.store(now_ms + 15000,
                                                std::memory_order_release);
      self->LaunchRepunchWithCurrentSnapshots("mbb-timeout",
                                              /*force_standalone=*/true);
    }
  }

  // 3. Drive NAT mapping lifetime probing & adaptive keepalive (B1).
  self->TickNatLifetimeAndKeepalive(now_ms);
  // 4. Detect mid-session CGNAT port rebinding on stalled direct P2P (B2).
  self->CheckMidSessionRebind(now_ms);
  // 5. Drive Path MTU Discovery & blackhole protection on direct UDP (B7).
  self->TickPathMtuProber(now_ms);
  // 6. Drive parallel TCP-SO trigger when one side is UDP-blocked (C1).
  self->MaybeTickUdpBlockedTcpFallback(now_ms);
  return G_SOURCE_CONTINUE;
}

void IceAgent::OnSystemWakeDetected(int64_t now_mono_ms, int64_t delta_mono_ms,
                                    int64_t delta_wall_ms) {
  if (gather_start_ms_.load(std::memory_order_acquire) <= 0 || destroyed_ ||
      send_disabled_)
    return;
  if (now_mono_ms - last_wake_recovery_ms_ < 3000) return;
  last_wake_recovery_ms_ = now_mono_ms;
  const uint32_t count =
      roam_rebind_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
  {
    std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
    cached_p2p_diag_.roam_rebind_count = count;
  }
  LOG_INFO(
      "ICE OS sleep/wake or suspend detected (delta_mono={}ms, "
      "delta_wall={}ms, skew={}ms, count={}): refreshing STUN and re-punching",
      delta_mono_ms, delta_wall_ms, std::llabs(delta_wall_ms - delta_mono_ms),
      count);

  const std::string fp = ComputeLocalIpFingerprint();
  if (!fp.empty()) local_ip_fingerprint_ = fp;
  {
    std::lock_guard<std::mutex> lock(nat_mutex_);
    punch_snapshots_.clear();
    nat_samples_.clear();
    fresh_mapped_ports_by_ip_.clear();
    last_known_ext_by_ip_.clear();
    aux_extra_ips_by_ip_.clear();
  }
  verified_direct_pair_rtts_.clear();
  endpoint_tracker_.Clear();
  hairpin_state_.store(-1, std::memory_order_release);
  path_mtu_prober_.Reset();
  SetComponentSocketsDontFragment(false);
  nat_lifetime_prober_.Reset();
#if defined(NICE_PUNCH_V2_ABI) && NICE_PUNCH_V2_ABI >= 5
  if (nice_agent_punch_get_v2_abi() >= 5 && agent_ && stream_id_) {
    nice_agent_refresh_local_interfaces(agent_, stream_id_, 1);
    ConfigureSocketBuffers();
  }
#endif
  if (IsForceRelayLocked()) {
    LOG_INFO("ICE OS wake detected under ForceRelay; keeping relay locked");
    return;
  }
  NotifyRouteMonitorNetworkChanged();
  ResetDirectRecheckIfSupported(agent_, stream_id_);
  relay_fallback_mode_.store(0, std::memory_order_release);
  if (agent_ && stream_id_) {
    nice_agent_set_relay_fallback(agent_, stream_id_, 1, 0);
  }
  const uint64_t probe_epoch =
      upgrade_probe_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
  upgrade_protection_until_ms_.store(now_mono_ms + kUpgradeProbeProtectionMs,
                                     std::memory_order_release);
  recovery_protection_until_ms_.store(now_mono_ms + 8000,
                                      std::memory_order_release);
  if (punch_remote_supported_.load(std::memory_order_acquire)) {
    // Only engage MBB relay bridge if we were previously on direct P2P;
    // when already on Relay, keep the live Relay flow uninterrupted until
    // a new direct pair succeeds.
    const bool force_mbb = on_direct_p2p_;
    if (!udp_stun_endpoints_.empty() &&
        !aux_probe_cancelled_.load(std::memory_order_acquire) &&
        !direct_policy_.enabled() && !ice_config_.proxy) {
      TriggerFreshStunAndRepunch("os-wake", force_mbb, now_mono_ms,
                                 probe_epoch);
    } else {
      LaunchRepunchWithCurrentSnapshots("os-wake");
    }
  } else if (agent_ && stream_id_) {
    const guint rechecked =
        nice_agent_recheck_direct(agent_, stream_id_, 1, FALSE);
    LOG_INFO("ICE OS wake fallback to nice_agent_recheck_direct rechecked={}",
             rechecked);
  }
}

void IceAgent::OnExternalNetworkChanged(bool has_active_network,
                                        bool from_transport) {
  if (destroyed_ || send_disabled_ || !nice_inited_) return;
  if (!has_active_network) {
    DispatchIceCallback([this] {
      if (destroyed_ || send_disabled_) return;
      LOG_INFO("ICE external network marked offline; waiting for active link");
      if (port_mapping_client_) {
        port_mapping_client_->NoteNetworkDown();
      }
    });
    return;
  }
  DispatchIceCallback([this, from_transport] {
    if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
    const int64_t now_ms = g_get_monotonic_time() / 1000;
    if (last_external_net_change_ms_ > 0 &&
        now_ms - last_external_net_change_ms_ < 1000) {
      return;
    }
    last_external_net_change_ms_ = now_ms;
    if (!from_transport) {
      NotifyRouteMonitorNetworkChanged();
    }
    const std::string fp = ComputeLocalIpFingerprint();
    HandleNetworkChangeOnIceContext(
        fp, now_ms,
        from_transport ? "external-network-change" : "os-network-change");
  });
}

void IceAgent::OnNetworkInterfaceChanged(const std::string& new_fingerprint,
                                         int64_t now_ms) {
  NotifyRouteMonitorNetworkChanged();
  HandleNetworkChangeOnIceContext(new_fingerprint, now_ms, "roam");
}

void IceAgent::HandleNetworkChangeOnIceContext(
    const std::string& new_fingerprint, int64_t now_ms,
    const std::string& reason) {
  if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
  if (!new_fingerprint.empty()) {
    local_ip_fingerprint_ = new_fingerprint;
  }
  last_roam_rebind_ms_ = now_ms;
  const uint32_t count =
      roam_rebind_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
  {
    std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
    cached_p2p_diag_.roam_rebind_count = count;
  }

  // Evict stale punch_snapshots_ & NAT observations belonging to disappeared
  // NICs so re-punch NEVER reuses dead interface snapshots.
  if (!new_fingerprint.empty()) {
    std::lock_guard<std::mutex> lock(nat_mutex_);
    for (auto it = punch_snapshots_.begin(); it != punch_snapshots_.end();) {
      if (!IpInFingerprint(it->second.local_ip, new_fingerprint)) {
        it = punch_snapshots_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = nat_samples_.begin(); it != nat_samples_.end();) {
      const size_t slash = it->first.rfind('/');
      const size_t colon = it->first.rfind(':');
      std::string base_ip;
      if (slash != std::string::npos && colon != std::string::npos &&
          colon > slash + 1) {
        base_ip = it->first.substr(slash + 1, colon - slash - 1);
      }
      if (!base_ip.empty() && !IpInFingerprint(base_ip, new_fingerprint)) {
        it = nat_samples_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = fresh_mapped_ports_by_ip_.begin();
         it != fresh_mapped_ports_by_ip_.end();) {
      if (!IpInFingerprint(it->first, new_fingerprint)) {
        it = fresh_mapped_ports_by_ip_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = last_known_ext_by_ip_.begin();
         it != last_known_ext_by_ip_.end();) {
      if (!IpInFingerprint(it->first, new_fingerprint)) {
        it = last_known_ext_by_ip_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = aux_extra_ips_by_ip_.begin();
         it != aux_extra_ips_by_ip_.end();) {
      if (!IpInFingerprint(it->first, new_fingerprint)) {
        it = aux_extra_ips_by_ip_.erase(it);
      } else {
        ++it;
      }
    }
  }

#if defined(NICE_PUNCH_V2_ABI) && NICE_PUNCH_V2_ABI >= 5
  if (nice_agent_punch_get_v2_abi() >= 5 && agent_ && stream_id_) {
    const guint added =
        nice_agent_refresh_local_interfaces(agent_, stream_id_, 1);
    if (added > 0) {
      const uint32_t total_hotplug =
          hotplug_interfaces_added_.fetch_add(added,
                                              std::memory_order_acq_rel) +
          added;
      {
        std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
        cached_p2p_diag_.hotplug_interfaces_added = total_hotplug;
      }
      ConfigureSocketBuffers();
      LOG_INFO(
          "ICE hotplug refresh ({}) added {} new local interface(s) "
          "(Make-Before-Break, total={})",
          reason, added, total_hotplug);
    }
  }
#endif

  bool selected_is_direct = false;
  bool selected_local_lost = false;
  NiceCandidate *sel_local = nullptr, *sel_remote = nullptr;
  if (nice_agent_get_selected_pair(agent_, stream_id_, 1, &sel_local,
                                   &sel_remote) &&
      sel_local && sel_remote &&
      sel_local->type != NICE_CANDIDATE_TYPE_RELAYED &&
      sel_remote->type != NICE_CANDIDATE_TYPE_RELAYED) {
    selected_is_direct = true;
    const auto& sel_base = nice_address_is_valid(&sel_local->base_addr)
                               ? sel_local->base_addr
                               : sel_local->addr;
    char sel_base_ip[NICE_ADDRESS_STRING_LEN] = {};
    if (nice_address_is_valid(&sel_base)) {
      nice_address_to_string(&sel_base, sel_base_ip);
    }
    if (!new_fingerprint.empty() && sel_base_ip[0] &&
        !IpInFingerprint(sel_base_ip, new_fingerprint)) {
      selected_local_lost = true;
      // Clear stale pre-vanish RX timestamp so fresh-traffic guards never
      // mistake a packet received on the dead NIC for post-roam traffic.
      last_p2p_rx_ms_ = 0;
      last_p2p_control_rx_ms_.store(0, std::memory_order_release);
      if (nice_agent_punch_get_v2_abi() >= 4 &&
          sel_remote->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
        const int remote_fam = nice_address_ip_version(&sel_remote->addr);
        GSList* locals =
            nice_agent_get_local_candidates(agent_, stream_id_, 1);
        NiceAddress best_live{};
        bool found_live = false;
        bool found_hotplug = false;
        for (GSList* li = locals; li; li = li->next) {
          const auto* lc = static_cast<NiceCandidate*>(li->data);
          if (lc->type != NICE_CANDIDATE_TYPE_HOST ||
              lc->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
              nice_address_ip_version(&lc->addr) != remote_fam)
            continue;
          char lip[NICE_ADDRESS_STRING_LEN] = {};
          nice_address_to_string(&lc->addr, lip);
          if (!IpInFingerprint(lip, new_fingerprint)) continue;
          const bool is_hotplug =
              strncmp(lc->foundation, "hotplug-", 8) == 0;
          if (!found_live || (is_hotplug && !found_hotplug)) {
            best_live = lc->addr;
            found_live = true;
            found_hotplug = is_hotplug;
          }
        }
        g_slist_free_full(
            locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
        if (found_live) {
          char live_ip[NICE_ADDRESS_STRING_LEN] = {};
          nice_address_to_string(&best_live, live_ip);
          const gboolean switched = nice_agent_select_better_direct_pair(
              agent_, stream_id_, 1, &best_live, &sel_remote->addr);
          LOG_INFO(
              "ICE Make-Before-Break failover from vanished NIC {} to live "
              "NIC {}:{} triggered={}",
              sel_base_ip, live_ip, nice_address_get_port(&best_live),
              switched ? "true" : "false");
        }
      }
    }
  }

  if (IsForceRelayLocked()) {
    LOG_INFO(
        "ICE {} (#{}) under ForceRelay: refreshed local interfaces only, "
        "keeping relay locked",
        reason, count);
    return;
  }

  // Healthy direct P2P on a surviving local IP: refresh local candidates only,
  // never disrupt the active direct path or trigger a pointless re-punch.
  if (selected_is_direct && !selected_local_lost &&
      IsDirectP2pHealthyOnIceContext(now_ms, kDirectP2pHealthySilenceMs)) {
    LOG_INFO(
        "ICE {} (#{}) while direct P2P is healthy on surviving local IP: "
        "refreshed candidates without disrupting direct path",
        reason, count);
    return;
  }

  LOG_INFO(
      "ICE network change ({} #{}): refreshing STUN and launching silent "
      "Make-Before-Break recovery (selected_direct={} local_lost={} "
      "prev_fallback_mode={})",
      reason, count, selected_is_direct, selected_local_lost,
      relay_fallback_mode_.load(std::memory_order_acquire));

  if (port_mapping_client_) {
    port_mapping_client_->NoteNetworkDown();
  }
  port_mapping_started_.store(false, std::memory_order_release);
  pending_port_mapping_.reset();
  hairpin_state_.store(-1, std::memory_order_release);
  ipv6_stun_verified_.store(false, std::memory_order_release);
  verified_direct_pair_rtts_.clear();
  endpoint_tracker_.Clear();
  path_mtu_prober_.Reset();
  SetComponentSocketsDontFragment(false);
  confirmed_payload_mtu_.store(path_mtu_prober_.recommended_payload_mtu(false),
                               std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
    cached_p2p_diag_.path_mtu = path_mtu_prober_.confirmed_mtu();
  }
  nat_lifetime_prober_.Reset();

  if (aux_probe_done_.load(std::memory_order_acquire)) {
    JoinAuxProbeThread();
    aux_probe_started_.store(false, std::memory_order_release);
  }
  ResetDirectRecheckIfSupported(agent_, stream_id_);
  if (nice_agent_punch_get_v2_abi() >= 4 && agent_ && stream_id_) {
    nice_agent_punch_extend_deadline(agent_, stream_id_, 1,
                                     (now_ms + 180000) * 1000);
  }

  // Clear any auto-degraded relay fallback mode (without tearing down the
  // currently active Relay pair) so direct candidates can promote seamlessly
  // once verified (Make-Before-Break).
  relay_fallback_mode_.store(0, std::memory_order_release);
  nice_agent_set_relay_fallback(agent_, stream_id_, 1, 0);
  const uint64_t probe_epoch =
      upgrade_probe_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
  upgrade_protection_until_ms_.store(now_ms + kUpgradeProbeProtectionMs,
                                     std::memory_order_release);
  recovery_protection_until_ms_.store(now_ms + 8000, std::memory_order_release);

  if (punch_remote_supported_.load(std::memory_order_acquire)) {
    if (!udp_stun_endpoints_.empty() &&
        !aux_probe_cancelled_.load(std::memory_order_acquire) &&
        !direct_policy_.enabled() && !ice_config_.proxy) {
      TriggerFreshStunAndRepunch(reason,
                                 /*force_mbb_relay_bridge=*/selected_local_lost,
                                 now_ms, probe_epoch);
    } else {
      LaunchRepunchWithCurrentSnapshots(reason);
    }
  } else {
    const guint rechecked =
        nice_agent_recheck_direct(agent_, stream_id_, 1, FALSE);
    LOG_INFO(
        "ICE {} fallback to nice_agent_recheck_direct (rechecked={})",
        reason, rechecked);
  }
}

void IceAgent::TickNatLifetimeAndKeepalive(int64_t now_ms) {
  if (!dtls_peer_verified_ || !pmtu_auth_negotiated_ || !pmtu_keys_ready_ ||
      !agent_ || !stream_id_ || send_disabled_ || destroyed_ || !on_direct_p2p_)
    return;
  NiceCandidate *local = nullptr, *remote = nullptr;
  if (!nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) ||
      !local || !remote || local->type == NICE_CANDIDATE_TYPE_RELAYED ||
      remote->type == NICE_CANDIDATE_TYPE_RELAYED ||
      local->transport != NICE_CANDIDATE_TRANSPORT_UDP)
    return;

  auto send_keepalive_probe = [&]() {
    const uint16_t seq = next_keepalive_seq_++;
    std::vector<uint8_t> pkt(8, 0);
    std::memcpy(pkt.data(), kPmtuMagic, 4);
    pkt[4] = kPmtuTypeKeepaliveProbe;
    pkt[5] = kPmtuFlagAuth;
    pkt[6] = static_cast<uint8_t>((seq >> 8) & 0xffu);
    pkt[7] = static_cast<uint8_t>(seq & 0xffu);
    if (!AppendPmtuAuthTag(pkt, pmtu_tx_key_)) return;
    std::lock_guard<std::mutex> send_lock(send_mutex_);
    if (!send_disabled_ && agent_) {
      nice_agent_send(agent_, stream_id_, 1, static_cast<guint>(pkt.size()),
                      reinterpret_cast<const gchar*>(pkt.data()));
      last_keepalive_sent_ms_ = now_ms;
    }
  };

  if (nat_lifetime_prober_.in_flight() &&
      nat_lifetime_prober_.IsProbeTimedOut(now_ms, 2500)) {
    nat_lifetime_prober_.OnProbeTimeout(now_ms);
    LOG_INFO(
        "ICE NAT lifetime prober locked: observed_alive={}ms "
        "recommended_keepalive={}ms",
        nat_lifetime_prober_.observed_alive_ms(),
        nat_lifetime_prober_.recommended_keepalive_ms());
  }

  if (nat_lifetime_prober_.ShouldSendProbe(now_ms)) {
    send_keepalive_probe();
    nat_lifetime_prober_.OnProbeSent(now_ms);
    return;
  }

  // Adaptive steady-state keepalive on direct UDP paths (protects 4G/5G CGNAT
  // conntrack entries as short as 12-15s when media/app traffic is idle).
  const int64_t keepalive_ms =
      static_cast<int64_t>(nat_lifetime_prober_.recommended_keepalive_ms());
  const int64_t last_tx =
      std::max(last_app_tx_ms_.load(std::memory_order_relaxed),
               last_keepalive_sent_ms_);
  if (last_tx > 0 && now_ms - last_tx >= keepalive_ms) {
    send_keepalive_probe();
  }
}

void IceAgent::CheckMidSessionRebind(int64_t now_ms) {
  if (!dtls_peer_verified_ || !agent_ || !stream_id_ || send_disabled_ ||
      destroyed_ || !on_direct_p2p_ || rebind_mbb_pending_ ||
      punch_runtime_ || punch_source_ || repunch_override_direct_ ||
      IsForceRelayLocked() ||
      relay_fallback_mode_.load(std::memory_order_acquire) != 0)
    return;
  if (now_ms < recovery_protection_until_ms_.load(std::memory_order_acquire))
    return;
  if (udp_stun_endpoints_.empty() ||
      !punch_remote_supported_.load(std::memory_order_acquire))
    return;
  const int64_t latest_rx_ms = std::max(
      last_p2p_rx_ms_, last_p2p_control_rx_ms_.load(std::memory_order_acquire));
  if (latest_rx_ms <= 0 || now_ms - latest_rx_ms < kB2RxStallCheckMs)
    return;
  const int64_t rx_silence_ms = now_ms - latest_rx_ms;
  const int64_t last_tx = last_app_tx_ms_.load(std::memory_order_relaxed);
  if (last_tx <= latest_rx_ms || now_ms - last_tx > 3000) return;
  if (now_ms - last_rebind_check_ms_ < 3000 ||
      now_ms - last_rebind_recovery_ms_ < 15000)
    return;

  NiceCandidate *local = nullptr, *remote = nullptr;
  if (!nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) ||
      !local || !remote || local->type == NICE_CANDIDATE_TYPE_RELAYED ||
      remote->type == NICE_CANDIDATE_TYPE_RELAYED ||
      local->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
      nice_address_ip_version(&local->addr) != 4)
    return;

  const auto& base = nice_address_is_valid(&local->base_addr) ? local->base_addr
                                                              : local->addr;
  char local_ip_buf[NICE_ADDRESS_STRING_LEN] = {};
  nice_address_to_string(&base, local_ip_buf);
  const uint16_t old_local_port = nice_address_get_port(&base);
  if (local_ip_buf[0] == '\0') return;

  std::string old_ext_ip;
  uint16_t old_ext_port = 0;
  if (local->type == NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE) {
    char ext_buf[NICE_ADDRESS_STRING_LEN] = {};
    nice_address_to_string(&local->addr, ext_buf);
    old_ext_ip = ext_buf;
    old_ext_port = nice_address_get_port(&local->addr);
  }
  {
    std::lock_guard<std::mutex> lock(nat_mutex_);
    const auto it = last_known_ext_by_ip_.find(local_ip_buf);
    if (it != last_known_ext_by_ip_.end() && !it->second.first.empty() &&
        it->second.second != 0) {
      old_ext_ip = it->second.first;
      old_ext_port = it->second.second;
    }
  }
  if (old_ext_ip.empty() || old_ext_port == 0) return;

  if (rebind_probe_in_flight_.exchange(true, std::memory_order_acq_rel)) return;
  last_rebind_check_ms_ = now_ms;
  const std::string active_local_ip(local_ip_buf);
  const int64_t stall_detected_ms = now_ms;
  auto udp_servers = udp_stun_endpoints_;
  {
    std::lock_guard<std::mutex> lock(nat_profile_mutex_);
    if (cached_nat_profile_) {
      udp_servers = PrioritizeStunByProfile(udp_servers, cached_nat_profile_);
    }
  }

  JoinRebindProbeThread();
  std::lock_guard<std::mutex> tlock(rebind_thread_mutex_);
  if (destroyed_ || aux_probe_cancelled_.load(std::memory_order_acquire)) {
    rebind_probe_in_flight_.store(false, std::memory_order_release);
    return;
  }
  rebind_probe_thread_ = std::thread(
      [this, active_local_ip, old_local_port, old_ext_ip, old_ext_port,
       stall_detected_ms, rx_silence_ms,
       udp_servers = std::move(udp_servers)]() {
        struct InFlightGuard {
          std::atomic<bool>& flag;
          ~InFlightGuard() { flag.store(false, std::memory_order_release); }
        } guard{rebind_probe_in_flight_};

        if (destroyed_ || aux_probe_cancelled_.load(std::memory_order_acquire))
          return;

        auto maybe_drain_pending = [this]() {
          rebind_probe_in_flight_.store(false, std::memory_order_release);
          DispatchIceCallback([this]() {
            if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
            if (repunch_pending_) {
              const std::string next_reason =
                  std::move(repunch_pending_reason_);
              const bool next_mbb = repunch_pending_force_mbb_;
              const int64_t next_ts = repunch_pending_triggered_ms_;
              const uint64_t next_epoch = repunch_pending_probe_epoch_;
              repunch_pending_ = false;
              repunch_pending_reason_.clear();
              repunch_pending_force_mbb_ = false;
              repunch_pending_triggered_ms_ = 0;
              repunch_pending_probe_epoch_ = 0;
              TriggerFreshStunAndRepunch(next_reason, next_mbb, next_ts,
                                         next_epoch);
            }
          });
        };

        // Check whether the selected local NIC disappeared or public IP
        // changed. Never treat an ephemeral probe socket's different mapped
        // port as a NAT rebind: non-port-preserving/Symmetric/CGNAT gateways
        // always assign a new external port to a new local socket.
        const std::string live_fp = ComputeLocalIpFingerprint();
        const bool local_nic_lost =
            !live_fp.empty() && !IpInFingerprint(active_local_ip, live_fp);

        const auto conc = ProbeStunConcurrent(udp_servers, active_local_ip, 800,
                                              2, &aux_probe_cancelled_);
        if (destroyed_ || aux_probe_cancelled_.load(std::memory_order_acquire))
          return;
        if (!conc.udp_reachable || !conc.best_mapped.valid()) {
          if (!ShouldTriggerMidSessionRebind(/*ext_ip_changed=*/false,
                                             local_nic_lost, rx_silence_ms,
                                             kB2RxStallCheckMs,
                                             kB2HardStallThresholdMs)) {
            maybe_drain_pending();
            return;
          }
          // Selected NIC disappeared or hard stall exceeded threshold even
          // though STUN probe got no reply; hand off to ICE context for
          // recovery if traffic is still dead.
          rebind_probe_in_flight_.store(false, std::memory_order_release);
          DispatchIceCallback([this, stall_detected_ms, local_nic_lost,
                               rx_silence_ms]() {
            if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
            if (repunch_pending_) {
              const std::string next_reason =
                  std::move(repunch_pending_reason_);
              const bool next_mbb = repunch_pending_force_mbb_;
              const int64_t next_ts = repunch_pending_triggered_ms_;
              const uint64_t next_epoch = repunch_pending_probe_epoch_;
              repunch_pending_ = false;
              repunch_pending_reason_.clear();
              repunch_pending_force_mbb_ = false;
              repunch_pending_triggered_ms_ = 0;
              repunch_pending_probe_epoch_ = 0;
              TriggerFreshStunAndRepunch(next_reason, next_mbb, next_ts,
                                         next_epoch);
              return;
            }
            const int64_t latest_rx_now = std::max(
                last_p2p_rx_ms_,
                last_p2p_control_rx_ms_.load(std::memory_order_acquire));
            if (!on_direct_p2p_ || latest_rx_now >= stall_detected_ms ||
                punch_runtime_ || punch_source_ || repunch_override_direct_ ||
                rebind_mbb_pending_ || IsForceRelayLocked() ||
                relay_fallback_mode_.load(std::memory_order_acquire) != 0)
              return;
            const int64_t now = g_get_monotonic_time() / 1000;
            last_rebind_recovery_ms_ = now;
            recovery_protection_until_ms_.store(now + 15000,
                                                std::memory_order_release);
            LOG_WARN(
                "ICE mid-session direct stall confirmed without STUN reply "
                "(local_nic_lost={} rx_silence={}ms); triggering recovery",
                local_nic_lost, rx_silence_ms);
            ResetDirectRecheckIfSupported(agent_, stream_id_);
            if (controlling_ &&
                (has_udp_relay_.load() || has_tcp_tls_relay_.load())) {
              rebind_mbb_pending_ = true;
              rebind_mbb_start_ms_ = now;
              const uint8_t mode = has_udp_relay_.load() ? 1 : 2;
              nice_agent_set_relay_fallback(agent_, stream_id_, 1, mode);
            } else {
              LaunchRepunchWithCurrentSnapshots("direct-hard-stall",
                                                /*force_standalone=*/true);
            }
          });
          return;
        }
        const std::string& new_ip = conc.best_mapped.ip;
        const uint16_t new_port = conc.best_mapped.port;
        const bool ext_ip_changed = (new_ip != old_ext_ip);
        const bool rebind_detected = ShouldTriggerMidSessionRebind(
            ext_ip_changed, local_nic_lost, rx_silence_ms, kB2RxStallCheckMs,
            kB2HardStallThresholdMs);
        if (!rebind_detected) {
          LOG_DEBUG(
              "ICE B2 STUN check on {} during RX silence ({}ms): public IP "
              "unchanged and NIC alive (old={}:{}, probe={}:{}); keeping "
              "direct path",
              active_local_ip, rx_silence_ms, old_ext_ip, old_ext_port, new_ip,
              new_port);
          maybe_drain_pending();
          return;
        }

        // Genuine public IP change, NIC loss, or hard stall confirmed!
        const int64_t ts = g_get_monotonic_time() / 1000;
        const uint16_t effective_new_port = new_port;
        {
          std::lock_guard<std::mutex> lock(nat_mutex_);
          last_known_ext_by_ip_[active_local_ip] = {new_ip, effective_new_port};
          fresh_mapped_ports_by_ip_[active_local_ip] = new_port;
          fresh_mapped_port_.store(new_port, std::memory_order_release);
          for (auto& [k, snap] : punch_snapshots_) {
            if (k.rfind("portmap/", 0) == 0) continue;
            if (snap.addr_family == 4 && snap.local_ip == active_local_ip) {
              snap.samples.clear();
              uint32_t seq = 1;
              for (const auto& obs : conc.observations) {
                if (!obs.mapped.valid()) continue;
                snap.samples.push_back(
                    {snap.socket, snap.generation,
                     obs.server_ip.empty() ? obs.server.host : obs.server_ip,
                     obs.mapped.ip, obs.server.port, obs.mapped.port, ts,
                     seq++});
              }
              if (snap.samples.size() == 1) {
                snap.single_sample_fallback = true;
              }
            }
          }
        }

        LOG_WARN(
            "ICE mid-session rebind/stall confirmed on {}: old={}:{} "
            "new={}:{} (ext_ip_changed={} local_nic_lost={} "
            "rx_silence={}ms); triggering Make-Before-Break recovery",
            active_local_ip, old_ext_ip, old_ext_port, new_ip,
            effective_new_port, ext_ip_changed, local_nic_lost, rx_silence_ms);

        rebind_probe_in_flight_.store(false, std::memory_order_release);
        DispatchIceCallback([this, stall_detected_ms, active_local_ip,
                             old_local_port, new_ip, effective_new_port]() {
          if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
          if (repunch_pending_) {
            const std::string next_reason = std::move(repunch_pending_reason_);
            const bool next_mbb = repunch_pending_force_mbb_;
            const int64_t next_ts = repunch_pending_triggered_ms_;
            const uint64_t next_epoch = repunch_pending_probe_epoch_;
            repunch_pending_ = false;
            repunch_pending_reason_.clear();
            repunch_pending_force_mbb_ = false;
            repunch_pending_triggered_ms_ = 0;
            repunch_pending_probe_epoch_ = 0;
            TriggerFreshStunAndRepunch(next_reason, next_mbb, next_ts,
                                       next_epoch);
            return;
          }
          const int64_t latest_rx_now = std::max(
              last_p2p_rx_ms_,
              last_p2p_control_rx_ms_.load(std::memory_order_acquire));
          if (!on_direct_p2p_ || latest_rx_now >= stall_detected_ms ||
              punch_runtime_ || punch_source_ || repunch_override_direct_ ||
              rebind_mbb_pending_ || IsForceRelayLocked())
            return;
          if (relay_fallback_mode_.load(std::memory_order_acquire) != 0) return;
          if (nice_agent_punch_get_v2_abi() >= 4 && old_local_port != 0 &&
              IsPublicPortMappingIp(new_ip)) {
            NiceAddress baddr{}, maddr{};
            nice_address_init(&baddr);
            nice_address_init(&maddr);
            if (nice_address_set_from_string(&baddr, active_local_ip.c_str()) &&
                nice_address_set_from_string(&maddr, new_ip.c_str())) {
              nice_address_set_port(&baddr, old_local_port);
              nice_address_set_port(&maddr, effective_new_port);
              nice_agent_add_portmapped_candidate(agent_, stream_id_, 1, &baddr,
                                                  &maddr);
            }
          }
          const int64_t now = g_get_monotonic_time() / 1000;
          last_rebind_recovery_ms_ = now;
          recovery_protection_until_ms_.store(now + 15000,
                                              std::memory_order_release);
          const uint32_t count =
              roam_rebind_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
          {
            std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
            cached_p2p_diag_.roam_rebind_count = count;
          }
          ResetDirectRecheckIfSupported(agent_, stream_id_);
          if (controlling_ &&
              (has_udp_relay_.load() || has_tcp_tls_relay_.load())) {
            rebind_mbb_pending_ = true;
            rebind_mbb_start_ms_ = now;
            const uint8_t mode = has_udp_relay_.load() ? 1 : 2;
            nice_agent_set_relay_fallback(agent_, stream_id_, 1, mode);
          } else {
            LaunchRepunchWithCurrentSnapshots("cgnat-rebind",
                                              /*force_standalone=*/true);
          }
        });
      });
}

void IceAgent::SetComponentSocketsDontFragment(bool enable) {
  if (!agent_ || !stream_id_) return;
  auto* sockets = nice_agent_get_sockets(agent_, stream_id_, 1);
  if (!sockets) return;
  for (guint i = 0; i < sockets->len; ++i) {
    auto* sock = G_SOCKET(g_ptr_array_index(sockets, i));
    if (g_socket_get_socket_type(sock) != G_SOCKET_TYPE_DATAGRAM) continue;
    const GSocketFamily fam = g_socket_get_family(sock);
    if (fam != G_SOCKET_FAMILY_IPV4 && fam != G_SOCKET_FAMILY_IPV6) continue;
    SetSocketDontFragment(static_cast<intptr_t>(g_socket_get_fd(sock)),
                          fam == G_SOCKET_FAMILY_IPV6, enable);
  }
  g_ptr_array_unref(sockets);
}

bool IceAgent::DerivePmtuAuthKeysFromPunch(const punch::Keys& punch_keys,
                                           const punch::Id& generation,
                                           bool offer_peer,
                                           punch::Key& tx_key,
                                           punch::Key& rx_key) {
  OPENSSL_cleanse(tx_key.data(), tx_key.size());
  OPENSSL_cleanse(rx_key.data(), rx_key.size());
  if (punch::IsZero(generation)) return false;
  const punch::Key& local_base =
      offer_peer ? punch_keys.offer_control : punch_keys.answer_control;
  const punch::Key& remote_base =
      offer_peer ? punch_keys.answer_control : punch_keys.offer_control;
  static constexpr char kDomain[] = "minirtc-pmtu-auth-v1";
  uint8_t info[sizeof(kDomain) - 1 + 16];
  std::memcpy(info, kDomain, sizeof(kDomain) - 1);
  std::memcpy(info + sizeof(kDomain) - 1, generation.data(), generation.size());
  unsigned out_len = 0;
  if (!HMAC(EVP_sha256(), local_base.data(),
            static_cast<int>(local_base.size()), info, sizeof(info),
            tx_key.data(), &out_len) ||
      out_len != tx_key.size()) {
    OPENSSL_cleanse(tx_key.data(), tx_key.size());
    return false;
  }
  out_len = 0;
  if (!HMAC(EVP_sha256(), remote_base.data(),
            static_cast<int>(remote_base.size()), info, sizeof(info),
            rx_key.data(), &out_len) ||
      out_len != rx_key.size()) {
    OPENSSL_cleanse(tx_key.data(), tx_key.size());
    OPENSSL_cleanse(rx_key.data(), rx_key.size());
    return false;
  }
  return true;
}

bool IceAgent::AppendPmtuAuthTag(std::vector<uint8_t>& packet,
                                 const punch::Key& key) {
  if (packet.size() < 8) return false;
  uint8_t mac[32] = {};
  unsigned mac_len = 0;
  if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
            packet.data(), packet.size(), mac, &mac_len) ||
      mac_len < kPmtuAuthTagLen) {
    OPENSSL_cleanse(mac, sizeof(mac));
    return false;
  }
  packet.insert(packet.end(), mac, mac + kPmtuAuthTagLen);
  OPENSSL_cleanse(mac, sizeof(mac));
  return true;
}

bool IceAgent::VerifyPmtuAuthTag(const uint8_t* data, size_t len,
                                 size_t min_body_len, const punch::Key& key) {
  if (!data || len < min_body_len + kPmtuAuthTagLen) return false;
  const size_t body_len = len - kPmtuAuthTagLen;
  uint8_t expected[32] = {};
  unsigned mac_len = 0;
  if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data,
            body_len, expected, &mac_len) ||
      mac_len < kPmtuAuthTagLen) {
    OPENSSL_cleanse(expected, sizeof(expected));
    return false;
  }
  const bool match =
      CRYPTO_memcmp(expected, data + body_len, kPmtuAuthTagLen) == 0;
  OPENSSL_cleanse(expected, sizeof(expected));
  return match;
}

bool IceAgent::DerivePmtuAuthKeys() {
  OPENSSL_cleanse(pmtu_tx_key_.data(), pmtu_tx_key_.size());
  OPENSSL_cleanse(pmtu_rx_key_.data(), pmtu_rx_key_.size());
  pmtu_keys_ready_ = false;
  if (!dtls_peer_verified_ || !ssl_ || destroyed_ || send_disabled_) {
    return false;
  }
  // Prefer deriving domain-separated PMTU MAC keys from ExportPunchKeys when
  // UDP punch is negotiated; otherwise (e.g. direct LAN / relay-only sessions
  // without punch negotiation), export dedicated directional keys from DTLS.
  punch::Keys punch_keys;
  punch::Id generation{};
  if (ExportPunchKeys(punch_keys, generation)) {
    if (DerivePmtuAuthKeysFromPunch(punch_keys, generation, punch_offer_peer_,
                                    pmtu_tx_key_, pmtu_rx_key_)) {
      pmtu_keys_ready_ = true;
      return true;
    }
  }
  std::array<uint8_t, 64> material{};
  static constexpr char kPmtuLabel[] = "EXPORTER-MiniRTC-PMTU-Auth-v1";
  const auto scope = PunchGenerationContext(punch_remote_ufrag_);
  const int ok = SSL_export_keying_material(
      ssl_, material.data(), material.size(), kPmtuLabel,
      sizeof(kPmtuLabel) - 1, scope.empty() ? nullptr : scope.data(),
      scope.size(), scope.empty() ? 0 : 1);
  if (ok == 1) {
    if (punch_offer_peer_) {
      std::copy_n(material.begin(), 32, pmtu_tx_key_.begin());
      std::copy_n(material.begin() + 32, 32, pmtu_rx_key_.begin());
    } else {
      std::copy_n(material.begin() + 32, 32, pmtu_tx_key_.begin());
      std::copy_n(material.begin(), 32, pmtu_rx_key_.begin());
    }
    pmtu_keys_ready_ = true;
  }
  OPENSSL_cleanse(material.data(), material.size());
  return pmtu_keys_ready_;
}

void IceAgent::TickPathMtuProber(int64_t now_ms) {
  if (!dtls_peer_verified_ || !pmtu_auth_negotiated_ || !pmtu_keys_ready_ ||
      !agent_ || !stream_id_ || send_disabled_ || destroyed_)
    return;
  NiceCandidate *local = nullptr, *remote = nullptr;
  if (!nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) ||
      !local || !remote)
    return;
  const bool is_direct_udp =
      local->type != NICE_CANDIDATE_TYPE_RELAYED &&
      remote->type != NICE_CANDIDATE_TYPE_RELAYED &&
      local->transport == NICE_CANDIDATE_TRANSPORT_UDP;
  if (!is_direct_udp) return;

  const bool is_v6 = nice_address_ip_version(&local->addr) == 6;
  const bool blackhole_stepped_down = path_mtu_prober_.OnTick(now_ms);
  if (blackhole_stepped_down) {
    const uint32_t confirmed = path_mtu_prober_.confirmed_mtu();
    const uint32_t payload_mtu =
        path_mtu_prober_.recommended_payload_mtu(is_v6);
    confirmed_payload_mtu_.store(payload_mtu, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
      cached_p2p_diag_.path_mtu = confirmed;
    }
    LOG_WARN(
        "ICE Path MTU blackhole detected: stepped down to wire_mtu={} "
        "payload_mtu={} ipv6={}",
        confirmed, payload_mtu, is_v6);
  }

  std::vector<uint32_t> sizes;
  if (!path_mtu_prober_.completed()) {
    sizes = path_mtu_prober_.NextProbes(now_ms, 2);
  } else {
    const uint32_t verify_mtu =
        path_mtu_prober_.NextBlackholeCheckProbe(now_ms, 10000);
    if (verify_mtu > 0) {
      sizes.push_back(verify_mtu);
    }
  }
  if (sizes.empty()) return;

  const uint32_t ip_udp_overhead = is_v6 ? 48u : 28u;
  for (uint32_t wire_mtu : sizes) {
    if (wire_mtu <= ip_udp_overhead + 8u + kPmtuAuthTagLen) continue;
    const size_t payload_len = wire_mtu - ip_udp_overhead;
    const size_t body_len = payload_len - kPmtuAuthTagLen;
    const uint32_t probe_id = next_pmtu_probe_id_++;
    std::vector<uint8_t> pkt(body_len);
    std::memcpy(pkt.data(), kPmtuMagic, 4);
    pkt[4] = kPmtuTypeProbe;
    pkt[5] = kPmtuFlagAuth;
    pkt[6] = static_cast<uint8_t>((probe_id >> 8) & 0xffu);
    pkt[7] = static_cast<uint8_t>(probe_id & 0xffu);
    for (size_t i = 8; i < body_len; ++i) {
      pkt[i] = static_cast<uint8_t>(((probe_id * 131u) + (i * 37u)) ^ 0xA5u);
    }
    if (!AppendPmtuAuthTag(pkt, pmtu_tx_key_)) continue;

    // Set DF=1 ONLY around sending this single probe packet under send_mutex_
    // and unconditionally clear DF=0 immediately afterward so media packets
    // NEVER suffer permanent DF blackholes!
    gint sent = -1;
    int send_err = 0;
    {
      std::lock_guard<std::mutex> send_lock(send_mutex_);
      if (send_disabled_ || destroyed_ || !agent_) return;
      struct DfGuard {
        IceAgent* self;
        ~DfGuard() { self->SetComponentSocketsDontFragment(false); }
      } df_guard{this};
      SetComponentSocketsDontFragment(true);
      ClearSocketErrorCode();
      sent = nice_agent_send(agent_, stream_id_, 1,
                             static_cast<guint>(pkt.size()),
                             reinterpret_cast<const gchar*>(pkt.data()));
      send_err = LastSocketErrorCode();
    }
    if (sent == static_cast<gint>(pkt.size())) {
      path_mtu_prober_.OnProbeSent(wire_mtu, probe_id, now_ms);
    } else if (IsMsgSizeSocketError(send_err)) {
      path_mtu_prober_.OnProbeErrorMsgSize(wire_mtu);
      const uint32_t confirmed = path_mtu_prober_.confirmed_mtu();
      const uint32_t payload_mtu =
          path_mtu_prober_.recommended_payload_mtu(is_v6);
      confirmed_payload_mtu_.store(payload_mtu, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
        cached_p2p_diag_.path_mtu = confirmed;
      }
      LOG_DEBUG("ICE PMTU probe EMSGSIZE at wire_mtu={}, confirmed={}",
                wire_mtu, confirmed);
    } else {
      LOG_DEBUG(
          "ICE PMTU probe transient send error at wire_mtu={} (err={}); "
          "skipping ceiling clamp",
          wire_mtu, send_err);
    }
  }
}

bool IceAgent::HandleInBandPmtuPacket(const uint8_t* data, size_t len) {
  if (!data || len < 8 || std::memcmp(data, kPmtuMagic, 4) != 0) return false;
  if (!dtls_peer_verified_ || destroyed_ || send_disabled_) return true;
  // Compatibility & fail-closed security policy:
  // - Upgraded peers mutually advertise `a=x-minirtc-pmtu-auth:1` and verify
  //   a 16-byte truncated HMAC-SHA256 tag (derived from ExportPunchKeys / DTLS
  //   exporter) in constant time before inspecting any field or reflecting an
  //   ACK.
  // - When connected to an unupgraded peer that omits `a=x-minirtc-pmtu-auth:1`,
  //   unauthenticated PMTU packets are silently dropped without reflection or
  //   MTU changes; media/ICE continue safely at the default 1132 B payload MTU.
  if (!pmtu_auth_negotiated_ || !pmtu_keys_ready_) {
    return true;
  }
  const uint8_t type = data[4];
  const size_t min_body_len = (type == kPmtuTypeAck) ? 12u : 8u;
  if ((data[5] & kPmtuFlagAuth) == 0 ||
      !VerifyPmtuAuthTag(data, len, min_body_len, pmtu_rx_key_)) {
    return true;
  }
  const uint16_t probe_id =
      static_cast<uint16_t>((uint16_t(data[6]) << 8) | uint16_t(data[7]));
  if (type == kPmtuTypeKeepaliveProbe) {
    std::vector<uint8_t> ack(8, 0);
    std::memcpy(ack.data(), kPmtuMagic, 4);
    ack[4] = kPmtuTypeKeepaliveAck;
    ack[5] = kPmtuFlagAuth;
    ack[6] = data[6];
    ack[7] = data[7];
    if (!AppendPmtuAuthTag(ack, pmtu_tx_key_)) return true;
    if (agent_ && stream_id_) {
      std::lock_guard<std::mutex> send_lock(send_mutex_);
      if (!send_disabled_ && agent_) {
        nice_agent_send(agent_, stream_id_, 1, static_cast<guint>(ack.size()),
                        reinterpret_cast<const gchar*>(ack.data()));
      }
    }
    return true;
  }
  if (type == kPmtuTypeKeepaliveAck) {
    const int64_t now_ms = g_get_monotonic_time() / 1000;
    nat_lifetime_prober_.OnProbeAcked(now_ms);
    return true;
  }
  if (type == kPmtuTypeProbe) {
    NiceCandidate *local = nullptr, *remote = nullptr;
    const bool is_v6 =
        (agent_ && stream_id_ &&
         nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) &&
         local && nice_address_ip_version(&local->addr) == 6);
    const uint32_t wire_mtu = static_cast<uint32_t>(len + (is_v6 ? 48u : 28u));
    std::vector<uint8_t> ack(12, 0);
    std::memcpy(ack.data(), kPmtuMagic, 4);
    ack[4] = kPmtuTypeAck;
    ack[5] = kPmtuFlagAuth;
    ack[6] = static_cast<uint8_t>((probe_id >> 8) & 0xffu);
    ack[7] = static_cast<uint8_t>(probe_id & 0xffu);
    ack[8] = static_cast<uint8_t>((wire_mtu >> 24) & 0xffu);
    ack[9] = static_cast<uint8_t>((wire_mtu >> 16) & 0xffu);
    ack[10] = static_cast<uint8_t>((wire_mtu >> 8) & 0xffu);
    ack[11] = static_cast<uint8_t>(wire_mtu & 0xffu);
    if (!AppendPmtuAuthTag(ack, pmtu_tx_key_)) return true;
    if (agent_ && stream_id_) {
      std::lock_guard<std::mutex> send_lock(send_mutex_);
      if (!send_disabled_ && agent_) {
        nice_agent_send(agent_, stream_id_, 1, static_cast<guint>(ack.size()),
                        reinterpret_cast<const gchar*>(ack.data()));
      }
    }
    return true;
  }
  if (type == kPmtuTypeAck && len >= 12 + kPmtuAuthTagLen) {
    const int64_t now_ms = g_get_monotonic_time() / 1000;
    if (path_mtu_prober_.OnProbeAcked(probe_id, now_ms)) {
      NiceCandidate *local = nullptr, *remote = nullptr;
      const bool is_v6 =
          (agent_ && stream_id_ &&
           nice_agent_get_selected_pair(agent_, stream_id_, 1, &local,
                                        &remote) &&
           local && nice_address_ip_version(&local->addr) == 6);
      const uint32_t confirmed = path_mtu_prober_.confirmed_mtu();
      const uint32_t payload_mtu =
          path_mtu_prober_.recommended_payload_mtu(is_v6);
      confirmed_payload_mtu_.store(payload_mtu, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
        cached_p2p_diag_.path_mtu = confirmed;
      }
      LOG_INFO("ICE Path MTU upgraded: wire_mtu={} payload_mtu={} ipv6={}",
               confirmed, payload_mtu, is_v6);
    }
    return true;
  }
  return true;
}

void IceAgent::MaybeEvaluateBetterDirectPath(double current_rtt_ms) {
  if (destroyed_ || send_disabled_ || !nice_inited_ || !controlling_ ||
      current_rtt_ms <= 30.0 ||
      relay_fallback_mode_.load(std::memory_order_acquire) != 0 ||
      nice_agent_punch_get_v2_abi() < 4)
    return;
  DispatchIceCallback([this, current_rtt_ms]() {
    if (destroyed_ || send_disabled_ || !agent_ || !stream_id_ ||
        relay_fallback_mode_.load(std::memory_order_acquire) != 0)
      return;
    // Record real measured RTT for the currently active verified direct pair.
    if (!active_direct_pair_key_.empty() && current_rtt_ms > 0.0) {
      verified_direct_pair_rtts_[active_direct_pair_key_] = current_rtt_ms;
    }
    const int64_t now_ms = g_get_monotonic_time() / 1000;
    if (last_better_path_eval_ms_ > 0 &&
        now_ms - last_better_path_eval_ms_ < kBetterPathEvalIntervalMs)
      return;
    last_better_path_eval_ms_ = now_ms;

    NiceCandidate *sel_local = nullptr, *sel_remote = nullptr;
    if (!nice_agent_get_selected_pair(agent_, stream_id_, 1, &sel_local,
                                      &sel_remote) ||
        !sel_local || !sel_remote)
      return;
    if (sel_local->type == NICE_CANDIDATE_TYPE_RELAYED ||
        sel_remote->type == NICE_CANDIDATE_TYPE_RELAYED)
      return;

    char cur_rip[NICE_ADDRESS_STRING_LEN] = {};
    nice_address_to_string(&sel_remote->addr, cur_rip);
    PathCandidateQuality current_q;
    current_q.ip = cur_rip;
    current_q.port = nice_address_get_port(&sel_remote->addr);
    current_q.is_relay = false;
    current_q.is_tcp = sel_local->transport != NICE_CANDIDATE_TRANSPORT_UDP;
    current_q.addr_family =
        static_cast<uint8_t>(nice_address_ip_version(&sel_remote->addr));
    current_q.rtt_ms = current_rtt_ms;
    current_q.wire_mtu = path_mtu_prober_.confirmed_mtu();

    GSList* locals = nice_agent_get_local_candidates(agent_, stream_id_, 1);
    GSList* remotes = nice_agent_get_remote_candidates(agent_, stream_id_, 1);
    NiceAddress best_l{}, best_r{};
    PathCandidateQuality best_q = current_q;
    bool found_better = false;

    for (auto* li = locals; li; li = li->next) {
      const auto* lc = static_cast<NiceCandidate*>(li->data);
      if (lc->type == NICE_CANDIDATE_TYPE_RELAYED ||
          lc->transport != NICE_CANDIDATE_TRANSPORT_UDP)
        continue;
      const int lfam = nice_address_ip_version(&lc->addr);
      for (auto* ri = remotes; ri; ri = ri->next) {
        const auto* rc = static_cast<NiceCandidate*>(ri->data);
        if (rc->type == NICE_CANDIDATE_TYPE_RELAYED ||
            rc->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
            nice_address_ip_version(&rc->addr) != lfam)
          continue;
        if (nice_address_equal(&lc->addr, &sel_local->addr) &&
            nice_address_equal(&rc->addr, &sel_remote->addr))
          continue;
        // NEVER copy IPv4 RTT onto unverified IPv6 or unchecked candidate pairs
        // and NEVER re-nominate any candidate pair without a real verified
        // connectivity check and measured RTT!
        const std::string pair_key = FormatDirectPairKey(lc->addr, rc->addr);
        const auto rtt_it = verified_direct_pair_rtts_.find(pair_key);
        if (rtt_it == verified_direct_pair_rtts_.end() ||
            rtt_it->second <= 0.0) {
          continue;
        }
        char rip[NICE_ADDRESS_STRING_LEN] = {};
        nice_address_to_string(&rc->addr, rip);
        PathCandidateQuality cand_q;
        cand_q.ip = rip;
        cand_q.port = nice_address_get_port(&rc->addr);
        cand_q.is_relay = false;
        cand_q.is_tcp = false;
        cand_q.addr_family = static_cast<uint8_t>(lfam);
        cand_q.rtt_ms = rtt_it->second;
        cand_q.wire_mtu = current_q.wire_mtu;
        if (IsBetterPath(cand_q, best_q)) {
          best_q = cand_q;
          best_l = lc->addr;
          best_r = rc->addr;
          found_better = true;
        }
      }
    }
    g_slist_free_full(locals,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    g_slist_free_full(remotes,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));

    if (found_better) {
      const gboolean triggered = nice_agent_select_better_direct_pair(
          agent_, stream_id_, 1, &best_l, &best_r);
      LOG_INFO(
          "ICE better direct path evaluation: current_rtt={:.1f}ms "
          "candidate={}:{} measured_rtt={:.1f}ms triggered={}",
          current_rtt_ms, best_q.ip, best_q.port, best_q.rtt_ms,
          triggered ? "true" : "false");
    }
  });
}

void IceAgent::StartAuxNatProbes(const std::string& local_ip,
                                 uint16_t reference_port,
                                 NatType observed_nat) {
  std::vector<std::string> ips;
  if (!local_ip.empty()) {
    ips.push_back(local_ip);
  } else {
    ips = CollectActiveLocalIpv4s(agent_, stream_id_);
  }
  StartAuxNatProbesMultiNic(ips, reference_port, observed_nat);
}

void IceAgent::StartAuxNatProbesMultiNic(
    const std::vector<std::string>& local_ips, uint16_t reference_port,
    NatType observed_nat) {
  if (direct_policy_.enabled() || ice_config_.proxy ||
      MiniRtcIsRelayOnly(turn_mode_) || destroyed_ ||
      !EnabledByDefault("MINIRTC_AUX_STUN_PROBES"))
    return;
  if (udp_stun_endpoints_.empty() && tcp_stun_endpoints_.empty()) return;
  if (aux_probe_started_.exchange(true)) return;
  aux_probe_done_.store(false, std::memory_order_release);
  aux_stun_egress_ready_.store(false, std::memory_order_release);
  const auto raw_udp_servers = udp_stun_endpoints_;
  const auto tcp_servers = tcp_stun_endpoints_;
  const std::vector<std::string> probe_ips = local_ips;
  const std::string primary_ip =
      probe_ips.empty() ? std::string{} : probe_ips.front();
  JoinAuxProbeThread();
  std::lock_guard<std::mutex> aux_tlock(aux_thread_mutex_);
  if (destroyed_ || aux_probe_cancelled_.load(std::memory_order_acquire)) {
    aux_probe_done_.store(true, std::memory_order_release);
    aux_stun_egress_ready_.store(true, std::memory_order_release);
    return;
  }
  aux_probe_thread_ = std::thread([this, primary_ip, probe_ips, reference_port,
                                   observed_nat, raw_udp_servers,
                                   tcp_servers]() {
    struct DoneGuard {
      std::atomic<bool>& done_flag;
      std::atomic<bool>& egress_flag;
      ~DoneGuard() {
        egress_flag.store(true, std::memory_order_release);
        done_flag.store(true, std::memory_order_release);
      }
    } guard{aux_probe_done_, aux_stun_egress_ready_};

    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }

    const auto now_unix_ms = []() -> int64_t {
      return std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::system_clock::now().time_since_epoch())
          .count();
    };

    // Gateway-fingerprinted persistent NAT profile lookup:
    // Reorders working STUN servers first and pre-seeds known NAT depth /
    // egress pool without ever overriding live probe observations.
    std::string gw_fp;
    std::optional<NatGatewayProfile> cached_profile;
    {
      const std::string gw_ip = DiscoverDefaultGatewayIpv4();
      gw_fp = ComputeGatewayFingerprint(primary_ip, gw_ip, probe_ips);
      if (!gw_fp.empty()) {
        cached_profile = NatProfileCache::Shared().Lookup(gw_fp, now_unix_ms());
        {
          std::lock_guard<std::mutex> lock(nat_profile_mutex_);
          gateway_fingerprint_ = gw_fp;
          cached_nat_profile_ = cached_profile;
        }
        if (cached_profile) {
          {
            std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
            cached_p2p_diag_.nat_profile_cache_hit = true;
            if (cached_profile->detected_nat_hops > 0 &&
                cached_p2p_diag_.detected_nat_hops == 0) {
              cached_p2p_diag_.detected_nat_hops =
                  cached_profile->detected_nat_hops;
            }
          }
          if (cached_profile->detected_nat_hops > 0) {
            detected_nat_hops_.store(cached_profile->detected_nat_hops,
                                     std::memory_order_release);
          }
          if (cached_profile->double_nat ||
              cached_profile->detected_nat_hops >= 2) {
            double_nat_detected_.store(true, std::memory_order_release);
          }
          const int64_t now_ms_unix = now_unix_ms();
          const int64_t age_ms =
              std::max<int64_t>(0, now_ms_unix - cached_profile->updated_at_ms);
          if (cached_profile->updated_at_ms > 0 &&
              cached_profile->updated_at_ms <= now_ms_unix + 60000 &&
              age_ms <= NatProfileCache::kEgressPoolFreshMs &&
              (!cached_profile->known_egress_ips.empty() ||
               !cached_profile->preferred_egress_ip.empty())) {
            std::lock_guard<std::mutex> lock(nat_mutex_);
            for (auto& [k, snap] : punch_snapshots_) {
              if (snap.addr_family != 4 || k.rfind("portmap/", 0) == 0)
                continue;
              ApplyCachedEgressPoolToSnapshot(snap, *cached_profile,
                                              now_ms_unix, probe_ips.size());
            }
            const std::string target_nic_ip =
                !cached_profile->preferred_local_ip.empty()
                    ? cached_profile->preferred_local_ip
                    : (probe_ips.size() == 1u ? probe_ips.front()
                                              : std::string{});
            if (!target_nic_ip.empty()) {
              auto& cached_extras = aux_extra_ips_by_ip_[target_nic_ip];
              size_t seeded = 0;
              constexpr size_t kMaxCachedEgressSeed = 6u;
              if (!cached_profile->preferred_egress_ip.empty() &&
                  IsPublicIpv4ForPrediction(
                      cached_profile->preferred_egress_ip)) {
                auto it = std::find(cached_extras.begin(), cached_extras.end(),
                                    cached_profile->preferred_egress_ip);
                if (it != cached_extras.end()) {
                  if (it != cached_extras.begin()) {
                    std::rotate(cached_extras.begin(), it, it + 1);
                  }
                } else {
                  if (cached_extras.size() >= 16u) cached_extras.pop_back();
                  cached_extras.insert(cached_extras.begin(),
                                       cached_profile->preferred_egress_ip);
                }
                ++seeded;
              }
              for (const auto& eip : cached_profile->known_egress_ips) {
                if (seeded >= kMaxCachedEgressSeed ||
                    cached_extras.size() >= 16u) {
                  break;
                }
                if (!IsPublicIpv4ForPrediction(eip)) continue;
                if (std::find(cached_extras.begin(), cached_extras.end(),
                              eip) == cached_extras.end()) {
                  cached_extras.push_back(eip);
                  ++seeded;
                }
              }
            }
          }
          LOG_INFO(
              "ICE NAT profile cache hit: fp={} nat={} step={} filter={} "
              "hops={} double_nat={} egress_ips={} working_stuns={} "
              "preferred_nic={} hits={}",
              gw_fp.substr(0, 12), cached_profile->nat_type,
              cached_profile->port_step, cached_profile->nat_filter,
              cached_profile->detected_nat_hops, cached_profile->double_nat,
              cached_profile->known_egress_ips.size(),
              cached_profile->working_stun_servers.size(),
              cached_profile->preferred_local_ip.empty()
                  ? "none"
                  : cached_profile->preferred_local_ip,
              cached_profile->hit_count);
        }
      }
    }
    const auto udp_servers =
        PrioritizeStunByProfile(raw_udp_servers, cached_profile);
    NatGatewayProfile live_profile;
    live_profile.fingerprint = gw_fp;
    if (observed_nat != NatType::Unknown) {
      live_profile.nat_type = NatTypeName(observed_nat);
    }

    // 0. Multi-NIC concurrent UDP STUN probing (D3): probe ALL active IPv4
    // local NICs in parallel so a dead physical NIC never blocks a working
    // Full-Tunnel VPN / secondary NIC, and each NIC records its own external
    // mapping independently.
    std::string local_ip = primary_ip;
    bool udp_ok = true;
    bool mark_udp_blocked = false;
    size_t conc_responses = 0;
    uint16_t conc_ref_port = reference_port;
    const bool ipv6_only_host = probe_ips.empty();

    struct MultiNicResult {
      std::string ip;
      NicKind kind = NicKind::Unknown;
      ConcurrentStunProbeResult conc;
    };
    std::vector<MultiNicResult> nic_results;

    if (!udp_servers.empty()) {
      if (ipv6_only_host) {
        // IPv6-only host: probe STUN without binding an IPv4 source so IPv6
        // STUN reachability is verified without falsely marking UDP blocked.
        const auto conc = ProbeStunConcurrent(udp_servers, "", 1500, 2,
                                              &aux_probe_cancelled_);
        udp_ok = conc.udp_reachable;
        if (conc.udp_reachable && conc.best_mapped.valid() &&
            DetectIpFamily(conc.best_mapped.ip) == 6) {
          ipv6_stun_verified_.store(true, std::memory_order_release);
        }
        aux_udp_stun_ok_.store(true, std::memory_order_release);
      } else {
        const size_t n_nics = std::min<size_t>(probe_ips.size(), 4u);
        nic_results.resize(n_nics);
        for (size_t i = 0; i < n_nics; ++i) {
          nic_results[i].ip = probe_ips[i];
          nic_results[i].kind = ClassifyLocalIpNicKind(probe_ips[i]);
        }
        auto probe_nic = [&](size_t idx) {
          if (aux_probe_cancelled_.load(std::memory_order_acquire) ||
              destroyed_)
            return;
          auto res = ProbeStunConcurrent(udp_servers, nic_results[idx].ip, 1500,
                                         3, &aux_probe_cancelled_);
          // If ECMP multi-egress IPs are observed live OR the gateway profile
          // already knows this NIC sits behind a multi-egress NAT pool, run one
          // fast wide fan-out to recover all active egress IPs (up to 16).
          if (ShouldRunWideStunFanout(res, udp_servers.size(), cached_profile,
                                      now_unix_ms(), nic_results[idx].ip,
                                      n_nics) &&
              !aux_probe_cancelled_.load(std::memory_order_acquire) &&
              !destroyed_) {
            const auto wide = ProbeStunConcurrent(
                udp_servers, nic_results[idx].ip, 900,
                std::min<size_t>(udp_servers.size(), 16u),
                &aux_probe_cancelled_);
            if (wide.udp_reachable) {
              auto merge_extra_ips = [](ConcurrentStunProbeResult& dst,
                                        const ConcurrentStunProbeResult& src) {
                auto add_ip = [&](const std::string& ip) {
                  if (!IsPublicIpv4ForPrediction(ip)) return;
                  if (dst.best_mapped.valid() && dst.best_mapped.ip == ip)
                    return;
                  if (std::find(dst.extra_ips.begin(), dst.extra_ips.end(),
                                ip) == dst.extra_ips.end() &&
                      dst.extra_ips.size() < 15u) {
                    dst.extra_ips.push_back(ip);
                  }
                };
                if (src.best_mapped.valid()) add_ip(src.best_mapped.ip);
                for (const auto& obs : src.observations) {
                  if (obs.mapped.valid()) add_ip(obs.mapped.ip);
                }
                for (const auto& eip : src.extra_ips) add_ip(eip);
                if (src.mapping_varies_by_dest) {
                  dst.mapping_varies_by_dest = true;
                }
              };
              if (wide.observations.size() > res.observations.size() ||
                  wide.extra_ips.size() > res.extra_ips.size()) {
                auto prev = std::move(res);
                res = wide;
                merge_extra_ips(res, prev);
              } else {
                merge_extra_ips(res, wide);
              }
            }
          }
          nic_results[idx].conc = std::move(res);
        };
        if (n_nics == 1) {
          probe_nic(0);
        } else {
          std::vector<std::thread> workers;
          workers.reserve(n_nics);
          for (size_t i = 0; i < n_nics; ++i) {
            workers.emplace_back(probe_nic, i);
          }
          for (auto& w : workers) {
            if (w.joinable()) w.join();
          }
        }

        if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
            !destroyed_) {
          bool any_ok = false;
          bool any_phys_failed = false;
          int best_idx = -1;
          auto effective_nic_cost = [&](const MultiNicResult& nr) -> uint32_t {
            uint32_t c = NicKindCost(nr.kind);
            if (nr.conc.observations.size() <= 1) {
              c += 90u;
            }
            if (cached_profile && !cached_profile->preferred_local_ip.empty() &&
                nr.ip == cached_profile->preferred_local_ip &&
                nr.conc.observations.size() >= 2) {
              c = std::min<uint32_t>(c, 5u);
            }
            return c;
          };
          for (size_t i = 0; i < nic_results.size(); ++i) {
            if (nic_results[i].conc.udp_reachable) {
              any_ok = true;
              if (best_idx < 0 ||
                  effective_nic_cost(nic_results[i]) <
                      effective_nic_cost(nic_results[best_idx])) {
                best_idx = static_cast<int>(i);
              }
            } else if (nic_results[i].kind != NicKind::VpnOverlay) {
              any_phys_failed = true;
            }
          }

          udp_ok = any_ok;
          if (any_ok) {
            udp_stun_confirmed_.store(true, std::memory_order_release);
            aux_udp_stun_ok_.store(true, std::memory_order_release);
            local_udp_blocked_.store(false, std::memory_order_release);
            mark_udp_blocked = false;
          } else {
            bool has_live_udp_stun =
                udp_stun_confirmed_.load(std::memory_order_acquire);
            if (!has_live_udp_stun) {
              const int64_t now_mono = g_get_monotonic_time() / 1000;
              std::lock_guard<std::mutex> lock(nat_mutex_);
              has_live_udp_stun = HasFreshLibniceUdpStunSample(
                  punch_snapshots_, now_mono,
                  punch_config_.v2_mapping_sample_max_age_ms);
            }
            mark_udp_blocked =
                ShouldMarkLocalUdpBlocked(any_ok, has_live_udp_stun);
            aux_udp_stun_ok_.store(!mark_udp_blocked,
                                   std::memory_order_release);
            local_udp_blocked_.store(mark_udp_blocked,
                                     std::memory_order_release);
          }

          if (best_idx >= 0) {
            local_ip = nic_results[best_idx].ip;
            const auto& best_conc = nic_results[best_idx].conc;
            conc_responses = best_conc.observations.size();
            if (best_conc.best_mapped.valid()) {
              fresh_mapped_port_.store(best_conc.best_mapped.port,
                                       std::memory_order_release);
              if (!conc_ref_port) conc_ref_port = best_conc.best_mapped.port;
            }

            std::vector<StunServerObservation> sorted_obs =
                best_conc.observations;
            std::sort(sorted_obs.begin(), sorted_obs.end(),
                      [](const auto& a, const auto& b) {
                        return a.rtt_ms < b.rtt_ms;
                      });
            for (const auto& obs : sorted_obs) {
              if (!obs.server.host.empty() && obs.server.port != 0 &&
                  live_profile.working_stun_servers.size() < 4) {
                const std::string skey =
                    obs.server.host + ":" + std::to_string(obs.server.port);
                if (std::find(live_profile.working_stun_servers.begin(),
                              live_profile.working_stun_servers.end(),
                              skey) == live_profile.working_stun_servers.end()) {
                  live_profile.working_stun_servers.push_back(skey);
                }
              }
            }

            std::set<std::string> distinct_public_ips;
            std::vector<TrackedEndpoint> observed;
            for (const auto& nr : nic_results) {
              if (!nr.conc.udp_reachable) continue;
              if (nr.conc.best_mapped.valid() &&
                  IsPublicIpv4ForPrediction(nr.conc.best_mapped.ip)) {
                distinct_public_ips.insert(nr.conc.best_mapped.ip);
              }
              for (const auto& obs : nr.conc.observations) {
                if (obs.mapped.valid() &&
                    IsPublicIpv4ForPrediction(obs.mapped.ip)) {
                  distinct_public_ips.insert(obs.mapped.ip);
                }
              }
              for (const auto& eip : nr.conc.extra_ips) {
                if (IsPublicIpv4ForPrediction(eip)) {
                  distinct_public_ips.insert(eip);
                }
              }
              for (const auto& sm : nr.conc.stable_mapped) {
                if (sm.valid()) {
                  observed.push_back(
                      {sm.ip, sm.port, std::string("stun:") + nr.ip});
                }
              }
            }
            for (const auto& ip : distinct_public_ips) {
              if (live_profile.known_egress_ips.size() < 16) {
                live_profile.known_egress_ips.push_back(ip);
              }
            }
            if (!distinct_public_ips.empty()) {
              std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
              const uint32_t cnt =
                  static_cast<uint32_t>(distinct_public_ips.size());
              if (cnt > cached_p2p_diag_.multi_egress_ip_count) {
                cached_p2p_diag_.multi_egress_ip_count = cnt;
              }
            }
            const auto retained = endpoint_tracker_.Update(
                observed, g_get_monotonic_time() / 1000);

            const int64_t ts = g_get_monotonic_time() / 1000;
            bool promoted_vpn_tunnel = false;
            {
              std::lock_guard<std::mutex> lock(nat_mutex_);
              for (const auto& nr : nic_results) {
                if (nr.conc.udp_reachable && nr.conc.best_mapped.valid()) {
                  fresh_mapped_ports_by_ip_[nr.ip] = nr.conc.best_mapped.port;
                  if (nr.conc.mapping_varies_by_dest ||
                      last_known_ext_by_ip_.find(nr.ip) ==
                          last_known_ext_by_ip_.end()) {
                    last_known_ext_by_ip_[nr.ip] = {nr.conc.best_mapped.ip,
                                                    nr.conc.best_mapped.port};
                  }
                  auto& cached_extras = aux_extra_ips_by_ip_[nr.ip];
                  auto push_cached = [&](const std::string& eip) {
                    if (!IsPublicIpv4ForPrediction(eip)) return;
                    if (std::find(cached_extras.begin(), cached_extras.end(),
                                  eip) == cached_extras.end() &&
                        cached_extras.size() < 16) {
                      cached_extras.push_back(eip);
                    }
                  };
                  push_cached(nr.conc.best_mapped.ip);
                  for (const auto& obs : nr.conc.observations) {
                    if (obs.mapped.valid()) push_cached(obs.mapped.ip);
                  }
                  for (const auto& eip : nr.conc.extra_ips) {
                    push_cached(eip);
                  }
                }
              }
              for (auto& entry : punch_snapshots_) {
                const auto& k = entry.first;
                auto& snap = entry.second;
                if (snap.addr_family != 4 || k.rfind("portmap/", 0) == 0)
                  continue;
                for (const auto& nr : nic_results) {
                  if (snap.local_ip != nr.ip) continue;
                  if (!nr.conc.udp_reachable) {
                    // Penalize dead/unreachable physical NIC behind working VPN.
                    snap.nic_cost = 250;
                  } else {
                    if (any_phys_failed && nr.kind == NicKind::VpnOverlay) {
                      snap.nic_cost = 0;
                      promoted_vpn_tunnel = true;
                    }
                    auto add_extra = [&](const std::string& eip) {
                      if (!IsPublicIpv4ForPrediction(eip)) return;
                      if (!snap.samples.empty() &&
                          snap.samples.front().mapped_ip == eip)
                        return;
                      if (std::find(snap.extra_ips.begin(),
                                    snap.extra_ips.end(),
                                    eip) == snap.extra_ips.end() &&
                          snap.extra_ips.size() < 15) {
                        snap.extra_ips.push_back(eip);
                      }
                    };
                    if (nr.conc.best_mapped.valid()) {
                      add_extra(nr.conc.best_mapped.ip);
                    }
                    for (const auto& obs : nr.conc.observations) {
                      if (obs.mapped.valid()) add_extra(obs.mapped.ip);
                    }
                    for (const auto& eip : nr.conc.extra_ips) {
                      add_extra(eip);
                    }
                    const std::string nic_stun_src =
                        std::string("stun:") + nr.ip;
                    const std::string nic_pm_src =
                        std::string("portmap:") + nr.ip;
                    const bool is_pref_nic =
                        cached_profile &&
                        !cached_profile->preferred_local_ip.empty() &&
                        nr.ip == cached_profile->preferred_local_ip;
                    for (const auto& te : retained) {
                      if (te.ip.empty()) continue;
                      const bool matches_nic =
                          (nic_results.size() <= 1u) ||
                          (te.source == nic_stun_src) ||
                          (te.source == nic_pm_src) ||
                          (te.source == "inband-echo" && is_pref_nic);
                      if (matches_nic) add_extra(te.ip);
                    }
                  }
                }
              }
            }

            // Ensure every STUN-reachable NIC (especially a Full-Tunnel VPN
            // interface when the physical NIC has a dead default route!) has a
            // real snapshot entry in punch_snapshots_ and is promoted to #1.
            std::vector<MultiNicResult> reachable_nics;
            for (const auto& nr : nic_results) {
              if (nr.conc.udp_reachable && nr.conc.best_mapped.valid()) {
                reachable_nics.push_back(nr);
              }
            }
            if (!reachable_nics.empty()) {
              DispatchIceCallback([this, reachable_nics = std::move(reachable_nics),
                                   any_phys_failed, ts]() {
                if (destroyed_ || send_disabled_ || !agent_ || !stream_id_)
                  return;
                GSList* locals =
                    nice_agent_get_local_candidates(agent_, stream_id_, 1);
                bool added_or_promoted = false;
                {
                  std::lock_guard<std::mutex> lock(nat_mutex_);
                  for (const auto& nr : reachable_nics) {
                    bool found_existing = false;
                    for (auto& [k, snap] : punch_snapshots_) {
                      if (k.rfind("portmap/", 0) == 0) continue;
                      if (snap.addr_family == 4 && snap.local_ip == nr.ip) {
                        found_existing = true;
                        if (any_phys_failed) {
                          snap.nic_cost = 0;
                          added_or_promoted = true;
                        }
                        break;
                      }
                    }
                    if (!found_existing &&
                        (any_phys_failed || nr.kind == NicKind::VpnOverlay)) {
                      for (GSList* it = locals; it; it = it->next) {
                        const auto* lc = static_cast<NiceCandidate*>(it->data);
                        if (lc->type != NICE_CANDIDATE_TYPE_HOST ||
                            lc->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
                            nice_address_ip_version(&lc->addr) != 4)
                          continue;
                        char hip[NICE_ADDRESS_STRING_LEN] = {};
                        nice_address_to_string(&lc->addr, hip);
                        const uint16_t hport = nice_address_get_port(&lc->addr);
                        if (nr.ip != hip || hport == 0) continue;
                        // Prefer a real libnice SRFLX port for this host socket
                        // when already gathered; otherwise on Cone NAT use
                        // hport rather than a closed ephemeral probe port.
                        uint16_t live_srflx_port = 0;
                        for (GSList* si = locals; si; si = si->next) {
                          const auto* sc = static_cast<NiceCandidate*>(si->data);
                          if (sc->type != NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE ||
                              sc->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
                              nice_address_ip_version(&sc->addr) != 4 ||
                              !nice_address_is_valid(&sc->base_addr) ||
                              !nice_address_equal(&sc->base_addr, &lc->addr))
                            continue;
                          const uint16_t sp = nice_address_get_port(&sc->addr);
                          if (sp != 0) {
                            live_srflx_port = sp;
                            break;
                          }
                        }
                        const bool is_cone = !nr.conc.mapping_varies_by_dest;
                        const std::string key =
                            "nic/" + nr.ip + ":" + std::to_string(hport);
                        auto& snap = punch_snapshots_[key];
                        if (!snap.socket) snap.socket = ++punch_snapshot_id_;
                        snap.generation = punch_epoch_;
                        snap.local_ip = nr.ip;
                        snap.local_port = hport;
                        snap.foundation = lc->foundation[0] != '\0'
                                              ? lc->foundation
                                              : "nic-v4";
                        snap.component = 1;
                        snap.addr_family = 4;
                        snap.nic_kind = nr.kind;
                        snap.nic_cost =
                            any_phys_failed ? 0u : NicKindCost(nr.kind);
                        snap.samples.clear();
                        uint32_t seq = 1;
                        for (const auto& obs : nr.conc.observations) {
                          if (!obs.mapped.valid()) continue;
                          const uint16_t mapped_port =
                              live_srflx_port != 0
                                  ? live_srflx_port
                                  : (is_cone ? hport : obs.mapped.port);
                          snap.samples.push_back(
                              {snap.socket, snap.generation,
                               obs.server_ip.empty() ? obs.server.host
                                                     : obs.server_ip,
                               obs.mapped.ip, obs.server.port, mapped_port, ts,
                               seq++});
                        }
                        if (snap.samples.size() == 1) {
                          snap.single_sample_fallback = true;
                        }
                        for (const auto& eip : nr.conc.extra_ips) {
                          if (std::find(snap.extra_ips.begin(),
                                        snap.extra_ips.end(),
                                        eip) == snap.extra_ips.end() &&
                              snap.extra_ips.size() < 15) {
                            snap.extra_ips.push_back(eip);
                          }
                        }
                        added_or_promoted = true;
                        break;
                      }
                    }
                  }
                }
                g_slist_free_full(
                    locals,
                    reinterpret_cast<GDestroyNotify>(nice_candidate_free));
                MaybeFlushPendingPortMapping();
                std::vector<std::string> discovered_ips;
                for (const auto& nr : reachable_nics) {
                  if (nr.conc.best_mapped.valid()) {
                    discovered_ips.push_back(nr.conc.best_mapped.ip);
                  }
                  for (const auto& eip : nr.conc.extra_ips) {
                    discovered_ips.push_back(eip);
                  }
                }
                NotifyAuxEgressDiscovered(reachable_nics.size(),
                                          discovered_ips);
                if (added_or_promoted) {
                  punch_mapping_updated_ = true;
                  MaybeStartPunch();
                }
              });
            }

            LOG_INFO(
                "ICE multi-NIC concurrent STUN probe: nics={} best_ip={} "
                "reachable=true responses={} varies={} elapsed_ms={} "
                "extra_ips={} vpn_promoted={}",
                nic_results.size(), local_ip, best_conc.observations.size(),
                best_conc.mapping_varies_by_dest, best_conc.elapsed_ms,
                best_conc.extra_ips.size(), promoted_vpn_tunnel);
            (void)promoted_vpn_tunnel;
          } else {
            LOG_INFO(
                "ICE multi-NIC concurrent STUN probe: nics={} reachable=false "
                "(local_udp_blocked={} transient_aux_timeout={})",
                nic_results.size(), mark_udp_blocked, !mark_udp_blocked);
          }
        }
      }
    }
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    std::set<std::string> step_probed_ips;
    auto run_cross_socket_probes = [&](bool fast_pass) {
      struct StepTarget {
        std::string ip;
        uint16_t ref_port = 0;
        bool single_stun = false;
        CrossSocketStepResult res;
      };
      std::vector<StepTarget> targets;
      if (!nic_results.empty()) {
        for (const auto& nr : nic_results) {
          if (!nr.conc.udp_reachable || step_probed_ips.count(nr.ip) > 0)
            continue;
          const bool is_single = (nr.conc.observations.size() == 1);
          const bool needs_step =
              is_single || nr.conc.mapping_varies_by_dest ||
              !nr.conc.extra_ips.empty() ||
              (!fast_pass && nr.ip == local_ip &&
               (observed_nat == NatType::RandomSymmetric ||
                observed_nat == NatType::LinearSymmetric));
          if (!needs_step) continue;
          const uint16_t rport =
              is_single
                  ? 0
                  : (nr.conc.best_mapped.valid() ? nr.conc.best_mapped.port
                                                 : (nr.ip == local_ip
                                                        ? conc_ref_port
                                                        : 0));
          targets.push_back({nr.ip, rport, is_single, {}});
        }
      } else if (!local_ip.empty() && step_probed_ips.count(local_ip) == 0) {
        const bool is_single = (conc_responses == 1);
        if (is_single || !fast_pass) {
          targets.push_back(
              {local_ip, is_single ? uint16_t{0} : conc_ref_port, is_single, {}});
        }
      }
      if (targets.empty()) return;

      auto probe_one = [&](size_t idx) {
        if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_)
          return;
        targets[idx].res = ProbeCrossSocketStep(
            udp_servers, targets[idx].ref_port, targets[idx].ip, 450,
            &aux_probe_cancelled_);
      };
      if (targets.size() == 1) {
        probe_one(0);
      } else {
        std::vector<std::thread> workers;
        workers.reserve(targets.size());
        for (size_t i = 0; i < targets.size(); ++i) {
          workers.emplace_back(probe_one, i);
        }
        for (auto& w : workers) {
          if (w.joinable()) w.join();
        }
      }
      if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
        return;
      }

      bool any_promoted = false;
      for (const auto& t : targets) {
        step_probed_ips.insert(t.ip);
        const auto& step_res = t.res;
        if (!step_res.confirmed) continue;
        if (!step_res.samples.empty() && step_res.samples.back().valid()) {
          if (t.ip == local_ip || local_ip.empty()) {
            fresh_mapped_port_.store(step_res.samples.back().port,
                                     std::memory_order_release);
          }
        } else if (t.ip == local_ip) {
          if (const auto fresh = RefreshFreshMappedEndpoint(
                  udp_servers, t.ip, 400, &aux_probe_cancelled_);
              fresh && fresh->valid()) {
            fresh_mapped_port_.store(fresh->port, std::memory_order_release);
          }
        }
        const ConcurrentStunProbeResult* conc_ptr = nullptr;
        for (const auto& nr : nic_results) {
          if (nr.ip == t.ip) {
            conc_ptr = &nr.conc;
            break;
          }
        }
        bool promoted_this_target = false;
        bool matched_any_snapshot = false;
        bool all_matched_cone = true;
        {
          std::lock_guard<std::mutex> lock(nat_mutex_);
          for (auto& [k, snap] : punch_snapshots_) {
            if (snap.addr_family != 4 || k.rfind("portmap/", 0) == 0) continue;
            if (!t.ip.empty() && snap.local_ip != t.ip) continue;
            matched_any_snapshot = true;
            const bool snap_is_cone =
                !snap.samples.empty() &&
                IsConfirmedStableConeSnapshot(snap,
                                              snap.samples.back().mapped_ip);
            if (!snap_is_cone) all_matched_cone = false;
            if (ShouldPromoteCrossSocketLinear(step_res, t.single_stun,
                                               conc_ptr, snap,
                                               cached_profile)) {
              snap.cross_socket_linear_confirmed = true;
              snap.cross_socket_step = step_res.port_step;
              snap.cross_socket_jitter = step_res.port_jitter;
              any_promoted = true;
              promoted_this_target = true;
            }
            for (const auto& sample : step_res.samples) {
              if (!sample.valid() || !IsPublicIpv4ForPrediction(sample.ip))
                continue;
              if (!snap.samples.empty() &&
                  snap.samples.front().mapped_ip == sample.ip)
                continue;
              if (std::find(snap.extra_ips.begin(), snap.extra_ips.end(),
                            sample.ip) == snap.extra_ips.end() &&
                  snap.extra_ips.size() < 15) {
                snap.extra_ips.push_back(sample.ip);
              }
            }
          }
          if (!matched_any_snapshot) {
            all_matched_cone = false;
            PunchMappingSnapshot probe_snap;
            probe_snap.local_ip = t.ip;
            probe_snap.addr_family = 4;
            promoted_this_target = ShouldPromoteCrossSocketLinear(
                step_res, t.single_stun, conc_ptr, probe_snap, cached_profile);
          }
          if (!all_matched_cone && !t.ip.empty() && !step_res.samples.empty() &&
              step_res.samples.back().valid()) {
            fresh_mapped_ports_by_ip_[t.ip] = step_res.samples.back().port;
          }
        }
        if (promoted_this_target &&
            (t.ip == local_ip || live_profile.nat_type.empty())) {
          live_profile.nat_type = "linear-symmetric";
          live_profile.port_step = step_res.port_step;
          live_profile.port_jitter = step_res.port_jitter;
          std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
          cached_p2p_diag_.local_nat_type = "linear-symmetric";
          cached_p2p_diag_.local_nat_step = step_res.port_step;
        }
        for (const auto& sample : step_res.samples) {
          if (sample.valid() && IsPublicIpv4ForPrediction(sample.ip) &&
              std::find(live_profile.known_egress_ips.begin(),
                        live_profile.known_egress_ips.end(),
                        sample.ip) == live_profile.known_egress_ips.end() &&
              live_profile.known_egress_ips.size() < 16) {
            live_profile.known_egress_ips.push_back(sample.ip);
          }
        }
        LOG_INFO(
            "ICE cross-socket step probe: local_ip={} confirmed={} linear={} "
            "promoted={} port_preserving={} step={} jitter={} samples={}",
            t.ip, step_res.confirmed, step_res.linear, promoted_this_target,
            step_res.port_preserving, step_res.port_step, step_res.port_jitter,
            step_res.samples.size());
      }
      if (any_promoted) {
        DispatchIceCallback([this] {
          punch_mapping_updated_ = true;
          MaybeStartPunch();
        });
      }
    };
    // 0b. Enterprise single-STUN fast path: when any reachable NIC only saw 1
    // STUN server respond (meaning ProbeStunConcurrent already waited 1.5s and
    // libnice same-socket STUN gathering has finished), run cross-socket step
    // probing concurrently across ALL symmetric/multi-egress/single-STUN NICs
    // and enable single-sample fallback BEFORE slower TCP STUN / NAT filter
    // timeouts so Punch v2 starts immediately once DTLS finishes.
    bool any_single_stun = (udp_ok && conc_responses == 1);
    for (const auto& nr : nic_results) {
      if (nr.conc.udp_reachable && nr.conc.observations.size() == 1) {
        any_single_stun = true;
        break;
      }
    }
    if (any_single_stun && !udp_servers.empty()) {
      run_cross_socket_probes(/*fast_pass=*/true);
      if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_) {
        bool enabled_single_sample = false;
        {
          std::lock_guard<std::mutex> lock(nat_mutex_);
          for (auto& [_, snap] : punch_snapshots_) {
            if (snap.addr_family == 4 && snap.samples.size() == 1) {
              snap.single_sample_fallback = true;
              enabled_single_sample = true;
            }
          }
        }
        if (enabled_single_sample) {
          DispatchIceCallback([this] {
            punch_mapping_updated_ = true;
            MaybeStartPunch();
          });
        }
      }
    }
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    // 1. Gap 1: TCP STUN probe (SO_REUSEADDR/SO_REUSEPORT) — run BEFORE
    // slower captive-portal / DNS checks so TCP simultaneous open is ready
    // immediately whenever UDP is blocked.
    if (!tcp_servers.empty() && !ipv6_only_host) {
      const auto tcp_res = ProbeTcpStun(tcp_servers, local_ip, 0, 1800,
                                        &aux_probe_cancelled_);
      if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_) {
        {
          std::lock_guard<std::mutex> lock(tcp_punch_mutex_);
          local_tcp_stun_ = tcp_res;
        }
        {
          std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
          cached_p2p_diag_.tcp_nat_type = TcpNatTypeName(tcp_res.nat_type);
          cached_p2p_diag_.tcp_nat_step = tcp_res.port_step;
        }
        LOG_INFO(
            "ICE TCP STUN probe: nat={} step={} local={}:{} mapped={}:{} "
            "extra_ips={}",
            TcpNatTypeName(tcp_res.nat_type), tcp_res.port_step,
            tcp_res.local_ip, tcp_res.local_port, tcp_res.mapped_ip,
            tcp_res.mapped_port, tcp_res.extra_ips.size());
        if (tcp_res.mapped_port != 0 &&
            tcp_res.nat_type != TcpNatType::Blocked) {
          std::vector<std::string> tcp_egress_ips;
          auto collect_tcp_ip = [&](const std::string& eip) {
            if (!IsPublicIpv4ForPrediction(eip)) return;
            if (std::find(tcp_egress_ips.begin(), tcp_egress_ips.end(), eip) ==
                tcp_egress_ips.end()) {
              tcp_egress_ips.push_back(eip);
            }
          };
          collect_tcp_ip(tcp_res.mapped_ip);
          for (const auto& eip : tcp_res.extra_ips) {
            collect_tcp_ip(eip);
          }
          if (!tcp_egress_ips.empty()) {
            const std::string owner_ip =
                !tcp_res.local_ip.empty() ? tcp_res.local_ip : local_ip;
            for (const auto& eip : tcp_egress_ips) {
              if (live_profile.known_egress_ips.size() < 16u &&
                  std::find(live_profile.known_egress_ips.begin(),
                            live_profile.known_egress_ips.end(),
                            eip) == live_profile.known_egress_ips.end()) {
                live_profile.known_egress_ips.push_back(eip);
              }
            }
            std::lock_guard<std::mutex> lock(nat_mutex_);
            if (!owner_ip.empty()) {
              auto& cached_extras = aux_extra_ips_by_ip_[owner_ip];
              for (const auto& eip : tcp_egress_ips) {
                if (cached_extras.size() < 16u &&
                    std::find(cached_extras.begin(), cached_extras.end(),
                              eip) == cached_extras.end()) {
                  cached_extras.push_back(eip);
                }
              }
            }
            for (auto& [k, snap] : punch_snapshots_) {
              if (snap.addr_family != 4 || k.rfind("portmap/", 0) == 0) {
                continue;
              }
              if (!owner_ip.empty() && snap.local_ip != owner_ip) continue;
              for (const auto& eip : tcp_egress_ips) {
                if (!snap.samples.empty() &&
                    snap.samples.front().mapped_ip == eip) {
                  continue;
                }
                if (snap.extra_ips.size() < 15u &&
                    std::find(snap.extra_ips.begin(), snap.extra_ips.end(),
                              eip) == snap.extra_ips.end()) {
                  snap.extra_ips.push_back(eip);
                }
              }
            }
          }
          DispatchIceCallback([this, tcp_egress_ips = std::move(tcp_egress_ips)] {
            MaybeFlushPendingPortMapping();
            NotifyAuxEgressDiscovered(0, tcp_egress_ips);
            const int64_t now_ms = g_get_monotonic_time() / 1000;
            if (peer_udp_blocked_.load(std::memory_order_acquire) &&
                !advertised_tcp_info_in_punch_ && punch_runtime_) {
              LaunchRepunchWithCurrentSnapshots("tcp-info-ready");
              return;
            }
            if (local_udp_blocked_.load(std::memory_order_acquire) ||
                peer_udp_blocked_.load(std::memory_order_acquire)) {
              const bool both_blocked =
                  local_udp_blocked_.load(std::memory_order_acquire) &&
                  peer_udp_blocked_.load(std::memory_order_acquire);
              ArmUdpBlockedTcpFallback(now_ms, both_blocked);
            }
            MaybeStartPunch();
          });
        } else {
          // Enterprise firewall fallback: if dedicated TCP STUN failed, harvest
          // any public IPv4 srflx/tcp-pass local candidate gathered by libnice.
          DispatchIceCallback([this] {
            if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
            GSList* locals =
                nice_agent_get_local_candidates(agent_, stream_id_, 1);
            TcpStunProbeResult fallback;
            for (GSList* item = locals; item; item = item->next) {
              const auto* c = static_cast<NiceCandidate*>(item->data);
              if (c->type != NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE) continue;
              if (c->transport != NICE_CANDIDATE_TRANSPORT_TCP_PASSIVE &&
                  c->transport != NICE_CANDIDATE_TRANSPORT_TCP_SO &&
                  c->transport != NICE_CANDIDATE_TRANSPORT_TCP_ACTIVE)
                continue;
              char mapped_ip[NICE_ADDRESS_STRING_LEN] = {};
              nice_address_to_string(&c->addr, mapped_ip);
              const uint16_t mapped_port = nice_address_get_port(&c->addr);
              if (!IsPublicIpv4ForPrediction(mapped_ip) || mapped_port == 0)
                continue;
              if (fallback.mapped_port == 0) {
                char base_ip[NICE_ADDRESS_STRING_LEN] = {};
                if (nice_address_is_valid(&c->base_addr)) {
                  nice_address_to_string(&c->base_addr, base_ip);
                  fallback.local_ip = base_ip;
                  fallback.local_port = nice_address_get_port(&c->base_addr);
                }
                fallback.mapped_ip = mapped_ip;
                fallback.mapped_port = mapped_port;
                fallback.nat_type = TcpNatType::Unknown;
              } else if (fallback.mapped_ip != mapped_ip &&
                         std::find(fallback.extra_ips.begin(),
                                   fallback.extra_ips.end(),
                                   mapped_ip) == fallback.extra_ips.end() &&
                         fallback.extra_ips.size() < 15) {
                fallback.extra_ips.push_back(mapped_ip);
              }
            }
            g_slist_free_full(
                locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
            if (fallback.mapped_port != 0 && fallback.local_port != 0) {
              {
                std::lock_guard<std::mutex> lock(tcp_punch_mutex_);
                if (local_tcp_stun_.mapped_port == 0 ||
                    local_tcp_stun_.nat_type == TcpNatType::Blocked) {
                  local_tcp_stun_ = fallback;
                }
              }
              {
                std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
                if (cached_p2p_diag_.tcp_nat_type.empty() ||
                    cached_p2p_diag_.tcp_nat_type == "blocked") {
                  cached_p2p_diag_.tcp_nat_type = "srflx-fallback";
                }
              }
              LOG_INFO(
                  "ICE TCP STUN fallback from libnice srflx/tcp: local={}:{} "
                  "mapped={}:{} extra_ips={}",
                  fallback.local_ip, fallback.local_port, fallback.mapped_ip,
                  fallback.mapped_port, fallback.extra_ips.size());
              MaybeStartPunch();
            }
          });
        }
      }
    }
    aux_stun_egress_ready_.store(true, std::memory_order_release);
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    // 1a. Unprivileged ICMP Time-Exceeded NAT depth calibration:
    // Run BEFORE NAT hairpinning so multi-probe hairpin ICMP Port-Unreachable
    // bursts cannot exhaust the outer NAT's icmp_ratelimit token bucket before
    // TTL-stepped Time-Exceeded replies are collected.
    if (!udp_servers.empty() && !ipv6_only_host &&
        !aux_probe_cancelled_.load(std::memory_order_acquire) && !destroyed_) {
      const auto depth =
          ProbeNatDepth(udp_servers, local_ip, 10, 600, &aux_probe_cancelled_);
      if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_ && depth.nat_hops > 0) {
        detected_nat_hops_.store(depth.nat_hops, std::memory_order_release);
        live_profile.detected_nat_hops = depth.nat_hops;
        if (depth.double_nat) {
          double_nat_detected_.store(true, std::memory_order_release);
          live_profile.double_nat = true;
        }
        {
          std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
          cached_p2p_diag_.detected_nat_hops = depth.nat_hops;
        }
        LOG_INFO(
            "ICE ICMP NAT depth probe: local_ip={} nat_hops={} double_nat={} "
            "rec_ttl={}",
            local_ip, depth.nat_hops, depth.double_nat,
            depth.recommended_low_ttl);
      }
    }
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    // 1a-bis. NAT Hairpinning (Loopback) self-test so same-NAT peers can
    // avoid wasting punch budget on dead self-hairpinning paths.
    if (udp_ok && !ipv6_only_host && !udp_servers.empty()) {
      const auto hp = ProbeNatHairpinning(udp_servers, local_ip, 500,
                                          &aux_probe_cancelled_);
      if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_ && hp.state != HairpinState::Unknown) {
        const int8_t val =
            (hp.state == HairpinState::Supported) ? static_cast<int8_t>(1)
                                                  : static_cast<int8_t>(0);
        hairpin_state_.store(val, std::memory_order_release);
        {
          std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
          cached_p2p_diag_.hairpin_supported = val;
        }
        LOG_INFO("ICE NAT hairpinning probe: local_ip={} state={} rtt_ms={}",
                 local_ip, HairpinStateName(hp.state), hp.rtt_ms);
      }
    }
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    // 1b. When IPv4 UDP is completely unreachable, probe for Captive Portal
    // (hotel/airport WiFi) and check configured TCP STUN endpoints rather than
    // hardcoded external TCP:53 DNS targets (which falsely kill enterprise/v6).
    if (mark_udp_blocked && !ipv6_only_host) {
      const auto cp = ProbeCaptivePortal({}, 1500, &aux_probe_cancelled_);
      if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_ && cp.state == CaptivePortalState::Detected) {
        {
          std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
          cached_p2p_diag_.captive_portal_detected = true;
        }
        LOG_WARN(
            "ICE Captive Portal detected (HTTP {} redirect='{}'): UDP P2P "
            "likely intercepted by portal authentication",
            cp.http_status, cp.redirect_location);
      }
      const auto fw_cfg = FirewallProbeConfig::FromEnvironment();
      if (punch_config_.firewall_probe_enabled && fw_cfg.enabled &&
          !aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_) {
        std::vector<FirewallProbeTarget> targets = fw_cfg.targets;
        if (targets.empty()) {
          const size_t max_tcp = std::min<size_t>(tcp_servers.size(), 3u);
          for (size_t i = 0; i < max_tcp; ++i) {
            if (!tcp_servers[i].host.empty() && tcp_servers[i].port != 0) {
              targets.push_back({tcp_servers[i].host, tcp_servers[i].port});
            }
          }
        }
        if (!targets.empty()) {
          size_t reachable = 0;
          size_t timed_out = 0;
          const uint32_t probe_to =
              std::min<uint32_t>(fw_cfg.timeout_ms, 1500u);
          for (const auto& target : targets) {
            if (aux_probe_cancelled_.load(std::memory_order_acquire) ||
                destroyed_)
              break;
            bool refused = false;
            if (PunchFirewallProbe::ProbeSingleTarget(local_ip, target,
                                                      probe_to, nullptr,
                                                      &refused)) {
              ++reachable;
            } else if (!refused) {
              ++timed_out;
            }
          }
          if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
              !destroyed_ && reachable == 0 && timed_out == targets.size()) {
            {
              std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
              cached_p2p_diag_.punch_firewall_blocked = true;
              if (cached_p2p_diag_.punch_stage.empty()) {
                cached_p2p_diag_.punch_stage = "firewall-blocked";
              }
            }
            LOG_WARN(
                "ICE firewall probe (UDP-blocked path): all {} TCP targets "
                "timed out",
                targets.size());
          }
        }
      }
    }
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    // 2. Gap 5: RFC 5780 CHANGE-REQUEST filtering detection.
    if (udp_ok && !udp_servers.empty()) {
      const auto filter_res =
          ProbeNatFilter(udp_servers, local_ip, 500, &aux_probe_cancelled_);
      if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_) {
        if (filter_res.mapped.valid()) {
          fresh_mapped_port_.store(filter_res.mapped.port,
                                   std::memory_order_release);
        }
        if (filter_res.filter != NatFilterType::Unknown) {
          {
            std::lock_guard<std::mutex> lock(nat_mutex_);
            for (auto& [_, snap] : punch_snapshots_) {
              if (local_ip.empty() || snap.local_ip == local_ip) {
                snap.nat_filter = filter_res.filter;
              }
            }
          }
          {
            live_profile.nat_filter = NatFilterTypeName(filter_res.filter);
            std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
            cached_p2p_diag_.local_nat_filter =
                NatFilterTypeName(filter_res.filter);
          }
          LOG_INFO("ICE NAT filter probe: local_ip={} filter={}", local_ip,
                   NatFilterTypeName(filter_res.filter));
        }
      }
    }
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    // 3. Gap 3: Multi-STUN symmetric NAT cross-socket step confirmation runs
    // after libnice's own STUN gathering and NAT filter probing so it never
    // injects concurrent port allocation jitter into same-socket STUN samples.
    if (udp_ok && !udp_servers.empty()) {
      run_cross_socket_probes(/*fast_pass=*/false);
    }
    // Persist learned gateway NAT profile for zero-cold-start future sessions.
    if (!aux_probe_cancelled_.load(std::memory_order_acquire) && !destroyed_ &&
        !live_profile.fingerprint.empty()) {
      if (double_nat_detected_.load(std::memory_order_acquire)) {
        live_profile.double_nat = true;
      }
      if (live_profile.nat_type.empty()) {
        std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
        if (!cached_p2p_diag_.local_nat_type.empty() &&
            cached_p2p_diag_.local_nat_type != "unknown") {
          live_profile.nat_type = cached_p2p_diag_.local_nat_type;
          if (live_profile.port_step == 0 &&
              cached_p2p_diag_.local_nat_step != 0) {
            live_profile.port_step = cached_p2p_diag_.local_nat_step;
          }
        }
      }
      if (!live_profile.working_stun_servers.empty() ||
          !live_profile.known_egress_ips.empty() ||
          live_profile.detected_nat_hops > 0 || !live_profile.nat_type.empty() ||
          !live_profile.nat_filter.empty()) {
        NatProfileCache::Shared().MergeAndStore(live_profile, now_unix_ms());
      }
    }
    // Final pass: if any single-sample IPv4 snapshot arrived while aux probes
    // were running (e.g., corporate firewall blocking third-party STUN), mark
    // it eligible for conservative Punch v2 participation and wake MaybeStartPunch.
    if (!aux_probe_cancelled_.load(std::memory_order_acquire) && !destroyed_) {
      bool woke = false;
      if (udp_ok || !mark_udp_blocked) {
        std::lock_guard<std::mutex> lock(nat_mutex_);
        for (auto& [_, snap] : punch_snapshots_) {
          if (snap.addr_family == 4 && snap.samples.size() == 1 &&
              !snap.single_sample_fallback) {
            snap.single_sample_fallback = true;
            woke = true;
          }
        }
      } else {
        // Wake PunchTickStatic when STUN ports were blocked so host-backed
        // DPI-resistant encrypted punching can run if peer has public UDP.
        woke = true;
      }
      if (woke) {
        aux_probe_done_.store(true, std::memory_order_release);
        DispatchIceCallback([this] {
          MaybeFlushPendingPortMapping();
          punch_mapping_updated_ = true;
          MaybeStartPunch();
        });
      }
    }
  });
}

void IceAgent::ArmUdpBlockedTcpFallback(int64_t now_ms, bool immediate) {
  if (!gcontext_ || !g_main_context_is_owner(gcontext_)) return;
  if (destroyed_ || send_disabled_ || tcp_punch_attempted_.load()) return;
  if (immediate) {
    udp_blocked_tcp_trigger_ms_ = now_ms;
    MaybeStartTcpPunchFallback();
    return;
  }
  const int64_t target_ms = now_ms + kUdpBlockedTcpParallelDelayMs;
  if (udp_blocked_tcp_trigger_ms_ == 0 ||
      target_ms < udp_blocked_tcp_trigger_ms_) {
    udp_blocked_tcp_trigger_ms_ = target_ms;
    LOG_INFO(
        "ICE UDP-blocked parallel TCP-SO fallback armed (+{}ms head-start "
        "for 0-STUN UDP, local_blocked={} peer_blocked={})",
        kUdpBlockedTcpParallelDelayMs,
        local_udp_blocked_.load(std::memory_order_acquire),
        peer_udp_blocked_.load(std::memory_order_acquire));
  }
}

void IceAgent::MaybeTickUdpBlockedTcpFallback(int64_t now_ms) {
  if (!gcontext_ || !g_main_context_is_owner(gcontext_)) return;
  if (udp_blocked_tcp_trigger_ms_ <= 0 || now_ms < udp_blocked_tcp_trigger_ms_)
    return;
  if (destroyed_ || send_disabled_ || tcp_punch_attempted_.load()) {
    udp_blocked_tcp_trigger_ms_ = 0;
    return;
  }
  if (on_direct_p2p_) {
    // 0-STUN UDP (e.g. S29) already succeeded before the 1.5s deadline!
    udp_blocked_tcp_trigger_ms_ = 0;
    return;
  }
  udp_blocked_tcp_trigger_ms_ = 0;
  MaybeStartTcpPunchFallback();
}

void IceAgent::MaybeStartTcpPunchFallback() {
  if (!gcontext_ || !g_main_context_is_owner(gcontext_)) return;
  if (destroyed_ || send_disabled_ || !agent_ || !stream_id_ ||
      relay_fallback_mode_.load(std::memory_order_acquire) != 0 ||
      nice_agent_punch_get_v2_abi() < 3)
    return;
  // Never start TCP P2P fallback if direct P2P is already selected.
  NiceCandidate *local = nullptr, *remote = nullptr;
  if (nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) &&
      local && remote && local->type != NICE_CANDIDATE_TYPE_RELAYED &&
      remote->type != NICE_CANDIDATE_TYPE_RELAYED) {
    return;
  }
  TcpStunProbeResult local_tcp;
  std::optional<PunchTcpHelloInfo> remote_tcp;
  {
    std::lock_guard<std::mutex> lock(tcp_punch_mutex_);
    local_tcp = local_tcp_stun_;
    remote_tcp = remote_tcp_info_;
  }
  if (local_tcp.local_port == 0 || local_tcp.nat_type == TcpNatType::Blocked) {
    GSList* locals = nice_agent_get_local_candidates(agent_, stream_id_, 1);
    for (GSList* item = locals; item; item = item->next) {
      const auto* c = static_cast<NiceCandidate*>(item->data);
      if (c->type != NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE) continue;
      if (c->transport != NICE_CANDIDATE_TRANSPORT_TCP_PASSIVE &&
          c->transport != NICE_CANDIDATE_TRANSPORT_TCP_SO &&
          c->transport != NICE_CANDIDATE_TRANSPORT_TCP_ACTIVE)
        continue;
      char mapped_ip[NICE_ADDRESS_STRING_LEN] = {};
      nice_address_to_string(&c->addr, mapped_ip);
      const uint16_t mapped_port = nice_address_get_port(&c->addr);
      if (!IsPublicIpv4ForPrediction(mapped_ip) || mapped_port == 0) continue;
      char base_ip[NICE_ADDRESS_STRING_LEN] = {};
      if (nice_address_is_valid(&c->base_addr)) {
        nice_address_to_string(&c->base_addr, base_ip);
        local_tcp.local_ip = base_ip;
        local_tcp.local_port = nice_address_get_port(&c->base_addr);
      }
      local_tcp.mapped_ip = mapped_ip;
      local_tcp.mapped_port = mapped_port;
      local_tcp.nat_type = TcpNatType::Unknown;
      break;
    }
    g_slist_free_full(locals,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  }
  if (!remote_tcp || !remote_tcp->valid()) {
    PunchTcpHelloInfo synthesized;
    GSList* remotes = nice_agent_get_remote_candidates(agent_, stream_id_, 1);
    for (GSList* item = remotes; item; item = item->next) {
      const auto* c = static_cast<NiceCandidate*>(item->data);
      if (c->type != NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE &&
          c->type != NICE_CANDIDATE_TYPE_PEER_REFLEXIVE)
        continue;
      if (c->transport != NICE_CANDIDATE_TRANSPORT_TCP_PASSIVE &&
          c->transport != NICE_CANDIDATE_TRANSPORT_TCP_SO)
        continue;
      char rip[NICE_ADDRESS_STRING_LEN] = {};
      nice_address_to_string(&c->addr, rip);
      const uint16_t rport = nice_address_get_port(&c->addr);
      if (!IsPublicIpv4ForPrediction(rip) || rport == 0) continue;
      if (!synthesized.valid()) {
        synthesized.ip = rip;
        synthesized.port = rport;
        synthesized.nat_type = TcpNatType::Unknown;
      } else if (synthesized.ip != rip &&
                 std::find(synthesized.extra_ips.begin(),
                           synthesized.extra_ips.end(),
                           rip) == synthesized.extra_ips.end() &&
                 synthesized.extra_ips.size() < 15) {
        synthesized.extra_ips.push_back(rip);
      }
    }
    g_slist_free_full(remotes,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    if (synthesized.valid()) {
      remote_tcp = std::move(synthesized);
    }
  }
  if (!remote_tcp || !remote_tcp->valid() || local_tcp.local_port == 0 ||
      local_tcp.nat_type == TcpNatType::Blocked) {
    return;
  }
  if (tcp_punch_attempted_.exchange(true)) return;

  punch::Keys keys;
  punch::Id generation{};
  const bool standalone = ShouldStartStandalonePunch();
  const bool keys_ok = standalone ? ExportStandalonePunchKeys(keys, generation)
                                  : ExportPunchKeys(keys, generation);
  if (!keys_ok) {
    tcp_punch_attempted_.store(false, std::memory_order_release);
    return;
  }

  TcpPunchConfig cfg;
  cfg.offer = punch_offer_peer_;
  cfg.local_ip = local_tcp.local_ip;
  cfg.local_port = local_tcp.local_port;
  std::vector<std::string> local_ips;
  if (!local_tcp.local_ip.empty()) {
    local_ips.push_back(local_tcp.local_ip);
  }
  if (IsAllowedPunchTargetIp(remote_tcp->ip, local_ips,
                             /*allow_same_lan=*/true)) {
    cfg.peer_endpoints.push_back({remote_tcp->ip, remote_tcp->port});
  }
  for (const auto& eip : remote_tcp->extra_ips) {
    if (!eip.empty() && eip != remote_tcp->ip && IsPublicAddressForPunch(eip)) {
      cfg.peer_endpoints.push_back({eip, remote_tcp->port});
    }
  }
  if (cfg.peer_endpoints.empty()) {
    tcp_punch_attempted_.store(false, std::memory_order_release);
    return;
  }
  cfg.keys = keys;
  cfg.generation = generation;
  cfg.timeout_ms = 8000;
  cfg.retry_interval_ms = 80;
  cfg.enable_listener = true;
  cfg.peer_port_step = remote_tcp->port_step;
  // Keep TCP low-TTL pre-warm disabled by default: stateful nf_conntrack_tcp
  // NATs lock SYN_SENT to the first ISN and reject retries with a new ISN as
  // INVALID (bypassing SNAT). UDP low-TTL pre-warm remains enabled via ABI=5.
  cfg.enable_low_ttl_prewarm = false;
  cfg.low_ttl_hops = static_cast<uint8_t>(punch_config_.low_ttl_hops);
  const uint32_t ctrl_rtt =
      last_punch_control_rtt_ms_.load(std::memory_order_acquire);
  cfg.estimated_rtt_ms = ctrl_rtt;
  cfg.start_delay_ms =
      (punch_offer_peer_ && ctrl_rtt >= 4)
          ? std::min<uint32_t>(ctrl_rtt / 2u, 500u)
          : 0u;

  {
    std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
    cached_p2p_diag_.punch_stage = "tcp-punching";
    if (cfg.start_delay_ms > 0 && cached_p2p_diag_.punch_rtt_sync_ms == 0) {
      cached_p2p_diag_.punch_rtt_sync_ms = cfg.start_delay_ms;
    }
  }
  LOG_INFO(
      "ICE TCP P2P fallback start: session={:016x} local={}:{} "
      "peer={}:{} peer_endpoints={} step={} low_ttl={} sync_ms={}",
      punch_log_id_.load(), cfg.local_ip, cfg.local_port, remote_tcp->ip,
      remote_tcp->port, cfg.peer_endpoints.size(), cfg.peer_port_step,
      cfg.enable_low_ttl_prewarm ? cfg.low_ttl_hops : 0, cfg.start_delay_ms);

  if (!tcp_punch_engine_) {
    tcp_punch_engine_ = std::make_unique<TcpPunchEngine>();
  }
  tcp_punch_running_.store(true, std::memory_order_release);
  const bool started = tcp_punch_engine_->Start(
      cfg, [this](TcpPunchResult res) {
        tcp_punch_running_.store(false, std::memory_order_release);
        if (!res.connected || res.fd < 0) {
          LOG_DEBUG("ICE TCP P2P fallback finished without connection: {}",
                    res.error);
          if (res.fd >= 0) CloseTcpPunchFd(res.fd);
          return;
        }
        if (destroyed_ || send_disabled_) {
          CloseTcpPunchFd(res.fd);
          return;
        }
        const int fd = res.fd;
        const std::string remote_ip = res.remote_ip;
        const uint16_t remote_port = res.remote_port;
        const bool via_accept = res.via_accept;
        DispatchIceCallback([this, fd, remote_ip, remote_port, via_accept]() {
          int owned_fd = fd;
          if (destroyed_ || send_disabled_ || !agent_ || !stream_id_ ||
              relay_fallback_mode_.load(std::memory_order_acquire) != 0) {
            CloseTcpPunchFd(owned_fd);
            return;
          }
          NiceAddress raddr{};
          nice_address_init(&raddr);
          if (!nice_address_set_from_string(&raddr, remote_ip.c_str())) {
            CloseTcpPunchFd(owned_fd);
            return;
          }
          nice_address_set_port(&raddr, remote_port);
          const gboolean promoted = nice_agent_punch_promote_tcp_fd(
              agent_, stream_id_, 1, owned_fd, &raddr);
          if (!promoted) {
            LOG_WARN(
                "ICE TCP P2P promote_tcp_fd rejected for {}:{} (via_accept={})",
                remote_ip, remote_port, via_accept);
            CloseTcpPunchFd(owned_fd);
            return;
          }
          LOG_INFO(
              "ICE TCP P2P promoted socket to libnice TCP_SO: peer={}:{} "
              "via_accept={}",
              remote_ip, remote_port, via_accept);
          std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
          cached_p2p_diag_.punch_stage = "tcp-promoted";
        });
      });
  if (!started) {
    tcp_punch_running_.store(false, std::memory_order_release);
    tcp_punch_attempted_.store(false, std::memory_order_release);
  }
}

void IceAgent::RefreshCachedPunchDiagnosticsLocked() {
  if (!punch_runtime_) return;
  const auto diag = punch_runtime_->Diagnostics(g_get_monotonic_time() / 1000);
  std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
  if (!diag.local_nat_type.empty())
    cached_p2p_diag_.local_nat_type = diag.local_nat_type;
  if (!diag.remote_nat_type.empty())
    cached_p2p_diag_.remote_nat_type = diag.remote_nat_type;
  if (diag.local_nat_step != 0)
    cached_p2p_diag_.local_nat_step = diag.local_nat_step;
  if (diag.remote_nat_step != 0)
    cached_p2p_diag_.remote_nat_step = diag.remote_nat_step;
  if (!diag.local_nat_filter.empty())
    cached_p2p_diag_.local_nat_filter = diag.local_nat_filter;
  if (!diag.strategy.empty()) cached_p2p_diag_.punch_strategy = diag.strategy;
  if (!diag.stage.empty()) {
    const bool keep_tcp_stage =
        cached_p2p_diag_.punch_stage == "tcp-punching" ||
        cached_p2p_diag_.punch_stage == "tcp-promoted" ||
        cached_p2p_diag_.punch_stage == "tcp-direct";
    if (!keep_tcp_stage || diag.stage == "direct") {
      cached_p2p_diag_.punch_stage = diag.stage;
    }
  }
  if (diag.epoch > 0) cached_p2p_diag_.punch_epoch = diag.epoch;
  cached_p2p_diag_.punch_elapsed_ms = diag.elapsed_ms;
  cached_p2p_diag_.punch_firewall_blocked = diag.firewall_blocked;
  if (diag.multi_egress_ip_count > cached_p2p_diag_.multi_egress_ip_count)
    cached_p2p_diag_.multi_egress_ip_count = diag.multi_egress_ip_count;
  if (diag.low_ttl_prewarm_packets > cached_p2p_diag_.low_ttl_prewarm_packets)
    cached_p2p_diag_.low_ttl_prewarm_packets = diag.low_ttl_prewarm_packets;
  if (diag.rtt_sync_ms > 0)
    cached_p2p_diag_.punch_rtt_sync_ms = diag.rtt_sync_ms;
  if (!diag.port_band_hint.empty())
    cached_p2p_diag_.port_band_hint = diag.port_band_hint;
  if (diag.inband_addr_echo_rx > cached_p2p_diag_.inband_addr_echo_rx)
    cached_p2p_diag_.inband_addr_echo_rx = diag.inband_addr_echo_rx;
  if (!diag.inband_observed_endpoint.empty())
    cached_p2p_diag_.inband_observed_endpoint = diag.inband_observed_endpoint;
  const uint32_t ctrl_rtt = punch_runtime_->control_rtt_ms();
  if (ctrl_rtt > 0) {
    last_punch_control_rtt_ms_.store(ctrl_rtt, std::memory_order_release);
  }
}

IceP2pDiagnostics IceAgent::GetP2pDiagnostics() const {
  IceP2pDiagnostics out;
  {
    std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
    out = cached_p2p_diag_;
  }
  return out;
}

bool IceAgent::ShouldStartStandalonePunch() const {
  if (!punch_standalone_supported_ || !punch_signaling_sender_ ||
      punch_remote_ufrag_.empty() || punch_remote_pwd_.empty() ||
      relay_fallback_mode_.load(std::memory_order_acquire) != 0)
    return false;
  // Activate standalone mode when TURN is disabled, or no TURN relay registered,
  // or explicit restart opened standalone window.
  return turn_mode_ == MiniRtcTurnDisabled || !registered_turn_ ||
         punch_standalone_active_;
}

void IceAgent::AppendGlobalIpv6Snapshots(
    std::vector<PunchMappingSnapshot>& out, int64_t now_ms) {
  if (!punch_config_.allow_ipv6 || !agent_ || !stream_id_) return;
  GSList* local = nice_agent_get_local_candidates(agent_, stream_id_, 1);
  for (auto* i = local; i; i = i->next) {
    const auto* c = static_cast<NiceCandidate*>(i->data);
    if (c->type != NICE_CANDIDATE_TYPE_HOST ||
        c->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
        nice_address_ip_version(&c->addr) != 6)
      continue;
    char ip[NICE_ADDRESS_STRING_LEN] = {};
    nice_address_to_string(&c->addr, ip);
    if (!IsGlobalIpv6ForPunch(ip)) continue;
    const uint16_t port = nice_address_get_port(&c->addr);
    const bool already = std::any_of(
        out.begin(), out.end(), [&](const PunchMappingSnapshot& s) {
          return s.local_ip == ip && s.local_port == port;
        });
    if (already) continue;
    PunchMappingSnapshot snap;
    snap.socket = ++punch_snapshot_id_;
    snap.generation = punch_epoch_;
    snap.local_ip = ip;
    snap.local_port = port;
    snap.foundation = c->foundation;
    snap.component = 1;
    snap.addr_family = 6;
    snap.nic_kind = ClassifyLocalIpNicKind(ip);
    snap.nic_cost = NicKindCost(snap.nic_kind);
    SetSnapshotIpv6Verified(
        snap, ipv6_stun_verified_.load(std::memory_order_acquire));
    out.push_back(std::move(snap));
  }
  g_slist_free_full(local, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  (void)now_ms;
}

bool IceAgent::ExportStandalonePunchKeys(punch::Keys& keys,
                                         punch::Id& generation) const {
  keys.Clear();
  generation = {};
  auto* agent = agent_.load();
  if (!agent || destroyed_ || !stream_id_ || punch_remote_ufrag_.empty() ||
      punch_remote_pwd_.empty())
    return false;
  gchar *local_ufrag = nullptr, *local_pwd = nullptr;
  const bool found = nice_agent_get_local_credentials(agent, stream_id_,
                                                      &local_ufrag, &local_pwd);
  const std::string lu = found && local_ufrag ? local_ufrag : "";
  const std::string lp = found && local_pwd ? local_pwd : "";
  g_free(local_ufrag);
  g_free(local_pwd);
  if (lu.empty() || lp.empty()) return false;
  return punch::DeriveStandalonePunchKeys(
      punch_offer_peer_ ? lu : punch_remote_ufrag_,
      punch_offer_peer_ ? lp : punch_remote_pwd_,
      punch_offer_peer_ ? punch_remote_ufrag_ : lu,
      punch_offer_peer_ ? punch_remote_pwd_ : lp, keys, generation);
}

void IceAgent::MaybeStartPunch() {
  if (!gcontext_ || !g_main_context_is_owner(gcontext_)) return;
  if (punch_attempted_ || punch_source_ || !punch_remote_supported_ ||
      send_disabled_ || !CanAdvertiseUdpPunch() ||
      relay_fallback_mode_.load(std::memory_order_acquire) != 0)
    return;

  // Check if we already have a working non-relayed P2P pair.
  // Bypass when explicitly recovering a stalled/dead direct pair via
  // standalone signaling re-punch (CGNAT rebind / WiFi->5G roam / OS wake).
  NiceCandidate *local = nullptr, *remote = nullptr;
  const bool has_pair = nice_agent_get_selected_pair(agent_, stream_id_, 1,
                                                     &local, &remote) &&
                        local && remote;
  const bool is_relay_pair =
      has_pair && (local->type == NICE_CANDIDATE_TYPE_RELAYED ||
                   remote->type == NICE_CANDIDATE_TYPE_RELAYED);
  const bool standalone = ShouldStartStandalonePunch();
  if (has_pair && !is_relay_pair &&
      !(standalone && repunch_override_direct_))
    return;
  if (!standalone) {
    bool has_tcp_mapping = false;
    if (!punch_mapping_updated_ && punch_v2_supported_.load()) {
      std::lock_guard<std::mutex> lock(tcp_punch_mutex_);
      has_tcp_mapping = !local_tcp_stun_.mapped_ip.empty() &&
                        local_tcp_stun_.mapped_port != 0 &&
                        local_tcp_stun_.nat_type != TcpNatType::Blocked;
    }
    if ((!punch_mapping_updated_ && !has_tcp_mapping) ||
        !punch_relay_ready_ms_ || !dtls_peer_verified_ || !is_relay_pair)
      return;
    if (punch_original_deadline_ms_ &&
        g_get_monotonic_time() / 1000 >= punch_original_deadline_ms_) {
      LOG_DEBUG(
          "ICE punch session={:016x} event=skipped reason=upgrade-window-expired",
          punch_log_id_.load());
      punch_attempted_ = true;
      return;
    }
  } else {
    if (!punch_standalone_armed_ms_) {
      punch_standalone_armed_ms_ = g_get_monotonic_time() / 1000;
    }
  }

  LOG_DEBUG("ICE punch session={:016x} event=armed standalone={} trigger_delay_ms={}",
            punch_log_id_.load(), standalone,
            standalone ? kStandalonePunchDelayMs : kPunchTriggerDelayMs);
  punch_packet_handler_ = g_signal_connect(
      agent_, "punch-packet", G_CALLBACK(OnPunchPacketStatic), this);
  punch_source_ = g_timeout_source_new(10);
  g_source_set_callback(punch_source_, PunchTickStatic, this, nullptr);
  g_source_attach(punch_source_, gcontext_);
  punch_active_.store(true, std::memory_order_release);
}
void IceAgent::StopPunch() {
  if (relay_selected_ms_ && !punch_runtime_) {
    LOG_DEBUG(
        "ICE punch session={:016x} event=closed-before-start enabled={} "
        "mapping_updated={} ice_ready={} dtls_verified={} attempted={}",
        punch_log_id_.load(), punch_remote_supported_.load(),
        punch_mapping_updated_, punch_relay_ready_ms_.load() != 0,
        dtls_peer_verified_.load(), punch_attempted_);
  }
  punch_attempted_ = true;
  punch_signaling_fallback_pending_ = false;
  punch_active_.store(false, std::memory_order_release);
  if (punch_source_) {
    g_source_destroy(punch_source_);
    g_source_unref(punch_source_);
    punch_source_ = nullptr;
  }
  if (punch_packet_handler_ && agent_) {
    g_signal_handler_disconnect(agent_, punch_packet_handler_);
    punch_packet_handler_ = 0;
  }
  if (punch_runtime_) {
    RefreshCachedPunchDiagnosticsLocked();
    punch_runtime_->Stop("disconnect", false);
    punch_runtime_.reset();
    last_punch_stop_ms_ = g_get_monotonic_time() / 1000;
  }
  if (punch_standalone_active_ && agent_ && stream_id_ &&
      nice_agent_punch_get_v2_abi() >= 2) {
    nice_agent_punch_set_standalone(agent_, stream_id_, 1, FALSE, 0);
    punch_standalone_active_ = false;
  }
}
gboolean IceAgent::PunchTickStatic(gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  const auto now = g_get_monotonic_time() / 1000;
  bool keep = false;
  bool launch_egress_upgrade = false;
  const bool standalone = self->ShouldStartStandalonePunch();
  const bool auth_ready = standalone || self->dtls_peer_verified_.load();
  if (!self->destroyed_ && !self->send_disabled_ && auth_ready &&
      self->punch_remote_supported_) {
    if (self->punch_runtime_) {
      keep = self->punch_runtime_->Tick(now);
      self->RefreshCachedPunchDiagnosticsLocked();
      self->MaybeTickUdpBlockedTcpFallback(now);
      if (keep && self->punch_new_egress_refresh_pending_ &&
          self->punch_egress_upgrade_retries_ < 1u && !self->on_direct_p2p_ &&
          self->punch_runtime_->probes_rx() == 0 &&
          self->punch_runtime_->promoted() == 0 &&
          self->punch_runtime_->started_at_ms() > 0 &&
          now - self->punch_runtime_->started_at_ms() >= 8000) {
        self->punch_new_egress_refresh_pending_ = false;
        ++self->punch_egress_upgrade_retries_;
        launch_egress_upgrade = true;
        keep = false;
        LOG_INFO(
            "ICE punch session={:016x} event=egress-discovery-upgrade "
            "probes_tx={} probes_rx=0; restarting with newly discovered "
            "NIC/egress IPs",
            self->punch_log_id_.load(), self->punch_runtime_->probes_tx());
        self->RefreshCachedPunchDiagnosticsLocked();
        self->punch_runtime_->Stop("egress-upgrade", /*notify=*/false,
                                   /*prune_checks=*/true,
                                   /*invoke_stopped_cb=*/false);
        self->punch_runtime_.reset();
        self->last_punch_stop_ms_ = now;
      }
    } else if (!standalone &&
               self->pending_inband_controls_.empty() &&
               (!self->relay_selected_ms_ ||
                now - self->relay_selected_ms_ < kPunchTriggerDelayMs)) {
      keep = true;
    } else if (standalone &&
               now - self->punch_standalone_armed_ms_ < kStandalonePunchDelayMs &&
               self->pending_signaling_controls_.empty()) {
      keep = true;
    } else if (!standalone && now < self->punch_original_deadline_ms_ &&
               !(self->punch_relay_ready_ms_.load(std::memory_order_acquire) !=
                     0 &&
                 self->dtls_peer_verified_.load(std::memory_order_acquire)) &&
               nice_agent_get_component_state(self->agent_, self->stream_id_,
                                              1) ==
                   NICE_COMPONENT_STATE_CONNECTED) {
      keep = true;
    } else {
      int64_t deadline = 0;
      if (standalone) {
        deadline = now + self->punch_config_.v2_total_duration_ms;
        if (nice_agent_punch_get_v2_abi() >= 2) {
          nice_agent_punch_set_standalone(self->agent_, self->stream_id_, 1,
                                          TRUE, deadline * 1000);
          self->punch_standalone_active_ = true;
        }
      } else {
        deadline =
            nice_agent_punch_get_deadline(self->agent_, self->stream_id_, 1) /
            1000;
        if (deadline <= now && self->punch_original_deadline_ms_ > now) {
          if (nice_agent_punch_get_v2_abi() >= 4 &&
              nice_agent_punch_extend_deadline(
                  self->agent_, self->stream_id_, 1,
                  self->punch_original_deadline_ms_ * 1000)) {
            deadline = self->punch_original_deadline_ms_;
          } else if (nice_agent_punch_get_v2_abi() >= 2) {
            deadline = self->punch_original_deadline_ms_;
            nice_agent_punch_set_standalone(self->agent_, self->stream_id_, 1,
                                            TRUE, deadline * 1000);
            self->punch_standalone_active_ = true;
          }
        }
      }
      punch::Keys keys;
      punch::Id generation{};
      char selected_ip[NICE_ADDRESS_STRING_LEN] = {};
      uint16_t selected_port = 0;
      NiceCandidate *local = nullptr, *remote = nullptr;
      if (nice_agent_get_selected_pair(self->agent_, self->stream_id_, 1,
                                       &local, &remote) &&
          local) {
        const auto& base = nice_address_is_valid(&local->base_addr)
                               ? local->base_addr
                               : local->addr;
        if (nice_address_is_valid(&base)) {
          nice_address_to_string(&base, selected_ip);
          selected_port = nice_address_get_port(&base);
        }
      }
      std::vector<PunchMappingSnapshot> snapshots;
      self->punch_mapping_updated_ = false;
      const uint16_t fallback_fresh_port =
          self->fresh_mapped_port_.load(std::memory_order_acquire);
      std::string preferred_local_ip;
      std::string cached_nat_type;
      std::optional<NatGatewayProfile> cached_profile_copy;
      {
        std::lock_guard<std::mutex> lock(self->nat_profile_mutex_);
        if (self->cached_nat_profile_) {
          cached_profile_copy = self->cached_nat_profile_;
          preferred_local_ip = self->cached_nat_profile_->preferred_local_ip;
          cached_nat_type = self->cached_nat_profile_->nat_type;
        }
      }
      const int64_t now_unix_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count();
      const bool cached_symmetric_nat =
          (cached_nat_type == "random-symmetric" ||
           cached_nat_type == "linear-symmetric");
      {
        std::lock_guard<std::mutex> lock(self->nat_mutex_);
        bool any_multi_sample_v4 = false;
        std::set<std::string> distinct_v4_locals;
        for (const auto& entry : self->punch_snapshots_) {
          if (entry.second.addr_family == 4) {
            if (entry.second.samples.size() >= 2) {
              any_multi_sample_v4 = true;
            }
            if (entry.first.rfind("portmap/", 0) != 0 &&
                !entry.second.local_ip.empty()) {
              distinct_v4_locals.insert(entry.second.local_ip);
            }
          }
        }
        const size_t v4_nic_count =
            std::max<size_t>(1u, distinct_v4_locals.size());
        for (const auto& entry : self->punch_snapshots_) {
          auto snap = entry.second;
          if (snap.addr_family == 4) {
            const auto fp_it = self->fresh_mapped_ports_by_ip_.find(snap.local_ip);
            if (fp_it != self->fresh_mapped_ports_by_ip_.end() &&
                fp_it->second != 0) {
              snap.fresh_mapped_port = fp_it->second;
            } else if (self->fresh_mapped_ports_by_ip_.empty() &&
                       fallback_fresh_port != 0) {
              snap.fresh_mapped_port = fallback_fresh_port;
            }
            // Fast single-STUN Begin() on NatProfileCache hit for known
            // symmetric NATs when no multi-sample IPv4 NIC is already ready,
            // avoiding a 730ms wait for a slow 2nd STUN server without
            // downgrading Cone NATs or outranking healthy multi-STUN NICs.
            bool cached_fast_start = false;
            if (cached_symmetric_nat && !any_multi_sample_v4 &&
                snap.samples.size() == 1 && !snap.single_sample_fallback &&
                (preferred_local_ip.empty() ||
                 snap.local_ip == preferred_local_ip)) {
              snap.single_sample_fallback = true;
              cached_fast_start = true;
            }
            if (cached_profile_copy &&
                entry.first.rfind("portmap/", 0) != 0) {
              ApplyCachedEgressPoolToSnapshot(snap, *cached_profile_copy,
                                              now_unix_ms, v4_nic_count);
            }
            if (!preferred_local_ip.empty() &&
                snap.local_ip == preferred_local_ip && snap.nic_cost < 200u &&
                (!snap.single_sample_fallback || cached_fast_start)) {
              snap.nic_cost = std::min<uint32_t>(snap.nic_cost, 5u);
            }
          }
          snapshots.push_back(std::move(snap));
        }
      }
      const bool use_v2 = self->punch_v2_supported_.load();
      if (use_v2) {
        self->AppendGlobalIpv6Snapshots(snapshots, now);
      }
      bool has_usable = false;
      std::vector<PunchCandidateGroup> v2_groups;
      std::optional<PunchMappingSnapshot> chosen_v1;
      if (use_v2) {
        v2_groups = CollectPunchCandidateGroups(
            snapshots, selected_ip, self->punch_epoch_, now,
            self->punch_config_.v2_mapping_sample_max_age_ms,
            self->punch_config_.allow_ipv6, 4);
        has_usable = !v2_groups.empty();
        if (has_usable) {
          // Dual-stack race guard: if only IPv6 is ready so far while an IPv4
          // snapshot is still gathering its 2nd STUN sample, wait briefly so we
          // include IPv4 in the first Hello instead of failing ineligible
          // against an IPv4-only peer.
          size_t v4_group_count = 0;
          for (const auto& g : v2_groups) {
            if (g.addr_family == 4) ++v4_group_count;
          }
          const bool has_v4_group = (v4_group_count > 0);
          const bool pending_v4_stun = std::any_of(
              snapshots.begin(), snapshots.end(),
              [](const PunchMappingSnapshot& s) {
                return s.addr_family == 4 && s.samples.size() == 1 &&
                       !s.single_sample_fallback;
              });
          if (!has_v4_group && pending_v4_stun &&
              self->relay_selected_ms_ > 0 &&
              now - self->relay_selected_ms_ < 2500) {
            return G_SOURCE_CONTINUE;
          }
          // Multi-NIC egress discovery race guard: on hosts with >=2 local
          // IPv4 NICs where only 1 IPv4 group is ready so far while concurrent
          // UDP+TCP STUN egress discovery is still in flight, wait up to 1.8s
          // from relay ready so round 1 advertises all reachable NICs and full
          // CGNAT egress IPs instead of locking a 75s round to a single NIC.
          if (!standalone && self->pending_inband_controls_.empty() &&
              v4_group_count < 2u &&
              self->aux_probe_started_.load(std::memory_order_acquire) &&
              !self->aux_stun_egress_ready_.load(std::memory_order_acquire) &&
              self->relay_selected_ms_ > 0 &&
              now - self->relay_selected_ms_ < 1800) {
            const auto active_v4_nics =
                CollectActiveLocalIpv4s(self->agent_, self->stream_id_);
            if (active_v4_nics.size() >= 2u) {
              return G_SOURCE_CONTINUE;
            }
          }
        }
        if (!has_usable) {
          // DPI-resistant 0-STUN fallback: when plaintext STUN ports (3478)
          // are blocked by a corporate firewall so we gathered zero UDP srflx
          // candidates, YET the remote peer DOES have a public IPv4 UDP
          // candidate, synthesize a host-backed snapshot so encrypted v2
          // probes (no STUN magic cookie) can traverse high UDP ports and
          // trigger dynamic peer IP learning + encrypted ObservedAddr echo!
          // Guarded so dual UDP-blocked scenarios (S5/S16/S25, where remote
          // also has no public UDP srflx) skip directly to TCP Simultaneous Open.
          if (!standalone) {
            bool remote_has_public_udp = false;
            GSList* remotes =
                nice_agent_get_remote_candidates(self->agent_, self->stream_id_, 1);
            for (GSList* item = remotes; item; item = item->next) {
              const auto* rc = static_cast<NiceCandidate*>(item->data);
              if (rc->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
                  rc->type == NICE_CANDIDATE_TYPE_RELAYED ||
                  nice_address_ip_version(&rc->addr) != 4)
                continue;
              char rip[NICE_ADDRESS_STRING_LEN] = {};
              nice_address_to_string(&rc->addr, rip);
              if (IsPublicIpv4ForPrediction(rip) &&
                  nice_address_get_port(&rc->addr) != 0) {
                remote_has_public_udp = true;
                break;
              }
            }
            g_slist_free_full(
                remotes, reinterpret_cast<GDestroyNotify>(nice_candidate_free));

            if (remote_has_public_udp &&
                !self->aux_probe_done_.load(std::memory_order_acquire) &&
                self->relay_selected_ms_ > 0 &&
                now - self->relay_selected_ms_ < 3000) {
              // Wait briefly for aux probes (UDP STUN + NatDepth) so we do not
              // prematurely drop into TCP-only fallback when 0-STUN P2P-UDP can work.
              return G_SOURCE_CONTINUE;
            }

            if (remote_has_public_udp &&
                self->aux_probe_done_.load(std::memory_order_acquire) &&
                !self->aux_udp_stun_ok_.load(std::memory_order_acquire)) {
              GSList* locals =
                  nice_agent_get_local_candidates(self->agent_, self->stream_id_, 1);
              std::string best_host_ip;
              uint16_t best_host_port = 0;
              std::string best_foundation;
              int best_cost = 10000;
              for (GSList* item = locals; item; item = item->next) {
                const auto* lc = static_cast<NiceCandidate*>(item->data);
                if (lc->type != NICE_CANDIDATE_TYPE_HOST ||
                    lc->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
                    nice_address_ip_version(&lc->addr) != 4)
                  continue;
                char hip[NICE_ADDRESS_STRING_LEN] = {};
                nice_address_to_string(&lc->addr, hip);
                const uint16_t hport = nice_address_get_port(&lc->addr);
                if (hip[0] == '\0' || hport == 0 ||
                    std::strncmp(hip, "127.", 4) == 0 ||
                    std::strncmp(hip, "169.254.", 8) == 0)
                  continue;
                const int cost =
                    (selected_ip[0] != '\0' && std::strcmp(hip, selected_ip) == 0)
                        ? 0
                        : 10;
                if (cost < best_cost) {
                  best_cost = cost;
                  best_host_ip = hip;
                  best_host_port = hport;
                  best_foundation = lc->foundation;
                }
              }
              g_slist_free_full(
                  locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));

              if (!best_host_ip.empty() && best_host_port != 0) {
                PunchMappingSnapshot synth;
                synth.generation = self->punch_epoch_;
                synth.socket = ++self->punch_snapshot_id_;
                synth.local_ip = best_host_ip;
                synth.local_port = best_host_port;
                synth.foundation =
                    best_foundation.empty() ? "host-v2" : best_foundation;
                synth.addr_family = 4;
                synth.single_sample_fallback = true;
                std::string advertised_ip;
                {
                  std::lock_guard<std::mutex> lock(self->tcp_punch_mutex_);
                  if (IsPublicIpv4ForPrediction(self->local_tcp_stun_.mapped_ip)) {
                    advertised_ip = self->local_tcp_stun_.mapped_ip;
                    for (const auto& eip : self->local_tcp_stun_.extra_ips) {
                      if (IsPublicIpv4ForPrediction(eip) &&
                          eip != advertised_ip && synth.extra_ips.size() < 15) {
                        synth.extra_ips.push_back(eip);
                      }
                    }
                  }
                }
                {
                  std::lock_guard<std::mutex> lock(self->nat_profile_mutex_);
                  if (self->cached_nat_profile_ &&
                      !self->cached_nat_profile_->known_egress_ips.empty()) {
                    for (const auto& eip :
                         self->cached_nat_profile_->known_egress_ips) {
                      if (!IsPublicIpv4ForPrediction(eip)) continue;
                      if (advertised_ip.empty()) {
                        advertised_ip = eip;
                      } else if (eip != advertised_ip &&
                                 std::find(synth.extra_ips.begin(),
                                           synth.extra_ips.end(),
                                           eip) == synth.extra_ips.end() &&
                                 synth.extra_ips.size() < 15) {
                        synth.extra_ips.push_back(eip);
                      }
                    }
                  }
                }
                // NEVER synthesize a bogus RFC 5737 placeholder IP
                // (198.51.100.254) when no real public egress IP was learned!
                // Only run 0-STUN host-backed UDP punching when we learned a
                // real public IP (e.g. from TCP STUN or cached gateway profile)
                // while ALSO arming parallel TCP-SO after 1.5s if UDP stalls.
                if (!advertised_ip.empty()) {
                  PunchMappingSample s;
                  s.socket = synth.socket;
                  s.generation = synth.generation;
                  s.server_ip = "198.51.100.1";
                  s.server_port = 3478;
                  s.mapped_ip = advertised_ip;
                  s.mapped_port = best_host_port;
                  s.received_ms = now;
                  s.sequence = 1;
                  synth.samples.push_back(std::move(s));
                  snapshots.push_back(std::move(synth));
                  const auto retry_groups = CollectPunchCandidateGroups(
                      snapshots, selected_ip, self->punch_epoch_, now,
                      self->punch_config_.v2_mapping_sample_max_age_ms,
                      self->punch_config_.allow_ipv6, 4);
                  has_usable = !retry_groups.empty();
                  if (has_usable) {
                    v2_groups = retry_groups;
                    LOG_INFO(
                        "ICE punch v2 0-STUN DPI-resistant fallback armed: "
                        "host={}:{} advertised_ip={}",
                        best_host_ip, best_host_port, advertised_ip);
                  }
                }
              }
            }
          }
          if (!has_usable) {
            bool tcp_ready = false;
            {
              std::lock_guard<std::mutex> lock(self->tcp_punch_mutex_);
              tcp_ready = !self->local_tcp_stun_.mapped_ip.empty() &&
                          self->local_tcp_stun_.mapped_port != 0 &&
                          self->local_tcp_stun_.nat_type != TcpNatType::Blocked;
            }
            if (tcp_ready) {
              has_usable = true;
            } else if (!self->aux_probe_done_.load(std::memory_order_acquire) &&
                       self->relay_selected_ms_ > 0 &&
                       now - self->relay_selected_ms_ < 4500) {
              return G_SOURCE_CONTINUE;
            }
          }
        }
      } else {
        chosen_v1 = SelectPunchMapping(
            snapshots, selected_ip, selected_port, self->punch_epoch_, now,
            self->punch_config_.mapping_sample_max_age_ms);
        has_usable = chosen_v1.has_value();
      }
      self->punch_attempted_ = deadline <= now || has_usable;
      const bool keys_ok =
          standalone ? self->ExportStandalonePunchKeys(keys, generation)
                     : self->ExportPunchKeys(keys, generation);
      if (deadline > now && has_usable && keys_ok) {
        PunchRuntimeOptions opts;
        opts.offer = self->punch_offer_peer_;
        opts.epoch = self->punch_epoch_;
        opts.initial_control_sequence = self->next_punch_control_seq_;
        opts.min_remote_hello_seq =
            standalone ? self->standalone_hello_replay_.highest_seq
                       : self->inband_hello_replay_.highest_seq;
        if (self->next_punch_control_seq_ <=
            (std::numeric_limits<uint32_t>::max)() - kPunchControlSeqStride) {
          self->next_punch_control_seq_ += kPunchControlSeqStride;
        } else {
          self->next_punch_control_seq_ = 1;
        }
        opts.deadline_ms = deadline;
        opts.log_id = self->punch_log_id_.load();
        opts.retry_enabled = self->punch_retry_supported_.load();
        opts.allow_stable_pair = self->punch_stable_pair_supported_.load();
        opts.v2_enabled = use_v2;
        opts.standalone = standalone;
        opts.relay_established =
            (self->punch_relay_ready_ms_.load(std::memory_order_acquire) != 0 &&
             self->dtls_peer_verified_.load(std::memory_order_acquire));
        opts.preferred_local_ip = preferred_local_ip;
        // Detect double-NAT (e.g., home router UPnP reporting CGNAT 100.64.x.x
        // alongside a different public STUN IP) for adaptive stepped TTL.
        bool has_private_srflx = false;
        bool has_public_srflx = false;
        GSList* local_cands =
            nice_agent_get_local_candidates(self->agent_, self->stream_id_, 1);
        for (GSList* item = local_cands; item; item = item->next) {
          const auto* c = static_cast<NiceCandidate*>(item->data);
          if (c->type != NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE ||
              c->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
              nice_address_ip_version(&c->addr) != 4)
            continue;
          char ip_buf[NICE_ADDRESS_STRING_LEN] = {};
          nice_address_to_string(&c->addr, ip_buf);
          if (IsPublicIpv4ForPrediction(ip_buf)) {
            has_public_srflx = true;
          } else if (ip_buf[0] != '\0') {
            has_private_srflx = true;
          }
        }
        g_slist_free_full(
            local_cands, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
        if (has_private_srflx && has_public_srflx) {
          self->double_nat_detected_.store(true, std::memory_order_release);
        }
        opts.double_nat_detected =
            self->double_nat_detected_.load(std::memory_order_acquire);
        opts.detected_nat_hops =
            self->detected_nat_hops_.load(std::memory_order_acquire);
        opts.selected_local_ip = selected_ip;
        opts.on_inband_observed_addr =
            [self](uint64_t /*socket_id*/, const std::string& public_ip,
                   uint16_t public_port) {
              if (self->destroyed_ || public_ip.empty() || public_port == 0) {
                return;
              }
              const int64_t now_mono = g_get_monotonic_time() / 1000;
              self->endpoint_tracker_.Update(
                  {{public_ip, public_port, "inband-echo"}}, now_mono);
              if (IsPublicIpv4ForPrediction(public_ip)) {
                std::string fp;
                {
                  std::lock_guard<std::mutex> lock(self->nat_profile_mutex_);
                  fp = self->gateway_fingerprint_;
                }
                if (!fp.empty()) {
                  NatGatewayProfile upd;
                  upd.fingerprint = fp;
                  upd.known_egress_ips.push_back(public_ip);
                  const int64_t unix_ms =
                      std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
                  NatProfileCache::Shared().MergeAndStore(upd, unix_ms);
                }
              }
            };
        if (use_v2) {
          opts.snapshots = std::move(snapshots);
          {
            std::lock_guard<std::mutex> lock(self->tcp_punch_mutex_);
            if (!self->local_tcp_stun_.mapped_ip.empty() &&
                self->local_tcp_stun_.mapped_port != 0) {
              opts.local_tcp_info.nat_type = self->local_tcp_stun_.nat_type;
              opts.local_tcp_info.ip = self->local_tcp_stun_.mapped_ip;
              opts.local_tcp_info.port = self->local_tcp_stun_.mapped_port;
              opts.local_tcp_info.port_step = self->local_tcp_stun_.port_step;
              opts.local_tcp_info.extra_ips = self->local_tcp_stun_.extra_ips;
            }
          }
          self->advertised_tcp_info_in_punch_ = opts.local_tcp_info.valid();
          const bool local_blocked =
              self->local_udp_blocked_.load(std::memory_order_acquire);
          SetOptionsUdpBlocked(
              opts, local_blocked, [self](bool peer_blocked) {
                if (!peer_blocked || self->destroyed_ || self->send_disabled_)
                  return;
                self->peer_udp_blocked_.store(true, std::memory_order_release);
                const int64_t cb_now = g_get_monotonic_time() / 1000;
                const bool both_blocked =
                    self->local_udp_blocked_.load(std::memory_order_acquire);
                LOG_INFO(
                    "ICE peer reported udp_blocked=true (local_blocked={}); "
                    "arming fast TCP-SO fallback",
                    both_blocked);
                self->ArmUdpBlockedTcpFallback(cb_now, both_blocked);
                if (!self->advertised_tcp_info_in_punch_) {
                  bool have_tcp = false;
                  {
                    std::lock_guard<std::mutex> lock(self->tcp_punch_mutex_);
                    have_tcp = !self->local_tcp_stun_.mapped_ip.empty() &&
                               self->local_tcp_stun_.mapped_port != 0 &&
                               self->local_tcp_stun_.nat_type !=
                                   TcpNatType::Blocked;
                  }
                  if (have_tcp) {
                    self->DispatchIceCallback([self] {
                      if (!self->destroyed_ && !self->send_disabled_ &&
                          !self->advertised_tcp_info_in_punch_ &&
                          !self->on_direct_p2p_) {
                        self->LaunchRepunchWithCurrentSnapshots(
                            "peer-udp-blocked-tcp-reannounce");
                      }
                    });
                  }
                }
              });
          SetOptionsFirewallTargets(opts, self->tcp_stun_endpoints_);
          SetOptionsIgnoreExistingDirectPair(opts,
                                             self->repunch_override_direct_);
          opts.on_remote_tcp_info = [self](const PunchTcpHelloInfo& info) {
            {
              std::lock_guard<std::mutex> lock(self->tcp_punch_mutex_);
              self->remote_tcp_info_ = info;
            }
            LOG_INFO(
                "ICE peer advertised TCP P2P endpoint: {}:{} nat={} step={}",
                info.ip, info.port, TcpNatTypeName(info.nat_type),
                info.port_step);
            const bool loc_blocked =
                self->local_udp_blocked_.load(std::memory_order_acquire);
            const bool rem_blocked =
                self->peer_udp_blocked_.load(std::memory_order_acquire);
            if (loc_blocked || rem_blocked) {
              const int64_t cb_now = g_get_monotonic_time() / 1000;
              self->ArmUdpBlockedTcpFallback(cb_now,
                                             loc_blocked && rem_blocked);
            }
          };
          opts.on_stopped = [self](const std::string& reason) {
            uint32_t sent_probes = 0;
            if (self->punch_runtime_) {
              sent_probes = self->punch_runtime_->probes_tx();
              const uint32_t ctrl_rtt = self->punch_runtime_->control_rtt_ms();
              if (ctrl_rtt > 0) {
                self->last_punch_control_rtt_ms_.store(
                    ctrl_rtt, std::memory_order_release);
              }
              self->RefreshCachedPunchDiagnosticsLocked();
            }
            const bool neg_timeout =
                (reason == "negotiation-timeout") ||
                (reason == "timeout" && sent_probes == 0);
            const bool can_signaling_bypass =
                self->punch_standalone_supported_.load(
                    std::memory_order_acquire) &&
                static_cast<bool>(self->punch_signaling_sender_) &&
                !self->punch_remote_ufrag_.empty() &&
                !self->punch_remote_pwd_.empty();
            if (neg_timeout && !self->punch_standalone_active_ &&
                can_signaling_bypass &&
                self->punch_signaling_fallback_retries_ < 1 &&
                !self->on_direct_p2p_ && !self->destroyed_ &&
                !self->send_disabled_) {
              ++self->punch_signaling_fallback_retries_;
              self->punch_signaling_fallback_pending_ = true;
              LOG_INFO(
                  "ICE punch session={:016x} "
                  "event=negotiation-timeout-signaling-fallback reason={} "
                  "probes_tx=0; deferring signaling bypass retry",
                  self->punch_log_id_.load(), reason);
              return;
            }
            if (reason == "ineligible" && self->punch_ineligible_retries_ < 1) {
              self->punch_ineligible_retry_pending_ = true;
            }
            if (reason == "firewall" || reason == "timeout" ||
                reason == "negotiation-timeout" ||
                reason == "round-complete" || reason == "tcp-fallback") {
              self->MaybeStartTcpPunchFallback();
            }
          };
        } else {
          opts.snapshots.push_back(std::move(*chosen_v1));
        }
        if (standalone && self->punch_signaling_sender_) {
          opts.control_sender = [self](const punch::Bytes& pkt) {
            const auto wire = punch::EncodeSignalingControlCandidate(pkt);
            if (wire.empty() || !self->punch_signaling_sender_) return false;
            self->punch_signaling_sender_(wire);
            return true;
          };
        }
        self->punch_runtime_ = std::make_unique<PunchRuntime>(
            self->agent_, self->stream_id_, self->punch_config_, keys,
            generation, std::move(opts));
        keep = self->punch_runtime_->Begin(now);
        // Replay any early control packets that arrived before runtime creation.
        if (keep) {
          self->punch_launched_v4_nic_count_ = 0;
          self->punch_launched_egress_ips_.clear();
          self->punch_new_egress_refresh_pending_ = false;
          for (const auto& g : v2_groups) {
            if (g.addr_family != 4) continue;
            ++self->punch_launched_v4_nic_count_;
            if (IsPublicIpv4ForPrediction(g.mapped_ip)) {
              self->punch_launched_egress_ips_.insert(g.mapped_ip);
            }
            for (const auto& eip : g.extra_ips) {
              if (IsPublicIpv4ForPrediction(eip)) {
                self->punch_launched_egress_ips_.insert(eip);
              }
            }
          }
          auto& pending_queue = standalone ? self->pending_signaling_controls_
                                           : self->pending_inband_controls_;
          if (!pending_queue.empty()) {
            auto queued = std::move(pending_queue);
            pending_queue.clear();
            for (const auto& pkt : queued) {
              if (pkt.size() >= punch::kHeaderSize + punch::kTagSize &&
                  pkt[5] == static_cast<uint8_t>(punch::Kind::Hello)) {
                const uint32_t seq =
                    (static_cast<uint32_t>(pkt[40]) << 24) |
                    (static_cast<uint32_t>(pkt[41]) << 16) |
                    (static_cast<uint32_t>(pkt[42]) << 8) |
                    static_cast<uint32_t>(pkt[43]);
                self->RememberConsumedHello(seq, punch::Digest(pkt), standalone,
                                            now);
              }
              self->punch_runtime_->Control(pkt.data(), pkt.size(), now);
            }
          }
        }
        self->RefreshCachedPunchDiagnosticsLocked();
      } else {
        const char* reason = deadline <= now ? "upgrade-window-unavailable"
                             : !has_usable   ? "no-eligible-mapping"
                                             : "key-export-failed";
        LOG_INFO(
            "ICE punch session={:016x} event=skipped reason={} standalone={} "
            "v2={} selected_base={}:{} snapshots={} remaining_ms={}",
            self->punch_log_id_.load(), reason, standalone, use_v2, selected_ip,
            selected_port, snapshots.size(), std::max<int64_t>(0, deadline - now));
      }
    }
  }
  if (!keep) {
    self->punch_active_.store(false, std::memory_order_release);
    if (self->punch_runtime_) {
      self->RefreshCachedPunchDiagnosticsLocked();
      self->punch_runtime_->Stop("state-change", false);
      self->punch_runtime_.reset();
      self->last_punch_stop_ms_ = now;
    }
    self->repunch_override_direct_ = false;
    self->recovery_protection_until_ms_.store(0, std::memory_order_release);
    if (self->punch_source_) {
      g_source_unref(self->punch_source_);
      self->punch_source_ = nullptr;
    }
    if (self->punch_packet_handler_) {
      g_signal_handler_disconnect(self->agent_, self->punch_packet_handler_);
      self->punch_packet_handler_ = 0;
    }
    const bool launch_signaling_fallback =
        self->punch_signaling_fallback_pending_;
    self->punch_signaling_fallback_pending_ = false;
    if (launch_signaling_fallback && !self->destroyed_ &&
        !self->send_disabled_ && !self->on_direct_p2p_) {
      self->LaunchRepunchWithCurrentSnapshots(
          "negotiation-timeout-signaling", /*force_standalone=*/true);
    } else if (launch_egress_upgrade && !self->destroyed_ &&
               !self->send_disabled_ && !self->on_direct_p2p_) {
      self->LaunchRepunchWithCurrentSnapshots("egress-discovery-upgrade");
    }
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}
void IceAgent::OnPunchPacketStatic(NiceAgent*, guint stream, guint component,
                                   guint64 epoch, guint64 handle,
                                   NiceCandidate* packet, GBytes* data,
                                   gpointer value) {
  auto* self = static_cast<IceAgent*>(value);
  if (!self->punch_runtime_ || self->destroyed_ || self->send_disabled_ ||
      stream != self->stream_id_ || component != 1)
    return;
  gsize size = 0;
  const auto* bytes =
      static_cast<const uint8_t*>(g_bytes_get_data(data, &size));
  self->punch_runtime_->Direct(epoch, handle, packet, bytes, size,
                               g_get_monotonic_time() / 1000);
}

punch::Bytes IceAgent::PunchGenerationContext(
    const std::string& remote_ufrag) const {
  auto* agent = agent_.load();
  if (!agent || destroyed_ || !stream_id_ || remote_ufrag.empty()) return {};
  // The backend owns credentials from add_stream onward, including before an
  // answerer generates SDP. Read the current scope for the exporter;
  // never rely on an uninitialized or previous-generation credential cache.
  gchar *local_ufrag = nullptr, *password = nullptr;
  const bool found = nice_agent_get_local_credentials(agent, stream_id_,
                                                      &local_ufrag, &password);
  const std::string local = found && local_ufrag ? local_ufrag : "";
  g_free(local_ufrag);
  g_free(password);
  return punch::GenerationContext(punch_offer_peer_ ? local : remote_ufrag,
                                  punch_offer_peer_ ? remote_ufrag : local);
}

bool IceAgent::ExportPunchKeys(punch::Keys& keys, punch::Id& generation) const {
  keys.Clear();
  generation = {};
  auto* context = gcontext_.load();
  if (!context || !g_main_context_is_owner(context) || !agent_ || destroyed_ ||
      send_disabled_ || !punch_remote_supported_ || !dtls_peer_verified_ || !ssl_)
    return false;
  const auto scope = PunchGenerationContext(punch_remote_ufrag_);
  if (scope.empty()) return false;
  std::array<uint8_t, 128> material{};
  constexpr char label[] = "EXPORTER-MiniRTC-UDP-Punch-v1";
  const int result = SSL_export_keying_material(
      ssl_, material.data(), material.size(), label, sizeof(label) - 1,
      scope.data(), scope.size(), 1);
  if (result == 1) {
    std::copy_n(material.begin(), 32, keys.offer_control.begin());
    std::copy_n(material.begin() + 32, 32, keys.answer_control.begin());
    std::copy_n(material.begin() + 64, 32, keys.offer_probe.begin());
    std::copy_n(material.begin() + 96, 32, keys.answer_probe.begin());
    generation = punch::GenerationId(scope);
  }
  OPENSSL_cleanse(material.data(), material.size());
  return result == 1;
}

bool IceAgent::ExportSrtpKeys(std::vector<uint8_t>& local_key,
                              std::vector<uint8_t>& local_salt,
                              std::vector<uint8_t>& remote_key,
                              std::vector<uint8_t>& remote_salt,
                              bool local_is_client_sender) const {
  if (!dtls_peer_verified_ || !ssl_) {
    LOG_ERROR("DTLS peer not verified");
    return false;
  }

  const SRTP_PROTECTION_PROFILE* prof = SSL_get_selected_srtp_profile(ssl_);
  if (!prof || !prof->name) {
    LOG_ERROR("No SRTP profile selected");
    return false;
  }

  size_t key_len = 0, salt_len = 0;
  if (std::strcmp(prof->name, "SRTP_AEAD_AES_128_GCM") == 0) {
    key_len = 16;
    salt_len = 12;  // AEAD GCM
  } else if (std::strcmp(prof->name, "SRTP_AEAD_AES_256_GCM") == 0) {
    key_len = 32;
    salt_len = 12;  // AEAD GCM 256
  } else if (std::strcmp(prof->name, "SRTP_AES128_CM_SHA1_80") == 0 ||
             std::strcmp(prof->name, "SRTP_AES128_CM_SHA1_32") == 0) {
    key_len = 16;
    salt_len = 14;  // CTR + HMAC
  } else {
    LOG_ERROR("Unsupported SRTP protection profile: {}", prof->name);
    return false;
  }

  const size_t total = 2 * (key_len + salt_len);

  std::vector<uint8_t> material(total);
  struct ScopedKeyCleanse {
    std::vector<uint8_t>& buf;
    ~ScopedKeyCleanse() {
      if (!buf.empty()) {
        OPENSSL_cleanse(buf.data(), buf.size());
      }
    }
  } cleanse_guard{material};
  static const char kLabel[] = "EXTRACTOR-dtls_srtp";
  if (SSL_export_keying_material(ssl_, material.data(), total, kLabel,
                                 sizeof(kLabel) - 1, nullptr, 0, 0) != 1) {
    LOG_ERROR("SSL_export_keying_material failed");
    return false;
  }

  // RFC 5764 section 4.2: client key, server key, client salt, server salt.
  const uint8_t* client_key = material.data();
  const uint8_t* server_key = material.data() + key_len;
  const uint8_t* client_salt = material.data() + 2 * key_len;
  const uint8_t* server_salt = material.data() + 2 * key_len + salt_len;

  // Peers declaring legacy (or v1.5.0 without an attribute) split client
  // key/salt before server key/salt. Both peers must advertise rfc5764 to use it.
  if (!remote_standard_srtp_key_layout_) {
    client_salt = material.data() + key_len;
    server_key = material.data() + key_len + salt_len;
  }

  const uint8_t* local_k = local_is_client_sender ? client_key : server_key;
  const uint8_t* local_s = local_is_client_sender ? client_salt : server_salt;
  const uint8_t* remote_k = local_is_client_sender ? server_key : client_key;
  const uint8_t* remote_s = local_is_client_sender ? server_salt : client_salt;

  local_key.assign(local_k, local_k + key_len);
  local_salt.assign(local_s, local_s + salt_len);
  remote_key.assign(remote_k, remote_k + key_len);
  remote_salt.assign(remote_s, remote_s + salt_len);
  OPENSSL_cleanse(material.data(), material.size());

  return true;
}

size_t IceAgent::ApplyCachedEgressPoolToSnapshot(
    PunchMappingSnapshot& snap, const NatGatewayProfile& profile,
    int64_t now_unix_ms, size_t v4_nic_count, size_t max_cached_inject) {
  if (snap.addr_family != 4) return 0;
  // Scope cached egress hints strictly to preferred_local_ip when recorded so
  // multi-NIC hosts never contaminate a secondary adapter (even if the
  // secondary adapter finishes STUN gathering first).
  const bool nic_matches = !profile.preferred_local_ip.empty()
                               ? (snap.local_ip == profile.preferred_local_ip)
                               : (v4_nic_count <= 1u);
  if (!nic_matches) return 0;

  const bool has_valid_pref =
      !profile.preferred_egress_ip.empty() &&
      IsPublicIpv4ForPrediction(profile.preferred_egress_ip);
  if (has_valid_pref) {
    auto extra_it = std::find(snap.extra_ips.begin(), snap.extra_ips.end(),
                              profile.preferred_egress_ip);
    if (extra_it != snap.extra_ips.end() &&
        extra_it != snap.extra_ips.begin()) {
      std::rotate(snap.extra_ips.begin(), extra_it, extra_it + 1);
    }
    bool has_pref_sample = false;
    bool has_other_sample = false;
    uint32_t max_seq = 0;
    for (const auto& s : snap.samples) {
      if (s.sequence > max_seq) max_seq = s.sequence;
      if (s.mapped_ip == profile.preferred_egress_ip) {
        has_pref_sample = true;
      } else if (!s.mapped_ip.empty()) {
        has_other_sample = true;
      }
    }
    if (has_pref_sample && has_other_sample) {
      for (auto& s : snap.samples) {
        if (s.mapped_ip == profile.preferred_egress_ip) {
          s.sequence = ++max_seq;
        }
      }
    }
  }

  if (profile.updated_at_ms <= 0 ||
      profile.updated_at_ms > now_unix_ms + 60000 || max_cached_inject == 0) {
    return 0;
  }
  const int64_t age_ms =
      std::max<int64_t>(0, now_unix_ms - profile.updated_at_ms);
  if (age_ms > NatProfileCache::kEgressPoolFreshMs) {
    return 0;
  }

  auto in_samples = [&](const std::string& ip) {
    for (const auto& s : snap.samples) {
      if (s.mapped_ip == ip) return true;
    }
    return false;
  };

  size_t injected = 0;
  if (has_valid_pref && !in_samples(profile.preferred_egress_ip) &&
      std::find(snap.extra_ips.begin(), snap.extra_ips.end(),
                profile.preferred_egress_ip) == snap.extra_ips.end()) {
    if (snap.extra_ips.size() >= 15u) {
      snap.extra_ips.pop_back();
    }
    snap.extra_ips.insert(snap.extra_ips.begin(), profile.preferred_egress_ip);
    ++injected;
  }

  for (const auto& eip : profile.known_egress_ips) {
    if (injected >= max_cached_inject || snap.extra_ips.size() >= 15u) break;
    if (!IsPublicIpv4ForPrediction(eip)) continue;
    if (in_samples(eip)) continue;
    if (std::find(snap.extra_ips.begin(), snap.extra_ips.end(), eip) !=
        snap.extra_ips.end()) {
      continue;
    }
    snap.extra_ips.push_back(eip);
    ++injected;
  }
  return injected;
}

bool IceAgent::ShouldRunWideStunFanout(
    const ConcurrentStunProbeResult& initial_res, size_t udp_server_count,
    const std::optional<NatGatewayProfile>& cached_profile,
    int64_t now_unix_ms, const std::string& nic_local_ip, size_t nic_count) {
  if (!initial_res.udp_reachable || udp_server_count <= 3u) return false;
  if (!initial_res.extra_ips.empty()) return true;
  if (initial_res.observations.empty() || !cached_profile) return false;
  if (cached_profile->known_egress_ips.size() <= 1u) return false;
  if (cached_profile->updated_at_ms <= 0 ||
      cached_profile->updated_at_ms > now_unix_ms + 60000) {
    return false;
  }
  const int64_t age_ms =
      std::max<int64_t>(0, now_unix_ms - cached_profile->updated_at_ms);
  if (age_ms > NatProfileCache::kEgressPoolFreshMs) return false;
  if (!cached_profile->preferred_local_ip.empty()) {
    return nic_local_ip == cached_profile->preferred_local_ip;
  }
  return nic_count <= 1u;
}

bool IceAgent::IsConfirmedStableConeSnapshot(
    const PunchMappingSnapshot& snap, const std::string& probe_mapped_ip) {
  if (snap.samples.size() < 2u || probe_mapped_ip.empty()) return false;
  std::vector<NatMappingSample> raw;
  raw.reserve(snap.samples.size());
  for (const auto& s : snap.samples) {
    if (s.mapped_port != 0 && !s.mapped_ip.empty() && !s.server_ip.empty() &&
        s.server_port != 0) {
      raw.push_back({s.server_ip, s.server_port, s.mapped_ip, s.mapped_port,
                     s.sequence});
    }
  }
  const auto analysis =
      AnalyzeNatMappings(std::move(raw), snap.local_ip, snap.local_port);
  if (analysis.nat_type != NatType::Cone &&
      analysis.nat_type != NatType::None) {
    return false;
  }
  const std::string& confirmed_ip = !analysis.dominant_mapped_ip.empty()
                                        ? analysis.dominant_mapped_ip
                                        : snap.samples.back().mapped_ip;
  return !confirmed_ip.empty() && confirmed_ip == probe_mapped_ip;
}

bool IceAgent::ShouldPromoteCrossSocketLinear(
    const CrossSocketStepResult& step_res, bool single_stun,
    const ConcurrentStunProbeResult* conc, const PunchMappingSnapshot& snap,
    const std::optional<NatGatewayProfile>& cached_profile) {
  if (!step_res.confirmed || !step_res.linear || step_res.port_step == 0 ||
      std::abs(step_res.port_step) > 1024) {
    return false;
  }
  if (single_stun && step_res.port_preserving) {
    return false;
  }
  // Never promote an already-confirmed stable Cone/None NAT to linear.
  if (snap.samples.size() >= 2u &&
      IsConfirmedStableConeSnapshot(snap, snap.samples.back().mapped_ip)) {
    return false;
  }
  // Reject multi-egress NICs: a 4-socket probe to one STUN server cannot
  // guarantee global linear port allocation across a multi-egress NAT pool.
  std::set<std::string> observed_public_ips;
  auto track_ip = [&](const std::string& ip) {
    if (IsPublicIpv4ForPrediction(ip)) observed_public_ips.insert(ip);
  };
  if (conc) {
    if (!conc->extra_ips.empty()) return false;
    if (conc->best_mapped.valid()) track_ip(conc->best_mapped.ip);
    for (const auto& obs : conc->observations) {
      if (obs.mapped.valid()) track_ip(obs.mapped.ip);
    }
  }
  for (const auto& s : snap.samples) {
    track_ip(s.mapped_ip);
  }
  for (const auto& s : step_res.samples) {
    if (s.valid()) track_ip(s.ip);
  }
  if (observed_public_ips.size() >= 2u) {
    return false;
  }
  // Cached gateway history guard (scoped to this NIC): refuse false linear
  // promotion when history already proved multi-egress, or proved random NAT
  // while the new 4-socket fit is non-strict (jitter > 0).
  if (cached_profile && (cached_profile->preferred_local_ip.empty() ||
                         snap.local_ip == cached_profile->preferred_local_ip)) {
    if (cached_profile->known_egress_ips.size() > 1u) {
      return false;
    }
    if (cached_profile->nat_type == "random-symmetric" &&
        step_res.port_jitter > 0) {
      return false;
    }
  }
  // Reject accidental 2-of-3 matches where another delta in step_res.samples
  // contradicts the step with a massive jump or large opposite-sign leap.
  const int max_consistent_delta =
      std::max(32, std::abs(step_res.port_step) * 8);
  const int max_step_outlier =
      std::max(512, std::abs(step_res.port_step) * 16);
  if (step_res.samples.size() >= 3u) {
    for (size_t i = 1; i < step_res.samples.size(); ++i) {
      if (!step_res.samples[i - 1].valid() || !step_res.samples[i].valid()) {
        continue;
      }
      const int d = WrappedPortDelta(step_res.samples[i - 1].port,
                                     step_res.samples[i].port);
      const bool opposite_sign =
          (d > 0 && step_res.port_step < 0) ||
          (d < 0 && step_res.port_step > 0);
      if ((opposite_sign && std::abs(d) > max_consistent_delta) ||
          std::abs(d) > max_step_outlier) {
        return false;
      }
    }
  }
  // Reject when same-socket same-IP observations already jumped wildly beyond
  // max(32, |step| * 8), contradicting linear allocation.
  if (snap.samples.size() >= 2u) {
    auto ordered = snap.samples;
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const PunchMappingSample& a,
                        const PunchMappingSample& b) {
                       return a.sequence < b.sequence;
                     });
    std::map<std::string, uint16_t> last_port_by_ip;
    for (const auto& s : ordered) {
      if (s.mapped_ip.empty() || s.mapped_port == 0) continue;
      const auto it = last_port_by_ip.find(s.mapped_ip);
      if (it != last_port_by_ip.end()) {
        const int delta = WrappedPortDelta(it->second, s.mapped_port);
        if (std::abs(delta) > max_consistent_delta) {
          return false;
        }
      }
      last_port_by_ip[s.mapped_ip] = s.mapped_port;
    }
  }
  if (conc && conc->observations.size() >= 2u) {
    std::map<std::string, std::vector<uint16_t>> ports_by_ip;
    for (const auto& obs : conc->observations) {
      if (obs.mapped.valid()) {
        ports_by_ip[obs.mapped.ip].push_back(obs.mapped.port);
      }
    }
    for (const auto& [_, ports] : ports_by_ip) {
      if (ports.size() < 2u) continue;
      const int span_cap = std::max(
          max_consistent_delta,
          std::abs(step_res.port_step) * 8 *
              static_cast<int>(ports.size() - 1u));
      for (size_t i = 0; i < ports.size(); ++i) {
        for (size_t j = i + 1; j < ports.size(); ++j) {
          const int delta = WrappedPortDelta(ports[i], ports[j]);
          if (std::abs(delta) > span_cap) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

bool IceAgent::HasFreshLibniceUdpStunSample(
    const std::map<std::string, PunchMappingSnapshot>& snapshots,
    int64_t now_mono_ms, int64_t max_age_ms) {
  const int64_t effective_max_age = std::max<int64_t>(1000, max_age_ms);
  for (const auto& [k, snap] : snapshots) {
    if (snap.addr_family != 4 || snap.samples.empty()) continue;
    if (k.rfind("portmap/", 0) == 0 || k.rfind("nic/", 0) == 0 ||
        k.rfind("fresh/", 0) == 0) {
      continue;
    }
    for (const auto& s : snap.samples) {
      if (s.mapped_port != 0 && !s.mapped_ip.empty() &&
          s.received_ms <= now_mono_ms &&
          (now_mono_ms - s.received_ms) <= effective_max_age) {
        return true;
      }
    }
  }
  return false;
}

bool IceAgent::ShouldMarkLocalUdpBlocked(bool aux_any_udp_ok,
                                         bool has_live_udp_stun_evidence) {
  return !aux_any_udp_ok && !has_live_udp_stun_evidence;
}

}  // namespace minirtc
