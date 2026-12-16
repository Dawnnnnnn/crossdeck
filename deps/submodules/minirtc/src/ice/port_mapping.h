/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PORT_MAPPING_H_
#define _PORT_MAPPING_H_

#include <array>
#include <atomic>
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

enum class PortMappingProtocol : uint8_t {
  None = 0,
  Pcp = 1,
  NatPmp = 2,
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

  bool valid() const {
    return protocol != PortMappingProtocol::None && !external_ip.empty() &&
           internal_port != 0 && external_port != 0 && lifetime_sec > 0;
  }
};

// RFC 6887 PCP MAP v2 codec (60-byte request / >=60-byte response).
std::vector<uint8_t> BuildPcpMapRequest(const std::string& client_ip,
                                        uint16_t internal_port,
                                        uint16_t suggested_ext_port,
                                        uint32_t lifetime_sec,
                                        const std::array<uint8_t, 12>& nonce);

bool ParsePcpMapResponse(const uint8_t* data, size_t len,
                         const std::array<uint8_t, 12>& expected_nonce,
                         PortMappingLease& out,
                         uint8_t* out_result_code = nullptr);

// RFC 6886 NAT-PMP v0 codec.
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

// Cross-platform default IPv4 gateway discovery.
std::string DiscoverDefaultGatewayIpv4();

class PortMappingClient {
 public:
  explicit PortMappingClient(std::string gateway_ip = {},
                             uint16_t gateway_port = 5351,
                             uint32_t timeout_ms = 1200);
  ~PortMappingClient();

  PortMappingClient(const PortMappingClient&) = delete;
  PortMappingClient& operator=(const PortMappingClient&) = delete;
  PortMappingClient(PortMappingClient&&) = delete;
  PortMappingClient& operator=(PortMappingClient&&) = delete;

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
  std::optional<PortMappingLease> MapUdpPortInternal(
      const std::string& local_ip, uint16_t internal_port,
      uint32_t lifetime_sec, const std::atomic<bool>* extra_cancel);

  std::optional<PortMappingLease> RenewMappingOnce(
      const std::string& local_ip, uint16_t internal_port,
      const PortMappingLease& current_lease, uint32_t lifetime_sec,
      const std::atomic<bool>* extra_cancel);

  std::string gateway_ip_;
  uint16_t gateway_port_ = 5351;
  uint32_t timeout_ms_ = 1200;
  std::atomic<bool> cancelled_{false};
  std::mutex threads_mutex_;
  std::vector<std::thread> workers_;
  std::mutex renew_lifecycle_mutex_;
  std::mutex renew_mutex_;
  std::condition_variable renew_cv_;
  std::atomic<bool> renew_stop_{false};
  std::atomic<uint32_t> renew_count_{0};
  std::thread renew_thread_;
};

}  // namespace minirtc

#endif
