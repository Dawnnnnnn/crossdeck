/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _STUN_FALLBACK_H_
#define _STUN_FALLBACK_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "ice_utils.h"

namespace minirtc {

struct StunAugmentResult {
  std::vector<StunEndpoint> endpoints;
  size_t configured_distinct = 0;
  size_t added_fallback = 0;
  bool turn_isolated = false;
};

std::vector<StunEndpoint> DefaultFallbackStunServers();

std::vector<StunEndpoint> DefaultFallbackTcpStunServers();

bool StunFallbackEnabledByEnvironment();

using DnsTxtResolver = std::function<std::vector<std::string>(
    const std::string& domain, uint32_t timeout_ms)>;

std::vector<uint8_t> BuildDnsTxtQuery(const std::string& domain,
                                      uint16_t tx_id);

std::vector<std::string> ParseDnsTxtResponse(const uint8_t* data, size_t len,
                                             uint16_t expected_tx_id);

std::vector<std::string> QueryDnsTxtRecords(
    const std::string& domain, uint32_t timeout_ms = 1200,
    const std::vector<std::string>& dns_servers = {});

std::vector<StunEndpoint> ParseStunEndpointsFromTxtRecords(
    const std::vector<std::string>& txt_records, uint16_t default_port = 3478);

std::vector<StunEndpoint> ResolveStunTxtDomain(
    const std::string& domain, uint32_t timeout_ms = 1200,
    const DnsTxtResolver& custom_resolver = nullptr);

std::vector<StunEndpoint> ExpandStunEndpointSpecs(
    const std::vector<StunEndpoint>& configured, uint32_t txt_timeout_ms = 1200,
    const DnsTxtResolver& custom_resolver = nullptr);

StunAugmentResult AugmentStunServers(
    const std::vector<StunEndpoint>& configured,
    const std::vector<std::string>& turn_hosts,
    bool allow_fallback = true,
    size_t min_distinct = 3,
    size_t max_total = 8,
    const std::vector<StunEndpoint>* custom_fallback_pool = nullptr);

// Header-only adapter for IceServerEndpoint-like structs without depending on
// ice_server_config.h or nlohmann/json.
template <typename ServerEndpoint>
inline StunAugmentResult AugmentStunServersFromEndpoints(
    const std::vector<ServerEndpoint>& servers,
    bool allow_fallback = true,
    size_t min_distinct = 3,
    size_t max_total = 8,
    const std::vector<StunEndpoint>* custom_fallback_pool = nullptr) {
  std::vector<StunEndpoint> configured;
  std::vector<std::string> turn_hosts;
  configured.reserve(servers.size());
  for (const auto& s : servers) {
    if (s.turn) {
      if (!s.host.empty()) turn_hosts.push_back(s.host);
    } else {
      configured.push_back(StunEndpoint{s.host, s.port});
    }
  }
  return AugmentStunServers(configured, turn_hosts, allow_fallback,
                            min_distinct, max_total, custom_fallback_pool);
}

template <typename ServerEndpoint>
inline std::vector<StunEndpoint> BuildTcpStunEndpointsFromServers(
    const std::vector<ServerEndpoint>& servers, bool allow_fallback) {
  std::vector<StunEndpoint> result;
  std::set<std::string> seen;
  auto append_tcp_stun = [&](const StunEndpoint& ep) {
    if (ep.host.empty() || ep.port == 0) return;
    const std::string key = ep.host + ":" + std::to_string(ep.port);
    if (seen.insert(key).second) {
      result.push_back(ep);
    }
  };
  for (const auto& server : servers) {
    if (!server.host.empty() && server.port != 0) {
      append_tcp_stun({server.host, server.port});
    }
  }
  if (allow_fallback) {
    for (const auto& ep : DefaultFallbackTcpStunServers()) {
      append_tcp_stun(ep);
    }
  }
  return result;
}

}  // namespace minirtc

#endif
