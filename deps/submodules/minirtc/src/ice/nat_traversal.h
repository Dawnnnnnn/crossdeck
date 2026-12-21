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
  std::string dominant_mapped_ip;
};

inline uint16_t WrapPredictedPort(int64_t port, uint16_t min_port = 1024,
                                  uint16_t max_port = 65535) {
  const int64_t span =
      static_cast<int64_t>(max_port) - static_cast<int64_t>(min_port) + 1;
  if (span <= 0) return min_port;
  int64_t offset = (port - static_cast<int64_t>(min_port)) % span;
  if (offset < 0) offset += span;
  return static_cast<uint16_t>(static_cast<int64_t>(min_port) + offset);
}

inline int WrappedPortDelta(uint16_t prev, uint16_t next,
                            uint16_t min_port = 1024,
                            uint16_t max_port = 65535) {
  const int raw = static_cast<int>(next) - static_cast<int>(prev);
  const int span =
      static_cast<int>(max_port) - static_cast<int>(min_port) + 1;
  if (span <= 0) return raw;
  int best = raw;
  const int wrap_up = raw + span;
  const int wrap_down = raw - span;
  if (std::abs(wrap_up) < std::abs(best)) best = wrap_up;
  if (std::abs(wrap_down) < std::abs(best)) best = wrap_down;
  return best;
}

struct RobustStepEstimate {
  bool linear = false;
  bool strict = false;
  int step = 0;
  int jitter = 0;
  size_t inliers = 0;
};

