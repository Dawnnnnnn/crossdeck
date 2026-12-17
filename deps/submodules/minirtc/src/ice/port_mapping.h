/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PORT_MAPPING_H_
#define _PORT_MAPPING_H_

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace minirtc {

// Suppresses spurious ICMP Port Unreachable errors on unconnected UDP sockets
// (Windows SIO_UDP_CONNRESET = FALSE; Linux IP_RECVERR = 0 where applicable).
void DisableUdpConnReset(intptr_t sock_fd);

enum class PortMappingProtocol : uint8_t {
  None = 0,
  Pcp = 1,
  NatPmp = 2,
  Upnp = 3,
};

const char* PortMappingProtocolName(PortMappingProtocol p);

struct PortMappingLease {
  PortMappingProtocol protocol = PortMappingProtocol::None;
  std::string gateway_ip;
  std::string external_ip;
  uint16_t internal_port = 0;
  uint16_t external_port = 0;
  uint32_t lifetime_sec = 0;
  uint32_t gateway_epoch = 0;
  std::array<uint8_t, 12> pcp_nonce{};
  bool external_is_public = false;
  std::string upnp_control_url;
  std::string upnp_service_type;

  bool valid() const {
    return protocol != PortMappingProtocol::None && !external_ip.empty() &&
           internal_port != 0 && external_port != 0 && lifetime_sec > 0;
  }
};

struct UpnpDiscoveredDevice {
  std::string location;
  std::string server;
  std::string usn;
  std::string source_ip;
};

struct PortMappingProbeResult {
  bool pmp = false;
  bool pcp = false;
  bool upnp = false;
  std::string gateway_ip;
  std::vector<UpnpDiscoveredDevice> upnp_devices;
};

struct UpnpServiceEndpoint {
  std::string service_type;
  std::string control_url;
  int priority_rank = 99;
};

// RFC 6887 PCP v2 codecs (24-byte ANNOUNCE / 60-byte MAP request / >=60-byte
// response).
std::vector<uint8_t> BuildPcpAnnounceRequest(const std::string& client_ip);

std::vector<uint8_t> BuildPcpMapRequest(const std::string& client_ip,
                                        uint16_t internal_port,
                                        uint16_t suggested_ext_port,
                                        uint32_t lifetime_sec,
                                        const std::array<uint8_t, 12>& nonce);

bool ParsePcpMapResponse(const uint8_t* data, size_t len,
                         const std::array<uint8_t, 12>& expected_nonce,
                         PortMappingLease& out,
                         uint8_t* out_result_code = nullptr);

// RFC 6886 NAT-PMP v0 codecs.
std::vector<uint8_t> BuildNatPmpPublicAddrRequest();

bool ParseNatPmpPublicAddrResponse(const uint8_t* data, size_t len,
                                   std::string& external_ip, uint32_t& epoch,
                                   uint16_t* out_result_code = nullptr);

std::vector<uint8_t> BuildNatPmpMapRequest(uint16_t internal_port,
                                           uint16_t suggested_ext_port,
                                           uint32_t lifetime_sec);

bool ParseNatPmpMapResponse(const uint8_t* data, size_t len,
                            PortMappingLease& out,
                            uint16_t* out_result_code = nullptr);

// Pure UPnP IGD v1/v2 XML & URL helpers.
std::string RewriteUrlHostIfDifferent(const std::string& url,
                                      const std::string& gateway_ip);

std::vector<UpnpServiceEndpoint> ParseUpnpServicesFromDeviceXml(
    const std::string& xml, const std::string& base_url);

std::string ExtractXmlTagValue(const std::string& xml, const std::string& tag);

// Protects against UPnP wildcard (0) and privileged (<1024) external ports:
// returns suggested_port if >= 1024, otherwise a random port in [1024, 65534].
uint16_t SanitizeUpnpExternalPort(uint16_t suggested_port);

// Returns true iff `ip` is a routable public IPv4 address suitable for SRFLX
// port-mapping candidate injection (strictly rejects RFC1918, CGNAT 100.64/10,
// RFC 2544 198.18/15, loopback, link-local, unspecified, and reserved ranges).
bool IsPublicPortMappingIp(const std::string& ip);

// Validates that a port-mapping lease is valid, has a verified public external
// IPv4, and (when live STUN public IP(s) are known) matches at least one STUN
// observed public IP so bogus/fake-success UPnP devices cannot inject dead IPs.
bool IsPortMappingLeaseSafeForInjection(
    const PortMappingLease& lease,
    const std::vector<std::string>& stun_public_ips = {});

// Cross-platform default IPv4 gateway discovery.
std::string DiscoverDefaultGatewayIpv4();

class PortMappingClient {
 public:
  explicit PortMappingClient(std::string gateway_ip = {},
                             uint16_t gateway_port = 5351,
                             uint32_t timeout_ms = 1200,
                             uint16_t upnp_ssdp_port = 1900);
  ~PortMappingClient();

  PortMappingClient(const PortMappingClient&) = delete;
  PortMappingClient& operator=(const PortMappingClient&) = delete;
  PortMappingClient(PortMappingClient&&) = delete;
  PortMappingClient& operator=(PortMappingClient&&) = delete;

  PortMappingProbeResult ProbeServices(const std::string& local_ip,
                                       uint32_t timeout_ms = 250);

  void NoteNetworkDown();

  std::optional<PortMappingLease> MapUdpPort(const std::string& local_ip,
                                             uint16_t internal_port,
                                             uint32_t lifetime_sec = 300);

  void MapUdpPortAsync(
      const std::string& local_ip, uint16_t internal_port,
      uint32_t lifetime_sec,
      std::function<void(std::optional<PortMappingLease>)> callback);

  bool ReleaseMapping(const PortMappingLease& lease,
                      const std::string& local_ip);

  void StartAutoRenew(
      const std::string& local_ip, uint16_t internal_port,
      const PortMappingLease& initial_lease, uint32_t renew_interval_ms = 0,
      std::function<void(const PortMappingLease&, uint32_t renew_count)>
          on_renewed = nullptr);

  void StopAutoRenew();

  uint32_t renew_count() const {
    return renew_count_.load(std::memory_order_acquire);
  }

  void Cancel();

 private:
  PortMappingProbeResult ProbeServicesInternal(
      const std::string& local_ip, uint32_t timeout_ms,
      const std::atomic<bool>* extra_cancel);

  std::optional<PortMappingLease> MapUdpPortInternal(
      const std::string& local_ip, uint16_t internal_port,
      uint32_t lifetime_sec, uint16_t preferred_ext_port,
      const std::atomic<bool>* extra_cancel);

  std::optional<PortMappingLease> MapUdpPortViaUpnp(
      const std::string& gw, const std::string& local_ip,
      uint16_t internal_port, uint16_t preferred_ext_port,
      uint32_t lifetime_sec, const std::atomic<bool>* extra_cancel);

  std::optional<PortMappingLease> RenewMappingOnce(
      const std::string& local_ip, uint16_t internal_port,
      const PortMappingLease& current_lease, uint32_t lifetime_sec,
      const std::atomic<bool>* extra_cancel);

  void InvalidateCacheLocked();
  void MaybeInvalidatePcpLocked(uint32_t epoch);
  void MaybeInvalidatePmpLocked(uint32_t epoch);

  std::string gateway_ip_;
  uint16_t gateway_port_ = 5351;
  uint32_t timeout_ms_ = 1200;
  uint16_t upnp_ssdp_port_ = 1900;
  std::atomic<bool> cancelled_{false};
  std::mutex threads_mutex_;
  std::vector<std::thread> workers_;
  std::mutex renew_lifecycle_mutex_;
  std::mutex renew_mutex_;
  std::condition_variable renew_cv_;
  std::atomic<bool> renew_stop_{false};
  std::atomic<uint32_t> renew_count_{0};
  std::thread renew_thread_;

  // Service probe & lease caches (10-minute positive / 5-second negative skip).
  std::mutex cache_mutex_;
  std::string cached_gw_;
  std::string cached_local_ip_;
  bool has_probed_ = false;
  std::chrono::steady_clock::time_point last_probe_time_{};
  bool has_pmp_ = false;
  std::chrono::steady_clock::time_point pmp_saw_time_{};
  std::string pmp_pub_ip_;
  uint32_t pmp_last_epoch_ = 0;
  bool has_pcp_ = false;
  std::chrono::steady_clock::time_point pcp_saw_time_{};
  uint32_t pcp_last_epoch_ = 0;
  bool has_upnp_ = false;
  std::chrono::steady_clock::time_point upnp_saw_time_{};
  std::vector<UpnpDiscoveredDevice> cached_upnp_devices_;
  std::optional<PortMappingLease> cached_lease_;
};

}  // namespace minirtc

#endif
