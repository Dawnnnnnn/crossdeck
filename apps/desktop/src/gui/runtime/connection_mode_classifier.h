/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-21
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_GUI_RUNTIME_CONNECTION_MODE_CLASSIFIER_H_
#define CROSSDESK_GUI_RUNTIME_CONNECTION_MODE_CLASSIFIER_H_

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

#if defined(__has_include)
#if __has_include("minirtc_types.h")
#include "minirtc_types.h"
#endif
#endif

namespace crossdesk::gui_detail {

// Fine-grained transport classification derived purely from local ICE and
// session telemetry, without wire protocol changes.
enum class ConnectionModeKind {
  Unknown = 0,
  LanDirect,
  VirtualLanDirect,
  Ipv6Direct,
  Ipv6DirectTcp,
  PublicDirect,
  PublicDirectIp,
  PublicDirectTcp,
  RelayUdp,
  RelayTcp,
  RelayTls,
  RelayPeer,
  RelayUnknown,
};

// Matches MiniRtcTraversalMode numerically (P2P = 0, Relay = 1, Unknown = 2)
// so targets without MiniRTC headers on their include path remain self-contained.
enum class TraversalKind {
  P2P = 0,
  Relay = 1,
  Unknown = 2,
};

struct ConnectionModeInput {
  TraversalKind traversal_mode = TraversalKind::Unknown;
  std::string_view local_endpoint;
  std::string_view remote_endpoint;
  std::string_view local_candidate_type;
  std::string_view remote_candidate_type;
  std::string_view relay_protocol;
  std::string_view p2p_transport;
  bool is_direct_ip_session = false;
  // Optional target host/IP for direct-IP sessions when ICE endpoints are not
  // yet populated.
  std::string_view target_address;
};

inline constexpr bool IsDirectConnectionMode(ConnectionModeKind kind) {
  switch (kind) {
    case ConnectionModeKind::LanDirect:
    case ConnectionModeKind::VirtualLanDirect:
    case ConnectionModeKind::Ipv6Direct:
    case ConnectionModeKind::Ipv6DirectTcp:
    case ConnectionModeKind::PublicDirect:
    case ConnectionModeKind::PublicDirectIp:
    case ConnectionModeKind::PublicDirectTcp:
      return true;
    case ConnectionModeKind::RelayUdp:
    case ConnectionModeKind::RelayTcp:
    case ConnectionModeKind::RelayTls:
    case ConnectionModeKind::RelayPeer:
    case ConnectionModeKind::RelayUnknown:
    case ConnectionModeKind::Unknown:
      return false;
  }
  return false;
}

inline constexpr bool IsRelayConnectionMode(ConnectionModeKind kind) {
  switch (kind) {
    case ConnectionModeKind::RelayUdp:
    case ConnectionModeKind::RelayTcp:
    case ConnectionModeKind::RelayTls:
    case ConnectionModeKind::RelayPeer:
    case ConnectionModeKind::RelayUnknown:
      return true;
    case ConnectionModeKind::LanDirect:
    case ConnectionModeKind::VirtualLanDirect:
    case ConnectionModeKind::Ipv6Direct:
    case ConnectionModeKind::Ipv6DirectTcp:
    case ConnectionModeKind::PublicDirect:
    case ConnectionModeKind::PublicDirectIp:
    case ConnectionModeKind::PublicDirectTcp:
    case ConnectionModeKind::Unknown:
      return false;
  }
  return false;
}

inline constexpr std::string_view ConnectionModeKey(ConnectionModeKind kind) {
  switch (kind) {
    case ConnectionModeKind::LanDirect:
      return "lan_direct";
    case ConnectionModeKind::VirtualLanDirect:
      return "virtual_lan_direct";
    case ConnectionModeKind::Ipv6Direct:
      return "ipv6_direct";
    case ConnectionModeKind::Ipv6DirectTcp:
      return "ipv6_direct_tcp";
    case ConnectionModeKind::PublicDirect:
      return "public_direct";
    case ConnectionModeKind::PublicDirectIp:
      return "public_direct_ip";
    case ConnectionModeKind::PublicDirectTcp:
      return "public_direct_tcp";
    case ConnectionModeKind::RelayUdp:
      return "relay_udp";
    case ConnectionModeKind::RelayTcp:
      return "relay_tcp";
    case ConnectionModeKind::RelayTls:
      return "relay_tls";
    case ConnectionModeKind::RelayPeer:
      return "relay_peer";
    case ConnectionModeKind::RelayUnknown:
      return "relay_unknown";
    case ConnectionModeKind::Unknown:
      return "unknown";
  }
  return "unknown";
}

namespace connection_mode_detail {

enum class IpScope {
  Invalid = 0,
  LanPrivate,
  VirtualLan,
  PublicIpv4,
  PublicIpv6,
};

inline std::string_view TrimAscii(std::string_view value) {
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.front())) != 0) {
    value.remove_prefix(1);
  }
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.back())) != 0) {
    value.remove_suffix(1);
  }
  return value;
}

