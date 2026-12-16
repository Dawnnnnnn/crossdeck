/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "port_mapping.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <limits>
#include <random>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#endif
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef __APPLE__
#include <net/route.h>
#include <sys/sysctl.h>
#endif
#endif

namespace minirtc {

namespace {

constexpr uint8_t kPcpVersion = 2;
constexpr uint8_t kPcpOpcodeMap = 1;
constexpr uint8_t kPcpResponseFlag = 0x80;
constexpr uint8_t kPcpResultSuccess = 0;
constexpr uint8_t kPcpResultUnsuppVersion = 1;
constexpr uint8_t kPcpProtocolUdp = 17;
constexpr size_t kPcpMapPacketSize = 60;

constexpr uint8_t kNatPmpVersion = 0;
constexpr uint8_t kNatPmpOpcodePublicAddr = 0;
constexpr uint8_t kNatPmpOpcodeMapUdp = 1;
constexpr uint8_t kNatPmpResponseFlag = 0x80;
constexpr uint16_t kNatPmpResultSuccess = 0;
constexpr uint16_t kNatPmpResultUnsuppVersion = 1;

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;

class ScopedWsa {
 public:
  ScopedWsa() {
    WSADATA data{};
    initialized_ = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
  }
  ~ScopedWsa() {
    if (initialized_) WSACleanup();
  }
  bool ok() const { return initialized_; }

 private:
  bool initialized_ = false;
};

void CloseSocket(SocketHandle s) {
  if (s != kInvalidSocket) closesocket(s);
}

bool SetNonBlocking(SocketHandle s) {
  u_long mode = 1;
  return ioctlsocket(s, FIONBIO, &mode) == 0;
}

int LastSocketError() { return WSAGetLastError(); }

bool IsWouldBlock(int err) { return err == WSAEWOULDBLOCK; }

int PollReadable(SocketHandle s, int timeout_ms) {
  WSAPOLLFD pfd{};
  pfd.fd = s;
  pfd.events = POLLIN;
  return WSAPoll(&pfd, 1, timeout_ms);
}
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;

class ScopedWsa {
 public:
  bool ok() const { return true; }
};

void CloseSocket(SocketHandle s) {
  if (s != kInvalidSocket) close(s);
}

bool SetNonBlocking(SocketHandle s) {
  const int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return false;
  if (fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) return false;
  (void)fcntl(s, F_SETFD, FD_CLOEXEC);
  return true;
}

int LastSocketError() { return errno; }

bool IsWouldBlock(int err) { return err == EAGAIN || err == EWOULDBLOCK; }

int PollReadable(SocketHandle s, int timeout_ms) {
  struct pollfd pfd {};
  pfd.fd = s;
  pfd.events = POLLIN;
  return poll(&pfd, 1, timeout_ms);
}
#endif

class ScopedSocket {
 public:
  explicit ScopedSocket(SocketHandle s = kInvalidSocket) : sock_(s) {}
  ~ScopedSocket() { CloseSocket(sock_); }
  ScopedSocket(const ScopedSocket&) = delete;
  ScopedSocket& operator=(const ScopedSocket&) = delete;
  SocketHandle get() const { return sock_; }
  bool valid() const { return sock_ != kInvalidSocket; }

 private:
  SocketHandle sock_ = kInvalidSocket;
};

void WriteBe16(uint8_t* dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>((value >> 8) & 0xFF);
  dst[1] = static_cast<uint8_t>(value & 0xFF);
}

void WriteBe32(uint8_t* dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>((value >> 24) & 0xFF);
  dst[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
  dst[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
  dst[3] = static_cast<uint8_t>(value & 0xFF);
}

uint16_t ReadBe16(const uint8_t* src) {
  return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                               static_cast<uint16_t>(src[1]));
}

uint32_t ReadBe32(const uint8_t* src) {
  return (static_cast<uint32_t>(src[0]) << 24) |
         (static_cast<uint32_t>(src[1]) << 16) |
         (static_cast<uint32_t>(src[2]) << 8) |
         static_cast<uint32_t>(src[3]);
}

std::string StripBrackets(const std::string& ip) {
  if (ip.size() >= 2 && ip.front() == '[' && ip.back() == ']') {
    return ip.substr(1, ip.size() - 2);
  }
  return ip;
}

bool IsIpv4Mapped(const uint8_t addr16[16]) {
  for (size_t i = 0; i < 10; ++i) {
    if (addr16[i] != 0) return false;
  }
  return addr16[10] == 0xFF && addr16[11] == 0xFF;
}

bool EncodePcpIpAddress(const std::string& ip, uint8_t out16[16],
                        bool& out_is_ipv4) {
  std::memset(out16, 0, 16);
  if (ip.empty()) {
    out16[10] = 0xFF;
    out16[11] = 0xFF;
    out_is_ipv4 = true;
    return true;
  }

  const std::string clean = StripBrackets(ip);
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) {
    out16[10] = 0xFF;
    out16[11] = 0xFF;
    std::memcpy(out16 + 12, &v4, 4);
    out_is_ipv4 = true;
    return true;
  }

  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) {
    std::memcpy(out16, &v6, 16);
    out_is_ipv4 = IsIpv4Mapped(out16);
    return true;
  }

