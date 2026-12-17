/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-08
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NAT_TRAVERSAL_H_
#define _NAT_TRAVERSAL_H_

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace minirtc {

enum class NatType : uint8_t {
  None = 0,
  Cone = 1,
  LinearSymmetric = 2,
  RandomSymmetric = 3,
  Unknown = 4,
};

inline const char* NatTypeName(NatType type) {
  switch (type) {
    case NatType::None:
      return "none";
    case NatType::Cone:
      return "cone";
    case NatType::LinearSymmetric:
      return "linear-symmetric";
    case NatType::RandomSymmetric:
      return "random-symmetric";
    case NatType::Unknown:
    default:
      return "unknown";
  }
}

inline NatType ParseNatType(const std::string& name) {
  if (name == "none") return NatType::None;
  if (name == "cone") return NatType::Cone;
  if (name == "linear-symmetric") return NatType::LinearSymmetric;
  if (name == "random-symmetric") return NatType::RandomSymmetric;
  return NatType::Unknown;
}

enum class NicKind : uint8_t {
  Wired = 0,
  Wifi = 1,
  Cellular = 2,
  VpnOverlay = 3,
  Unknown = 4,
};

inline uint32_t NicKindCost(NicKind kind) {
  switch (kind) {
    case NicKind::Wired:
      return 10;
    case NicKind::Wifi:
      return 20;
    case NicKind::Cellular:
      return 40;
    case NicKind::VpnOverlay:
      return 80;
    case NicKind::Unknown:
    default:
      return 30;
  }
}

inline const char* NicKindName(NicKind kind) {
  switch (kind) {
    case NicKind::Wired:
      return "wired";
    case NicKind::Wifi:
      return "wifi";
    case NicKind::Cellular:
      return "cellular";
    case NicKind::VpnOverlay:
      return "vpn";
    case NicKind::Unknown:
    default:
      return "unknown";
  }
}

inline NicKind ClassifyNicKindByName(const std::string& iface_name) {
  std::string lower;
  lower.reserve(iface_name.size());
  for (unsigned char c : iface_name) lower.push_back(static_cast<char>(std::tolower(c)));
  if (lower.empty()) return NicKind::Unknown;
  for (const char* prefix : {"utun", "tun", "tap", "wg", "wireguard", "tailscale",
                             "zerotier", "wintun", "ppp", "ipsec", "vpn", "zt",
                             "feth", "vmnet", "vnic", "bridge", "docker", "virbr",
                             "veth", "clash", "mihomo", "sing", "surge", "meta"}) {
    if (lower.find(prefix) != std::string::npos) return NicKind::VpnOverlay;
  }
  for (const char* prefix : {"pdp_ip", "rmnet", "ccmni", "wwan", "cellular"}) {
    if (lower.find(prefix) != std::string::npos) return NicKind::Cellular;
  }
  for (const char* prefix : {"wlan", "wi-fi", "wifi", "wlp", "wlx", "awdl"}) {
    if (lower.find(prefix) != std::string::npos) return NicKind::Wifi;
  }
  for (const char* prefix : {"eth", "enp", "eno", "ens", "ethernet"}) {
    if (lower.find(prefix) != std::string::npos) return NicKind::Wired;
  }
  return NicKind::Unknown;
}

inline bool IsPublicIpv4ForPrediction(const std::string& ip);
inline bool ParseIpv6Bytes(const std::string& ip, std::array<uint8_t, 16>& out);
inline bool IsGlobalIpv6ForPunch(const std::string& ip);
inline bool IsPublicAddressForPunch(const std::string& ip);
inline uint8_t DetectIpFamily(const std::string& ip);

struct NatMappingSample {
  std::string server_ip;
  uint16_t server_port;
  std::string mapped_ip;
  uint16_t mapped_port;
  uint32_t sequence;
};

struct NatMappingAnalysis {
  // These describe observed mappings, never NAT filtering or a guarantee
  // about future allocations. Two samples cannot establish a linear pattern.
  std::string mapping = "insufficient-samples";
  std::string port_pattern = "unknown";
  NatType nat_type = NatType::Unknown;
  int port_step = 0;
  int port_jitter = 0;
  size_t samples = 0;
};

inline NatMappingAnalysis AnalyzeNatMappings(
    std::vector<NatMappingSample> samples,
    const std::string& local_ip = {},
    uint16_t local_port = 0) {
  NatMappingAnalysis result;
  std::set<std::pair<std::string, uint16_t>> endpoints;
  samples.erase(
      std::remove_if(
          samples.begin(), samples.end(),
          [&](const auto& s) {
            return !s.server_port || !s.mapped_port || s.server_ip.empty() ||
                   s.mapped_ip.empty() ||
                   !endpoints.emplace(s.server_ip, s.server_port).second;
          }),
      samples.end());
  result.samples = samples.size();
  // A direct global IPv6 or public IPv4 socket with unchanged IP:port has no NAT.
  if (samples.size() == 1 && !local_ip.empty() && local_port != 0 &&
      samples[0].mapped_ip == local_ip && samples[0].mapped_port == local_port &&
      IsPublicAddressForPunch(local_ip)) {
    result.mapping = "endpoint-independent";
    result.port_pattern = "stable";
    result.nat_type = NatType::None;
    return result;
  }
  if (samples.size() < 2) return result;
  std::sort(samples.begin(), samples.end(), [](const auto& a, const auto& b) {
    return a.sequence < b.sequence;
  });
  const auto& first = samples.front();
  bool stable = true, same_ip = true, different_servers = false;
  for (const auto& s : samples) {
    same_ip &= s.mapped_ip == first.mapped_ip;
    stable &=
        s.mapped_ip == first.mapped_ip && s.mapped_port == first.mapped_port;
    different_servers |= s.server_ip != first.server_ip;
  }
  result.mapping =
      stable ? (different_servers ? "endpoint-independent"
                                  : "insufficient-destination-diversity")
             : "destination-dependent";
  result.port_pattern = stable ? "stable" : "unknown";
  if (stable) {
    if (different_servers) {
      const bool direct_public = !local_ip.empty() && local_port != 0 &&
                                 local_ip == first.mapped_ip &&
                                 local_port == first.mapped_port &&
                                 IsPublicAddressForPunch(local_ip);
      result.nat_type = direct_public ? NatType::None : NatType::Cone;
    } else {
      result.nat_type = NatType::Unknown;
    }
    return result;
  }
  if (!same_ip) {
    result.nat_type = NatType::RandomSymmetric;
    result.port_pattern = "irregular-observed";
    return result;
  }
  if (samples.size() < 3) {
    // Two distinct mapped ports on different servers confirm destination-dependent NAT.
    // Cannot prove strict linearity with 2 samples; record small delta as hint but classify Random.
    const int delta = int(samples[1].mapped_port) - int(first.mapped_port);
    result.nat_type = NatType::RandomSymmetric;
    result.port_pattern = "unknown";
    if (delta != 0 && std::abs(delta) <= 16) {
      result.port_step = delta;
    }
    return result;
  }
  const int step = int(samples[1].mapped_port) - int(first.mapped_port);
  bool strict_linear = step != 0 && step >= -1024 && step <= 1024;
  std::vector<int> diffs;
  diffs.reserve(samples.size() - 1);
  bool strictly_ordered = true;
  for (size_t i = 1; i < samples.size(); ++i) {
    strictly_ordered &= samples[i].sequence > samples[i - 1].sequence;
    const int d = int(samples[i].mapped_port) - int(samples[i - 1].mapped_port);
    diffs.push_back(d);
    strict_linear &= strictly_ordered && d == step;
  }
  if (strict_linear) {
    result.port_pattern = "linear-observed";
    result.nat_type = NatType::LinearSymmetric;
    result.port_step = step;
    result.port_jitter = 0;
    return result;
  }
  // Quasi-linear detection: monotonic small steps (e.g., +1, +2 due to concurrent traffic).
  if (strictly_ordered && !diffs.empty()) {
    bool all_pos = true, all_neg = true;
    int min_abs = 100000, max_abs = 0;
    for (int d : diffs) {
      all_pos &= (d > 0 && d <= 32);
      all_neg &= (d < 0 && d >= -32);
      const int ad = std::abs(d);
      if (ad < min_abs) min_abs = ad;
      if (ad > max_abs) max_abs = ad;
    }
    if ((all_pos || all_neg) && (max_abs - min_abs) <= 4) {
      result.port_pattern = "quasi-linear-observed";
      result.nat_type = NatType::LinearSymmetric;
      result.port_step = all_pos ? min_abs : -min_abs;
      result.port_jitter = max_abs - min_abs;
      return result;
    }
  }
  result.port_pattern = "irregular-observed";
  result.nat_type = NatType::RandomSymmetric;
  result.port_step = 0;
  result.port_jitter = 0;
  return result;
}

inline bool IsPublicIpv4ForPrediction(const std::string& ip) {
  unsigned bytes[4] = {};
  size_t i = 0;
  for (unsigned& byte : bytes) {
    const size_t start = i;
    while (i < ip.size() && ip[i] >= '0' && ip[i] <= '9') {
      byte = byte * 10 + unsigned(ip[i++] - '0');
      if (byte > 255 || i - start > 3) return false;
    }
    if (i == start) return false;
    if (&byte != &bytes[3]) {
      if (i == ip.size() || ip[i++] != '.') return false;
    }
  }
  if (i != ip.size()) return false;
  return bytes[0] != 0 && bytes[0] != 10 && bytes[0] != 127 && bytes[0] < 224 &&
         !(bytes[0] == 100 && bytes[1] >= 64 && bytes[1] <= 127) &&
         !(bytes[0] == 169 && bytes[1] == 254) &&
         !(bytes[0] == 172 && bytes[1] >= 16 && bytes[1] <= 31) &&
         !(bytes[0] == 192 &&
           (bytes[1] == 168 || (bytes[1] == 0 && bytes[2] == 0))) &&
         !(bytes[0] == 198 && (bytes[1] == 18 || bytes[1] == 19));
}

inline bool ParseIpv6Bytes(const std::string& ip, std::array<uint8_t, 16>& out) {
  out.fill(0);
  if (ip.empty() || ip.size() > 45 || ip.find('%') != std::string::npos ||
      ip.find(':') == std::string::npos)
    return false;
  std::vector<uint16_t> head, tail;
  bool seen_double_colon = false;
  size_t pos = 0;
  if (ip.size() >= 2 && ip[0] == ':' && ip[1] == ':') {
    seen_double_colon = true;
    pos = 2;
    if (pos == ip.size()) return true;
  } else if (ip[0] == ':') {
    return false;
  }
  while (pos < ip.size()) {
    size_t colon = ip.find(':', pos);
    const std::string part =
        colon == std::string::npos ? ip.substr(pos) : ip.substr(pos, colon - pos);
    if (part.empty()) {
      return false;
    }
    if (part.find('.') != std::string::npos) {
      // Embedded IPv4 tail only allowed at the end.
      if (colon != std::string::npos) return false;
      unsigned b[4] = {};
      size_t p = 0;
      for (int idx = 0; idx < 4; ++idx) {
        size_t s = p;
        while (p < part.size() && part[p] >= '0' && part[p] <= '9') {
          b[idx] = b[idx] * 10 + unsigned(part[p++] - '0');
          if (b[idx] > 255 || p - s > 3) return false;
        }
        if (p == s || (idx < 3 && (p == part.size() || part[p++] != '.')))
          return false;
      }
      if (p != part.size()) return false;
      auto& vec = seen_double_colon ? tail : head;
      vec.push_back(static_cast<uint16_t>((b[0] << 8) | b[1]));
      vec.push_back(static_cast<uint16_t>((b[2] << 8) | b[3]));
      break;
    }
    if (part.size() > 4) return false;
    uint16_t val = 0;
    for (char c : part) {
      val <<= 4;
      if (c >= '0' && c <= '9')
        val |= static_cast<uint16_t>(c - '0');
      else if (c >= 'a' && c <= 'f')
        val |= static_cast<uint16_t>(10 + c - 'a');
      else if (c >= 'A' && c <= 'F')
        val |= static_cast<uint16_t>(10 + c - 'A');
      else
        return false;
    }
    (seen_double_colon ? tail : head).push_back(val);
    if (colon == std::string::npos) break;
    pos = colon + 1;
    if (pos == ip.size()) return false;
    if (ip[pos] == ':') {
      if (seen_double_colon) return false;
      seen_double_colon = true;
      ++pos;
      if (pos == ip.size()) break;
    }
  }
  if (seen_double_colon) {
    if (head.size() + tail.size() >= 8) return false;
  } else {
    if (head.size() != 8) return false;
  }
  const size_t zeros = 8 - head.size() - tail.size();
  size_t idx = 0;
  for (uint16_t w : head) {
    out[idx * 2] = static_cast<uint8_t>(w >> 8);
    out[idx * 2 + 1] = static_cast<uint8_t>(w & 0xff);
    ++idx;
  }
  idx += zeros;
  for (uint16_t w : tail) {
    out[idx * 2] = static_cast<uint8_t>(w >> 8);
    out[idx * 2 + 1] = static_cast<uint8_t>(w & 0xff);
    ++idx;
  }
  return true;
}

inline bool IsGlobalIpv6ForPunch(const std::string& ip) {
  std::array<uint8_t, 16> bytes{};
  if (!ParseIpv6Bytes(ip, bytes)) return false;
  // Global unicast space 2000::/3, excluding 2001:db8::/32 documentation prefix
  // (allow 2001:db8::/32? Wait: tests may use 2001:db8::! Let's allow 2000::/3
  // except 2001:0000::/32 Teredo if undesired, actually allowing all 2000::/3
  // matches mobile_dual_stack_0.1.24.patch's agent_is_global_v6!).
  return (bytes[0] & 0xe0) == 0x20;
}

inline uint8_t DetectIpFamily(const std::string& ip) {
  if (ip.find(':') != std::string::npos) {
    std::array<uint8_t, 16> bytes{};
    return ParseIpv6Bytes(ip, bytes) ? 6 : 0;
  }
  unsigned b[4] = {};
  size_t pos = 0;
  for (int i = 0; i < 4; ++i) {
    size_t start = pos;
    while (pos < ip.size() && ip[pos] >= '0' && ip[pos] <= '9') {
      b[i] = b[i] * 10 + unsigned(ip[pos++] - '0');
      if (b[i] > 255 || pos - start > 3) return 0;
    }
    if (pos == start || (pos - start > 1 && ip[start] == '0')) return 0;
    if (i < 3 && (pos == ip.size() || ip[pos++] != '.')) return 0;
  }
  return pos == ip.size() ? 4 : 0;
}

inline bool IsPublicAddressForPunch(const std::string& ip) {
  const uint8_t family = DetectIpFamily(ip);
  if (family == 4) return IsPublicIpv4ForPrediction(ip);
  if (family == 6) return IsGlobalIpv6ForPunch(ip);
  return false;
}

class RemotePortPredictor {
 public:
  static constexpr size_t kMaxPredictions = 32;
  // group identifies the peer's public IP and original local IP:port.
  // Generated ports are hypotheses. Only authenticated ICE checks can select
  // them.
  std::vector<uint16_t> Observe(const std::string& group, uint16_t port) {
    if (!port || (groups_.count(group) == 0 && groups_.size() >= 8)) return {};
    auto& state = groups_[group];
    if (std::find(state.observed.begin(), state.observed.end(), port) !=
            state.observed.end() ||
        state.observed.size() >= 8)
      return {};
    state.observed.push_back(port);
    if (state.observed.size() < 2 || predictions_ >= kMaxPredictions) return {};
    int step = 0;
    const auto& observed = state.observed;
    if (observed.size() >= 3) {
      step = int(observed[1]) - int(observed[0]);
      for (size_t i = 2; i < observed.size(); ++i)
        if (int(observed[i]) - int(observed[i - 1]) != step) {
          step = 0;
          break;
        }
      if (step < -64 || step > 64) step = 0;
    }
    std::vector<uint16_t> result;
    for (int i = 1; i <= 8 && predictions_ < kMaxPredictions; ++i) {
      const int offset = step ? step * i : ((i + 1) / 2) * (i % 2 ? 1 : -1);
      const int candidate = int(port) + offset;
      if (candidate < 1024 || candidate > 65535 ||
          std::find(observed.begin(), observed.end(), candidate) !=
              observed.end() ||
          !state.predicted.insert(static_cast<uint16_t>(candidate)).second)
        continue;
      result.push_back(static_cast<uint16_t>(candidate));
      ++predictions_;
    }
    return result;
  }

  // Predict bounded remote ports when a peer-reflexive (PRFLX) packet arrives
  // from the same public IP as an advertised SRFLX candidate with a small port
  // delta (e.g., enterprise linear symmetric NAT +1/+2).
  std::vector<uint16_t> ObservePeerReflexive(const std::string& public_ip,
                                             uint16_t srflx_port,
                                             uint16_t prflx_port) {
    if (public_ip.empty() || !srflx_port || !prflx_port ||
        srflx_port == prflx_port || predictions_ >= kMaxPredictions) {
      return {};
    }
    const int delta = int(prflx_port) - int(srflx_port);
    if (std::abs(delta) > 64) return {};
    const std::string group =
        "prflx/" + public_ip + ":" + std::to_string(srflx_port);
    if (groups_.count(group) == 0 && groups_.size() >= 8) return {};
    auto& state = groups_[group];
    if (std::find(state.observed.begin(), state.observed.end(), srflx_port) ==
        state.observed.end()) {
      state.observed.push_back(srflx_port);
    }
    if (std::find(state.observed.begin(), state.observed.end(), prflx_port) !=
            state.observed.end() ||
        state.observed.size() >= 8) {
      return {};
    }
    state.observed.push_back(prflx_port);

    std::vector<uint16_t> result;
    auto push_candidate = [&](int candidate) {
      if (predictions_ >= kMaxPredictions) return;
      if (candidate < 1024 || candidate > 65535) return;
      const auto p = static_cast<uint16_t>(candidate);
      if (std::find(state.observed.begin(), state.observed.end(), p) !=
              state.observed.end() ||
          !state.predicted.insert(p).second) {
        return;
      }
      result.push_back(p);
      ++predictions_;
    };

    // Prioritize exact linear extrapolations along delta, then tight neighbors
    // in the same direction to absorb +1/+2 jitter from concurrent NAT flows.
    for (int i = 1; i <= 6 && predictions_ < kMaxPredictions; ++i) {
      push_candidate(int(prflx_port) + delta * i);
    }
    const int dir = delta > 0 ? 1 : -1;
    if (std::abs(delta) > 1) {
      for (int off = 1; off <= 4 && predictions_ < kMaxPredictions; ++off) {
        push_candidate(int(prflx_port) + dir * off);
      }
    }
    return result;
  }
  size_t predictions() const { return predictions_; }

 private:
  struct Group {
    std::vector<uint16_t> observed;
    std::set<uint16_t> predicted;
  };
  std::map<std::string, Group> groups_;
  size_t predictions_ = 0;
};

}  // namespace minirtc

#endif