inline bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) return false;
  }
  return true;
}

inline bool IsValidPort(std::string_view port) {
  if (port.empty() || port.size() > 5) return false;
  uint32_t value = 0;
  for (char ch : port) {
    if (ch < '0' || ch > '9') return false;
    value = value * 10U + static_cast<uint32_t>(ch - '0');
  }
  return value <= 65535U;
}

inline std::optional<std::array<uint8_t, 4>> ParseIpv4(std::string_view text) {
  if (text.empty()) return std::nullopt;
  std::array<uint8_t, 4> octets{};
  size_t pos = 0;
  for (size_t i = 0; i < 4; ++i) {
    const size_t dot = text.find('.', pos);
    if (i < 3 && dot == std::string_view::npos) return std::nullopt;
    if (i == 3 && dot != std::string_view::npos) return std::nullopt;
    const std::string_view part =
        i < 3 ? text.substr(pos, dot - pos) : text.substr(pos);
    if (part.empty() || part.size() > 3) return std::nullopt;
    if (part.size() > 1 && part[0] == '0') return std::nullopt;
    uint32_t value = 0;
    for (char ch : part) {
      if (ch < '0' || ch > '9') return std::nullopt;
      value = value * 10U + static_cast<uint32_t>(ch - '0');
    }
    if (value > 255U) return std::nullopt;
    octets[i] = static_cast<uint8_t>(value);
    pos = dot + 1;
  }
  return octets;
}

inline int HexDigitValue(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
  if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
  return -1;
}

inline bool ParseIpv6Groups(std::string_view part, bool allow_ipv4_tail,
                            std::array<uint16_t, 8>& out, size_t& count) {
  count = 0;
  if (part.empty()) return true;
  if (part.front() == ':' || part.back() == ':') return false;

  size_t pos = 0;
  while (pos < part.size()) {
    const size_t colon = part.find(':', pos);
    const bool is_last = (colon == std::string_view::npos);
    const std::string_view token =
        is_last ? part.substr(pos) : part.substr(pos, colon - pos);
    if (token.empty()) return false;

    if (token.find('.') != std::string_view::npos) {
      if (!allow_ipv4_tail || !is_last || count + 2 > 8) return false;
      const auto v4 = ParseIpv4(token);
      if (!v4) return false;
      out[count++] = static_cast<uint16_t>(
          (static_cast<uint16_t>((*v4)[0]) << 8) | (*v4)[1]);
      out[count++] = static_cast<uint16_t>(
          (static_cast<uint16_t>((*v4)[2]) << 8) | (*v4)[3]);
      return true;
    }

    if (token.size() > 4 || count >= 8) return false;
    uint16_t value = 0;
    for (char ch : token) {
      const int digit = HexDigitValue(ch);
      if (digit < 0) return false;
      value = static_cast<uint16_t>((value << 4) | static_cast<uint16_t>(digit));
    }
    out[count++] = value;
    if (is_last) break;
    pos = colon + 1;
  }
  return true;
}