  return false;
}

std::string DecodePcpIpAddress(const uint8_t addr16[16]) {
  char buf[INET6_ADDRSTRLEN] = {};
  if (IsIpv4Mapped(addr16)) {
    in_addr v4{};
    std::memcpy(&v4, addr16 + 12, 4);
    if (inet_ntop(AF_INET, &v4, buf, sizeof(buf)) != nullptr) {
      return std::string(buf);
    }
    return {};
  }

  in6_addr v6{};
  std::memcpy(&v6, addr16, 16);
  if (inet_ntop(AF_INET6, &v6, buf, sizeof(buf)) != nullptr) {
    return std::string(buf);
  }
  return {};
}

std::array<uint8_t, 12> GeneratePcpNonce() {
  std::array<uint8_t, 12> nonce{};
  std::random_device rd;
  std::mt19937_64 gen(
      (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
      static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  std::uniform_int_distribution<uint32_t> dist(0, 255);
  for (auto& b : nonce) {
    b = static_cast<uint8_t>(dist(gen));
  }
  return nonce;
}

bool ParseGatewayAddress(const std::string& gateway_ip, uint16_t gateway_port,
                         sockaddr_storage& out_addr, socklen_t& out_len,
                         bool& out_is_ipv4) {
  if (gateway_ip.empty() || gateway_port == 0) return false;
  const std::string clean = StripBrackets(gateway_ip);
  std::memset(&out_addr, 0, sizeof(out_addr));

  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) {
    auto* sin = reinterpret_cast<sockaddr_in*>(&out_addr);
    sin->sin_family = AF_INET;
    sin->sin_port = htons(gateway_port);
    sin->sin_addr = v4;
    out_len = static_cast<socklen_t>(sizeof(sockaddr_in));
    out_is_ipv4 = true;
    return true;
  }

  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) {
    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&out_addr);
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(gateway_port);
    sin6->sin6_addr = v6;
    out_len = static_cast<socklen_t>(sizeof(sockaddr_in6));
    out_is_ipv4 = false;
    return true;
  }

  return false;
}

std::string QuerySocketLocalIp(SocketHandle sock, int family) {
  sockaddr_storage local{};
  socklen_t len = static_cast<socklen_t>(sizeof(local));
  if (getsockname(sock, reinterpret_cast<sockaddr*>(&local), &len) != 0) {
    return {};
  }
  char buf[INET6_ADDRSTRLEN] = {};
  if (family == AF_INET && local.ss_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(&local);
    if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) != nullptr) {
      return std::string(buf);
    }
  } else if (family == AF_INET6 && local.ss_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&local);
    if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)) != nullptr) {
      return std::string(buf);
    }
  }
  return {};
}

