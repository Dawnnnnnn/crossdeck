#include "ice_agent.h"

#include <glib.h>

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "ice_server_resolver.h"
#include "ice_utils.h"
#include "log.h"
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
#endif

// #define SAVE_IO_STREAM

namespace minirtc {

namespace {

constexpr int64_t kPunchTriggerDelayMs = 250;
constexpr int64_t kStandalonePunchDelayMs = 1500;
constexpr guint kBackupTurnDelayMs = 150;
constexpr guint kHistoryCheckpointDelayMs = 2000;
constexpr guint kRoamWatchIntervalMs = 2000;
constexpr int64_t kRoamDebounceMs = 5000;
constexpr int64_t kBetterPathEvalIntervalMs = 60000;
constexpr uint8_t kPmtuMagic[4] = {0xf3, 0x4d, 0x54, 0x55};
constexpr uint8_t kPmtuTypeProbe = 1;
constexpr uint8_t kPmtuTypeAck = 2;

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
  punch_relay_ready_ms_ = 0;
  punch_original_deadline_ms_ = 0;
  punch_standalone_armed_ms_ = 0;
  punch_remote_pwd_.clear();
  pending_signaling_controls_.clear();
  pending_inband_controls_.clear();
  last_punch_stop_ms_ = 0;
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
                                                allow_fallback, 6, 8);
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
      tcp_stun_endpoints_.clear();
      std::set<std::string> seen_tcp_stun;
      auto append_tcp_stun = [&](const StunEndpoint& ep) {
        if (ep.host.empty() || ep.port == 0) return;
        const std::string key = ep.host + ":" + std::to_string(ep.port);
        if (seen_tcp_stun.insert(key).second) {
          tcp_stun_endpoints_.push_back(ep);
        }
      };
      for (const auto& server : ice_config_.servers) {
        if (!server.host.empty() && server.port != 0) {
          append_tcp_stun({server.host, server.port});
        }
      }
      for (const auto& ep : DefaultFallbackTcpStunServers()) {
        append_tcp_stun(ep);
      }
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
#if defined(MINIRTC_IOS) || defined(__ANDROID__)
    // Mobile libnice builds omit UPnP; keep runtime settings and logs aligned.
    g_object_set(agent, "upnp", FALSE, nullptr);
    LOG_DEBUG("ICE UPnP mapping disabled in mobile builds");
#else
    // Enable port mapping unless the caller explicitly requires relay-only ICE.
    const bool enable_upnp =
        !direct_policy_.enabled() && !MiniRtcIsRelayOnly(turn_mode_);
    g_object_set(agent, "upnp", enable_upnp,
                 "upnp-timeout", 3000u, nullptr);
    LOG_DEBUG("ICE UPnP mapping [{}], discovery timeout 3000 ms",
             enable_upnp);
#endif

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

    nice_agent_attach_recv(agent, stream_id_, NICE_COMPONENT_TYPE_RTP,
                           g_main_loop_get_context(loop),
                           &IceAgent::OnNiceRecvStatic, this);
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
  if (tcp_punch_engine_) {
    tcp_punch_engine_->Stop();
  }
  if (aux_probe_thread_.joinable()) {
    aux_probe_thread_.join();
  }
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
  // Only the standard media fingerprint requests SRTP. The punch fingerprint
  // authenticates DTLS independently and preserves legacy RTP fallback.
  if (fingerprints->fingerprint.empty()) enable_srtp_ = false;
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
      auto& snapshot = self->punch_snapshots_[key];
      if (!snapshot.socket) {
        snapshot.socket = ++self->punch_snapshot_id_;
        snapshot.generation = self->punch_epoch_;
        snapshot.local_ip = base;
        snapshot.local_port = nice_address_get_port(&sample->base_addr);
        snapshot.component = sample->component_id;
        snapshot.addr_family = DetectIpFamily(base);
        snapshot.nic_kind = ClassifyLocalIpNicKind(base);
        snapshot.nic_cost = NicKindCost(snapshot.nic_kind);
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
      }
      snapshot.samples.push_back(
          {snapshot.socket, snapshot.generation, server_ip, mapped,
           static_cast<uint16_t>(server_port),
           static_cast<uint16_t>(nice_address_get_port(&sample->addr)),
           g_get_monotonic_time() / 1000, sequence});
      if (snapshot.samples.size() == 1 &&
          self->aux_probe_done_.load(std::memory_order_acquire)) {
        snapshot.single_sample_fallback = true;
      }
    }
    analysis = AnalyzeNatMappings(
        samples, base, nice_address_get_port(&sample->base_addr));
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
    self->endpoint_tracker_.Update({{mapped, mapped_port, "stun"}}, now_ms);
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
    std::string probe_local_ip;
    GList* ips = nice_interfaces_get_local_ips(FALSE);
    for (GList* it = ips; it; it = it->next) {
      const char* s = static_cast<const char*>(it->data);
      if (s && DetectIpFamily(s) == 4) {
        probe_local_ip = s;
        break;
      }
    }
    g_list_free_full(ips, g_free);
    StartAuxNatProbes(probe_local_ip, 0, NatType::Unknown);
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
      if (g_socket_get_socket_type(socket) != G_SOCKET_TYPE_DATAGRAM) continue;
      // UDP ICMP Port Unreachable immunity (Windows
      // SIO_UDP_CONNRESET = FALSE; Linux IP_RECVERR = 0).
      DisableUdpConnReset(static_cast<intptr_t>(g_socket_get_fd(socket)));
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
               : 1200u;
      return static_cast<long>(std::max<uint32_t>(1200u, mtu));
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

  SSL_CTX_set_verify(ssl_ctx_, SSL_VERIFY_PEER, nullptr);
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