inline std::optional<std::array<uint8_t, 16>> ParseIpv6(std::string_view text) {
  const size_t zone = text.find('%');
  if (zone != std::string_view::npos) {
    if (zone == 0 || zone + 1 >= text.size()) return std::nullopt;
    text = text.substr(0, zone);
  }
  if (text.size() < 2) return std::nullopt;

  const size_t double_colon = text.find("::");
  if (double_colon != std::string_view::npos &&
      text.find("::", double_colon + 2) != std::string_view::npos) {
    return std::nullopt;
  }

  std::array<uint16_t, 8> left{};
  std::array<uint16_t, 8> right{};
  size_t left_count = 0;
  size_t right_count = 0;

  if (double_colon == std::string_view::npos) {
    if (!ParseIpv6Groups(text, true, left, left_count) || left_count != 8) {
      return std::nullopt;
    }
  } else {
    const std::string_view left_part = text.substr(0, double_colon);
    const std::string_view right_part = text.substr(double_colon + 2);
    if (!ParseIpv6Groups(left_part, false, left, left_count)) {
      return std::nullopt;
    }
    if (!ParseIpv6Groups(right_part, true, right, right_count)) {
      return std::nullopt;
    }
    if (left_count + right_count >= 8) {
      return std::nullopt;
    }
  }

  std::array<uint16_t, 8> combined{};
  for (size_t i = 0; i < left_count; ++i) {
    combined[i] = left[i];
  }
  const size_t right_start = 8 - right_count;
  for (size_t i = 0; i < right_count; ++i) {
    combined[right_start + i] = right[i];
  }

  std::array<uint8_t, 16> bytes{};
  for (size_t i = 0; i < 8; ++i) {
    bytes[i * 2] = static_cast<uint8_t>((combined[i] >> 8) & 0xFFU);
    bytes[i * 2 + 1] = static_cast<uint8_t>(combined[i] & 0xFFU);
  }
  return bytes;
}

inline IpScope ClassifyIpv4(const std::array<uint8_t, 4>& v4) {
  const uint8_t a = v4[0];
  const uint8_t b = v4[1];
  // 0.0.0.0/8 (unspecified) and 224.0.0.0/4+ (multicast/reserved).
  if (a == 0 || a >= 224) return IpScope::Invalid;
  // RFC 1918 private, loopback (127/8), and link-local (169.254/16).
  if (a == 10 || a == 127 || (a == 172 && b >= 16 && b <= 31) ||
      (a == 192 && b == 168) || (a == 169 && b == 254)) {
    return IpScope::LanPrivate;
  }
  // RFC 6598 Shared Address Space (100.64.0.0/10): CGNAT & virtual LAN meshes.
  if (a == 100 && (b & 0xC0U) == 0x40U) {
    return IpScope::VirtualLan;
  }
  return IpScope::PublicIpv4;
}

inline IpScope ClassifyIpv6(const std::array<uint8_t, 16>& v6) {
  // IPv4-mapped IPv6 (::ffff:0:0/96) inherits its embedded IPv4 address scope.
  bool ipv4_mapped = true;
  for (size_t i = 0; i < 10; ++i) {
    if (v6[i] != 0) {
      ipv4_mapped = false;
      break;
    }
  }
  if (ipv4_mapped && v6[10] == 0xFFU && v6[11] == 0xFFU) {
    return ClassifyIpv4({v6[12], v6[13], v6[14], v6[15]});
  }

  // Unspecified (::) and multicast (ff00::/8).
  bool all_zero = true;
  for (uint8_t byte : v6) {
    if (byte != 0) {
      all_zero = false;
      break;
    }
  }
  if (all_zero || v6[0] == 0xFFU) return IpScope::Invalid;

  // Loopback (::1).
  bool is_loopback = (v6[15] == 1);
  for (size_t i = 0; i < 15 && is_loopback; ++i) {
    if (v6[i] != 0) is_loopback = false;
  }
  if (is_loopback) return IpScope::LanPrivate;

  // Unique Local Address (fc00::/7) and Link-Local / deprecated Site-Local
  // (fe80::/10, fec0::/10).
  if ((v6[0] & 0xFEU) == 0xFCU) return IpScope::LanPrivate;
  if (v6[0] == 0xFEU && ((v6[1] & 0xC0U) == 0x80U || (v6[1] & 0xC0U) == 0xC0U)) {
    return IpScope::LanPrivate;
  }

  // Global Unicast IPv6 (2000::/3).
  if ((v6[0] & 0xE0U) == 0x20U) return IpScope::PublicIpv6;

  return IpScope::Invalid;
}

