/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#if defined(__APPLE__) && !defined(__APPLE_USE_RFC_3542)
#define __APPLE_USE_RFC_3542 1
#endif

#include "path_intelligence.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef IP_DONTFRAGMENT
#define IP_DONTFRAGMENT 14
#endif
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace minirtc {

namespace {

std::string CleanIpForClassify(const std::string& raw) {
  std::string s = TrimIceWhitespace(raw);
  if (s.size() >= 2 && s.front() == '[' && s.back() == ']') {
    s = s.substr(1, s.size() - 2);
  }
  const size_t pct = s.find('%');
  if (pct != std::string::npos) {
    s.erase(pct);
  }
  return s;
}

bool ParseIpv4Octets(const std::string& ip, std::array<uint8_t, 4>& out) {
  unsigned b[4] = {};
  size_t pos = 0;
  for (int i = 0; i < 4; ++i) {
    const size_t start = pos;
    while (pos < ip.size() && ip[pos] >= '0' && ip[pos] <= '9') {
      b[i] = b[i] * 10u + static_cast<unsigned>(ip[pos++] - '0');
      if (b[i] > 255u || pos - start > 3u) return false;
    }
    if (pos == start || (pos - start > 1u && ip[start] == '0')) return false;
    if (i < 3 && (pos == ip.size() || ip[pos++] != '.')) return false;
  }
  if (pos != ip.size()) return false;
  for (size_t i = 0; i < 4; ++i) out[i] = static_cast<uint8_t>(b[i]);
  return true;
}

AddressScope ClassifyIpv4Octets(const std::array<uint8_t, 4>& b) {
  if (b[0] == 127u) return AddressScope::Loopback;
  if (b[0] == 169u && b[1] == 254u) return AddressScope::LinkLocal;
  if (b[0] == 10u) return AddressScope::Private;
  if (b[0] == 172u && b[1] >= 16u && b[1] <= 31u) return AddressScope::Private;
  if (b[0] == 192u && b[1] == 168u) return AddressScope::Private;
  return AddressScope::Public;
}

int ScopeBonus(AddressScope scope) {
  switch (scope) {
    case AddressScope::Loopback:
      return 50;
    case AddressScope::LinkLocal:
      return 30;
    case AddressScope::Private:
      return 20;
    case AddressScope::Public:
    default:
      return 0;
  }
}

uint8_t EffectiveAddressFamily(const PathCandidateQuality& c) {
  const std::string clean = CleanIpForClassify(c.ip);
  const uint8_t detected = DetectIpFamily(clean);
  if (detected == 4u || detected == 6u) return detected;
  return c.addr_family;
}

bool IsValidCandidate(const PathCandidateQuality& c) {
  return !c.ip.empty() && c.port != 0;
}

std::string MakeEndpointKey(const std::string& ip, uint16_t port) {
  return ip + "#" + std::to_string(port);
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. EndpointStabilityTracker
// ---------------------------------------------------------------------------

EndpointStabilityTracker::EndpointStabilityTracker(int64_t lifetime_ms,
                                                   size_t max_ports_per_ip)
    : lifetime_ms_(std::max<int64_t>(0, lifetime_ms)),
      max_ports_per_ip_(std::max<size_t>(1, max_ports_per_ip)) {}

std::vector<TrackedEndpoint> EndpointStabilityTracker::Update(
    const std::vector<TrackedEndpoint>& current, int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mu_);

  std::vector<TrackedEndpoint> dedup_current;
  dedup_current.reserve(current.size());
  std::unordered_set<std::string> current_keys;
  current_keys.reserve(current.size());

  for (const auto& ep : current) {
    if (ep.ip.empty() || ep.port == 0) continue;
    const std::string key = MakeEndpointKey(ep.ip, ep.port);
    if (current_keys.insert(key).second) {
      dedup_current.push_back(ep);
    }
  }

  const int64_t until_ms = now_ms + lifetime_ms_;

  // 1. Extend endpoints already in cache before expiring old ones.
  for (const auto& ep : dedup_current) {
    auto it = by_ip_.find(ep.ip);
    if (it == by_ip_.end()) continue;
    for (auto& entry : it->second) {
      if (entry.endpoint.port == ep.port) {
        entry.endpoint.source = ep.source;
        entry.expires_at_ms = until_ms;
        entry.seq = ++seq_counter_;
        break;
      }
    }
  }

  // 2. Evict expired entries across all IPs.
  for (auto it = by_ip_.begin(); it != by_ip_.end();) {
    auto& entries = it->second;
    entries.erase(
        std::remove_if(entries.begin(), entries.end(),
                       [now_ms](const Entry& e) {
                         return now_ms >= e.expires_at_ms;
                       }),
        entries.end());
    if (entries.empty()) {
      it = by_ip_.erase(it);
    } else {
      ++it;
    }
  }

  // 3. Insert new endpoints from current, enforcing max_ports_per_ip_ by
  //    evicting the oldest entry (earliest expires_at_ms, tie-breaking by seq).
  for (const auto& ep : dedup_current) {
    auto& entries = by_ip_[ep.ip];
    const bool exists = std::any_of(
        entries.begin(), entries.end(),
        [&ep](const Entry& e) { return e.endpoint.port == ep.port; });
    if (!exists) {
      entries.push_back(Entry{ep, until_ms, ++seq_counter_});
      while (entries.size() > max_ports_per_ip_) {
        auto oldest = std::min_element(
            entries.begin(), entries.end(),
            [](const Entry& lhs, const Entry& rhs) {
              if (lhs.expires_at_ms != rhs.expires_at_ms) {
                return lhs.expires_at_ms < rhs.expires_at_ms;
              }
              return lhs.seq < rhs.seq;
            });
        entries.erase(oldest);
      }
    }
  }

  // 4. Return merged active endpoints: current + retained non-expired cached.
  std::vector<TrackedEndpoint> merged = dedup_current;
  for (const auto& kv : by_ip_) {
    for (const auto& entry : kv.second) {
      if (now_ms >= entry.expires_at_ms) continue;
      const std::string key =
          MakeEndpointKey(entry.endpoint.ip, entry.endpoint.port);
      if (current_keys.find(key) == current_keys.end()) {
        merged.push_back(entry.endpoint);
      }
    }
  }
  return merged;
}

void EndpointStabilityTracker::Clear() {
  std::lock_guard<std::mutex> lock(mu_);
  by_ip_.clear();
  seq_counter_ = 0;
}

size_t EndpointStabilityTracker::Size() const {
  std::lock_guard<std::mutex> lock(mu_);
  size_t total = 0;
  for (const auto& kv : by_ip_) {
    total += kv.second.size();
  }
  return total;
}

// ---------------------------------------------------------------------------
// 2. Multi-Dimensional Path Quality Scorer
// ---------------------------------------------------------------------------

AddressScope ClassifyAddressScope(const std::string& ip) {
  const std::string clean = CleanIpForClassify(ip);
  if (clean.empty()) return AddressScope::Public;

  if (clean.find(':') == std::string::npos) {
    std::array<uint8_t, 4> v4{};
    if (!ParseIpv4Octets(clean, v4)) return AddressScope::Public;
    return ClassifyIpv4Octets(v4);
  }

  std::array<uint8_t, 16> v6{};
  if (!ParseIpv6Bytes(clean, v6)) return AddressScope::Public;

  // Check IPv4-mapped IPv6 (::ffff:0:0/96).
  bool is_v4_mapped = true;
  for (size_t i = 0; i < 10; ++i) {
    if (v6[i] != 0u) {
      is_v4_mapped = false;
      break;
    }
  }
  if (is_v4_mapped && v6[10] == 0xFFu && v6[11] == 0xFFu) {
    std::array<uint8_t, 4> v4 = {v6[12], v6[13], v6[14], v6[15]};
    return ClassifyIpv4Octets(v4);
  }

  // Loopback ::1.
  bool is_loopback = (v6[15] == 1u);
  for (size_t i = 0; i < 15 && is_loopback; ++i) {
    if (v6[i] != 0u) is_loopback = false;
  }
  if (is_loopback) return AddressScope::Loopback;

  // Link-local unicast fe80::/10.
  if (v6[0] == 0xFEu && (v6[1] & 0xC0u) == 0x80u) {
    return AddressScope::LinkLocal;
  }

  // Unique Local Address (ULA) fc00::/7.
  if ((v6[0] & 0xFEu) == 0xFCu) {
    return AddressScope::Private;
  }

  return AddressScope::Public;
}

bool IsBetterPath(const PathCandidateQuality& a,
                  const PathCandidateQuality& b) {
  const bool a_valid = IsValidCandidate(a);
  const bool b_valid = IsValidCandidate(b);

  // Rule 1: Same endpoint & transport -> better only if wire_mtu strictly rises.
  if (a_valid && b_valid && a.ip == b.ip && a.port == b.port &&
      a.is_relay == b.is_relay && a.is_tcp == b.is_tcp) {
    return a.wire_mtu > b.wire_mtu;
  }
  if (!b_valid) return a_valid;
  if (!a_valid) return false;

  // Rule 2: Direct (!is_relay) always beats Relay (is_relay).
  if (!a.is_relay && b.is_relay) return true;
  if (a.is_relay && !b.is_relay) return false;

  // Rule 3: Direct UDP beats Direct TCP unless UDP RTT is unknown (while TCP
  // RTT is measured) or severely degraded (> 3x TCP).
  if (!a.is_relay && !b.is_relay && a.is_tcp != b.is_tcp) {
    if (!a.is_tcp && b.is_tcp) {
      const bool udp_unknown_while_tcp_known =
          (a.rtt_ms <= 0.0 && b.rtt_ms > 0.0);
      const bool udp_severely_degraded =
          (a.rtt_ms > 0.0 && b.rtt_ms > 0.0 && a.rtt_ms > 3.0 * b.rtt_ms);
      return !(udp_unknown_while_tcp_known || udp_severely_degraded);
    }
    // a is Direct TCP, b is Direct UDP.
    const bool udp_unknown_while_tcp_known =
        (b.rtt_ms <= 0.0 && a.rtt_ms > 0.0);
    const bool udp_severely_degraded =
        (a.rtt_ms > 0.0 && b.rtt_ms > 0.0 && b.rtt_ms > 3.0 * a.rtt_ms);
    return udp_unknown_while_tcp_known || udp_severely_degraded;
  }

  // Rule 4: Relative latency score (0..100).
  int a_points = 0;
  int b_points = 0;
  if (a.rtt_ms > 0.0 && b.rtt_ms > 0.0) {
    if (a.rtt_ms > b.rtt_ms) {
      b_points +=
          static_cast<int>(std::floor(100.0 - (b.rtt_ms * 100.0) / a.rtt_ms));
    } else if (b.rtt_ms > a.rtt_ms) {
      a_points +=
          static_cast<int>(std::floor(100.0 - (a.rtt_ms * 100.0) / b.rtt_ms));
    }
  } else if (a.rtt_ms > 0.0 && b.rtt_ms <= 0.0) {
    a_points += 50;
  } else if (b.rtt_ms > 0.0 && a.rtt_ms <= 0.0) {
    b_points += 50;
  }

  // Rule 5: Scope bonus.
  const AddressScope scope_a = ClassifyAddressScope(a.ip);
  const AddressScope scope_b = ClassifyAddressScope(b.ip);
  a_points += ScopeBonus(scope_a);
  b_points += ScopeBonus(scope_b);

  // Rule 6: IPv6 bonus (+10).
  const uint8_t family_a = EffectiveAddressFamily(a);
  const uint8_t family_b = EffectiveAddressFamily(b);
  if (family_a == 6u) a_points += 10;
  if (family_b == 6u) b_points += 10;

  // Rule 7: Hysteresis when scope & family tie: require >= 2% relative gain
  // AND >= 3ms absolute gain to prevent flapping.
  if (scope_a == scope_b && family_a == family_b && a.rtt_ms > 0.0 &&
      b.rtt_ms > 0.0) {
    const double abs_gain = b.rtt_ms - a.rtt_ms;
    const double rel_gain = abs_gain / b.rtt_ms;
    if ((abs_gain + 1e-9) < 3.0 || (rel_gain + 1e-9) < 0.02) {
      return false;
    }
  }

  return a_points > b_points;
}

// ---------------------------------------------------------------------------
// 3. Path MTU Discovery
// ---------------------------------------------------------------------------

bool SetSocketDontFragment(intptr_t sock_fd, bool is_ipv6, bool enable) {
#ifdef _WIN32
  const SOCKET s = static_cast<SOCKET>(sock_fd);
  if (s == INVALID_SOCKET) return false;
  DWORD val = enable ? 1u : 0u;
  if (!is_ipv6) {
    return setsockopt(s, IPPROTO_IP, IP_DONTFRAGMENT,
                      reinterpret_cast<const char*>(&val), sizeof(val)) == 0;
  }
#ifdef IPV6_DONTFRAG
  return setsockopt(s, IPPROTO_IPV6, IPV6_DONTFRAG,
                    reinterpret_cast<const char*>(&val), sizeof(val)) == 0;
#else
  (void)val;
  return false;
#endif
#else
  if (sock_fd < 0) return false;
  const int s = static_cast<int>(sock_fd);
  if (!is_ipv6) {
#if defined(IP_MTU_DISCOVER)
    int val = 0;
    if (enable) {
#if defined(IP_PMTUDISC_PROBE)
      val = IP_PMTUDISC_PROBE;
#else
      val = IP_PMTUDISC_DO;
#endif
    } else {
      val = IP_PMTUDISC_DONT;
    }
    return setsockopt(s, IPPROTO_IP, IP_MTU_DISCOVER, &val, sizeof(val)) == 0;
#elif defined(IP_DONTFRAG)
    int val = enable ? 1 : 0;
    return setsockopt(s, IPPROTO_IP, IP_DONTFRAG, &val, sizeof(val)) == 0;
#else
    (void)s;
    (void)enable;
    return false;
#endif
  } else {
#if defined(IPV6_MTU_DISCOVER)
    int val = 0;
    if (enable) {
#if defined(IPV6_PMTUDISC_PROBE)
      val = IPV6_PMTUDISC_PROBE;
#else
      val = IPV6_PMTUDISC_DO;
#endif
    } else {
      val = IPV6_PMTUDISC_DONT;
    }
    return setsockopt(s, IPPROTO_IPV6, IPV6_MTU_DISCOVER, &val, sizeof(val)) ==
           0;
#elif defined(IPV6_DONTFRAG)
    int val = enable ? 1 : 0;
    return setsockopt(s, IPPROTO_IPV6, IPV6_DONTFRAG, &val, sizeof(val)) == 0;
#else
    (void)s;
    (void)enable;
    return false;
#endif
  }
#endif
}

const std::vector<uint32_t>& PathMtuProber::StandardProbeSizes() {
  static const std::vector<uint32_t> kSizes = {1200u, 1280u, 1360u,
                                               1400u, 1440u, 1472u};
  return kSizes;
}

PathMtuProber::PathMtuProber(uint32_t baseline_mtu,
                             std::vector<uint32_t> probe_sizes)
    : baseline_mtu_(baseline_mtu > 0 ? baseline_mtu : kSafeBaselineMtu),
      confirmed_mtu_(baseline_mtu_),
      probe_sizes_(std::move(probe_sizes)) {
  std::sort(probe_sizes_.begin(), probe_sizes_.end());
  probe_sizes_.erase(std::unique(probe_sizes_.begin(), probe_sizes_.end()),
                     probe_sizes_.end());
  InitStates();
}

void PathMtuProber::InitStates() {
  confirmed_mtu_ = baseline_mtu_;
  ceiling_mtu_ = UINT32_MAX;
  consecutive_blackhole_timeouts_ = 0;
  blackhole_detected_ = false;
  last_blackhole_check_ms_ = -1;
  in_flight_probes_.clear();
  sizes_.clear();
  sizes_.reserve(probe_sizes_.size());
  for (uint32_t sz : probe_sizes_) {
    if (sz == 0) continue;
    SizeState st;
    st.wire_mtu = sz;
    if (sz <= baseline_mtu_) {
      st.acked = true;
    }
    sizes_.push_back(st);
  }
}

void PathMtuProber::RefreshInFlightFlags() {
  for (auto& st : sizes_) {
    st.in_flight = false;
  }
  for (const auto& kv : in_flight_probes_) {
    for (auto& st : sizes_) {
      if (st.wire_mtu == kv.second.wire_mtu) {
        st.in_flight = true;
        break;
      }
    }
  }
}

std::vector<uint32_t> PathMtuProber::NextProbes(int64_t now_ms,
                                                size_t max_batch) {
  OnTick(now_ms);
  std::vector<uint32_t> out;
  if (max_batch == 0) return out;
  out.reserve(std::min(max_batch, sizes_.size()));

  for (const auto& st : sizes_) {
    if (out.size() >= max_batch) break;
    if (st.wire_mtu <= confirmed_mtu_) continue;
    if (st.wire_mtu >= ceiling_mtu_) continue;
    if (st.acked || st.failed || st.in_flight) continue;
    if (st.attempts >= kMaxRetriesPerSize) continue;
    if (st.last_sent_ms >= 0 && (now_ms - st.last_sent_ms) < kRetryCooldownMs) {
      continue;
    }
    out.push_back(st.wire_mtu);
  }
  return out;
}

uint32_t PathMtuProber::NextBlackholeCheckProbe(int64_t now_ms,
                                                int64_t interval_ms) {
  OnTick(now_ms);
  if (confirmed_mtu_ <= kBlackholeFallbackMtu) return 0;
  for (const auto& kv : in_flight_probes_) {
    if (kv.second.wire_mtu <= confirmed_mtu_) return 0;
  }
  const int64_t eff_interval = std::max<int64_t>(kRetryCooldownMs, interval_ms);
  if (last_blackhole_check_ms_ >= 0 &&
      (now_ms - last_blackhole_check_ms_) < eff_interval) {
    return 0;
  }
  last_blackhole_check_ms_ = now_ms;
  return confirmed_mtu_;
}

void PathMtuProber::OnProbeSent(uint32_t wire_mtu, uint32_t probe_id,
                                int64_t now_ms) {
  if (wire_mtu == 0) return;
  in_flight_probes_[probe_id] = InFlightProbe{wire_mtu, now_ms};
  for (auto& st : sizes_) {
    if (st.wire_mtu == wire_mtu) {
      st.in_flight = true;
      ++st.attempts;
      st.last_sent_ms = now_ms;
      break;
    }
  }
}

bool PathMtuProber::OnProbeAcked(uint32_t probe_id, int64_t now_ms) {
  (void)now_ms;
  const auto it = in_flight_probes_.find(probe_id);
  if (it == in_flight_probes_.end()) return false;

  const uint32_t acked_mtu = it->second.wire_mtu;
  in_flight_probes_.erase(it);

  if (acked_mtu >= confirmed_mtu_) {
    consecutive_blackhole_timeouts_ = 0;
  }

  for (auto& st : sizes_) {
    if (st.wire_mtu <= acked_mtu) {
      st.acked = true;
    }
  }
  RefreshInFlightFlags();

  if (acked_mtu > confirmed_mtu_) {
    confirmed_mtu_ = acked_mtu;
    blackhole_detected_ = false;
    return true;
  }
  return false;
}

void PathMtuProber::OnProbeErrorMsgSize(uint32_t wire_mtu) {
  if (wire_mtu == 0) return;
  if (wire_mtu < ceiling_mtu_) {
    ceiling_mtu_ = wire_mtu;
  }
  if (wire_mtu <= confirmed_mtu_) {
    uint32_t fallback = kBlackholeFallbackMtu;
    for (const auto& st : sizes_) {
      if (st.acked && st.wire_mtu < ceiling_mtu_ && st.wire_mtu > fallback) {
        fallback = st.wire_mtu;
      }
    }
    if (fallback >= ceiling_mtu_) {
      fallback = ceiling_mtu_ > kBlackholeFallbackMtu
                     ? std::min<uint32_t>(ceiling_mtu_ - 1u, kSafeBaselineMtu)
                     : kBlackholeFallbackMtu;
    }
    confirmed_mtu_ = std::max<uint32_t>(kBlackholeFallbackMtu, fallback);
    blackhole_detected_ = true;
  }
  for (auto& st : sizes_) {
    if (st.wire_mtu >= ceiling_mtu_) {
      st.failed = true;
      st.in_flight = false;
    }
  }
  for (auto it = in_flight_probes_.begin(); it != in_flight_probes_.end();) {
    if (it->second.wire_mtu >= ceiling_mtu_) {
      it = in_flight_probes_.erase(it);
    } else {
      ++it;
    }
  }
  RefreshInFlightFlags();
}

bool PathMtuProber::RecordCurrentMtuProbeResult(bool acked) {
  if (acked) {
    consecutive_blackhole_timeouts_ = 0;
    return false;
  }
  ++consecutive_blackhole_timeouts_;
  if (consecutive_blackhole_timeouts_ < kBlackholeConsecutiveTimeouts) {
    return false;
  }
  consecutive_blackhole_timeouts_ = 0;
  blackhole_detected_ = true;
  if (confirmed_mtu_ <= kBlackholeFallbackMtu) {
    return false;
  }
  if (confirmed_mtu_ < ceiling_mtu_) {
    ceiling_mtu_ = confirmed_mtu_;
  }
  const uint32_t next_mtu =
      confirmed_mtu_ > kSafeBaselineMtu ? kSafeBaselineMtu
                                        : kBlackholeFallbackMtu;
  confirmed_mtu_ = next_mtu;
  for (auto& st : sizes_) {
    if (st.wire_mtu >= ceiling_mtu_) {
      st.failed = true;
      st.acked = false;
      st.in_flight = false;
    }
  }
  for (auto it = in_flight_probes_.begin(); it != in_flight_probes_.end();) {
    if (it->second.wire_mtu >= ceiling_mtu_) {
      it = in_flight_probes_.erase(it);
    } else {
      ++it;
    }
  }
  RefreshInFlightFlags();
  return true;
}

bool PathMtuProber::OnTick(int64_t now_ms) {
  bool erased = false;
  bool mtu_reduced = false;
  for (auto it = in_flight_probes_.begin(); it != in_flight_probes_.end();) {
    if ((now_ms - it->second.sent_ms) >= kProbeTimeoutMs) {
      const uint32_t timed_out_mtu = it->second.wire_mtu;
      it = in_flight_probes_.erase(it);
      erased = true;
      if (timed_out_mtu <= confirmed_mtu_) {
        if (RecordCurrentMtuProbeResult(false)) {
          mtu_reduced = true;
          break;
        }
      }
    } else {
      ++it;
    }
  }
  if (erased) {
    RefreshInFlightFlags();
  }
  for (auto& st : sizes_) {
    if (!st.acked && !st.in_flight && st.attempts >= kMaxRetriesPerSize) {
      st.failed = true;
    }
  }
  return mtu_reduced;
}

void PathMtuProber::Reset() { InitStates(); }

uint32_t PathMtuProber::recommended_payload_mtu(bool is_ipv6) const {
  // IP/UDP header (28B IPv4, 48B IPv6) + DTLS/SRTP/RTP safety margin (40B).
  const uint32_t overhead = is_ipv6 ? 88u : 68u;
  if (confirmed_mtu_ <= overhead) {
    return confirmed_mtu_ > 1u ? (confirmed_mtu_ - 1u) : confirmed_mtu_;
  }
  return confirmed_mtu_ - overhead;
}

bool PathMtuProber::completed() const {
  for (const auto& st : sizes_) {
    if (st.wire_mtu <= confirmed_mtu_) continue;
    if (st.wire_mtu >= ceiling_mtu_) continue;
    if (st.acked || st.failed) continue;
    if (st.in_flight || st.attempts < kMaxRetriesPerSize) {
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// 4. NatLifetimeProber
// ---------------------------------------------------------------------------

const std::vector<uint32_t>& NatLifetimeProber::DefaultIntervalsSec() {
  static const std::vector<uint32_t> kSec = {8u, 12u, 15u, 20u, 30u, 60u};
  return kSec;
}

NatLifetimeProber::NatLifetimeProber(std::vector<uint32_t> intervals_ms) {
  for (uint32_t v : intervals_ms) {
    if (v > 0u) intervals_ms_.push_back(v);
  }
  if (intervals_ms_.empty()) {
    intervals_ms_ = {8000u, 12000u, 15000u, 20000u, 30000u, 60000u};
  } else {
    std::sort(intervals_ms_.begin(), intervals_ms_.end());
    intervals_ms_.erase(std::unique(intervals_ms_.begin(), intervals_ms_.end()),
                        intervals_ms_.end());
  }
}

void NatLifetimeProber::Start(int64_t now_ms) {
  current_idx_ = 0;
  last_alive_ms_ = 0;
  wait_start_ms_ = now_ms;
  probe_sent_ms_ = 0;
  state_ = intervals_ms_.empty() ? State::Finished : State::Waiting;
}

bool NatLifetimeProber::ShouldSendProbe(int64_t now_ms) const {
  if (state_ != State::Waiting || current_idx_ >= intervals_ms_.size()) {
    return false;
  }
  return (now_ms - wait_start_ms_) >=
         static_cast<int64_t>(intervals_ms_[current_idx_]);
}

bool NatLifetimeProber::IsProbeTimedOut(int64_t now_ms,
                                        int64_t timeout_ms) const {
  if (state_ != State::InFlight) return false;
  return (now_ms - probe_sent_ms_) >= std::max<int64_t>(1, timeout_ms);
}

void NatLifetimeProber::OnProbeSent(int64_t now_ms) {
  if (state_ != State::Waiting) return;
  state_ = State::InFlight;
  probe_sent_ms_ = now_ms;
}

void NatLifetimeProber::OnProbeAcked(int64_t now_ms) {
  if (state_ != State::InFlight || current_idx_ >= intervals_ms_.size()) return;
  last_alive_ms_ = intervals_ms_[current_idx_];
  ++current_idx_;
  if (current_idx_ >= intervals_ms_.size()) {
    state_ = State::Finished;
  } else {
    wait_start_ms_ = now_ms;
    state_ = State::Waiting;
  }
}

void NatLifetimeProber::OnProbeTimeout(int64_t now_ms) {
  (void)now_ms;
  if (state_ != State::InFlight) return;
  state_ = State::Finished;
}

void NatLifetimeProber::Reset() {
  state_ = State::Idle;
  current_idx_ = 0;
  wait_start_ms_ = 0;
  probe_sent_ms_ = 0;
  last_alive_ms_ = 0;
}

uint32_t NatLifetimeProber::recommended_keepalive_ms() const {
  constexpr uint32_t kMinKeepaliveMs = 8000u;
  constexpr uint32_t kMaxKeepaliveMs = 45000u;
  constexpr uint32_t kDefaultKeepaliveMs = 10000u;
  if (last_alive_ms_ == 0u) {
    return state_ == State::Finished ? kMinKeepaliveMs : kDefaultKeepaliveMs;
  }
  const uint32_t scaled =
      static_cast<uint32_t>((static_cast<uint64_t>(last_alive_ms_) * 70u) /
                            100u);
  return std::clamp<uint32_t>(scaled, kMinKeepaliveMs, kMaxKeepaliveMs);
}

bool DetectSystemSleepWake(int64_t delta_mono_ms, int64_t delta_wall_ms,
                           int64_t mono_jump_threshold_ms,
                           int64_t clock_skew_threshold_ms) {
  if (delta_mono_ms < 0) return false;
  const int64_t skew = std::llabs(delta_wall_ms - delta_mono_ms);
  return delta_mono_ms > mono_jump_threshold_ms ||
         skew > clock_skew_threshold_ms;
}

// ---------------------------------------------------------------------------
// 5. BuildStaticPortForwardHint
// ---------------------------------------------------------------------------

std::optional<StunMappedAddress> BuildStaticPortForwardHint(
    NatType nat_type, const std::string& mapped_ip, uint16_t mapped_port,
    uint16_t fixed_local_port) {
  if (nat_type != NatType::LinearSymmetric &&
      nat_type != NatType::RandomSymmetric) {
    return std::nullopt;
  }
  if (fixed_local_port == 0 || fixed_local_port == mapped_port) {
    return std::nullopt;
  }
  if (!IsPublicIpv4ForPrediction(mapped_ip)) {
    return std::nullopt;
  }
  return StunMappedAddress{mapped_ip, fixed_local_port};
}

// ---------------------------------------------------------------------------
// 6. Gateway-Fingerprinted Persistent NAT Profile Cache
// ---------------------------------------------------------------------------

namespace {

std::string Sha256Hex(const std::string& input) {
  unsigned char digest[SHA256_DIGEST_LENGTH] = {};
  SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(),
         digest);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(SHA256_DIGEST_LENGTH * 2);
  for (unsigned char b : digest) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0f]);
  }
  return out;
}

bool IsValidHexFingerprint(const std::string& s) {
  if (s.size() != 64) return false;
  return std::all_of(s.begin(), s.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

std::string FormatStunKey(const StunEndpoint& ep) {
  if (ep.host.empty() || ep.port == 0) return {};
  return ep.host + ":" + std::to_string(ep.port);
}

void AppendUniqueBounded(std::vector<std::string>& dst,
                         const std::string& value, size_t max_items) {
  if (value.empty() || dst.size() >= max_items) return;
  if (std::find(dst.begin(), dst.end(), value) == dst.end()) {
    dst.push_back(value);
  }
}

bool IsValidIpv4Text(const std::string& ip) {
  if (ip.size() < 7 || ip.size() > 15) return false;
  unsigned parts = 0;
  size_t i = 0;
  while (parts < 4) {
    if (i >= ip.size() || ip[i] < '0' || ip[i] > '9') return false;
    if (ip[i] == '0' && i + 1 < ip.size() && ip[i + 1] >= '0' &&
        ip[i + 1] <= '9')
      return false;
    unsigned val = 0;
    size_t digits = 0;
    while (i < ip.size() && ip[i] >= '0' && ip[i] <= '9') {
      val = val * 10u + static_cast<unsigned>(ip[i++] - '0');
      if (++digits > 3 || val > 255u) return false;
    }
    ++parts;
    if (parts < 4) {
      if (i >= ip.size() || ip[i++] != '.') return false;
    }
  }
  return i == ip.size();
}

}  // namespace

std::string ComputeGatewayFingerprint(
    const std::string& local_ip, const std::string& gateway_ip,
    const std::vector<std::string>& local_interfaces) {
  const std::string clean_local = CleanIpForClassify(local_ip);
  const std::string clean_gw = CleanIpForClassify(gateway_ip);
  if (clean_local.empty() && clean_gw.empty() && local_interfaces.empty()) {
    return {};
  }
  std::vector<std::string> sorted_ifaces;
  sorted_ifaces.reserve(local_interfaces.size());
  for (const auto& ip : local_interfaces) {
    const std::string c = CleanIpForClassify(ip);
    if (!c.empty() && DetectIpFamily(c) == 4) {
      sorted_ifaces.push_back(c);
    }
  }
  std::sort(sorted_ifaces.begin(), sorted_ifaces.end());
  sorted_ifaces.erase(std::unique(sorted_ifaces.begin(), sorted_ifaces.end()),
                      sorted_ifaces.end());
  std::string material = "nat-profile-v1|" + clean_gw + "|" + clean_local;
  for (const auto& ip : sorted_ifaces) {
    material.push_back('|');
    material += ip;
  }
  return Sha256Hex(material);
}

std::vector<StunEndpoint> PrioritizeStunByProfile(
    const std::vector<StunEndpoint>& servers,
    const std::optional<NatGatewayProfile>& profile) {
  if (!profile || profile->working_stun_servers.empty() || servers.size() <= 1) {
    return servers;
  }
  std::vector<StunEndpoint> prioritized;
  prioritized.reserve(servers.size());
  std::vector<bool> used(servers.size(), false);
  for (const auto& wanted : profile->working_stun_servers) {
    for (size_t i = 0; i < servers.size(); ++i) {
      if (!used[i] && FormatStunKey(servers[i]) == wanted) {
        prioritized.push_back(servers[i]);
        used[i] = true;
        break;
      }
    }
  }
  for (size_t i = 0; i < servers.size(); ++i) {
    if (!used[i]) {
      prioritized.push_back(servers[i]);
    }
  }
  return prioritized;
}

NatProfileCache& NatProfileCache::Shared() {
  static NatProfileCache instance;
  return instance;
}

NatProfileCache::NatProfileCache(std::string override_file_path)
    : override_file_path_(std::move(override_file_path)) {}

std::string NatProfileCache::ResolveFilePath() const {
  if (!override_file_path_.empty()) return override_file_path_;
  if (const char* env_enabled = std::getenv("MINIRTC_NAT_PROFILE_CACHE")) {
    if (std::string(env_enabled) == "0" || std::string(env_enabled) == "false") {
      return {};
    }
  }
  if (const char* env_path = std::getenv("MINIRTC_NAT_PROFILE_PATH")) {
    if (env_path[0] != '\0') return std::string(env_path);
  }
  const char* root = g_get_user_cache_dir();
  if (!root || !g_path_is_absolute(root)) return {};
  gchar* path = g_build_filename(root, "minirtc", "nat-profiles-v1.json", nullptr);
  std::string out(path);
  g_free(path);
  return out;
}

void NatProfileCache::LoadLocked(int64_t now_ms) {
  if (loaded_) return;
  loaded_ = true;
  const std::string file = ResolveFilePath();
  if (file.empty() || !g_file_test(file.c_str(), G_FILE_TEST_IS_REGULAR)) return;
  FILE* fp = g_fopen(file.c_str(), "rb");
  if (!fp) return;
  std::string raw;
  char buf[4096];
  constexpr size_t kMaxBytes = 64 * 1024;
  while (raw.size() < kMaxBytes) {
    const size_t n = std::fread(buf, 1, sizeof(buf), fp);
    if (n == 0) break;
    raw.append(buf, n);
  }
  const bool ok = std::feof(fp) && !std::ferror(fp);
  std::fclose(fp);
  if (!ok || raw.empty()) return;
  try {
    const auto j = nlohmann::json::parse(raw);
    if (!j.is_object() || j.value("schema", 0) != 1 ||
        !j.contains("profiles") || !j["profiles"].is_array()) {
      return;
    }
    for (const auto& item : j["profiles"]) {
      if (!item.is_object()) continue;
      NatGatewayProfile p;
      p.fingerprint = item.value("fp", std::string{});
      if (!IsValidHexFingerprint(p.fingerprint)) continue;
      p.nat_type = item.value("nat_type", std::string{});
      p.nat_filter = item.value("nat_filter", std::string{});
      p.port_step = item.value("port_step", 0);
      p.port_jitter = item.value("port_jitter", 0);
      p.port_band = item.value("port_band", std::string{});
      p.double_nat = item.value("double_nat", false);
      const int hops = item.value("nat_hops", 0);
      p.detected_nat_hops =
          static_cast<uint8_t>(std::clamp(hops, 0, 16));
      p.updated_at_ms = item.value("updated_at_ms", int64_t{0});
      p.hit_count = item.value("hit_count", uint32_t{0});
      if (p.updated_at_ms <= 0 || (now_ms > 0 && p.updated_at_ms > now_ms + 60000)) {
        continue;
      }
      if (now_ms > 0 && now_ms - p.updated_at_ms > kDefaultTtlMs) continue;
      if (item.contains("egress_ips") && item["egress_ips"].is_array()) {
        for (const auto& ip : item["egress_ips"]) {
          if (ip.is_string() && IsPublicIpv4ForPrediction(ip.get<std::string>())) {
            AppendUniqueBounded(p.known_egress_ips, ip.get<std::string>(), 16);
          }
        }
      }
      if (item.contains("working_stun") && item["working_stun"].is_array()) {
        for (const auto& s : item["working_stun"]) {
          if (s.is_string() && s.get<std::string>().size() <= 128) {
            AppendUniqueBounded(p.working_stun_servers, s.get<std::string>(), 4);
          }
        }
      }
      const std::string pref_ip =
          item.value("preferred_local_ip", std::string{});
      if (!pref_ip.empty() && IsValidIpv4Text(pref_ip)) {
        p.preferred_local_ip = pref_ip;
      }
      const std::string pref_egress =
          item.value("preferred_egress_ip", std::string{});
      if (!pref_egress.empty() && IsPublicIpv4ForPrediction(pref_egress)) {
        p.preferred_egress_ip = pref_egress;
      }
      entries_[p.fingerprint] = std::move(p);
      if (entries_.size() >= kMaxProfiles) break;
    }
  } catch (const std::exception&) {
    entries_.clear();
  }
}

void NatProfileCache::PruneLocked(int64_t now_ms) {
  if (now_ms > 0) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (now_ms - it->second.updated_at_ms > kDefaultTtlMs) {
        it = entries_.erase(it);
      } else {
        ++it;
      }
    }
  }
  while (entries_.size() > kMaxProfiles) {
    auto oldest = std::min_element(
        entries_.begin(), entries_.end(), [](const auto& a, const auto& b) {
          return a.second.updated_at_ms < b.second.updated_at_ms;
        });
    entries_.erase(oldest);
  }
}

void NatProfileCache::SaveLocked() const {
  const std::string file = ResolveFilePath();
  if (file.empty()) return;
  gchar* dir = g_path_get_dirname(file.c_str());
  const int mk = g_mkdir_with_parents(dir, 0700);
  g_free(dir);
  if (mk != 0) return;

  nlohmann::json arr = nlohmann::json::array();
  for (const auto& [_, p] : entries_) {
    arr.push_back({
        {"fp", p.fingerprint},
        {"nat_type", p.nat_type},
        {"nat_filter", p.nat_filter},
        {"port_step", p.port_step},
        {"port_jitter", p.port_jitter},
        {"port_band", p.port_band},
        {"double_nat", p.double_nat},
        {"nat_hops", p.detected_nat_hops},
        {"egress_ips", p.known_egress_ips},
        {"working_stun", p.working_stun_servers},
        {"preferred_local_ip", p.preferred_local_ip},
        {"preferred_egress_ip", p.preferred_egress_ip},
        {"updated_at_ms", p.updated_at_ms},
        {"hit_count", p.hit_count},
    });
  }
  const std::string payload =
      nlohmann::json{{"schema", 1}, {"profiles", std::move(arr)}}.dump();
  g_file_set_contents_full(file.c_str(), payload.data(),
                           static_cast<gssize>(payload.size()),
                           G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr);
}

std::optional<NatGatewayProfile> NatProfileCache::Lookup(
    const std::string& fingerprint, int64_t now_ms) {
  if (!IsValidHexFingerprint(fingerprint)) return std::nullopt;
  std::lock_guard<std::mutex> lock(mu_);
  LoadLocked(now_ms);
  PruneLocked(now_ms);
  auto it = entries_.find(fingerprint);
  if (it == entries_.end()) return std::nullopt;
  ++it->second.hit_count;
  return it->second;
}

void NatProfileCache::MergeAndStore(const NatGatewayProfile& update,
                                    int64_t now_ms) {
  if (!IsValidHexFingerprint(update.fingerprint)) return;
  std::lock_guard<std::mutex> lock(mu_);
  LoadLocked(now_ms);
  auto& dst = entries_[update.fingerprint];
  dst.fingerprint = update.fingerprint;
  if (!update.nat_type.empty() && update.nat_type != "unknown") {
    dst.nat_type = update.nat_type;
  }
  if (!update.nat_filter.empty() && update.nat_filter != "unknown") {
    dst.nat_filter = update.nat_filter;
  }
  if (update.port_step != 0) {
    dst.port_step = update.port_step;
    dst.port_jitter = update.port_jitter;
  }
  if (!update.port_band.empty()) {
    dst.port_band = update.port_band;
  }
  if (update.double_nat) {
    dst.double_nat = true;
  }
  if (update.detected_nat_hops > 0) {
    dst.detected_nat_hops = update.detected_nat_hops;
    if (update.detected_nat_hops >= 2) dst.double_nat = true;
  }
  // Keep newest observed egress IPs at the front, bounded to 16 public IPv4s.
  if (!update.known_egress_ips.empty()) {
    std::vector<std::string> merged;
    for (const auto& ip : update.known_egress_ips) {
      if (IsPublicIpv4ForPrediction(ip)) AppendUniqueBounded(merged, ip, 16);
    }
    for (const auto& ip : dst.known_egress_ips) {
      if (IsPublicIpv4ForPrediction(ip)) AppendUniqueBounded(merged, ip, 16);
    }
    dst.known_egress_ips = std::move(merged);
  }
  // Keep newest confirmed working STUN servers first, bounded to 4.
  if (!update.working_stun_servers.empty()) {
    std::vector<std::string> merged;
    for (const auto& s : update.working_stun_servers) {
      AppendUniqueBounded(merged, s, 4);
    }
    for (const auto& s : dst.working_stun_servers) {
      AppendUniqueBounded(merged, s, 4);
    }
    dst.working_stun_servers = std::move(merged);
  }
  if (!update.preferred_local_ip.empty() &&
      IsValidIpv4Text(update.preferred_local_ip)) {
    dst.preferred_local_ip = update.preferred_local_ip;
  }
  if (!update.preferred_egress_ip.empty() &&
      IsPublicIpv4ForPrediction(update.preferred_egress_ip)) {
    dst.preferred_egress_ip = update.preferred_egress_ip;
    // Keep the winning public egress IP at index 0 of known_egress_ips so
    // reconnects prioritize it first without breaking multi-egress discovery.
    std::vector<std::string> prioritized;
    AppendUniqueBounded(prioritized, dst.preferred_egress_ip, 16);
    for (const auto& ip : dst.known_egress_ips) {
      if (IsPublicIpv4ForPrediction(ip)) AppendUniqueBounded(prioritized, ip, 16);
    }
    dst.known_egress_ips = std::move(prioritized);
  }
  dst.updated_at_ms = now_ms > 0 ? now_ms : update.updated_at_ms;
  PruneLocked(now_ms);
  SaveLocked();
}

void NatProfileCache::Clear() {
  std::lock_guard<std::mutex> lock(mu_);
  entries_.clear();
  loaded_ = false;
  const std::string file = ResolveFilePath();
  if (!file.empty()) {
    g_unlink(file.c_str());
  }
}

size_t NatProfileCache::Size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return entries_.size();
}

}  // namespace minirtc
