/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _STUN_FALLBACK_H_
#define _STUN_FALLBACK_H_

#include <cstddef>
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

bool StunFallbackEnabledByEnvironment();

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

}  // namespace minirtc

#endif