// Sends a UDP request on a connected non-blocking socket and invokes
// `handle_packet` for each received datagram until `handle_packet` returns
// true (finished, either success or terminal error), timeout expires, or
// `cancelled` / `extra_cancel` becomes true.
bool ExchangeUdp(SocketHandle sock, const std::vector<uint8_t>& request,
                 uint32_t timeout_ms, const std::atomic<bool>& cancelled,
                 const std::function<bool(const uint8_t*, size_t)>& on_packet,
                 const std::atomic<bool>* extra_cancel = nullptr) {
  auto is_stopped = [&]() -> bool {
    return cancelled.load(std::memory_order_acquire) ||
           (extra_cancel != nullptr &&
            extra_cancel->load(std::memory_order_acquire));
  };

  if (request.empty() || is_stopped()) {
    return false;
  }

  const auto sent =
      send(sock, reinterpret_cast<const char*>(request.data()),
#ifdef _WIN32
           static_cast<int>(request.size()),
#else
           request.size(),
#endif
           0);
  if (sent != static_cast<decltype(sent)>(request.size())) {
    return false;
  }

  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  std::array<uint8_t, 1200> recv_buf{};

  while (!is_stopped()) {
    const auto now = Clock::now();
    if (now >= deadline) break;

    const auto remaining_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    const int slice_ms = static_cast<int>(
        std::min<int64_t>(remaining_ms > 0 ? remaining_ms : 1, 50));

    const int ready = PollReadable(sock, slice_ms);
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      return false;
    }
    if (ready == 0) continue;

    while (!is_stopped()) {
      const auto n =
          recv(sock, reinterpret_cast<char*>(recv_buf.data()),
#ifdef _WIN32
               static_cast<int>(recv_buf.size()),
#else
               recv_buf.size(),
#endif
               0);
      if (n < 0) {
        const int err = LastSocketError();
        if (IsWouldBlock(err)) break;
        return false;
      }
      if (n == 0) break;
      if (on_packet(recv_buf.data(), static_cast<size_t>(n))) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

const char* PortMappingProtocolName(PortMappingProtocol p) {
  switch (p) {
    case PortMappingProtocol::Pcp:
      return "PCP";
    case PortMappingProtocol::NatPmp:
      return "NAT-PMP";
    case PortMappingProtocol::None:
    default:
      return "none";
  }
}

std::vector<uint8_t> BuildPcpMapRequest(const std::string& client_ip,
                                        uint16_t internal_port,
                                        uint16_t suggested_ext_port,
                                        uint32_t lifetime_sec,
                                        const std::array<uint8_t, 12>& nonce) {
  uint8_t client_addr[16] = {};
  bool is_ipv4 = true;
  if (!EncodePcpIpAddress(client_ip, client_addr, is_ipv4)) {
    return {};
  }

  std::vector<uint8_t> pkt(kPcpMapPacketSize, 0);
  // 24-byte PCP request header (RFC 6887 Section 7.1).
  pkt[0] = kPcpVersion;
  pkt[1] = kPcpOpcodeMap;  // R=0, Opcode=1 (MAP)
  // pkt[2..3] = Reserved (0)
  WriteBe32(pkt.data() + 4, lifetime_sec);
  std::memcpy(pkt.data() + 8, client_addr, 16);

  // 36-byte MAP request payload (RFC 6887 Section 11.1).
  std::memcpy(pkt.data() + 24, nonce.data(), 12);
  pkt[36] = kPcpProtocolUdp;
  // pkt[37..39] = Reserved (0)
  WriteBe16(pkt.data() + 40, internal_port);
  WriteBe16(pkt.data() + 42, suggested_ext_port);
  // Suggested External IP Address: ::ffff:0.0.0.0 for IPv4, :: for IPv6.
  if (is_ipv4) {
    pkt[54] = 0xFF;
    pkt[55] = 0xFF;
  }
  return pkt;
}

bool ParsePcpMapResponse(const uint8_t* data, size_t len,
                         const std::array<uint8_t, 12>& expected_nonce,
                         PortMappingLease& out, uint8_t* out_result_code) {
  if (!data || len < 4) return false;
  if (data[0] != kPcpVersion ||
      data[1] != static_cast<uint8_t>(kPcpResponseFlag | kPcpOpcodeMap)) {
    return false;
  }

  const uint8_t result_code = data[3];
  if (out_result_code) *out_result_code = result_code;
  if (result_code != kPcpResultSuccess) return false;
  if (len < kPcpMapPacketSize) return false;

  if (std::memcmp(data + 24, expected_nonce.data(), 12) != 0) {
    return false;
  }

  const uint8_t protocol = data[36];
  if (protocol != kPcpProtocolUdp && protocol != 0) {
    return false;
  }

  const std::string ext_ip = DecodePcpIpAddress(data + 44);
  if (ext_ip.empty()) return false;

  out.protocol = PortMappingProtocol::Pcp;
  out.lifetime_sec = ReadBe32(data + 4);
  out.gateway_epoch = ReadBe32(data + 8);
  out.internal_port = ReadBe16(data + 40);
  out.external_port = ReadBe16(data + 42);
  out.external_ip = ext_ip;
  out.pcp_nonce = expected_nonce;
  return true;
}

std::vector<uint8_t> BuildNatPmpPublicAddrRequest() {
  return {kNatPmpVersion, kNatPmpOpcodePublicAddr};
}

bool ParseNatPmpPublicAddrResponse(const uint8_t* data, size_t len,
                                   std::string& external_ip, uint32_t& epoch,
                                   uint16_t* out_result_code) {
  if (!data || len < 4) return false;
  if (data[0] != kNatPmpVersion ||
      data[1] !=
          static_cast<uint8_t>(kNatPmpResponseFlag | kNatPmpOpcodePublicAddr)) {
    return false;
  }

  const uint16_t result_code = ReadBe16(data + 2);
  if (out_result_code) *out_result_code = result_code;
  if (result_code != kNatPmpResultSuccess || len < 12) return false;

  epoch = ReadBe32(data + 4);
  in_addr addr{};
  std::memcpy(&addr, data + 8, 4);
  char buf[INET_ADDRSTRLEN] = {};
  if (inet_ntop(AF_INET, &addr, buf, sizeof(buf)) == nullptr) {
    return false;
  }
  external_ip = buf;
  return true;
}

std::vector<uint8_t> BuildNatPmpMapRequest(uint16_t internal_port,
                                           uint16_t suggested_ext_port,
                                           uint32_t lifetime_sec) {
  std::vector<uint8_t> pkt(12, 0);
  pkt[0] = kNatPmpVersion;
  pkt[1] = kNatPmpOpcodeMapUdp;
  // pkt[2..3] = Reserved (0)
  WriteBe16(pkt.data() + 4, internal_port);
  WriteBe16(pkt.data() + 6, suggested_ext_port);
  WriteBe32(pkt.data() + 8, lifetime_sec);
  return pkt;
}

bool ParseNatPmpMapResponse(const uint8_t* data, size_t len,
                            PortMappingLease& out, uint16_t* out_result_code) {
  if (!data || len < 4) return false;
  if (data[0] != kNatPmpVersion ||
      data[1] !=
          static_cast<uint8_t>(kNatPmpResponseFlag | kNatPmpOpcodeMapUdp)) {
    return false;
  }

  const uint16_t result_code = ReadBe16(data + 2);
  if (out_result_code) *out_result_code = result_code;
  if (result_code != kNatPmpResultSuccess || len < 16) return false;

  out.protocol = PortMappingProtocol::NatPmp;
  out.gateway_epoch = ReadBe32(data + 4);
  out.internal_port = ReadBe16(data + 8);
  out.external_port = ReadBe16(data + 10);
  out.lifetime_sec = ReadBe32(data + 12);
  return true;
}

std::string DiscoverDefaultGatewayIpv4() {
#if defined(__APPLE__)
  int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_GATEWAY};
  size_t needed = 0;
  if (sysctl(mib, 6, nullptr, &needed, nullptr, 0) != 0 || needed == 0) {
    return {};
  }

  std::vector<uint8_t> buf(needed);
  if (sysctl(mib, 6, buf.data(), &needed, nullptr, 0) != 0) {
    return {};
  }

  const uint8_t* cur = buf.data();
  const uint8_t* end = buf.data() + needed;

  auto align_sockaddr_len = [](size_t sa_len) -> size_t {
    if (sa_len == 0) return sizeof(uint32_t);
    return (sa_len + sizeof(uint32_t) - 1) & ~(sizeof(uint32_t) - 1);
  };

  while (cur + sizeof(rt_msghdr) <= end) {
    const auto* rtm = reinterpret_cast<const rt_msghdr*>(cur);
    if (rtm->rtm_msglen == 0 || cur + rtm->rtm_msglen > end) break;
    const uint8_t* msg_end = cur + rtm->rtm_msglen;

    const bool usable =
        (rtm->rtm_flags & RTF_UP) != 0 && (rtm->rtm_flags & RTF_GATEWAY) != 0 &&
        (rtm->rtm_flags & (RTF_REJECT | RTF_BLACKHOLE)) == 0;
    if (usable && rtm->rtm_msglen > sizeof(rt_msghdr)) {
      const sockaddr* addrs[RTAX_MAX] = {};
      const uint8_t* sa_ptr = cur + sizeof(rt_msghdr);
      for (int i = 0; i < RTAX_MAX && sa_ptr < msg_end; ++i) {
        if ((rtm->rtm_addrs & (1 << i)) == 0) continue;
        const auto* sa = reinterpret_cast<const sockaddr*>(sa_ptr);
        const size_t step = align_sockaddr_len(sa->sa_len);
        if (sa_ptr + step > msg_end) break;
        addrs[i] = sa;
        sa_ptr += step;
      }

      const sockaddr* dst = addrs[RTAX_DST];
      const sockaddr* gw = addrs[RTAX_GATEWAY];
      const sockaddr* mask = addrs[RTAX_NETMASK];

      bool dst_is_default = false;
      if (dst && dst->sa_family == AF_INET &&
          dst->sa_len >= sizeof(sockaddr_in)) {
        const auto* dst_in = reinterpret_cast<const sockaddr_in*>(dst);
        dst_is_default = (dst_in->sin_addr.s_addr == 0);
      }

      bool mask_is_default = (mask == nullptr || mask->sa_len == 0);
      if (!mask_is_default) {
        const size_t addr_offset = offsetof(sockaddr_in, sin_addr);
        if (mask->sa_len <= addr_offset) {
          mask_is_default = true;
        } else {
          const auto* raw = reinterpret_cast<const uint8_t*>(mask);
          const size_t check_end =
              std::min<size_t>(mask->sa_len, addr_offset + sizeof(in_addr));
          mask_is_default = true;
          for (size_t b = addr_offset; b < check_end; ++b) {
            if (raw[b] != 0) {
              mask_is_default = false;
              break;
            }
          }
        }
      }

      if (dst_is_default && mask_is_default && gw && gw->sa_family == AF_INET &&
          gw->sa_len >= sizeof(sockaddr_in)) {
        const auto* gw_in = reinterpret_cast<const sockaddr_in*>(gw);
        if (gw_in->sin_addr.s_addr != 0) {
          char ip_buf[INET_ADDRSTRLEN] = {};
          if (inet_ntop(AF_INET, &gw_in->sin_addr, ip_buf, sizeof(ip_buf)) !=
              nullptr) {
            return std::string(ip_buf);
          }
        }
      }
    }

    cur = msg_end;
  }
  return {};
#elif defined(__linux__)
  std::ifstream route_file("/proc/net/route");
  if (!route_file.is_open()) return {};

  std::string line;
  if (!std::getline(route_file, line)) return {};  // Skip header.

  bool found = false;
  uint32_t best_metric = std::numeric_limits<uint32_t>::max();
  uint32_t best_gw = 0;

  while (std::getline(route_file, line)) {
    std::istringstream ss(line);
    std::string iface, dest_hex, gw_hex, flags_hex, refcnt, use, metric_str,
        mask_hex;
    if (!(ss >> iface >> dest_hex >> gw_hex >> flags_hex >> refcnt >> use >>
          metric_str >> mask_hex)) {
      continue;
    }

    try {
      const uint32_t dest = static_cast<uint32_t>(std::stoul(dest_hex, nullptr, 16));
      const uint32_t gw = static_cast<uint32_t>(std::stoul(gw_hex, nullptr, 16));
      const uint32_t flags = static_cast<uint32_t>(std::stoul(flags_hex, nullptr, 16));
      const uint32_t metric = static_cast<uint32_t>(std::stoul(metric_str, nullptr, 10));
      const uint32_t mask = static_cast<uint32_t>(std::stoul(mask_hex, nullptr, 16));

      // RTF_UP (0x1) | RTF_GATEWAY (0x2)
      if (dest == 0 && mask == 0 && gw != 0 && (flags & 0x3u) == 0x3u) {
        if (!found || metric < best_metric) {
          found = true;
          best_metric = metric;
          best_gw = gw;
        }
      }
    } catch (...) {
      continue;
    }
  }

  if (!found) return {};
  in_addr addr{};
  addr.s_addr = best_gw;
  char ip_buf[INET_ADDRSTRLEN] = {};
  if (inet_ntop(AF_INET, &addr, ip_buf, sizeof(ip_buf)) == nullptr) {
    return {};
  }
  return std::string(ip_buf);
#elif defined(_WIN32)
  ULONG size = 0;
  if (GetIpForwardTable(nullptr, &size, FALSE) != ERROR_INSUFFICIENT_BUFFER ||
      size == 0) {
    return {};
  }
  std::vector<uint8_t> buffer(size);
  auto* table = reinterpret_cast<MIB_IPFORWARDTABLE*>(buffer.data());
  if (GetIpForwardTable(table, &size, FALSE) != NO_ERROR) {
    return {};
  }

  bool found = false;
  DWORD best_metric = std::numeric_limits<DWORD>::max();
  DWORD best_next_hop = 0;

  for (DWORD i = 0; i < table->dwNumEntries; ++i) {
    const MIB_IPFORWARDROW& row = table->table[i];
    if (row.dwForwardDest == 0 && row.dwForwardMask == 0 &&
        row.dwForwardNextHop != 0) {
      if (!found || row.dwForwardMetric1 < best_metric) {
        found = true;
        best_metric = row.dwForwardMetric1;
        best_next_hop = row.dwForwardNextHop;
      }
    }
  }

  if (!found) return {};
  in_addr addr{};
  addr.s_addr = best_next_hop;
  char ip_buf[INET_ADDRSTRLEN] = {};
  if (inet_ntop(AF_INET, &addr, ip_buf, sizeof(ip_buf)) == nullptr) {
    return {};
  }
  return std::string(ip_buf);
#else
  return {};
#endif
}

PortMappingClient::PortMappingClient(std::string gateway_ip,
                                     uint16_t gateway_port,
                                     uint32_t timeout_ms)
    : gateway_ip_(std::move(gateway_ip)),
      gateway_port_(gateway_port),
      timeout_ms_(timeout_ms > 0 ? timeout_ms : 1200) {}

PortMappingClient::~PortMappingClient() { Cancel(); }

std::optional<PortMappingLease> PortMappingClient::MapUdpPort(
    const std::string& local_ip, uint16_t internal_port,
    uint32_t lifetime_sec) {
  return MapUdpPortInternal(local_ip, internal_port, lifetime_sec, nullptr);
}

std::optional<PortMappingLease> PortMappingClient::MapUdpPortInternal(
    const std::string& local_ip, uint16_t internal_port, uint32_t lifetime_sec,
    const std::atomic<bool>* extra_cancel) {
  auto is_stopped = [&]() -> bool {
    return cancelled_.load(std::memory_order_acquire) ||
           (extra_cancel != nullptr &&
            extra_cancel->load(std::memory_order_acquire));
  };

  if (internal_port == 0 || is_stopped()) {
    return std::nullopt;
  }

  const std::string gw =
      gateway_ip_.empty() ? DiscoverDefaultGatewayIpv4() : gateway_ip_;
  if (gw.empty()) return std::nullopt;

  ScopedWsa wsa;
  if (!wsa.ok()) return std::nullopt;

  sockaddr_storage gw_addr{};
  socklen_t gw_len = 0;
  bool gw_is_ipv4 = true;
  if (!ParseGatewayAddress(gw, gateway_port_, gw_addr, gw_len, gw_is_ipv4)) {
    return std::nullopt;
  }

  ScopedSocket sock(socket(gw_addr.ss_family, SOCK_DGRAM, IPPROTO_UDP));
  if (!sock.valid() || !SetNonBlocking(sock.get())) {
    return std::nullopt;
  }

  if (connect(sock.get(), reinterpret_cast<const sockaddr*>(&gw_addr),
              gw_len) != 0) {
    return std::nullopt;
  }

  std::string effective_local_ip = local_ip;
  if (effective_local_ip.empty()) {
    effective_local_ip = QuerySocketLocalIp(sock.get(), gw_addr.ss_family);
  }

  // Step 1: Attempt PCP v2 MAP (RFC 6887).
  const auto nonce = GeneratePcpNonce();
  const auto pcp_req = BuildPcpMapRequest(effective_local_ip, internal_port,
                                          internal_port, lifetime_sec, nonce);
  if (!pcp_req.empty()) {
    PortMappingLease pcp_lease;
    bool pcp_succeeded = false;
    bool should_fallback = true;

    ExchangeUdp(
        sock.get(), pcp_req, timeout_ms_, cancelled_,
        [&](const uint8_t* data, size_t len) -> bool {
          uint8_t pcp_rc = 0xFF;
          if (ParsePcpMapResponse(data, len, nonce, pcp_lease, &pcp_rc)) {
            pcp_lease.gateway_ip = gw;
            pcp_succeeded = true;
            return true;
          }
          // Explicit PCP UNSUPP_VERSION(1) or another non-zero PCP error code.
          if (pcp_rc != 0xFF && pcp_rc != kPcpResultSuccess) {
            should_fallback = (pcp_rc == kPcpResultUnsuppVersion);
            return true;
          }
          // RFC 6887 Section 9 / RFC 6886: NAT-PMP v0 server replying
          // UNSUPP_VERSION (version=0, R=1, result=1) to a PCP v2 request.
          if (len >= 4 && data[0] == kNatPmpVersion &&
              (data[1] & kNatPmpResponseFlag) != 0 &&
              ReadBe16(data + 2) == kNatPmpResultUnsuppVersion) {
            should_fallback = true;
            return true;
          }
          // Otherwise (e.g., mismatched nonce): ignore per RFC 6887 and keep
          // waiting until deadline.
          return false;
        },
        extra_cancel);

    if (pcp_succeeded && (lifetime_sec == 0 || pcp_lease.valid())) {
      return pcp_lease;
    }
    if (!should_fallback || is_stopped()) {
      return std::nullopt;
    }
  }

  // Step 2: Automatic fallback to NAT-PMP v0 (RFC 6886, IPv4 gateways only).
  if (!gw_is_ipv4 || is_stopped()) {
    return std::nullopt;
  }

  std::string external_ip;
  uint32_t pub_epoch = 0;
  bool got_public_addr = false;

  const auto pub_req = BuildNatPmpPublicAddrRequest();
  ExchangeUdp(
      sock.get(), pub_req, timeout_ms_, cancelled_,
      [&](const uint8_t* data, size_t len) -> bool {
        uint16_t rc = 0xFFFF;
        if (ParseNatPmpPublicAddrResponse(data, len, external_ip, pub_epoch,
                                          &rc)) {
          got_public_addr = true;
          return true;
        }
        return rc != 0xFFFF && rc != kNatPmpResultSuccess;
      },
      extra_cancel);

  if (!got_public_addr || external_ip.empty() || is_stopped()) {
    return std::nullopt;
  }

  PortMappingLease natpmp_lease;
  bool mapped = false;
  const auto map_req =
      BuildNatPmpMapRequest(internal_port, internal_port, lifetime_sec);
  ExchangeUdp(
      sock.get(), map_req, timeout_ms_, cancelled_,
      [&](const uint8_t* data, size_t len) -> bool {
        uint16_t rc = 0xFFFF;
        if (ParseNatPmpMapResponse(data, len, natpmp_lease, &rc)) {
          natpmp_lease.gateway_ip = gw;
          natpmp_lease.external_ip = external_ip;
          mapped = true;
          return true;
        }
        return rc != 0xFFFF && rc != kNatPmpResultSuccess;
      },
      extra_cancel);

  if (!mapped) return std::nullopt;
  if (lifetime_sec > 0 && !natpmp_lease.valid()) return std::nullopt;
  return natpmp_lease;
}

std::optional<PortMappingLease> PortMappingClient::RenewMappingOnce(
    const std::string& local_ip, uint16_t internal_port,
    const PortMappingLease& current_lease, uint32_t lifetime_sec,
    const std::atomic<bool>* extra_cancel) {
  auto is_stopped = [&]() -> bool {
    return cancelled_.load(std::memory_order_acquire) ||
           (extra_cancel != nullptr &&
            extra_cancel->load(std::memory_order_acquire));
  };

  if (internal_port == 0 || is_stopped()) return std::nullopt;

  const std::string gw =
      !current_lease.gateway_ip.empty()
          ? current_lease.gateway_ip
          : (!gateway_ip_.empty() ? gateway_ip_ : DiscoverDefaultGatewayIpv4());
  if (!gw.empty()) {
    ScopedWsa wsa;
    sockaddr_storage gw_addr{};
    socklen_t gw_len = 0;
    bool gw_is_ipv4 = true;

    if (wsa.ok() &&
        ParseGatewayAddress(gw, gateway_port_, gw_addr, gw_len, gw_is_ipv4)) {
      ScopedSocket sock(socket(gw_addr.ss_family, SOCK_DGRAM, IPPROTO_UDP));
      if (sock.valid() && SetNonBlocking(sock.get()) &&
          connect(sock.get(), reinterpret_cast<const sockaddr*>(&gw_addr),
                  gw_len) == 0) {
        if (current_lease.protocol == PortMappingProtocol::Pcp) {
          std::string effective_local_ip = local_ip;
          if (effective_local_ip.empty()) {
            effective_local_ip =
                QuerySocketLocalIp(sock.get(), gw_addr.ss_family);
          }
          const auto pcp_req = BuildPcpMapRequest(
              effective_local_ip, internal_port, current_lease.external_port,
              lifetime_sec, current_lease.pcp_nonce);
          if (!pcp_req.empty()) {
            PortMappingLease renewed;
            bool ok = false;
            ExchangeUdp(
                sock.get(), pcp_req, timeout_ms_, cancelled_,
                [&](const uint8_t* data, size_t len) -> bool {
                  uint8_t rc = 0xFF;
                  if (ParsePcpMapResponse(data, len, current_lease.pcp_nonce,
                                          renewed, &rc)) {
                    renewed.gateway_ip = gw;
                    ok = true;
                    return true;
                  }
                  return rc != 0xFF && rc != kPcpResultSuccess;
                },
                extra_cancel);
            if (ok && renewed.valid() &&
                renewed.gateway_epoch >= current_lease.gateway_epoch) {
              return renewed;
            }
          }
        } else if (current_lease.protocol == PortMappingProtocol::NatPmp &&
                   gw_is_ipv4) {
          const auto map_req = BuildNatPmpMapRequest(
              internal_port, current_lease.external_port, lifetime_sec);
          PortMappingLease renewed;
          bool ok = false;
          ExchangeUdp(
              sock.get(), map_req, timeout_ms_, cancelled_,
              [&](const uint8_t* data, size_t len) -> bool {
                uint16_t rc = 0xFFFF;
                if (ParseNatPmpMapResponse(data, len, renewed, &rc)) {
                  renewed.gateway_ip = gw;
                  renewed.external_ip = current_lease.external_ip;
                  ok = true;
                  return true;
                }
                return rc != 0xFFFF && rc != kNatPmpResultSuccess;
              },
              extra_cancel);
          if (ok && renewed.valid() &&
              renewed.gateway_epoch >= current_lease.gateway_epoch) {
            return renewed;
          }
        }
      }
    }
  }

  if (is_stopped()) return std::nullopt;
  return MapUdpPortInternal(local_ip, internal_port, lifetime_sec,
                            extra_cancel);
}

void PortMappingClient::MapUdpPortAsync(
    const std::string& local_ip, uint16_t internal_port, uint32_t lifetime_sec,
    std::function<void(std::optional<PortMappingLease>)> callback) {
  if (cancelled_.load(std::memory_order_acquire)) return;

  std::lock_guard<std::mutex> lock(threads_mutex_);
  if (cancelled_.load(std::memory_order_acquire)) return;

  workers_.emplace_back([this, local_ip, internal_port, lifetime_sec,
                         cb = std::move(callback)]() mutable {
    auto res = MapUdpPort(local_ip, internal_port, lifetime_sec);
    if (!cancelled_.load(std::memory_order_acquire) && cb) {
      cb(std::move(res));
    }
  });
}

bool PortMappingClient::ReleaseMapping(const PortMappingLease& lease,
                                       const std::string& local_ip) {
  if (lease.protocol == PortMappingProtocol::None || lease.internal_port == 0) {
    return false;
  }

  const std::string gw =
      !lease.gateway_ip.empty()
          ? lease.gateway_ip
          : (!gateway_ip_.empty() ? gateway_ip_ : DiscoverDefaultGatewayIpv4());
  if (gw.empty()) return false;

  ScopedWsa wsa;
  if (!wsa.ok()) return false;

  sockaddr_storage gw_addr{};
  socklen_t gw_len = 0;
  bool gw_is_ipv4 = true;
  if (!ParseGatewayAddress(gw, gateway_port_, gw_addr, gw_len, gw_is_ipv4)) {
    return false;
  }

  ScopedSocket sock(socket(gw_addr.ss_family, SOCK_DGRAM, IPPROTO_UDP));
  if (!sock.valid() || !SetNonBlocking(sock.get())) {
    return false;
  }

  if (connect(sock.get(), reinterpret_cast<const sockaddr*>(&gw_addr),
              gw_len) != 0) {
    return false;
  }

  if (lease.protocol == PortMappingProtocol::Pcp) {
    std::string effective_local_ip = local_ip;
    if (effective_local_ip.empty()) {
      effective_local_ip = QuerySocketLocalIp(sock.get(), gw_addr.ss_family);
    }
    const auto req = BuildPcpMapRequest(effective_local_ip, lease.internal_port,
                                        0, 0, lease.pcp_nonce);
    if (req.empty()) return false;

    bool released = false;
    ExchangeUdp(
        sock.get(), req, timeout_ms_, cancelled_,
        [&](const uint8_t* data, size_t len) -> bool {
          PortMappingLease resp;
          uint8_t rc = 0xFF;
          if (ParsePcpMapResponse(data, len, lease.pcp_nonce, resp, &rc)) {
            released = (resp.lifetime_sec == 0);
            return true;
          }
          return rc != 0xFF && rc != kPcpResultSuccess;
        });
    return released;
  }

  if (lease.protocol == PortMappingProtocol::NatPmp) {
    if (!gw_is_ipv4) return false;
    const auto req = BuildNatPmpMapRequest(lease.internal_port, 0, 0);
    bool released = false;
    ExchangeUdp(
        sock.get(), req, timeout_ms_, cancelled_,
        [&](const uint8_t* data, size_t len) -> bool {
          PortMappingLease resp;
          uint16_t rc = 0xFFFF;
          if (ParseNatPmpMapResponse(data, len, resp, &rc)) {
            released = (resp.lifetime_sec == 0);
            return true;
          }
          return rc != 0xFFFF && rc != kNatPmpResultSuccess;
        });
    return released;
  }

  return false;
}

void PortMappingClient::StartAutoRenew(
    const std::string& local_ip, uint16_t internal_port,
    const PortMappingLease& initial_lease, uint32_t renew_interval_ms,
    std::function<void(const PortMappingLease&, uint32_t renew_count)>
        on_renewed) {
  if (internal_port == 0 || !initial_lease.valid() ||
      cancelled_.load(std::memory_order_acquire)) {
    return;
  }

  const uint32_t interval_ms =
      renew_interval_ms > 0
          ? renew_interval_ms
          : static_cast<uint32_t>(std::min<uint64_t>(
                240000ULL,
                std::max<uint64_t>(
                    30000ULL,
                    static_cast<uint64_t>(initial_lease.lifetime_sec) *
                        800ULL)));

  std::unique_lock<std::mutex> lifecycle_lock(renew_lifecycle_mutex_);
  while (renew_thread_.joinable()) {
    if (renew_thread_.get_id() == std::this_thread::get_id()) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(renew_mutex_);
      renew_stop_.store(true, std::memory_order_release);
    }
    renew_cv_.notify_all();
    std::thread prev = std::move(renew_thread_);
    lifecycle_lock.unlock();
    prev.join();
    lifecycle_lock.lock();
  }

  if (cancelled_.load(std::memory_order_acquire)) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(renew_mutex_);
    renew_stop_.store(false, std::memory_order_release);
  }
  renew_count_.store(0, std::memory_order_release);

  renew_thread_ = std::thread([this, local_ip, internal_port, initial_lease,
                               interval_ms,
                               cb = std::move(on_renewed)]() mutable {
    PortMappingLease current_lease = initial_lease;
    const uint32_t target_lifetime =
        initial_lease.lifetime_sec > 0 ? initial_lease.lifetime_sec : 300u;

    while (true) {
      {
        std::unique_lock<std::mutex> lock(renew_mutex_);
        renew_cv_.wait_for(
            lock, std::chrono::milliseconds(interval_ms), [this]() {
              return renew_stop_.load(std::memory_order_acquire) ||
                     cancelled_.load(std::memory_order_acquire);
            });
        if (renew_stop_.load(std::memory_order_acquire) ||
            cancelled_.load(std::memory_order_acquire)) {
          break;
        }
      }

      auto renewed = RenewMappingOnce(local_ip, internal_port, current_lease,
                                      target_lifetime, &renew_stop_);
      if (renew_stop_.load(std::memory_order_acquire) ||
          cancelled_.load(std::memory_order_acquire)) {
        break;
      }

      if (renewed.has_value() && renewed->valid()) {
        current_lease = std::move(*renewed);
        const uint32_t count =
            renew_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (cb) {
          cb(current_lease, count);
        }
      }
    }
  });
}