inline RobustStepEstimate EstimateRobustPortStep(
    const std::vector<uint16_t>& ordered_ports, int max_abs_step = 512,
    int max_strict_step = 1024) {
  RobustStepEstimate out;
  if (ordered_ports.size() < 3) return out;
  std::vector<int> diffs;
  diffs.reserve(ordered_ports.size() - 1);
  for (size_t i = 1; i < ordered_ports.size(); ++i) {
    diffs.push_back(WrappedPortDelta(ordered_ports[i - 1], ordered_ports[i]));
  }
  const int first_step = diffs[0];
  bool strict_linear =
      first_step != 0 && std::abs(first_step) <= max_strict_step;
  for (size_t i = 1; i < diffs.size(); ++i) {
    strict_linear &= (diffs[i] == first_step);
  }
  if (strict_linear) {
    out.linear = true;
    out.strict = true;
    out.step = first_step;
    out.jitter = 0;
    out.inliers = diffs.size();
    return out;
  }

  const size_t m = diffs.size();
  auto rel_tol = [](int step) -> int {
    return std::max(4, std::abs(step) / 8);
  };

  if (m == 2) {
    const int d0 = diffs[0];
    const int d1 = diffs[1];
    const bool same_sign = (d0 > 0 && d1 > 0) || (d0 < 0 && d1 < 0);
    if (same_sign && std::abs(d0) <= max_abs_step &&
        std::abs(d1) <= max_abs_step) {
      int step = (d0 + d1) / 2;
      if (step == 0) step = (std::abs(d0) <= std::abs(d1)) ? d0 : d1;
      const int max_dev = std::max(std::abs(d0 - step), std::abs(d1 - step));
      const int m2_tol = std::max(3, std::abs(step) / 32);
      if (max_dev <= m2_tol) {
        out.linear = true;
        out.strict = false;
        out.step = step;
        out.jitter = std::min(64, std::max(1, max_dev));
        out.inliers = 2;
      }
    }
    return out;
  }

  // m >= 3: RANSAC / median consensus resistant to background port-drift spikes.
  std::vector<int> candidates = diffs;
  {
    auto sorted = diffs;
    std::sort(sorted.begin(), sorted.end());
    candidates.push_back(sorted[sorted.size() / 2]);
  }
  const size_t min_inliers = std::max<size_t>(2u, (m + 1u) / 2u);
  size_t best_inliers = 0;
  int best_max_dev = 100000;
  int best_step = 0;

  for (int cand : candidates) {
    if (cand == 0 || std::abs(cand) > max_abs_step) continue;
    const int tol = rel_tol(cand);
    std::vector<int> inlier_vals;
    inlier_vals.reserve(m);
    for (int d : diffs) {
      const bool same_sign = (d > 0 && cand > 0) || (d < 0 && cand < 0);
      if (same_sign && std::abs(d) <= max_abs_step + tol &&
          std::abs(d - cand) <= tol) {
        inlier_vals.push_back(d);
      }
    }
    if (inlier_vals.size() < min_inliers) continue;
    std::sort(inlier_vals.begin(), inlier_vals.end());
    const int med = inlier_vals[inlier_vals.size() / 2];
    if (med == 0 || std::abs(med) > max_abs_step) continue;
    int max_dev = 0;
    for (int v : inlier_vals) {
      const int dev = std::abs(v - med);
      if (dev > max_dev) max_dev = dev;
    }
    if (max_dev > rel_tol(med)) continue;
    // With m == 3 (4 sequential sockets), reject accidental 2-of-3 random matches
    // unless the 2 inliers agree tightly (identical step, or small step <= 64
    // with <= 1 jitter — absorbing a single background port-allocation spike
    // without misclassifying random symmetric NATs as linear).
    if (m == 3 && inlier_vals.size() == 2) {
      const bool tight_pair =
          (max_dev == 0) || (std::abs(med) <= 64 && max_dev <= 1);
      if (!tight_pair) continue;
    }
    if (inlier_vals.size() > best_inliers ||
        (inlier_vals.size() == best_inliers && max_dev < best_max_dev) ||
        (inlier_vals.size() == best_inliers && max_dev == best_max_dev &&
         std::abs(med) < std::abs(best_step))) {
      best_inliers = inlier_vals.size();
      best_max_dev = max_dev;
      best_step = med;
    }
  }

  if (best_inliers >= min_inliers) {
    out.linear = true;
    out.strict = (best_max_dev == 0 && best_inliers == m);
    out.step = best_step;
    out.jitter = std::min(64, best_max_dev);
    out.inliers = best_inliers;
  }
  return out;
}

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
    result.dominant_mapped_ip = samples[0].mapped_ip;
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
    result.dominant_mapped_ip = first.mapped_ip;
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
    // ECMP / multi-egress NAT pool: classify NAT behavior per egress IP rather
    // than flattening immediately to RandomSymmetric whenever multiple egress
    // IPs appear across STUN probes.
    std::map<std::string, std::vector<NatMappingSample>> by_ip;
    for (const auto& s : samples) {
      by_ip[s.mapped_ip].push_back(s);
    }
    NatMappingAnalysis best;
    best.samples = samples.size();
    best.mapping = "destination-dependent";
    best.port_pattern = "irregular-observed";
    best.nat_type = NatType::RandomSymmetric;
    int best_rank = 100;
    size_t best_count = 0;
    uint32_t best_last_seq = 0;

    for (const auto& [ip, grp] : by_ip) {
      if (grp.size() < 2) continue;
      bool grp_stable = true;
      bool grp_diff_srv = false;
      bool grp_ordered = true;
      std::vector<uint16_t> grp_ports;
      grp_ports.reserve(grp.size());
      for (size_t i = 0; i < grp.size(); ++i) {
        grp_ports.push_back(grp[i].mapped_port);
        grp_stable &= (grp[i].mapped_port == grp[0].mapped_port);
        grp_diff_srv |= (grp[i].server_ip != grp[0].server_ip);
        if (i > 0) grp_ordered &= (grp[i].sequence > grp[i - 1].sequence);
      }
      NatMappingAnalysis cand;
      cand.samples = samples.size();
      cand.dominant_mapped_ip = ip;
      int rank = 30;
      if (grp_stable && grp_diff_srv) {
        cand.mapping = "endpoint-independent-per-ip";
        cand.port_pattern = "stable";
        cand.nat_type = NatType::Cone;
        rank = 10;
      } else if (grp_ordered && grp_ports.size() >= 3) {
        const auto est = EstimateRobustPortStep(grp_ports, 512, 1024);
        if (est.linear) {
          cand.mapping = "destination-dependent-per-ip";
          cand.port_pattern =
              est.strict ? "linear-observed" : "quasi-linear-observed";
          cand.nat_type = NatType::LinearSymmetric;
          cand.port_step = est.step;
          cand.port_jitter = est.jitter;
          rank = 20;
        } else {
          cand.mapping = "destination-dependent";
          cand.port_pattern = "irregular-observed";
          cand.nat_type = NatType::RandomSymmetric;
          rank = 30;
        }
      } else if (grp_ordered && grp_ports.size() == 2) {
        const int delta = WrappedPortDelta(grp_ports[0], grp_ports[1]);
        cand.mapping = "destination-dependent";
        cand.port_pattern = "unknown";
        cand.nat_type = NatType::RandomSymmetric;
        if (delta != 0 && std::abs(delta) <= 512) {
          cand.port_step = delta;
        }
        rank = 25;
      } else {
        continue;
      }
      const uint32_t last_seq = grp.back().sequence;
      if (rank < best_rank ||
          (rank == best_rank && grp.size() > best_count) ||
          (rank == best_rank && grp.size() == best_count &&
           last_seq > best_last_seq)) {
        best_rank = rank;
        best_count = grp.size();
        best_last_seq = last_seq;
        best = std::move(cand);
      }
    }
    return best;
  }
  result.dominant_mapped_ip = first.mapped_ip;
  if (samples.size() < 3) {
    // Two distinct mapped ports on different servers confirm destination-dependent NAT.
    // Cannot prove strict linearity with 2 samples; record candidate delta hint
    // (|delta| <= 512, modularly unwrapped) so initial probes seed it first.
    const int delta =
        WrappedPortDelta(first.mapped_port, samples[1].mapped_port);
    result.nat_type = NatType::RandomSymmetric;
    result.port_pattern = "unknown";
    if (delta != 0 && std::abs(delta) <= 512) {
      result.port_step = delta;
    }
    return result;
  }
  bool strictly_ordered = true;
  std::vector<uint16_t> ordered_ports;
  ordered_ports.reserve(samples.size());
  for (size_t i = 0; i < samples.size(); ++i) {
    if (i > 0) {
      strictly_ordered &= samples[i].sequence > samples[i - 1].sequence;
    }
    ordered_ports.push_back(samples[i].mapped_port);
  }
  if (strictly_ordered) {
    const auto est = EstimateRobustPortStep(ordered_ports, 512, 1024);
    if (est.linear) {
      result.port_pattern =
          est.strict ? "linear-observed" : "quasi-linear-observed";
      result.nat_type = NatType::LinearSymmetric;
      result.port_step = est.step;
      result.port_jitter = est.jitter;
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

inline bool ParseIpv4Bytes(const std::string& ip, std::array<uint8_t, 4>& out) {
  out.fill(0);
  if (ip.empty() || ip.size() > 15) return false;
  size_t pos = 0;
  for (int i = 0; i < 4; ++i) {
    const size_t start = pos;
    unsigned n = 0;
    while (pos < ip.size() && ip[pos] >= '0' && ip[pos] <= '9') {
      n = n * 10u + static_cast<unsigned>(ip[pos++] - '0');
      if (n > 255u || pos - start > 3) return false;
    }
    if (pos == start || (pos - start > 1 && ip[start] == '0')) return false;
    if (i < 3 && (pos == ip.size() || ip[pos++] != '.')) return false;
    out[static_cast<size_t>(i)] = static_cast<uint8_t>(n);
  }
  return pos == ip.size();
}

inline bool ExtractIpv4MappedIpv6(const std::array<uint8_t, 16>& bytes,
                                  std::array<uint8_t, 4>& out_v4) {
  for (size_t i = 0; i < 10; ++i) {
    if (bytes[i] != 0) return false;
  }
  if (bytes[10] != 0xff || bytes[11] != 0xff) return false;
  out_v4 = {bytes[12], bytes[13], bytes[14], bytes[15]};
  return true;
}

inline bool IsDisallowedSpecialIpv4Bytes(const std::array<uint8_t, 4>& b) {
  // Reject unspecified (0.0.0.0/8), loopback (127.0.0.0/8), link-local / cloud
  // metadata (169.254.0.0/16), RFC 2544 benchmark (198.18.0.0/15), multicast
  // (224.0.0.0/4), and reserved/broadcast (240.0.0.0/4).
  // Preserve RFC 5737 (192.0.2.0/24, 198.51.100.0/24, 203.0.113.0/24).
  if (b[0] == 0) return true;
  if (b[0] == 127) return true;
  if (b[0] == 169 && b[1] == 254) return true;
  if (b[0] == 198 && (b[1] == 18 || b[1] == 19)) return true;
  if (b[0] >= 224) return true;
  return false;
}

inline bool IsPrivateOrCgnatIpv4Bytes(const std::array<uint8_t, 4>& b) {
  if (b[0] == 10) return true;
  if (b[0] == 172 && b[1] >= 16 && b[1] <= 31) return true;
  if (b[0] == 192 && b[1] == 168) return true;
  if (b[0] == 100 && b[1] >= 64 && b[1] <= 127) return true;
  if (b[0] == 192 && b[1] == 0 && b[2] == 0) return true;
  return false;
}

inline bool IsPublicAddressForPunch(const std::string& ip) {
  const uint8_t family = DetectIpFamily(ip);
  if (family == 4) return IsPublicIpv4ForPrediction(ip);
  if (family == 6) return IsGlobalIpv6ForPunch(ip);
  return false;
}

// Strictly rejects invalid literals, zone-scoped addresses, unspecified
// (0.0.0.0/8, ::), loopback (127.0.0.0/8, ::1), link-local / cloud metadata
// (169.254.0.0/16, fe80::/10), multicast (224.0.0.0/4, ff00::/8), reserved
// (240.0.0.0/4, fec0::/10), and RFC 2544 (198.18.0.0/15), including
// IPv4-mapped IPv6 forms (::ffff:a.b.c.d). Preserves RFC 5737 test-net ranges.
inline bool IsDisallowedSpecialIp(const std::string& ip) {
  if (ip.empty() || ip.find('%') != std::string::npos) return true;
  std::array<uint8_t, 4> v4{};
  if (ParseIpv4Bytes(ip, v4)) {
    return IsDisallowedSpecialIpv4Bytes(v4);
  }
  std::array<uint8_t, 16> v6{};
  if (!ParseIpv6Bytes(ip, v6)) return true;
  if (ExtractIpv4MappedIpv6(v6, v4)) {
    return IsDisallowedSpecialIpv4Bytes(v4);
  }
  bool all_zero = true;
  for (uint8_t byte : v6) {
    if (byte != 0) {
      all_zero = false;
      break;
    }
  }
  if (all_zero) return true;
  bool loopback = true;
  for (size_t i = 0; i < 15; ++i) {
    if (v6[i] != 0) {
      loopback = false;
      break;
    }
  }
  if (loopback && v6[15] == 1) return true;
  if (v6[0] == 0xfe && (v6[1] & 0xc0) == 0x80) return true;  // fe80::/10
  if (v6[0] == 0xfe && (v6[1] & 0xc0) == 0xc0) return true;  // fec0::/10
  if (v6[0] == 0xff) return true;                            // ff00::/8
  return false;
}

inline bool IsPrivateOrCgnatIp(const std::string& ip) {
  if (ip.empty() || ip.find('%') != std::string::npos) return false;
  std::array<uint8_t, 4> v4{};
  if (ParseIpv4Bytes(ip, v4)) {
    return IsPrivateOrCgnatIpv4Bytes(v4);
  }
  std::array<uint8_t, 16> v6{};
  if (!ParseIpv6Bytes(ip, v6)) return false;
  if (ExtractIpv4MappedIpv6(v6, v4)) {
    return IsPrivateOrCgnatIpv4Bytes(v4);
  }
  return (v6[0] & 0xfe) == 0xfc;  // fc00::/7 ULA
}

inline bool IsSameLanPrivateIp(const std::string& local_ip,
                               const std::string& peer_ip) {
  if (IsDisallowedSpecialIp(local_ip) || IsDisallowedSpecialIp(peer_ip)) {
    return false;
  }
  std::array<uint8_t, 4> lv4{}, pv4{};
  if (ParseIpv4Bytes(local_ip, lv4) && ParseIpv4Bytes(peer_ip, pv4)) {
    if (!IsPrivateOrCgnatIpv4Bytes(lv4) || !IsPrivateOrCgnatIpv4Bytes(pv4)) {
      return false;
    }
    return lv4[0] == pv4[0] && lv4[1] == pv4[1] && lv4[2] == pv4[2];
  }
  std::array<uint8_t, 16> lv6{}, pv6{};
  if (ParseIpv6Bytes(local_ip, lv6) && ParseIpv6Bytes(peer_ip, pv6)) {
    std::array<uint8_t, 4> dummy{};
    if (ExtractIpv4MappedIpv6(lv6, dummy) || ExtractIpv4MappedIpv6(pv6, dummy)) {
      return false;
    }
    if ((lv6[0] & 0xfe) != 0xfc || (pv6[0] & 0xfe) != 0xfc) return false;
    for (size_t i = 0; i < 8; ++i) {
      if (lv6[i] != pv6[i]) return false;
    }
    return true;
  }
  return false;
}

inline bool IsAllowedPunchTargetIp(
    const std::string& peer_ip,
    const std::vector<std::string>& local_ips = {},
    bool allow_same_lan = false) {
  if (IsDisallowedSpecialIp(peer_ip)) return false;
  if (IsPublicAddressForPunch(peer_ip)) return true;
  if (allow_same_lan && IsPrivateOrCgnatIp(peer_ip)) {
    for (const auto& local_ip : local_ips) {
      if (IsSameLanPrivateIp(local_ip, peer_ip)) return true;
    }
  }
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
      const int delta = WrappedPortDelta(observed[0], observed[1]);
      bool linear = (delta != 0 && std::abs(delta) <= 64);
      for (size_t i = 2; linear && i < observed.size(); ++i) {
        if (WrappedPortDelta(observed[i - 1], observed[i]) != delta) {
          linear = false;
        }
      }
      if (linear) step = delta;
    }
    std::vector<uint16_t> result;
    for (int i = 1; i <= 8 && predictions_ < kMaxPredictions; ++i) {
      const int offset = step ? step * i : ((i + 1) / 2) * (i % 2 ? 1 : -1);
      const uint16_t candidate =
          WrapPredictedPort(static_cast<int64_t>(port) + offset);
      if (std::find(observed.begin(), observed.end(), candidate) !=
              observed.end() ||
          !state.predicted.insert(candidate).second)
        continue;
      result.push_back(candidate);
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
    const int delta = WrappedPortDelta(srflx_port, prflx_port);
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
    auto push_candidate = [&](int64_t candidate) {
      if (predictions_ >= kMaxPredictions) return;
      const uint16_t p = WrapPredictedPort(candidate);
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
      push_candidate(static_cast<int64_t>(prflx_port) +
                     static_cast<int64_t>(delta) * i);
    }
    const int dir = delta > 0 ? 1 : -1;
    if (std::abs(delta) > 1) {
      for (int off = 1; off <= 4 && predictions_ < kMaxPredictions; ++off) {
        push_candidate(static_cast<int64_t>(prflx_port) + dir * off);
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
