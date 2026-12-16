/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "stun_fallback.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <sstream>
#include <unordered_set>

namespace minirtc {

namespace {

std::string Trim(const std::string& value) {
  return TrimIceWhitespace(value);
}

std::string NormalizeHost(const std::string& raw) {
  std::string host = Trim(raw);
  if (host.empty()) return {};
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  if (host.empty() || host.find_first_of(" \t\r\n") != std::string::npos) {
    return {};
  }
  const auto zone = host.find('%');
  std::transform(host.begin(),
                 zone == std::string::npos ? host.end() : host.begin() + zone,
                 host.begin(), [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return host;
}

std::string ToLowerAscii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

bool ParsePort(const std::string& text, uint16_t& port_out) {
  if (text.empty()) return false;
  uint32_t value = 0;
  const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
  if (res.ec != std::errc{} || res.ptr != text.data() + text.size() ||
      value == 0 || value > 65535) {
    return false;
  }
  port_out = static_cast<uint16_t>(value);
  return true;
}

bool ParseStunEntry(const std::string& raw, StunEndpoint& out) {
  std::string token = Trim(raw);
  if (token.empty()) return false;

  if (token.size() > 5 && ToLowerAscii(token.substr(0, 5)) == "stun:") {
    token.erase(0, 5);
  }
  if (token.empty()) return false;

  std::string host;
  uint16_t port = 3478;

  if (token.front() == '[') {
    const auto close_bracket = token.find(']');
    if (close_bracket == std::string::npos) return false;
    host = NormalizeHost(token.substr(1, close_bracket - 1));
    if (host.empty()) return false;
    if (close_bracket + 1 < token.size()) {
      if (token[close_bracket + 1] != ':') return false;
      if (!ParsePort(Trim(token.substr(close_bracket + 2)), port)) return false;
    }
  } else {
    const auto first_colon = token.find(':');
    const auto last_colon = token.rfind(':');
    if (first_colon != std::string::npos && first_colon == last_colon) {
      host = NormalizeHost(token.substr(0, last_colon));
      if (host.empty() || !ParsePort(Trim(token.substr(last_colon + 1)), port)) {
        return false;
      }
    } else {
      host = NormalizeHost(token);
      if (host.empty()) return false;
    }
  }

  out.host = std::move(host);
  out.port = port;
  return true;
}

std::vector<StunEndpoint> BuiltinFallbackStunServers() {
  return {
      {"stun.miwifi.com", 3478},
      {"stun.qq.com", 3478},
      {"stun.cloudflare.com", 3478},
      {"stun.l.google.com", 19302},
      {"stun1.l.google.com", 19302},
  };
}

}  // namespace

std::vector<StunEndpoint> DefaultFallbackStunServers() {
  if (const char* env_servers = std::getenv("MINIRTC_FALLBACK_STUN_SERVERS")) {
    std::vector<StunEndpoint> parsed;
    std::unordered_set<std::string> seen;
    std::istringstream ss(env_servers);
    std::string item;
    while (std::getline(ss, item, ',')) {
      StunEndpoint ep;
      if (!ParseStunEntry(item, ep)) continue;
      const std::string key = ep.ToString();
      if (seen.insert(key).second) {
        parsed.push_back(std::move(ep));
      }
    }
    if (!parsed.empty()) {
      return parsed;
    }
  }
  return BuiltinFallbackStunServers();
}

bool StunFallbackEnabledByEnvironment() {
  const char* env = std::getenv("MINIRTC_STUN_FALLBACK");
  if (!env) return true;
  const std::string v = ToLowerAscii(Trim(env));
  if (v == "0" || v == "false" || v == "off" || v == "no") {
    return false;
  }
  return true;
}

StunAugmentResult AugmentStunServers(
    const std::vector<StunEndpoint>& configured,
    const std::vector<std::string>& turn_hosts,
    bool allow_fallback,
    size_t min_distinct,
    size_t max_total,
    const std::vector<StunEndpoint>* custom_fallback_pool) {
  StunAugmentResult result;
  if (max_total == 0) return result;

  std::unordered_set<std::string> turn_host_set;
  turn_host_set.reserve(turn_hosts.size());
  for (const auto& host : turn_hosts) {
    const std::string norm = NormalizeHost(host);
    if (!norm.empty()) {
      turn_host_set.insert(norm);
    }
  }

  std::unordered_set<std::string> seen_endpoints;
  std::unordered_set<std::string> all_hosts;
  std::unordered_set<std::string> independent_hosts;

  for (const auto& raw_ep : configured) {
    if (result.endpoints.size() >= max_total) break;
    const std::string host = NormalizeHost(raw_ep.host);
    if (host.empty() || raw_ep.port == 0) continue;

    StunEndpoint normalized{host, raw_ep.port};
    const std::string ep_key = normalized.ToString();
    if (!seen_endpoints.insert(ep_key).second) continue;

    result.endpoints.push_back(std::move(normalized));
    all_hosts.insert(host);
    if (turn_host_set.find(host) == turn_host_set.end()) {
      independent_hosts.insert(host);
    }
  }

  result.configured_distinct = independent_hosts.size();
  result.turn_isolated =
      !all_hosts.empty() && (all_hosts.size() > independent_hosts.size());

  if (!allow_fallback || independent_hosts.size() >= min_distinct ||
      result.endpoints.size() >= max_total) {
    return result;
  }

  const std::vector<StunEndpoint> default_pool =
      custom_fallback_pool ? std::vector<StunEndpoint>{}
                           : DefaultFallbackStunServers();
  const auto& pool = custom_fallback_pool ? *custom_fallback_pool : default_pool;

  for (const auto& raw_ep : pool) {
    if (independent_hosts.size() >= min_distinct ||
        result.endpoints.size() >= max_total) {
      break;
    }
    const std::string host = NormalizeHost(raw_ep.host);
    if (host.empty() || raw_ep.port == 0) continue;
    if (turn_host_set.find(host) != turn_host_set.end()) continue;
    if (all_hosts.find(host) != all_hosts.end()) continue;

    StunEndpoint normalized{host, raw_ep.port};
    const std::string ep_key = normalized.ToString();
    if (!seen_endpoints.insert(ep_key).second) continue;

    result.endpoints.push_back(std::move(normalized));
    all_hosts.insert(host);
    independent_hosts.insert(host);
    ++result.added_fallback;
  }

  return result;
}

}  // namespace minirtc