inline std::optional<std::pair<std::string_view, bool>> ExtractEndpointHost(
    std::string_view endpoint) {
  endpoint = TrimAscii(endpoint);
  if (endpoint.empty()) return std::nullopt;

  if (endpoint.front() == '[') {
    const size_t close = endpoint.find(']');
    if (close == std::string_view::npos || close <= 1) return std::nullopt;
    const std::string_view host = endpoint.substr(1, close - 1);
    const std::string_view rest = endpoint.substr(close + 1);
    if (!rest.empty()) {
      if (rest.front() != ':' || !IsValidPort(rest.substr(1))) {
        return std::nullopt;
      }
    }
    return std::pair<std::string_view, bool>{host, true};
  }

  if (endpoint.find(']') != std::string_view::npos) return std::nullopt;

  const size_t first_colon = endpoint.find(':');
  if (first_colon == std::string_view::npos) {
    return std::pair<std::string_view, bool>{endpoint, false};
  }
  const size_t second_colon = endpoint.find(':', first_colon + 1);
  if (second_colon == std::string_view::npos) {
    const std::string_view host = endpoint.substr(0, first_colon);
    const std::string_view port = endpoint.substr(first_colon + 1);
    if (host.empty() || !IsValidPort(port)) return std::nullopt;
    return std::pair<std::string_view, bool>{host, false};
  }
  // Multiple colons without brackets: bare IPv6 address without port.
  return std::pair<std::string_view, bool>{endpoint, true};
}

inline IpScope ClassifyEndpointScope(std::string_view endpoint) {
  const auto extracted = ExtractEndpointHost(endpoint);
  if (!extracted) return IpScope::Invalid;
  const auto [host, is_ipv6] = *extracted;
  if (is_ipv6) {
    const auto v6 = ParseIpv6(host);
    return v6 ? ClassifyIpv6(*v6) : IpScope::Invalid;
  }
  const auto v4 = ParseIpv4(host);
  return v4 ? ClassifyIpv4(*v4) : IpScope::Invalid;
}

template <size_t N>
inline std::string_view BoundedView(const char (&buf)[N]) {
  return std::string_view(buf, strnlen(buf, N));
}

}  // namespace connection_mode_detail