void IceAgent::OnNiceRecvStatic(NiceAgent* agent, guint stream_id,
                                guint component_id, guint size, gchar* buffer,
                                gpointer data) {
  IceAgent* self = reinterpret_cast<IceAgent*>(data);
  if (!self) return;
  self->OnNiceRecv(agent, stream_id, component_id, size, buffer);
}

void IceAgent::OnNiceRecv(NiceAgent* agent, guint stream_id, guint component_id,
                          guint size, gchar* buffer) {
#ifdef SAVE_IO_STREAM
  if (file_in_) fwrite(buffer, 1, size, file_in_);
#endif

  if (dtls_failed_ || send_disabled_ || destroyed_) return;
  if (size >= 8 && buffer &&
      HandleInBandPmtuPacket(reinterpret_cast<const uint8_t*>(buffer), size)) {
    return;
  }
  if (punch_remote_supported_ && dtls_peer_verified_) MaybeStartPunch();
  if (punch_negotiated_once_ &&
      punch::IsMagic(reinterpret_cast<uint8_t*>(buffer), size)) {
    const int64_t now_ms = g_get_monotonic_time() / 1000;
    if (punch_runtime_ && !send_disabled_) {
      punch_runtime_->Control(reinterpret_cast<uint8_t*>(buffer), size,
                              now_ms);
    } else if (!punch_runtime_ && !send_disabled_) {
      if (size <= punch::kControlMax && pending_inband_controls_.size() < 16) {
        pending_inband_controls_.emplace_back(
            reinterpret_cast<const uint8_t*>(buffer),
            reinterpret_cast<const uint8_t*>(buffer) + size);
      }
      if (!punch_early_control_seen_) {
        punch_early_control_seen_ = true;
        LOG_DEBUG("ICE punch session={:016x} event=packet-before-runtime",
                  punch_log_id_.load());
      }
      if (dtls_peer_verified_ && punch_remote_supported_ && !punch_source_ &&
          relay_fallback_mode_.load(std::memory_order_acquire) == 0) {
        NiceCandidate *local = nullptr, *remote = nullptr;
        const bool is_relay_pair =
            agent_ && stream_id_ &&
            nice_agent_get_selected_pair(agent_, stream_id_, 1, &local,
                                         &remote) &&
            local && remote &&
            (local->type == NICE_CANDIDATE_TYPE_RELAYED ||
             remote->type == NICE_CANDIDATE_TYPE_RELAYED);
        if (!punch_attempted_) {
          bool has_snapshot = false;
          {
            std::lock_guard<std::mutex> lock(nat_mutex_);
            has_snapshot = !punch_snapshots_.empty();
          }
          if (has_snapshot) {
            punch_mapping_updated_ = true;
            MaybeStartPunch();
          }
        } else if (is_relay_pair && now_ms - last_punch_stop_ms_ >= 5000) {
          // Peer initiated a fresh in-band punch round (e.g., manual restart
          // or periodic upgrade timer firing earlier on the remote side).
          ++punch_epoch_;
          {
            std::lock_guard<std::mutex> lock(nat_mutex_);
            const bool aux_done =
                aux_probe_done_.load(std::memory_order_acquire);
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
          punch_standalone_active_ = false;
          punch_mapping_updated_ = true;
          const int64_t window_ms = punch_v2_supported_
                                        ? punch_config_.v2_total_duration_ms
                                        : 30000;
          punch_original_deadline_ms_ = now_ms + window_ms;
          if (nice_agent_punch_get_v2_abi() >= 4) {
            nice_agent_punch_extend_deadline(
                agent_, stream_id_, 1, punch_original_deadline_ms_ * 1000);
          }
          LOG_INFO(
              "ICE punch session={:016x} event=peer-inband-restart epoch={} "
              "window_ms={}",
              punch_log_id_.load(), punch_epoch_, window_ms);
          MaybeStartPunch();
        }
      }
    }
    return;  // Includes relay-carried PROBE: never forward to
             // DTLS/SRTP/business.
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

  if (on_recv_) {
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
  self->DispatchIceCallback([self] { self->ProbePredictedRemoteCandidates(); });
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
              self->CancelLateCheck();
              self->RememberDirectPath();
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
                self->path_mtu_prober_.Reset();
                self->pmtu_df_applied_ = false;
                self->nat_lifetime_prober_.Start(g_get_monotonic_time() / 1000);
              }
            } else {
              {
                std::lock_guard<std::mutex> lock(self->p2p_diag_mutex_);
                self->cached_p2p_diag_.p2p_transport.clear();
              }
              self->path_mtu_prober_.Reset();
              self->pmtu_df_applied_ = false;
              self->CancelHistoryCheckpoint();
              // Anchor all timers to first relay selection, never to a recheck.
              if (!self->relay_selected_ms_) {
                self->relay_selected_ms_ = g_get_monotonic_time() / 1000;
                self->ScheduleLateCheck();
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

void IceAgent::OnPunchSignalingControl(const std::string& wire_candidate) {
  auto decoded = punch::DecodeSignalingControlCandidate(wire_candidate);
  if (!decoded || decoded->empty()) return;
  DispatchIceCallback([this, bytes = std::move(*decoded)]() mutable {
    if (destroyed_ || send_disabled_) return;
    const int64_t now = g_get_monotonic_time() / 1000;
    if (punch_runtime_) {
      punch_runtime_->Control(bytes.data(), bytes.size(), now);
      return;
    }
    if (pending_signaling_controls_.size() < 16) {
      pending_signaling_controls_.push_back(std::move(bytes));
    }
    MaybeStartPunch();
  });
}

int IceAgent::SetRelayFallbackMode(uint8_t mode) {
  if (mode > 2 || destroyed_ || !nice_inited_) return -1;
  relay_fallback_mode_.store(mode, std::memory_order_release);
  DispatchIceCallback([this, mode] {
    if (destroyed_ || !agent_ || !stream_id_) return;
    if (mode != 0 && punch_runtime_) {
      RefreshCachedPunchDiagnosticsLocked();
      punch_runtime_->Stop("route-degraded", /*notify=*/true,
                           /*prune_checks=*/true);
      punch_runtime_.reset();
    }
    const gboolean ok =
        nice_agent_set_relay_fallback(agent_, stream_id_, 1, mode);
    LOG_INFO("ICE relay fallback mode={} applied={}", mode, ok ? "true" : "false");
  });
  return 0;
}

int IceAgent::RestartP2pPunch() {
  if (destroyed_ || !nice_inited_ || !punch_remote_supported_) return -1;
  relay_fallback_mode_.store(0, std::memory_order_release);
  DispatchIceCallback([this] {
    if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
    nice_agent_set_relay_fallback(agent_, stream_id_, 1, 0);
    StopPunch();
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
          // Keep existing NAT observation fresh for immediate re-punching.
          s.received_ms = now_ms;
        }
      }
    }
    punch_attempted_ = false;
    tcp_punch_attempted_.store(false, std::memory_order_release);
    if (tcp_punch_engine_) tcp_punch_engine_->Stop();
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
    if (has_dtls_relay && nice_agent_punch_get_v2_abi() >= 4) {
      extended_inband = nice_agent_punch_extend_deadline(
                            agent_, stream_id_, 1,
                            punch_original_deadline_ms_ * 1000) == TRUE;
    }
    if (extended_inband) {
      // Prefer the already-verified DTLS/Relay control channel rather than
      // forcing standalone signaling when TURN+DTLS is live.
      punch_standalone_active_ = false;
    } else {
      if (nice_agent_punch_get_v2_abi() >= 4) {
        nice_agent_punch_extend_deadline(agent_, stream_id_, 1,
                                         punch_original_deadline_ms_ * 1000);
      }
      if (nice_agent_punch_get_v2_abi() >= 2) {
        nice_agent_punch_set_standalone(agent_, stream_id_, 1, TRUE,
                                        punch_original_deadline_ms_ * 1000);
        punch_standalone_active_ = true;
      }
    }
    LOG_INFO(
        "ICE punch session={:016x} event=manual-restart epoch={} window_ms={} "
        "standalone={}",
        punch_log_id_.load(), punch_epoch_, window_ms,
        punch_standalone_active_);
    MaybeStartPunch();
  });
  return 0;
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
  const int64_t now_ms = g_get_monotonic_time() / 1000;
  endpoint_tracker_.Update({{lease.external_ip, lease.external_port, "portmap"}},
                           now_ms);
  DispatchIceCallback([this, local_ip, local_port, lease]() {
    if (destroyed_ || send_disabled_ || !agent_ || !stream_id_) return;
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
    // If the mapped external address is globally routable, also publish it in
    // punch_snapshots_ as a static Cone/FullCone endpoint so v2 punching can
    // use it even if outbound STUN saw Symmetric NAT!
    if (lease.external_is_public && punch_config_.enabled() &&
        PunchPlatformSupported()) {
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
          snap.nic_cost = NicKindCost(snap.nic_kind);
          snap.nat_filter = NatFilterType::FullCone;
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

void IceAgent::StartRoamWatch() {
  if (direct_policy_.enabled() || ice_config_.proxy ||
      MiniRtcIsRelayOnly(turn_mode_) || roam_watch_source_ || !gcontext_)
    return;
  local_ip_fingerprint_ = ComputeLocalIpFingerprint();
  roam_watch_source_ = g_timeout_source_new(kRoamWatchIntervalMs);
  g_source_set_callback(roam_watch_source_, RoamWatchTickStatic, this, nullptr);
  g_source_attach(roam_watch_source_, gcontext_);
}

void IceAgent::StopRoamWatch() {
  if (!roam_watch_source_) return;
  g_source_destroy(roam_watch_source_);
  g_source_unref(roam_watch_source_);
  roam_watch_source_ = nullptr;
}

gboolean IceAgent::RoamWatchTickStatic(gpointer data) {
  auto* self = static_cast<IceAgent*>(data);
  if (!self || self->destroyed_ || self->send_disabled_) return G_SOURCE_REMOVE;
  const int64_t now_ms = g_get_monotonic_time() / 1000;
  // 1. Network roam detection (WiFi <-> 4G / cable plug-unplug / VPN change).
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
          selected_local_lost ? 1000 : kRoamDebounceMs;
      if (now_ms - self->last_roam_rebind_ms_ >= debounce_ms) {
        self->OnNetworkInterfaceChanged(fp, now_ms);
      }
    } else if (self->local_ip_fingerprint_.empty() && !fp.empty()) {
      self->local_ip_fingerprint_ = fp;
    }
  }
  // 2. Drive Path MTU Discovery on active direct UDP paths.
  self->TickPathMtuProber(now_ms);
  return G_SOURCE_CONTINUE;
}

void IceAgent::OnNetworkInterfaceChanged(const std::string& new_fingerprint,
                                         int64_t now_ms) {
  local_ip_fingerprint_ = new_fingerprint;
  last_roam_rebind_ms_ = now_ms;
  const uint32_t count =
      roam_rebind_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
  {
    std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
    cached_p2p_diag_.roam_rebind_count = count;
  }
  LOG_INFO(
      "ICE network interface change detected (roam #{}): refreshing caches and "
      "re-punching without dropping session",
      count);
  if (port_mapping_client_) {
    port_mapping_client_->NoteNetworkDown();
  }
  port_mapping_started_.store(false, std::memory_order_release);
  hairpin_state_.store(-1, std::memory_order_release);
  endpoint_tracker_.Clear();
  path_mtu_prober_.Reset();
  pmtu_df_applied_ = false;
  nat_lifetime_prober_.Reset();
  if (aux_probe_done_.load(std::memory_order_acquire)) {
    if (aux_probe_thread_.joinable()) aux_probe_thread_.join();
    aux_probe_started_.store(false, std::memory_order_release);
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
          "ICE hotplug refresh added {} new local interface(s) "
          "(Make-Before-Break, total={})",
          added, total_hotplug);
    }
  }
#endif
  if (nice_agent_punch_get_v2_abi() >= 4 && agent_ && stream_id_) {
    nice_agent_punch_extend_deadline(agent_, stream_id_, 1,
                                     (now_ms + 180000) * 1000);
    // If the currently selected direct pair's local NIC just disappeared,
    // immediately nominate a surviving local UDP HOST candidate (e.g. a
    // pre-warmed hotplug-* interface) for seamless Make-Before-Break failover.
    NiceCandidate *sel_local = nullptr, *sel_remote = nullptr;
    if (nice_agent_get_selected_pair(agent_, stream_id_, 1, &sel_local,
                                     &sel_remote) &&
        sel_local && sel_remote &&
        sel_local->type != NICE_CANDIDATE_TYPE_RELAYED &&
        sel_remote->type != NICE_CANDIDATE_TYPE_RELAYED &&
        sel_remote->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
      const auto& sel_base = nice_address_is_valid(&sel_local->base_addr)
                                 ? sel_local->base_addr
                                 : sel_local->addr;
      char sel_base_ip[NICE_ADDRESS_STRING_LEN] = {};
      if (nice_address_is_valid(&sel_base)) {
        nice_address_to_string(&sel_base, sel_base_ip);
      }
      if (sel_base_ip[0] && !IpInFingerprint(sel_base_ip, new_fingerprint)) {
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
  if (punch_remote_supported_.load(std::memory_order_acquire) &&
      relay_fallback_mode_.load(std::memory_order_acquire) == 0) {
    RestartP2pPunch();
  }
}

void IceAgent::TickPathMtuProber(int64_t now_ms) {
  if (!dtls_peer_verified_ || !agent_ || !stream_id_ || send_disabled_ ||
      destroyed_)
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
  if (!pmtu_df_applied_) {
    auto* sockets = nice_agent_get_sockets(agent_, stream_id_, 1);
    if (sockets) {
      for (guint i = 0; i < sockets->len; ++i) {
        auto* sock = G_SOCKET(g_ptr_array_index(sockets, i));
        if (g_socket_get_socket_type(sock) == G_SOCKET_TYPE_DATAGRAM) {
          SetSocketDontFragment(static_cast<intptr_t>(g_socket_get_fd(sock)),
                                is_v6, true);
        }
      }
      g_ptr_array_unref(sockets);
    }
    pmtu_df_applied_ = true;
  }

  path_mtu_prober_.OnTick(now_ms);
  if (path_mtu_prober_.completed()) return;

  const uint32_t ip_udp_overhead = is_v6 ? 48u : 28u;
  const auto sizes = path_mtu_prober_.NextProbes(now_ms, 2);
  for (uint32_t wire_mtu : sizes) {
    if (wire_mtu <= ip_udp_overhead + 8u) continue;
    const size_t payload_len = wire_mtu - ip_udp_overhead;
    const uint32_t probe_id = next_pmtu_probe_id_++;
    std::vector<uint8_t> pkt(payload_len, 0);
    std::memcpy(pkt.data(), kPmtuMagic, 4);
    pkt[4] = kPmtuTypeProbe;
    pkt[5] = 0;
    pkt[6] = static_cast<uint8_t>((probe_id >> 8) & 0xffu);
    pkt[7] = static_cast<uint8_t>(probe_id & 0xffu);
    const gint sent = nice_agent_send(
        agent_, stream_id_, 1, static_cast<guint>(pkt.size()),
        reinterpret_cast<const gchar*>(pkt.data()));
    if (sent == static_cast<gint>(pkt.size())) {
      path_mtu_prober_.OnProbeSent(wire_mtu, probe_id, now_ms);
    } else {
      path_mtu_prober_.OnProbeErrorMsgSize(wire_mtu);
    }
  }
}

bool IceAgent::HandleInBandPmtuPacket(const uint8_t* data, size_t len) {
  if (!data || len < 8 || std::memcmp(data, kPmtuMagic, 4) != 0) return false;
  if (!dtls_peer_verified_ || destroyed_ || send_disabled_) return true;
  const uint8_t type = data[4];
  const uint16_t probe_id =
      static_cast<uint16_t>((uint16_t(data[6]) << 8) | uint16_t(data[7]));
  if (type == kPmtuTypeProbe) {
    NiceCandidate *local = nullptr, *remote = nullptr;
    const bool is_v6 =
        (agent_ && stream_id_ &&
         nice_agent_get_selected_pair(agent_, stream_id_, 1, &local, &remote) &&
         local && nice_address_ip_version(&local->addr) == 6);
    const uint32_t wire_mtu = static_cast<uint32_t>(len + (is_v6 ? 48u : 28u));
    uint8_t ack[12] = {};
    std::memcpy(ack, kPmtuMagic, 4);
    ack[4] = kPmtuTypeAck;
    ack[5] = 0;
    ack[6] = static_cast<uint8_t>((probe_id >> 8) & 0xffu);
    ack[7] = static_cast<uint8_t>(probe_id & 0xffu);
    ack[8] = static_cast<uint8_t>((wire_mtu >> 24) & 0xffu);
    ack[9] = static_cast<uint8_t>((wire_mtu >> 16) & 0xffu);
    ack[10] = static_cast<uint8_t>((wire_mtu >> 8) & 0xffu);
    ack[11] = static_cast<uint8_t>(wire_mtu & 0xffu);
    if (agent_ && stream_id_) {
      nice_agent_send(agent_, stream_id_, 1, sizeof(ack),
                      reinterpret_cast<const gchar*>(ack));
    }
    return true;
  }
  if (type == kPmtuTypeAck && len >= 12) {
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
        char rip[NICE_ADDRESS_STRING_LEN] = {};
        nice_address_to_string(&rc->addr, rip);
        PathCandidateQuality cand_q;
        cand_q.ip = rip;
        cand_q.port = nice_address_get_port(&rc->addr);
        cand_q.is_relay = false;
        cand_q.is_tcp = false;
        cand_q.addr_family = static_cast<uint8_t>(lfam);
        // Estimate scope-preferred LAN or direct UDP replacement candidate.
        cand_q.rtt_ms = current_rtt_ms;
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
          "candidate={}:{} triggered={}",
          current_rtt_ms, best_q.ip, best_q.port, triggered ? "true" : "false");
    }
  });
}

void IceAgent::StartAuxNatProbes(const std::string& local_ip,
                                 uint16_t reference_port,
                                 NatType observed_nat) {
  if (direct_policy_.enabled() || ice_config_.proxy ||
      MiniRtcIsRelayOnly(turn_mode_) || destroyed_ ||
      !EnabledByDefault("MINIRTC_AUX_STUN_PROBES"))
    return;
  if (udp_stun_endpoints_.empty() && tcp_stun_endpoints_.empty()) return;
  if (aux_probe_started_.exchange(true)) return;
  aux_probe_done_.store(false, std::memory_order_release);
  const auto raw_udp_servers = udp_stun_endpoints_;
  const auto tcp_servers = tcp_stun_endpoints_;
  aux_probe_thread_ = std::thread([this, local_ip, reference_port, observed_nat,
                                   raw_udp_servers, tcp_servers]() {
    struct DoneGuard {
      std::atomic<bool>& flag;
      ~DoneGuard() { flag.store(true, std::memory_order_release); }
    } guard{aux_probe_done_};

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
      gw_fp = ComputeGatewayFingerprint(local_ip, gw_ip);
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
          const int64_t age_ms =
              std::max<int64_t>(0, now_unix_ms() - cached_profile->updated_at_ms);
          if (age_ms <= NatProfileCache::kEgressPoolFreshMs &&
              !cached_profile->known_egress_ips.empty()) {
            std::lock_guard<std::mutex> lock(nat_mutex_);
            for (auto& [_, snap] : punch_snapshots_) {
              if (snap.addr_family != 4) continue;
              for (const auto& eip : cached_profile->known_egress_ips) {
                if (IsPublicIpv4ForPrediction(eip) &&
                    std::find(snap.extra_ips.begin(), snap.extra_ips.end(),
                              eip) == snap.extra_ips.end() &&
                    snap.extra_ips.size() < 4) {
                  snap.extra_ips.push_back(eip);
                }
              }
            }
          }
          LOG_INFO(
              "ICE NAT profile cache hit: fp={} nat={} step={} filter={} "
              "hops={} double_nat={} egress_ips={} working_stuns={} hits={}",
              gw_fp.substr(0, 12), cached_profile->nat_type,
              cached_profile->port_step, cached_profile->nat_filter,
              cached_profile->detected_nat_hops, cached_profile->double_nat,
              cached_profile->known_egress_ips.size(),
              cached_profile->working_stun_servers.size(),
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

    // 0. Staggered concurrent early-stop STUN probe +
    // Captive Portal & firewall detection when UDP is completely blocked.
    bool udp_ok = true;
    bool conc_varies = false;
    size_t conc_responses = 0;
    uint16_t conc_ref_port = reference_port;
    if (!udp_servers.empty()) {
      const auto conc = ProbeStunConcurrent(udp_servers, local_ip, 1500, 3,
                                            &aux_probe_cancelled_);
      udp_ok = conc.udp_reachable;
      aux_udp_stun_ok_.store(udp_ok, std::memory_order_release);
      conc_varies = conc.mapping_varies_by_dest;
      conc_responses = conc.observations.size();
      if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_) {
        if (conc.udp_reachable) {
          std::vector<StunServerObservation> sorted_obs = conc.observations;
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
          if (conc.best_mapped.valid()) {
            fresh_mapped_port_.store(conc.best_mapped.port,
                                     std::memory_order_release);
            if (!conc_ref_port) conc_ref_port = conc.best_mapped.port;
          }
          std::set<std::string> distinct_public_ips;
          if (conc.best_mapped.valid() &&
              IsPublicIpv4ForPrediction(conc.best_mapped.ip)) {
            distinct_public_ips.insert(conc.best_mapped.ip);
          }
          for (const auto& obs : conc.observations) {
            if (obs.mapped.valid() && IsPublicIpv4ForPrediction(obs.mapped.ip)) {
              distinct_public_ips.insert(obs.mapped.ip);
            }
          }
          for (const auto& eip : conc.extra_ips) {
            if (IsPublicIpv4ForPrediction(eip)) {
              distinct_public_ips.insert(eip);
            }
          }
          for (const auto& ip : distinct_public_ips) {
            if (live_profile.known_egress_ips.size() < 6) {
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
          std::vector<TrackedEndpoint> observed;
          for (const auto& sm : conc.stable_mapped) {
            if (sm.valid()) observed.push_back({sm.ip, sm.port, "stun"});
          }
          const auto retained = endpoint_tracker_.Update(
              observed, g_get_monotonic_time() / 1000);
          std::lock_guard<std::mutex> lock(nat_mutex_);
          for (auto& [_, snap] : punch_snapshots_) {
            if (snap.addr_family != 4) continue;
            for (const auto& eip : conc.extra_ips) {
              if (std::find(snap.extra_ips.begin(), snap.extra_ips.end(),
                            eip) == snap.extra_ips.end() &&
                  snap.extra_ips.size() < 4) {
                snap.extra_ips.push_back(eip);
              }
            }
            for (const auto& te : retained) {
              if (!te.ip.empty() &&
                  std::find(snap.extra_ips.begin(), snap.extra_ips.end(),
                            te.ip) == snap.extra_ips.end() &&
                  snap.extra_ips.size() < 4) {
                snap.extra_ips.push_back(te.ip);
              }
            }
          }
          LOG_INFO(
              "ICE concurrent STUN probe: reachable=true responses={} "
              "varies={} elapsed_ms={} extra_ips={}",
              conc.observations.size(), conc.mapping_varies_by_dest,
              conc.elapsed_ms, conc.extra_ips.size());
        }
      }
    }
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    auto run_cross_socket_probe = [&](bool single_stun_mode) {
      const uint16_t step_ref_port = single_stun_mode ? 0 : conc_ref_port;
      const auto step_res = ProbeCrossSocketStep(
          udp_servers, step_ref_port, local_ip, 450, &aux_probe_cancelled_);
      if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_ && step_res.confirmed) {
        if (!step_res.samples.empty() && step_res.samples.back().valid()) {
          fresh_mapped_port_.store(step_res.samples.back().port,
                                   std::memory_order_release);
        } else if (const auto fresh = RefreshFreshMappedEndpoint(
                       udp_servers, local_ip, 400, &aux_probe_cancelled_);
                   fresh && fresh->valid()) {
          fresh_mapped_port_.store(fresh->port, std::memory_order_release);
        }
        const bool promote_linear =
            step_res.linear && step_res.port_step != 0 &&
            (!single_stun_mode || !step_res.port_preserving);
        {
          std::lock_guard<std::mutex> lock(nat_mutex_);
          for (auto& [_, snap] : punch_snapshots_) {
            if (snap.addr_family != 4) continue;
            if (promote_linear && (local_ip.empty() || snap.local_ip == local_ip)) {
              snap.cross_socket_linear_confirmed = true;
              snap.cross_socket_step = step_res.port_step;
              snap.cross_socket_jitter = step_res.port_jitter;
            }
            for (const auto& sample : step_res.samples) {
              if (!sample.valid()) continue;
              if (std::find(snap.extra_ips.begin(), snap.extra_ips.end(),
                            sample.ip) == snap.extra_ips.end() &&
                  snap.extra_ips.size() < 4) {
                snap.extra_ips.push_back(sample.ip);
              }
            }
          }
        }
        if (promote_linear) {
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
              live_profile.known_egress_ips.size() < 6) {
            live_profile.known_egress_ips.push_back(sample.ip);
          }
        }
        LOG_INFO(
            "ICE cross-socket step probe: confirmed={} linear={} "
            "port_preserving={} step={} jitter={} samples={}",
            step_res.confirmed, step_res.linear, step_res.port_preserving,
            step_res.port_step, step_res.port_jitter, step_res.samples.size());
      }
    };
    // 0b. Enterprise single-STUN fast path: when only 1 STUN server responded
    // (conc_responses == 1, meaning ProbeStunConcurrent already waited 1.5s and
    // libnice same-socket STUN gathering has finished), run cross-socket step
    // probing and enable single-sample fallback BEFORE slower TCP STUN / NAT
    // filter timeouts so Punch v2 starts immediately once DTLS finishes.
    const bool single_stun_only = (udp_ok && conc_responses == 1);
    if (single_stun_only && !udp_servers.empty()) {
      run_cross_socket_probe(/*single_stun_mode=*/true);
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
    if (!tcp_servers.empty()) {
      const auto tcp_res = ProbeTcpStun(tcp_servers, local_ip, 0, 1000,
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
          DispatchIceCallback([this] { MaybeStartPunch(); });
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
                         fallback.extra_ips.size() < 3) {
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
    if (aux_probe_cancelled_.load(std::memory_order_acquire) || destroyed_) {
      return;
    }
    // 1a. TOP1: NAT Hairpinning (Loopback) self-test so same-NAT peers can
    // avoid wasting punch budget on dead self-hairpinning paths.
    if (udp_ok && !udp_servers.empty()) {
      const auto hp = ProbeNatHairpinning(udp_servers, local_ip, 220,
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
    // 1a-bis. Unprivileged ICMP Time-Exceeded NAT depth calibration:
    // Measures exact private/CGNAT router hop count before the first public IP
    // (works even when UPnP is disabled or STUN ports are DPI-filtered).
    if (!udp_servers.empty() &&
        !aux_probe_cancelled_.load(std::memory_order_acquire) && !destroyed_) {
      const auto depth =
          ProbeNatDepth(udp_servers, local_ip, 5, 450, &aux_probe_cancelled_);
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
    // 1b. When UDP is completely unreachable, probe for Captive Portal
    // (hotel/airport WiFi) and strict egress firewall (TCP:53 circuit breaker).
    if (!udp_ok) {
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
          !fw_cfg.targets.empty() &&
          !aux_probe_cancelled_.load(std::memory_order_acquire) &&
          !destroyed_) {
        size_t reachable = 0;
        size_t timed_out = 0;
        const uint32_t probe_to = std::min<uint32_t>(fw_cfg.timeout_ms, 1500u);
        for (const auto& target : fw_cfg.targets) {
          if (aux_probe_cancelled_.load(std::memory_order_acquire) ||
              destroyed_)
            break;
          bool refused = false;
          if (PunchFirewallProbe::ProbeSingleTarget(local_ip, target, probe_to,
                                                    nullptr, &refused)) {
            ++reachable;
          } else if (!refused) {
            ++timed_out;
          }
        }
        if (!aux_probe_cancelled_.load(std::memory_order_acquire) &&
            !destroyed_ && reachable == 0 &&
            timed_out == fw_cfg.targets.size()) {
          {
            std::lock_guard<std::mutex> lock(p2p_diag_mutex_);
            cached_p2p_diag_.punch_firewall_blocked = true;
            if (cached_p2p_diag_.punch_stage.empty()) {
              cached_p2p_diag_.punch_stage = "firewall-blocked";
            }
          }
          LOG_WARN(
              "ICE firewall probe (UDP-blocked path): all {} TCP:53 targets "
              "timed out",
              fw_cfg.targets.size());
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
    if (!single_stun_only && udp_ok && !udp_servers.empty() &&
        (observed_nat == NatType::RandomSymmetric ||
         observed_nat == NatType::LinearSymmetric || conc_varies)) {
      run_cross_socket_probe(/*single_stun_mode=*/false);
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
      if (udp_ok) {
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
          punch_mapping_updated_ = true;
          MaybeStartPunch();
        });
      }
    }
  });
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
                 synthesized.extra_ips.size() < 3) {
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
  cfg.peer_endpoints.push_back({remote_tcp->ip, remote_tcp->port});
  for (const auto& eip : remote_tcp->extra_ips) {
    if (!eip.empty() && eip != remote_tcp->ip) {
      cfg.peer_endpoints.push_back({eip, remote_tcp->port});
    }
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
  const bool started = tcp_punch_engine_->Start(
      cfg, [this](TcpPunchResult res) {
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
  NiceCandidate *local = nullptr, *remote = nullptr;
  const bool has_pair = nice_agent_get_selected_pair(agent_, stream_id_, 1,
                                                     &local, &remote) &&
                        local && remote;
  const bool is_relay_pair =
      has_pair && (local->type == NICE_CANDIDATE_TYPE_RELAYED ||
                   remote->type == NICE_CANDIDATE_TYPE_RELAYED);
  if (has_pair && !is_relay_pair) return;

  const bool standalone = ShouldStartStandalonePunch();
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
  const bool standalone = self->ShouldStartStandalonePunch();
  const bool auth_ready = standalone || self->dtls_peer_verified_.load();
  if (!self->destroyed_ && !self->send_disabled_ && auth_ready &&
      self->punch_remote_supported_) {
    if (self->punch_runtime_) {
      keep = self->punch_runtime_->Tick(now);
      self->RefreshCachedPunchDiagnosticsLocked();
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
      const uint16_t fresh_port =
          self->fresh_mapped_port_.load(std::memory_order_acquire);
      {
        std::lock_guard<std::mutex> lock(self->nat_mutex_);
        for (const auto& entry : self->punch_snapshots_) {
          auto snap = entry.second;
          if (snap.addr_family == 4 && fresh_port != 0) {
            snap.fresh_mapped_port = fresh_port;
          }
          snapshots.push_back(std::move(snap));
        }
      }
      const bool use_v2 = self->punch_v2_supported_.load();
      if (use_v2) {
        self->AppendGlobalIpv6Snapshots(snapshots, now);
      }
      bool has_usable = false;
      std::optional<PunchMappingSnapshot> chosen_v1;
      if (use_v2) {
        const auto groups = CollectPunchCandidateGroups(
            snapshots, selected_ip, self->punch_epoch_, now,
            self->punch_config_.v2_mapping_sample_max_age_ms,
            self->punch_config_.allow_ipv6, 4);
        has_usable = !groups.empty();
        if (has_usable) {
          // Dual-stack race guard: if only IPv6 is ready so far while an IPv4
          // snapshot is still gathering its 2nd STUN sample, wait briefly so we
          // include IPv4 in the first Hello instead of failing ineligible
          // against an IPv4-only peer.
          const bool has_v4_group = std::any_of(
              groups.begin(), groups.end(),
              [](const PunchCandidateGroup& g) { return g.addr_family == 4; });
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
                          eip != advertised_ip && synth.extra_ips.size() < 3) {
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
                                 synth.extra_ips.size() < 3) {
                        synth.extra_ips.push_back(eip);
                      }
                    }
                  }
                }
                if (advertised_ip.empty()) {
                  // Cold-start 0-STUN with no TCP STUN or cached egress IP:
                  // use RFC 5737 TEST-NET-2 placeholder so Peer B still enters
                  // RandomSymmetric pool mode, probes Peer A's real public
                  // endpoint, and learns its real public IP via encrypted
                  // Kind::ObservedAddr echo.
                  advertised_ip = "198.51.100.254";
                }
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
                  LOG_INFO(
                      "ICE punch v2 0-STUN DPI-resistant fallback armed: "
                      "host={}:{} advertised_ip={}",
                      best_host_ip, best_host_port, advertised_ip);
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
        opts.deadline_ms = deadline;
        opts.log_id = self->punch_log_id_.load();
        opts.retry_enabled = self->punch_retry_supported_.load();
        opts.allow_stable_pair = self->punch_stable_pair_supported_.load();
        opts.v2_enabled = use_v2;
        opts.standalone = standalone;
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
          opts.on_remote_tcp_info = [self](const PunchTcpHelloInfo& info) {
            {
              std::lock_guard<std::mutex> lock(self->tcp_punch_mutex_);
              self->remote_tcp_info_ = info;
            }
            LOG_INFO(
                "ICE peer advertised TCP P2P endpoint: {}:{} nat={} step={}",
                info.ip, info.port, TcpNatTypeName(info.nat_type),
                info.port_step);
          };
          opts.on_stopped = [self](const std::string& reason) {
            if (self->punch_runtime_) {
              const uint32_t ctrl_rtt = self->punch_runtime_->control_rtt_ms();
              if (ctrl_rtt > 0) {
                self->last_punch_control_rtt_ms_.store(
                    ctrl_rtt, std::memory_order_release);
              }
              self->RefreshCachedPunchDiagnosticsLocked();
            }
            if (reason == "ineligible" && self->punch_ineligible_retries_ < 1) {
              self->punch_ineligible_retry_pending_ = true;
            }
            if (reason == "firewall" || reason == "timeout" ||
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
          auto& pending_queue = standalone ? self->pending_signaling_controls_
                                           : self->pending_inband_controls_;
          if (!pending_queue.empty()) {
            auto queued = std::move(pending_queue);
            pending_queue.clear();
            for (const auto& pkt : queued) {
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
    if (self->punch_runtime_) {
      self->RefreshCachedPunchDiagnosticsLocked();
      self->punch_runtime_->Stop("state-change", false);
      self->punch_runtime_.reset();
      self->last_punch_stop_ms_ = now;
    }
    if (self->punch_source_) {
      g_source_unref(self->punch_source_);
      self->punch_source_ = nullptr;
    }
    if (self->punch_packet_handler_) {
      g_signal_handler_disconnect(self->agent_, self->punch_packet_handler_);
      self->punch_packet_handler_ = 0;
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
  if (!prof) {
    LOG_ERROR("No SRTP profile selected");
    return false;
  }

  size_t key_len = 0, salt_len = 0;
  if (std::strcmp(prof->name, "SRTP_AEAD_AES_128_GCM") == 0) {
    key_len = 16;
    salt_len = 12;  // AEAD GCM
  } else if (std::strcmp(prof->name, "SRTP_AES128_CM_SHA1_80") == 0 ||
             std::strcmp(prof->name, "SRTP_AES128_CM_SHA1_32") == 0) {
    key_len = 16;
    salt_len = 14;  // CTR + HMAC
  } else {
    key_len = 16;
    salt_len = 14;
  }

  const size_t total = 2 * (key_len + salt_len);

  std::vector<uint8_t> material(total);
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

  return true;
}

}  // namespace minirtc