void PortMappingClient::StopAutoRenew() {
  {
    std::lock_guard<std::mutex> lock(renew_mutex_);
    renew_stop_.store(true, std::memory_order_release);
  }
  renew_cv_.notify_all();

  std::thread to_join;
  {
    std::lock_guard<std::mutex> lifecycle_lock(renew_lifecycle_mutex_);
    if (renew_thread_.joinable() &&
        renew_thread_.get_id() != std::this_thread::get_id()) {
      to_join = std::move(renew_thread_);
    }
  }
  if (to_join.joinable()) {
    to_join.join();
  }
}

void PortMappingClient::Cancel() {
  {
    std::lock_guard<std::mutex> lock(renew_mutex_);
    cancelled_.store(true, std::memory_order_release);
    renew_stop_.store(true, std::memory_order_release);
  }
  renew_cv_.notify_all();

  StopAutoRenew();

  std::vector<std::thread> to_join;
  const auto self = std::this_thread::get_id();
  {
    std::lock_guard<std::mutex> lock(threads_mutex_);
    std::vector<std::thread> keep;
    for (auto& t : workers_) {
      if (!t.joinable()) continue;
      if (t.get_id() == self) {
        keep.push_back(std::move(t));
      } else {
        to_join.push_back(std::move(t));
      }
    }
    workers_ = std::move(keep);
  }

  for (auto& t : to_join) {
    if (t.joinable()) t.join();
  }
}

}  // namespace minirtc