inline ConnectionModeKind ClassifyConnectionMode(
    const ConnectionModeInput& input) {
  using namespace connection_mode_detail;

  if (input.traversal_mode == TraversalKind::Unknown) {
    return ConnectionModeKind::Unknown;
  }

  const std::string_view local_cand = TrimAscii(input.local_candidate_type);
  const std::string_view remote_cand = TrimAscii(input.remote_candidate_type);
  const bool is_local_relay = EqualsIgnoreCase(local_cand, "relay");
  const bool is_remote_relay = EqualsIgnoreCase(remote_cand, "relay");

  if (input.traversal_mode == TraversalKind::Relay) {
    const std::string_view proto = TrimAscii(input.relay_protocol);
    if (EqualsIgnoreCase(proto, "UDP")) return ConnectionModeKind::RelayUdp;
    if (EqualsIgnoreCase(proto, "TCP")) return ConnectionModeKind::RelayTcp;
    if (EqualsIgnoreCase(proto, "TLS")) return ConnectionModeKind::RelayTls;
    if (!is_local_relay && is_remote_relay) {
      return ConnectionModeKind::RelayPeer;
    }
    return ConnectionModeKind::RelayUnknown;
  }

  // Direct P2P or signaling-free direct-IP path.
  const std::string_view transport = TrimAscii(input.p2p_transport);
  const bool is_tcp_p2p = EqualsIgnoreCase(transport, "TCP");
  const bool is_nat_reflexive =
      EqualsIgnoreCase(local_cand, "srflx") ||
      EqualsIgnoreCase(local_cand, "prflx") ||
      EqualsIgnoreCase(remote_cand, "srflx") ||
      EqualsIgnoreCase(remote_cand, "prflx");

  const IpScope local_scope = ClassifyEndpointScope(input.local_endpoint);
  const IpScope remote_scope = ClassifyEndpointScope(input.remote_endpoint);
  const bool has_valid_endpoint =
      local_scope != IpScope::Invalid || remote_scope != IpScope::Invalid;

  if (input.is_direct_ip_session) {
    if (local_scope == IpScope::PublicIpv6 ||
        remote_scope == IpScope::PublicIpv6) {
      return is_tcp_p2p ? ConnectionModeKind::Ipv6DirectTcp
                        : ConnectionModeKind::Ipv6Direct;
    }
    if (local_scope == IpScope::PublicIpv4 ||
        remote_scope == IpScope::PublicIpv4 || is_nat_reflexive) {
      return is_tcp_p2p ? ConnectionModeKind::PublicDirectTcp
                        : ConnectionModeKind::PublicDirectIp;
    }
    if (local_scope == IpScope::VirtualLan ||
        remote_scope == IpScope::VirtualLan) {
      return ConnectionModeKind::VirtualLanDirect;
    }
    if (local_scope == IpScope::LanPrivate ||
        remote_scope == IpScope::LanPrivate) {
      return ConnectionModeKind::LanDirect;
    }
    if (!has_valid_endpoint) {
      const IpScope target_scope = ClassifyEndpointScope(input.target_address);
      if (target_scope == IpScope::PublicIpv6) {
        return is_tcp_p2p ? ConnectionModeKind::Ipv6DirectTcp
                          : ConnectionModeKind::Ipv6Direct;
      }
      if (target_scope == IpScope::VirtualLan) {
        return ConnectionModeKind::VirtualLanDirect;
      }
      if (target_scope == IpScope::LanPrivate) {
        return ConnectionModeKind::LanDirect;
      }
    }
    return is_tcp_p2p ? ConnectionModeKind::PublicDirectTcp
                      : ConnectionModeKind::PublicDirectIp;
  }

  // Signaling-established ICE P2P session.
  if (local_scope == IpScope::PublicIpv6 ||
      remote_scope == IpScope::PublicIpv6) {
    return is_tcp_p2p ? ConnectionModeKind::Ipv6DirectTcp
                      : ConnectionModeKind::Ipv6Direct;
  }
  if (is_nat_reflexive || local_scope == IpScope::PublicIpv4 ||
      remote_scope == IpScope::PublicIpv4) {
    return is_tcp_p2p ? ConnectionModeKind::PublicDirectTcp
                      : ConnectionModeKind::PublicDirect;
  }
  if (local_scope == IpScope::VirtualLan ||
      remote_scope == IpScope::VirtualLan) {
    return ConnectionModeKind::VirtualLanDirect;
  }
  if (local_scope == IpScope::LanPrivate ||
      remote_scope == IpScope::LanPrivate) {
    return ConnectionModeKind::LanDirect;
  }
  return is_tcp_p2p ? ConnectionModeKind::PublicDirectTcp
                    : ConnectionModeKind::PublicDirect;
}

#ifdef _MINIRTC_TYPES_H_
inline TraversalKind ToTraversalKind(MiniRtcTraversalMode mode) {
  switch (mode) {
    case MiniRtcTraversalP2P:
      return TraversalKind::P2P;
    case MiniRtcTraversalRelay:
      return TraversalKind::Relay;
    case MiniRtcTraversalUnknown:
    default:
      return TraversalKind::Unknown;
  }
}

inline ConnectionModeKind ClassifyConnectionMode(
    MiniRtcTraversalMode traversal_mode, const MiniRtcNetTrafficStats& stats,
    bool is_direct_ip_session = false, std::string_view target_address = {}) {
  using connection_mode_detail::BoundedView;
  ConnectionModeInput input{};
  input.traversal_mode = ToTraversalKind(traversal_mode);
  input.local_endpoint = BoundedView(stats.local_endpoint);
  input.remote_endpoint = BoundedView(stats.remote_endpoint);
  input.local_candidate_type = BoundedView(stats.local_candidate_type);
  input.remote_candidate_type = BoundedView(stats.remote_candidate_type);
  input.relay_protocol = BoundedView(stats.relay_protocol);
  input.p2p_transport = BoundedView(stats.p2p_transport);
  input.is_direct_ip_session = is_direct_ip_session;
  input.target_address = target_address;
  return ClassifyConnectionMode(input);
}
#endif

}  // namespace crossdesk::gui_detail

#endif  // CROSSDESK_GUI_RUNTIME_CONNECTION_MODE_CLASSIFIER_H_
