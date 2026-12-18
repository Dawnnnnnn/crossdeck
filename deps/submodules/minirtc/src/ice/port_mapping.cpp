/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "port_mapping.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <type_traits>
#include <utility>

#include "nat_traversal.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <iphlpapi.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#endif
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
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
constexpr uint8_t kPcpOpcodeAnnounce = 0;
constexpr uint8_t kPcpOpcodeMap = 1;
constexpr uint8_t kPcpResponseFlag = 0x80;
constexpr uint8_t kPcpResultSuccess = 0;
constexpr uint8_t kPcpResultUnsuppVersion = 1;
constexpr uint8_t kPcpResultNotAuthorized = 2;
constexpr uint8_t kPcpResultAddressMismatch = 12;
constexpr uint8_t kPcpProtocolUdp = 17;
constexpr size_t kPcpAnnouncePacketSize = 24;
constexpr size_t kPcpMapPacketSize = 60;

constexpr uint8_t kNatPmpVersion = 0;
constexpr uint8_t kNatPmpOpcodePublicAddr = 0;
constexpr uint8_t kNatPmpOpcodeMapUdp = 1;
constexpr uint8_t kNatPmpResponseFlag = 0x80;
constexpr uint16_t kNatPmpResultSuccess = 0;
constexpr uint16_t kNatPmpResultUnsuppVersion = 1;

constexpr uint16_t kUpnpDefaultSsdpPort = 1900;
constexpr const char* kUpnpMulticastIp = "239.255.255.250";
constexpr const char* kUpnpProtocolUdp = "UDP";
constexpr const char* kUpnpPortMapDescription = "crossdesk-portmap";
constexpr const char* kUpnpServiceWanIpV2 =
    "urn:schemas-upnp-org:service:WANIPConnection:2";
constexpr const char* kUpnpServiceWanIpV1 =
    "urn:schemas-upnp-org:service:WANIPConnection:1";
constexpr const char* kUpnpServiceWanPppV1 =
    "urn:schemas-upnp-org:service:WANPPPConnection:1";

constexpr int64_t kTrustServiceMs = 600000;
constexpr int64_t kNegativeProbeSkipMs = 5000;
constexpr int64_t kMultiRouterAggWindowMs = 50;
constexpr size_t kMaxUpnpDiscoveredDevices = 10;
constexpr uint32_t kMaxHttpTimeoutMs = 3000;
constexpr size_t kMaxHttpResponseBytes = 512 * 1024;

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

bool IsConnectInProgress(int err) {
  return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}

bool IsFatalRecvError(int err) {
  return err == WSAEBADF || err == WSAENOTSOCK || err == WSAEINVAL;
}

int PollReadable(SocketHandle s, int timeout_ms) {
  WSAPOLLFD pfd{};
  pfd.fd = s;
  pfd.events = POLLIN;
  return WSAPoll(&pfd, 1, timeout_ms);
}

int PollWritable(SocketHandle s, int timeout_ms) {
  WSAPOLLFD pfd{};
  pfd.fd = s;
  pfd.events = POLLOUT;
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

bool IsConnectInProgress(int err) { return err == EINPROGRESS; }

bool IsFatalRecvError(int err) {
  return err == EBADF || err == ENOTSOCK || err == EINVAL;
}

int PollReadable(SocketHandle s, int timeout_ms) {
  struct pollfd pfd {};
  pfd.fd = s;
  pfd.events = POLLIN;
  return poll(&pfd, 1, timeout_ms);
}

int PollWritable(SocketHandle s, int timeout_ms) {
  struct pollfd pfd {};
  pfd.fd = s;
  pfd.events = POLLOUT;
  return poll(&pfd, 1, timeout_ms);
}
#endif

SocketHandle CreateUdpSocket(int family) {
  SocketHandle s = socket(family, SOCK_DGRAM, IPPROTO_UDP);
  if (s == kInvalidSocket) return kInvalidSocket;
  DisableUdpConnReset(static_cast<intptr_t>(s));
  if (!SetNonBlocking(s)) {
    CloseSocket(s);
    return kInvalidSocket;
  }
  return s;
}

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
  if (sent !=
      static_cast<std::remove_const_t<decltype(sent)>>(request.size())) {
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

std::string TrimAscii(const std::string& s) {
  size_t start = 0;
  while (start < s.size() &&
         std::isspace(static_cast<unsigned char>(s[start]))) {
    ++start;
  }
  size_t end = s.size();
  while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
    --end;
  }
  return s.substr(start, end - start);
}

std::string ToLowerAscii(const std::string& s) {
  std::string out = s;
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

bool HasControlChar(const std::string& s) {
  for (unsigned char ch : s) {
    if (ch < 0x20u || ch == 0x7fu) return true;
  }
  return false;
}

bool HasControlOrWhitespace(const std::string& s) {
  for (unsigned char ch : s) {
    if (ch <= 0x20u || ch == 0x7fu) return true;
  }
  return false;
}

bool IsValidUpnpServiceType(const std::string& service_type) {
  if (service_type.empty() || service_type.size() > 256 ||
      HasControlOrWhitespace(service_type)) {
    return false;
  }
  for (char ch : service_type) {
    if (ch == '"' || ch == '\'' || ch == '<' || ch == '>' || ch == '\\') {
      return false;
    }
  }
  return true;
}

bool ContainsCaseInsensitive(const std::string& haystack,
                             const std::string& needle) {
  if (needle.empty()) return true;
  if (haystack.size() < needle.size()) return false;
  const std::string h = ToLowerAscii(haystack);
  const std::string n = ToLowerAscii(needle);
  return h.find(n) != std::string::npos;
}

bool IsLoopbackIpv4(const std::string& ip) {
  const std::string clean = StripBrackets(TrimAscii(ip));
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) != 1) return false;
  return (ntohl(v4.s_addr) >> 24) == 127u;
}

bool IsLoopbackIp(const std::string& ip) {
  const std::string clean = StripBrackets(TrimAscii(ip));
  if (IsLoopbackIpv4(clean)) return true;
  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) != 1) return false;
  static constexpr uint8_t kLoopback6[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                             0, 0, 0, 0, 0, 0, 0, 1};
  return std::memcmp(&v6, kLoopback6, 16) == 0;
}

bool IsIpLiteral(const std::string& host) {
  const std::string clean = StripBrackets(TrimAscii(host));
  if (clean.empty()) return false;
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) return true;
  in6_addr v6{};
  return inet_pton(AF_INET6, clean.c_str(), &v6) == 1;
}

// Allows public, RFC1918, and CGNAT (100.64.0.0/10) external IPs while
// rejecting invalid, unspecified (0.0.0.0 / ::), and loopback
// (127.x.x.x / ::1) addresses.
bool IsUsableExternalIp(const std::string& ip) {
  const std::string clean = StripBrackets(TrimAscii(ip));
  if (clean.empty()) return false;
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) {
    const uint32_t host_order = ntohl(v4.s_addr);
    if (host_order == 0u) return false;
    if ((host_order >> 24) == 127u) return false;
    return true;
  }
  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) {
    bool all_zero = true;
    for (uint8_t b : v6.s6_addr) {
      if (b != 0) {
        all_zero = false;
        break;
      }
    }
    if (all_zero) return false;
    static constexpr uint8_t kLoopback6[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                               0, 0, 0, 0, 0, 0, 0, 1};
    if (std::memcmp(&v6, kLoopback6, 16) == 0) return false;
    return true;
  }
  return false;
}

std::string ResolveLocalIpForGateway(const std::string& gw,
                                     uint16_t gateway_port) {
  sockaddr_storage gw_addr{};
  socklen_t gw_len = 0;
  bool gw_is_ipv4 = true;
  if (!ParseGatewayAddress(gw, gateway_port > 0 ? gateway_port : 5351, gw_addr,
                           gw_len, gw_is_ipv4)) {
    return {};
  }
  ScopedSocket sock(CreateUdpSocket(gw_addr.ss_family));
  if (!sock.valid()) return {};
  if (connect(sock.get(), reinterpret_cast<const sockaddr*>(&gw_addr),
              gw_len) != 0) {
    return {};
  }
  return QuerySocketLocalIp(sock.get(), gw_addr.ss_family);
}

struct ParsedUrl {
  std::string scheme;
  std::string userinfo;
  std::string host;
  bool host_is_ipv6 = false;
  std::string port_str;
  uint16_t port = 80;
  std::string rest;  // Starts with '/', '?', '#', or empty.
};

bool ParseUrlComponents(const std::string& url, ParsedUrl& out) {
  if (url.empty() || url.size() > 2048 || HasControlOrWhitespace(url)) {
    return false;
  }
  const size_t scheme_pos = url.find("://");
  if (scheme_pos == std::string::npos || scheme_pos == 0) return false;

  out = ParsedUrl{};
  out.scheme = url.substr(0, scheme_pos);
  const size_t auth_start = scheme_pos + 3;
  size_t auth_end = url.find_first_of("/?#", auth_start);
  if (auth_end == std::string::npos) {
    auth_end = url.size();
  } else {
    out.rest = url.substr(auth_end);
  }

  std::string authority = url.substr(auth_start, auth_end - auth_start);
  if (authority.empty()) return false;

  const size_t at_pos = authority.rfind('@');
  if (at_pos != std::string::npos) {
    // Reject embedded userinfo in UPnP URLs to avoid authority confusion.
    return false;
  }
  if (authority.empty()) return false;

  if (authority.front() == '[') {
    const size_t close_br = authority.find(']');
    if (close_br == std::string::npos || close_br <= 1) return false;
    out.host = authority.substr(1, close_br - 1);
    out.host_is_ipv6 = true;
    if (close_br + 1 < authority.size()) {
      if (authority[close_br + 1] != ':') return false;
      out.port_str = authority.substr(close_br + 2);
    }
  } else {
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
      out.host = authority.substr(0, colon);
      out.port_str = authority.substr(colon + 1);
    } else {
      out.host = authority;
    }
  }
  if (out.host.empty()) return false;

  if (!out.port_str.empty()) {
    uint32_t port_val = 0;
    for (char ch : out.port_str) {
      if (ch < '0' || ch > '9') return false;
      port_val = port_val * 10u + static_cast<uint32_t>(ch - '0');
      if (port_val > 65535u) return false;
    }
    if (port_val == 0u) return false;
    out.port = static_cast<uint16_t>(port_val);
  } else {
    out.port = (ToLowerAscii(out.scheme) == "https") ? 443u : 80u;
  }
  return true;
}

std::string ResolveRelativeUrl(const std::string& base_url,
                               const std::string& ref) {
  if (HasControlChar(base_url) || HasControlChar(ref)) return {};
  const std::string trimmed = TrimAscii(ref);
  if (trimmed.empty() || HasControlOrWhitespace(trimmed)) return {};

  const std::string lower = ToLowerAscii(trimmed);
  if (lower.rfind("http://", 0) == 0) {
    return trimmed;
  }
  if (trimmed.find("://") != std::string::npos) {
    return {};
  }
  const size_t first_colon = trimmed.find(':');
  const size_t first_slash = trimmed.find('/');
  if (first_colon != std::string::npos &&
      (first_slash == std::string::npos || first_colon < first_slash)) {
    return {};
  }

  ParsedUrl base;
  if (!ParseUrlComponents(base_url, base) ||
      ToLowerAscii(base.scheme) != "http") {
    return {};
  }

  if (trimmed.size() >= 2 && trimmed[0] == '/' && trimmed[1] == '/') {
    return "http:" + trimmed;
  }

  std::string origin = "http://";
  if (base.host_is_ipv6) {
    origin += "[" + base.host + "]";
  } else {
    origin += base.host;
  }
  if (!base.port_str.empty()) {
    origin += ":" + base.port_str;
  }

  if (trimmed.front() == '/') {
    return origin + trimmed;
  }

  // Relative path without leading '/': resolve against base directory.
  std::string base_path = base.rest;
  const size_t q_or_f = base_path.find_first_of("?#");
  if (q_or_f != std::string::npos) {
    base_path.resize(q_or_f);
  }
  const size_t last_slash = base_path.rfind('/');
  const std::string dir = (last_slash == std::string::npos)
                              ? std::string("/")
                              : base_path.substr(0, last_slash + 1);
  return origin + dir + trimmed;
}

std::string UnescapeXmlBasic(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '&') {
      if (s.compare(i, 5, "&amp;") == 0) {
        out.push_back('&');
        i += 5;
        continue;
      }
      if (s.compare(i, 4, "&lt;") == 0) {
        out.push_back('<');
        i += 4;
        continue;
      }
      if (s.compare(i, 4, "&gt;") == 0) {
        out.push_back('>');
        i += 4;
        continue;
      }
      if (s.compare(i, 6, "&quot;") == 0) {
        out.push_back('"');
        i += 6;
        continue;
      }
      if (s.compare(i, 6, "&apos;") == 0) {
        out.push_back('\'');
        i += 6;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

std::string XmlLocalTagName(const std::string& raw_name) {
  const size_t colon = raw_name.rfind(':');
  return (colon == std::string::npos) ? raw_name : raw_name.substr(colon + 1);
}

size_t FindXmlTagEnd(const std::string& xml, size_t from) {
  char quote = 0;
  for (size_t i = from; i < xml.size(); ++i) {
    const char ch = xml[i];
    if (quote != 0) {
      if (ch == quote) quote = 0;
    } else if (ch == '"' || ch == '\'') {
      quote = ch;
    } else if (ch == '>') {
      return i;
    }
  }
  return std::string::npos;
}

std::vector<std::string> ExtractXmlTagBlocks(const std::string& xml,
                                             const std::string& tag) {
  std::vector<std::string> blocks;
  const std::string target_lower = ToLowerAscii(TrimAscii(tag));
  if (target_lower.empty()) return blocks;

  size_t pos = 0;
  while (pos < xml.size()) {
    const size_t lt = xml.find('<', pos);
    if (lt == std::string::npos) break;
    if (xml.compare(lt, 4, "<!--") == 0) {
      const size_t cend = xml.find("-->", lt + 4);
      if (cend == std::string::npos) break;
      pos = cend + 3;
      continue;
    }
    if (lt + 1 >= xml.size()) break;
    const char next = xml[lt + 1];
    if (next == '/' || next == '?' || next == '!') {
      const size_t gt = FindXmlTagEnd(xml, lt + 2);
      if (gt == std::string::npos) break;
      pos = gt + 1;
      continue;
    }

    size_t name_end = lt + 1;
    while (name_end < xml.size() &&
           !std::isspace(static_cast<unsigned char>(xml[name_end])) &&
           xml[name_end] != '>' && xml[name_end] != '/') {
      ++name_end;
    }
    const std::string open_local =
        ToLowerAscii(XmlLocalTagName(xml.substr(lt + 1, name_end - (lt + 1))));

    const size_t open_gt = FindXmlTagEnd(xml, name_end);
    if (open_gt == std::string::npos) break;

    bool self_closing = false;
    size_t back = open_gt;
    while (back > name_end &&
           std::isspace(static_cast<unsigned char>(xml[back - 1]))) {
      --back;
    }
    if (back > lt && xml[back - 1] == '/') {
      self_closing = true;
    }

    if (self_closing || open_local != target_lower) {
      pos = open_gt + 1;
      continue;
    }

    const size_t body_start = open_gt + 1;
    int depth = 1;
    size_t scan = body_start;
    size_t body_end = std::string::npos;
    size_t after_close = open_gt + 1;

    while (scan < xml.size() && depth > 0) {
      const size_t clt = xml.find('<', scan);
      if (clt == std::string::npos) break;
      if (xml.compare(clt, 4, "<!--") == 0) {
        const size_t cend = xml.find("-->", clt + 4);
        if (cend == std::string::npos) break;
        scan = cend + 3;
        continue;
      }
      if (clt + 1 >= xml.size()) break;
      if (xml[clt + 1] == '/') {
        size_t cname_start = clt + 2;
        while (cname_start < xml.size() &&
               std::isspace(static_cast<unsigned char>(xml[cname_start]))) {
          ++cname_start;
        }
        size_t cname_end = cname_start;
        while (cname_end < xml.size() &&
               !std::isspace(static_cast<unsigned char>(xml[cname_end])) &&
               xml[cname_end] != '>') {
          ++cname_end;
        }
        const size_t close_gt = xml.find('>', cname_end);
        if (close_gt == std::string::npos) break;
        const std::string close_local = ToLowerAscii(
            XmlLocalTagName(xml.substr(cname_start, cname_end - cname_start)));
        if (close_local == target_lower) {
          --depth;
          if (depth == 0) {
            body_end = clt;
            after_close = close_gt + 1;
            break;
          }
        }
        scan = close_gt + 1;
      } else if (xml[clt + 1] == '?' || xml[clt + 1] == '!') {
        const size_t cgt = FindXmlTagEnd(xml, clt + 2);
        if (cgt == std::string::npos) break;
        scan = cgt + 1;
      } else {
        size_t nend = clt + 1;
        while (nend < xml.size() &&
               !std::isspace(static_cast<unsigned char>(xml[nend])) &&
               xml[nend] != '>' && xml[nend] != '/') {
          ++nend;
        }
        const size_t ngt = FindXmlTagEnd(xml, nend);
        if (ngt == std::string::npos) break;
        bool nested_self = false;
        size_t nback = ngt;
        while (nback > nend &&
               std::isspace(static_cast<unsigned char>(xml[nback - 1]))) {
          --nback;
        }
        if (nback > clt && xml[nback - 1] == '/') nested_self = true;
        const std::string nested_local =
            ToLowerAscii(XmlLocalTagName(xml.substr(clt + 1, nend - (clt + 1))));
        if (!nested_self && nested_local == target_lower) {
          ++depth;
        }
        scan = ngt + 1;
      }
    }

    if (body_end != std::string::npos) {
      blocks.push_back(xml.substr(body_start, body_end - body_start));
      pos = after_close;
    } else {
      pos = open_gt + 1;
    }
  }
  return blocks;
}

int ClassifyUpnpServiceRank(const std::string& service_type) {
  const std::string trimmed = TrimAscii(service_type);
  if (trimmed == kUpnpServiceWanIpV2) return 0;
  if (trimmed == kUpnpServiceWanIpV1) return 1;
  if (trimmed == kUpnpServiceWanPppV1) return 2;

  const std::string lower = ToLowerAscii(trimmed);
  if (lower == "urn:schemas-upnp-org:service:wanipconnection:2") return 0;
  if (lower == "urn:schemas-upnp-org:service:wanipconnection:1") return 1;
  if (lower == "urn:schemas-upnp-org:service:wanpppconnection:1") return 3;
  if (lower.find("wanpppconnection") != std::string::npos) return 3;
  if (lower.find("wanipconnection") != std::string::npos ||
      lower.find("wanconnectiondevice") != std::string::npos) {
    return 4;
  }
  return -1;
}

bool ParseUpnpSsdpResponse(const uint8_t* data, size_t len,
                           const std::string& src_ip,
                           UpnpDiscoveredDevice& out) {
  if (!data || len < 16) return false;
  std::string text(reinterpret_cast<const char*>(data), len);
  if (!ContainsCaseInsensitive(text, ":InternetGatewayDevice:")) {
    return false;
  }

  // Verify HTTP response status line.
  const size_t first_nl = text.find('\n');
  const std::string status_line =
      (first_nl == std::string::npos) ? text : text.substr(0, first_nl);
  if (ToLowerAscii(TrimAscii(status_line)).rfind("http/", 0) != 0) {
    return false;
  }

  out = UpnpDiscoveredDevice{};
  out.source_ip = src_ip;

  size_t pos = (first_nl == std::string::npos) ? text.size() : first_nl + 1;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    std::string line = (nl == std::string::npos)
                           ? text.substr(pos)
                           : text.substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? text.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) break;

    const size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    const std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
    const std::string val = TrimAscii(line.substr(colon + 1));
    if (key == "location") {
      out.location = val;
    } else if (key == "server") {
      out.server = val;
    } else if (key == "usn") {
      out.usn = val;
    }
  }

  if (out.location.empty() || HasControlOrWhitespace(out.location)) {
    return false;
  }
  ParsedUrl loc_parsed;
  if (!ParseUrlComponents(out.location, loc_parsed) ||
      ToLowerAscii(loc_parsed.scheme) != "http" ||
      !IsIpLiteral(loc_parsed.host)) {
    return false;
  }
  return true;
}

void SortAndDeduplicateUpnpDevices(std::vector<UpnpDiscoveredDevice>& devices) {
  std::sort(devices.begin(), devices.end(),
            [](const UpnpDiscoveredDevice& a, const UpnpDiscoveredDevice& b) {
              // Sort USN descending so InternetGatewayDevice:2 comes before :1.
              if (a.usn != b.usn) return a.usn > b.usn;
              if (a.location != b.location) return a.location < b.location;
              return a.server < b.server;
            });

  std::set<std::pair<std::string, std::string>> seen;
  std::vector<UpnpDiscoveredDevice> deduped;
  deduped.reserve(devices.size());
  for (auto& d : devices) {
    auto key = std::make_pair(d.location, d.server);
    if (seen.insert(std::move(key)).second) {
      deduped.push_back(std::move(d));
    }
  }
  devices = std::move(deduped);
}

bool TryDecodeChunkedBody(const std::string& input, std::string& out) {
  out.clear();
  size_t pos = 0;
  while (pos < input.size()) {
    size_t line_end = input.find("\r\n", pos);
    size_t sep_len = 2;
    if (line_end == std::string::npos) {
      line_end = input.find('\n', pos);
      sep_len = 1;
      if (line_end == std::string::npos) return false;
    }
    std::string size_str = input.substr(pos, line_end - pos);
    const size_t semi = size_str.find(';');
    if (semi != std::string::npos) size_str.resize(semi);
    size_str = TrimAscii(size_str);
    if (size_str.empty()) return false;

    size_t chunk_size = 0;
    for (char ch : size_str) {
      const unsigned char c = static_cast<unsigned char>(ch);
      size_t digit = 0;
      if (c >= '0' && c <= '9') {
        digit = static_cast<size_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        digit = static_cast<size_t>(10 + (c - 'a'));
      } else if (c >= 'A' && c <= 'F') {
        digit = static_cast<size_t>(10 + (c - 'A'));
      } else {
        return false;
      }
      if (chunk_size > (kMaxHttpResponseBytes >> 4)) return false;
      chunk_size = (chunk_size << 4) | digit;
    }

    pos = line_end + sep_len;
    if (chunk_size == 0) {
      if (pos >= input.size()) return false;
      if (input.compare(pos, 2, "\r\n") == 0 || input[pos] == '\n') {
        return true;
      }
      if (input.find("\r\n\r\n", pos) != std::string::npos ||
          input.find("\n\n", pos) != std::string::npos) {
        return true;
      }
      return false;
    }

    if (chunk_size > kMaxHttpResponseBytes ||
        out.size() + chunk_size > kMaxHttpResponseBytes) {
      return false;
    }
    if (pos + chunk_size + 1 > input.size()) return false;
    out.append(input, pos, chunk_size);
    pos += chunk_size;
    if (pos + 2 <= input.size() && input[pos] == '\r' &&
        input[pos + 1] == '\n') {
      pos += 2;
    } else if (pos < input.size() && input[pos] == '\n') {
      pos += 1;
    } else {
      return false;
    }
  }
  return false;
}

struct HttpResponse {
  bool ok = false;
  int status_code = 0;
  std::string body;
};

HttpResponse HttpRequestTcp(const std::string& method, const std::string& url,
                            const std::string& soap_action,
                            const std::string& req_body, uint32_t timeout_ms,
                            const std::atomic<bool>& cancelled,
                            const std::atomic<bool>* extra_cancel,
                            const std::string& expected_gateway_ip) {
  HttpResponse resp;
  auto is_stopped = [&]() -> bool {
    return cancelled.load(std::memory_order_acquire) ||
           (extra_cancel != nullptr &&
            extra_cancel->load(std::memory_order_acquire));
  };
  if (is_stopped()) return resp;

  if (method.empty() || HasControlOrWhitespace(method) ||
      HasControlOrWhitespace(url) || HasControlChar(soap_action) ||
      soap_action.find('"') != std::string::npos) {
    return resp;
  }

  const std::string clean_gw = StripBrackets(TrimAscii(expected_gateway_ip));
  if (clean_gw.empty() || HasControlOrWhitespace(clean_gw) ||
      !IsIpLiteral(clean_gw)) {
    return resp;
  }

  ParsedUrl parsed;
  if (!ParseUrlComponents(url, parsed)) return resp;
  if (ToLowerAscii(parsed.scheme) != "http") return resp;
  if (!parsed.userinfo.empty() || !IsIpLiteral(parsed.host)) return resp;
  if (StripBrackets(parsed.host) != clean_gw) return resp;

  const uint32_t clamped_timeout =
      (timeout_ms == 0 || timeout_ms > kMaxHttpTimeoutMs) ? kMaxHttpTimeoutMs
                                                          : timeout_ms;
  using Clock = std::chrono::steady_clock;
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(clamped_timeout);

  sockaddr_storage remote_addr{};
  socklen_t remote_len = 0;
  bool dummy_v4 = true;
  if (!ParseGatewayAddress(parsed.host, parsed.port, remote_addr, remote_len,
                           dummy_v4) ||
      is_stopped()) {
    return resp;
  }

  ScopedSocket sock(socket(remote_addr.ss_family, SOCK_STREAM, IPPROTO_TCP));
  if (!sock.valid() || !SetNonBlocking(sock.get())) return resp;

#ifdef SO_NOSIGPIPE
  {
    int one = 1;
    (void)setsockopt(sock.get(), SOL_SOCKET, SO_NOSIGPIPE,
                     reinterpret_cast<const char*>(&one), sizeof(one));
  }
#endif

  int rc = connect(sock.get(), reinterpret_cast<const sockaddr*>(&remote_addr),
                   remote_len);
  if (rc != 0) {
    if (!IsConnectInProgress(LastSocketError())) {
      return resp;
    }
    bool connected = false;
    while (!is_stopped()) {
      const auto now = Clock::now();
      if (now >= deadline) return resp;
      const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                           deadline - now)
                           .count();
      const int slice =
          static_cast<int>(std::min<int64_t>(rem > 0 ? rem : 1, 50));
      const int ready = PollWritable(sock.get(), slice);
      if (ready < 0) {
#ifndef _WIN32
        if (LastSocketError() == EINTR) continue;
#endif
        return resp;
      }
      if (ready == 0) continue;
      int so_err = 0;
      socklen_t so_len = static_cast<socklen_t>(sizeof(so_err));
      if (getsockopt(sock.get(), SOL_SOCKET, SO_ERROR,
                     reinterpret_cast<char*>(&so_err), &so_len) != 0 ||
          so_err != 0) {
        return resp;
      }
      connected = true;
      break;
    }
    if (!connected) return resp;
  }

  std::string path = parsed.rest;
  if (path.empty() || path.front() != '/') {
    path = "/" + path;
  }
  std::string host_header =
      parsed.host_is_ipv6 ? ("[" + parsed.host + "]") : parsed.host;
  if (!parsed.port_str.empty() && parsed.port != 80) {
    host_header += ":" + parsed.port_str;
  }

  std::ostringstream req;
  req << method << " " << path << " HTTP/1.1\r\n";
  req << "Host: " << host_header << "\r\n";
  req << "User-Agent: crossdesk-portmap/1.0\r\n";
  if (method == "POST") {
    req << "Content-Type: text/xml; charset=\"utf-8\"\r\n";
    if (!soap_action.empty()) {
      req << "SOAPACTION: \"" << soap_action << "\"\r\n";
    }
    req << "Content-Length: " << req_body.size() << "\r\n";
  }
  req << "Connection: close\r\n\r\n";
  if (!req_body.empty()) {
    req << req_body;
  }
  const std::string wire = req.str();

  // Send request payload.
  size_t total_sent = 0;
  while (total_sent < wire.size() && !is_stopped()) {
    const auto now = Clock::now();
    if (now >= deadline) return resp;
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                         deadline - now)
                         .count();
    const int slice =
        static_cast<int>(std::min<int64_t>(rem > 0 ? rem : 1, 50));
    const int ready = PollWritable(sock.get(), slice);
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      return resp;
    }
    if (ready == 0) continue;

    int send_flags = 0;
#ifdef MSG_NOSIGNAL
    send_flags = MSG_NOSIGNAL;
#endif
    const auto n = send(sock.get(), wire.data() + total_sent,
#ifdef _WIN32
                        static_cast<int>(wire.size() - total_sent),
#else
                        wire.size() - total_sent,
#endif
                        send_flags);
    if (n < 0) {
      const int err = LastSocketError();
      if (IsWouldBlock(err)) continue;
      return resp;
    }
    if (n == 0) return resp;
    total_sent += static_cast<size_t>(n);
  }
  if (total_sent < wire.size() || is_stopped()) return resp;

  // Read HTTP response.
  std::string raw;
  raw.reserve(4096);
  bool headers_parsed = false;
  size_t body_offset = 0;
  bool has_content_length = false;
  size_t content_length = 0;
  bool is_chunked = false;
  std::array<char, 4096> buf{};

  while (!is_stopped()) {
    const auto now = Clock::now();
    if (now >= deadline) break;
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                         deadline - now)
                         .count();
    const int slice =
        static_cast<int>(std::min<int64_t>(rem > 0 ? rem : 1, 50));
    const int ready = PollReadable(sock.get(), slice);
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      return resp;
    }
    if (ready == 0) continue;

    bool peer_eof = false;
    while (!is_stopped()) {
      const auto n = recv(sock.get(), buf.data(),
#ifdef _WIN32
                          static_cast<int>(buf.size()),
#else
                          buf.size(),
#endif
                          0);
      if (n < 0) {
        const int err = LastSocketError();
        if (IsWouldBlock(err)) break;
        return resp;
      }
      if (n == 0) {
        peer_eof = true;
        break;
      }
      if (raw.size() + static_cast<size_t>(n) > kMaxHttpResponseBytes) {
        return resp;
      }
      raw.append(buf.data(), static_cast<size_t>(n));
    }

    if (!headers_parsed) {
      size_t hdr_end = raw.find("\r\n\r\n");
      size_t sep_len = 4;
      if (hdr_end == std::string::npos) {
        hdr_end = raw.find("\n\n");
        sep_len = 2;
      }
      if (hdr_end != std::string::npos) {
        headers_parsed = true;
        body_offset = hdr_end + sep_len;

        const std::string header_block = raw.substr(0, hdr_end);
        const size_t first_nl = header_block.find('\n');
        std::string status_line = (first_nl == std::string::npos)
                                      ? header_block
                                      : header_block.substr(0, first_nl);
        if (!status_line.empty() && status_line.back() == '\r') {
          status_line.pop_back();
        }
        std::istringstream status_ss(status_line);
        std::string http_ver;
        int code = 0;
        if (!(status_ss >> http_ver >> code) || code < 100 || code > 599) {
          return resp;
        }
        resp.status_code = code;

        size_t hpos = (first_nl == std::string::npos) ? header_block.size()
                                                      : first_nl + 1;
        while (hpos < header_block.size()) {
          size_t nl = header_block.find('\n', hpos);
          std::string line = (nl == std::string::npos)
                                 ? header_block.substr(hpos)
                                 : header_block.substr(hpos, nl - hpos);
          hpos = (nl == std::string::npos) ? header_block.size() : nl + 1;
          if (!line.empty() && line.back() == '\r') line.pop_back();
          const size_t colon = line.find(':');
          if (colon == std::string::npos) continue;
          const std::string key =
              ToLowerAscii(TrimAscii(line.substr(0, colon)));
          const std::string val = TrimAscii(line.substr(colon + 1));
          if (key == "content-length") {
            size_t cl = 0;
            bool valid_cl = !val.empty();
            for (char ch : val) {
              if (ch < '0' || ch > '9') {
                valid_cl = false;
                break;
              }
              if (cl > (kMaxHttpResponseBytes / 10)) {
                valid_cl = false;
                break;
              }
              cl = cl * 10 + static_cast<size_t>(ch - '0');
            }
            if (valid_cl) {
              has_content_length = true;
              content_length = cl;
            }
          } else if (key == "transfer-encoding") {
            if (ContainsCaseInsensitive(val, "chunked")) {
              is_chunked = true;
            }
          }
        }
      }
    }

    if (headers_parsed) {
      if (is_chunked) {
        std::string decoded;
        if (TryDecodeChunkedBody(raw.substr(body_offset), decoded)) {
          resp.body = std::move(decoded);
          resp.ok = true;
          return resp;
        }
      } else if (has_content_length) {
        if (raw.size() - body_offset >= content_length) {
          resp.body = raw.substr(body_offset, content_length);
          resp.ok = true;
          return resp;
        }
      }
    }

    if (peer_eof) {
      if (!headers_parsed) return resp;
      if (is_chunked) {
        std::string decoded;
        if (TryDecodeChunkedBody(raw.substr(body_offset), decoded)) {
          resp.body = std::move(decoded);
        } else {
          resp.body = raw.substr(body_offset);
        }
      } else {
        resp.body = raw.substr(body_offset);
        if (has_content_length && resp.body.size() > content_length) {
          resp.body.resize(content_length);
        }
      }
      resp.ok = true;
      return resp;
    }
  }

  return resp;
}

std::string BuildSoapEnvelope(const std::string& service_type,
                              const std::string& action,
                              const std::string& args_xml) {
  std::ostringstream ss;
  ss << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
     << "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
     << "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\r\n"
     << "<s:Body>\r\n"
     << "<u:" << action << " xmlns:u=\"" << service_type << "\">\r\n"
     << args_xml
     << "</u:" << action << ">\r\n"
     << "</s:Body>\r\n"
     << "</s:Envelope>\r\n";
  return ss.str();
}

HttpResponse SendUpnpSoapAction(const std::string& control_url,
                                const std::string& service_type,
                                const std::string& action,
                                const std::string& args_xml,
                                uint32_t timeout_ms,
                                const std::atomic<bool>& cancelled,
                                const std::atomic<bool>* extra_cancel,
                                const std::string& expected_gateway_ip) {
  if (!IsValidUpnpServiceType(service_type) || action.empty() ||
      HasControlOrWhitespace(action)) {
    return {};
  }
  const std::string envelope = BuildSoapEnvelope(service_type, action, args_xml);
  const std::string soap_action = service_type + "#" + action;
  return HttpRequestTcp("POST", control_url, soap_action, envelope, timeout_ms,
                        cancelled, extra_cancel, expected_gateway_ip);
}

int ParseUpnpSoapErrorCode(const std::string& body) {
  const std::string val = ExtractXmlTagValue(body, "errorCode");
  if (val.empty()) return 0;
  int code = 0;
  for (char ch : val) {
    if (ch < '0' || ch > '9') return 0;
    if (code > 100000) return 0;
    code = code * 10 + (ch - '0');
  }
  return code;
}

bool ParseUint16Strict(const std::string& s, uint16_t& out) {
  if (s.empty()) return false;
  uint32_t v = 0;
  for (char ch : s) {
    if (ch < '0' || ch > '9') return false;
    v = v * 10u + static_cast<uint32_t>(ch - '0');
    if (v > 65535u) return false;
  }
  out = static_cast<uint16_t>(v);
  return true;
}

bool UpnpQueryStatusConnected(const UpnpServiceEndpoint& svc,
                              uint32_t timeout_ms,
                              const std::atomic<bool>& cancelled,
                              const std::atomic<bool>* extra_cancel,
                              const std::string& expected_gateway_ip) {
  const auto resp = SendUpnpSoapAction(svc.control_url, svc.service_type,
                                       "GetStatusInfo", "", timeout_ms,
                                       cancelled, extra_cancel,
                                       expected_gateway_ip);
  if (!resp.ok || resp.status_code < 200 || resp.status_code >= 300) {
    return false;
  }
  const std::string status =
      ToLowerAscii(ExtractXmlTagValue(resp.body, "NewConnectionStatus"));
  return status == "connected" || status == "up";
}

std::string UpnpQueryExternalIp(const UpnpServiceEndpoint& svc,
                                uint32_t timeout_ms,
                                const std::atomic<bool>& cancelled,
                                const std::atomic<bool>* extra_cancel,
                                const std::string& expected_gateway_ip) {
  const auto resp = SendUpnpSoapAction(svc.control_url, svc.service_type,
                                       "GetExternalIPAddress", "", timeout_ms,
                                       cancelled, extra_cancel,
                                       expected_gateway_ip);
  if (!resp.ok || resp.status_code < 200 || resp.status_code >= 300) {
    return {};
  }
  return TrimAscii(ExtractXmlTagValue(resp.body, "NewExternalIPAddress"));
}

struct UpnpAddResult {
  bool ok = false;
  uint16_t external_port = 0;
  int soap_error_code = 0;
};

UpnpAddResult UpnpInvokeAddAction(const std::string& control_url,
                                  const std::string& service_type,
                                  const std::string& action,
                                  uint16_t external_port,
                                  uint16_t internal_port,
                                  const std::string& local_ip,
                                  uint32_t lease_duration_sec,
                                  uint32_t timeout_ms,
                                  const std::atomic<bool>& cancelled,
                                  const std::atomic<bool>* extra_cancel,
                                  const std::string& expected_gateway_ip) {
  UpnpAddResult result;
  std::ostringstream args;
  args << "<NewRemoteHost></NewRemoteHost>\r\n"
       << "<NewExternalPort>" << external_port << "</NewExternalPort>\r\n"
       << "<NewProtocol>" << kUpnpProtocolUdp << "</NewProtocol>\r\n"
       << "<NewInternalPort>" << internal_port << "</NewInternalPort>\r\n"
       << "<NewInternalClient>" << local_ip << "</NewInternalClient>\r\n"
       << "<NewEnabled>1</NewEnabled>\r\n"
       << "<NewPortMappingDescription>" << kUpnpPortMapDescription
       << "</NewPortMappingDescription>\r\n"
       << "<NewLeaseDuration>" << lease_duration_sec
       << "</NewLeaseDuration>\r\n";

  const auto resp =
      SendUpnpSoapAction(control_url, service_type, action, args.str(),
                         timeout_ms, cancelled, extra_cancel,
                         expected_gateway_ip);
  if (!resp.ok) return result;
  if (resp.status_code >= 200 && resp.status_code < 300) {
    if (action == "AddAnyPortMapping") {
      uint16_t reserved = 0;
      const std::string reserved_str =
          ExtractXmlTagValue(resp.body, "NewReservedPort");
      if (ParseUint16Strict(reserved_str, reserved) && reserved != 0) {
        result.ok = true;
        result.external_port = reserved;
      }
      return result;
    }
    result.ok = true;
    result.external_port = external_port;
    return result;
  }

  result.soap_error_code = ParseUpnpSoapErrorCode(resp.body);
  return result;
}

bool UpnpAddPortMappingWithRetry(const std::string& control_url,
                                 const std::string& service_type,
                                 uint16_t suggested_ext_port,
                                 uint16_t internal_port,
                                 const std::string& local_ip,
                                 uint32_t lease_duration_sec,
                                 uint32_t timeout_ms,
                                 const std::atomic<bool>& cancelled,
                                 const std::atomic<bool>* extra_cancel,
                                 const std::string& expected_gateway_ip,
                                 uint16_t& out_external_port) {
  const uint16_t req_ext_port = SanitizeUpnpExternalPort(suggested_ext_port);
  const bool is_wan_ip_v2 =
      (ToLowerAscii(TrimAscii(service_type)) ==
       "urn:schemas-upnp-org:service:wanipconnection:2");

  auto try_action = [&](const std::string& action) -> UpnpAddResult {
    auto res = UpnpInvokeAddAction(control_url, service_type, action,
                                   req_ext_port, internal_port, local_ip,
                                   lease_duration_sec, timeout_ms, cancelled,
                                   extra_cancel, expected_gateway_ip);
    if (!res.ok && lease_duration_sec > 0 &&
        (res.soap_error_code == 402 || res.soap_error_code == 725)) {
      res = UpnpInvokeAddAction(control_url, service_type, action, req_ext_port,
                                internal_port, local_ip, 0, timeout_ms,
                                cancelled, extra_cancel, expected_gateway_ip);
    }
    return res;
  };

  if (is_wan_ip_v2) {
    auto res = try_action("AddAnyPortMapping");
    if (res.ok && res.external_port != 0) {
      out_external_port = res.external_port;
      return true;
    }
    if (res.soap_error_code != 401) {
      return false;
    }
  }

  auto res = try_action("AddPortMapping");
  if (res.ok && res.external_port != 0) {
    out_external_port = res.external_port;
    return true;
  }
  return false;
}

}  // namespace

void DisableUdpConnReset(intptr_t sock_fd) {
#ifdef _WIN32
  const SOCKET s = static_cast<SOCKET>(sock_fd);
  if (s == INVALID_SOCKET) return;
  BOOL new_behavior = FALSE;
  DWORD bytes_returned = 0;
  (void)WSAIoctl(s, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior),
                 nullptr, 0, &bytes_returned, nullptr, nullptr);
#elif defined(__linux__)
  const int fd = static_cast<int>(sock_fd);
  if (fd < 0) return;
#ifdef IP_RECVERR
  {
    int opt = 0;
    (void)setsockopt(fd, IPPROTO_IP, IP_RECVERR, &opt, sizeof(opt));
  }
#endif
#ifdef IPV6_RECVERR
  {
    int opt = 0;
    (void)setsockopt(fd, IPPROTO_IPV6, IPV6_RECVERR, &opt, sizeof(opt));
  }
#endif
#else
  (void)sock_fd;
#endif
}

const char* PortMappingProtocolName(PortMappingProtocol p) {
  switch (p) {
    case PortMappingProtocol::Pcp:
      return "PCP";
    case PortMappingProtocol::NatPmp:
      return "NAT-PMP";
    case PortMappingProtocol::Upnp:
      return "UPnP";
    case PortMappingProtocol::None:
    default:
      return "none";
  }
}

std::vector<uint8_t> BuildPcpAnnounceRequest(const std::string& client_ip) {
  uint8_t client_addr[16] = {};
  bool is_ipv4 = true;
  if (!EncodePcpIpAddress(client_ip, client_addr, is_ipv4)) {
    return {};
  }

  std::vector<uint8_t> pkt(kPcpAnnouncePacketSize, 0);
  pkt[0] = kPcpVersion;
  pkt[1] = kPcpOpcodeAnnounce;  // R=0, Opcode=0 (ANNOUNCE)
  std::memcpy(pkt.data() + 8, client_addr, 16);
  return pkt;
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
  out.external_is_public = IsPublicIpv4ForPrediction(ext_ip);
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

std::string RewriteUrlHostIfDifferent(const std::string& url,
                                      const std::string& gateway_ip) {
  if (url.empty() || gateway_ip.empty() || HasControlChar(url) ||
      HasControlChar(gateway_ip)) {
    return {};
  }
  const std::string clean_gw = StripBrackets(TrimAscii(gateway_ip));
  if (clean_gw.empty() || HasControlOrWhitespace(clean_gw) ||
      !IsIpLiteral(clean_gw)) {
    return {};
  }

  ParsedUrl parsed;
  if (!ParseUrlComponents(url, parsed)) return {};
  if (ToLowerAscii(parsed.scheme) != "http") return {};
  if (!parsed.userinfo.empty()) return {};
  if (!IsIpLiteral(parsed.host)) return {};

  const bool gw_is_loopback = IsLoopbackIp(clean_gw);
  const bool host_is_loopback = IsLoopbackIp(parsed.host);
  if (parsed.host != clean_gw && !(gw_is_loopback && host_is_loopback)) {
    return {};
  }

  std::string out = "http://";
  if (clean_gw.find(':') != std::string::npos) {
    out += "[" + clean_gw + "]";
  } else {
    out += clean_gw;
  }
  if (!parsed.port_str.empty()) {
    out += ":" + parsed.port_str;
  }
  out += parsed.rest;
  return out;
}

std::string ExtractXmlTagValue(const std::string& xml, const std::string& tag) {
  const auto blocks = ExtractXmlTagBlocks(xml, tag);
  if (blocks.empty()) return {};
  return UnescapeXmlBasic(TrimAscii(blocks.front()));
}

std::vector<UpnpServiceEndpoint> ParseUpnpServicesFromDeviceXml(
    const std::string& xml, const std::string& base_url) {
  std::vector<UpnpServiceEndpoint> endpoints;
  if (HasControlChar(base_url)) return endpoints;
  const auto service_blocks = ExtractXmlTagBlocks(xml, "service");
  std::set<std::pair<std::string, std::string>> seen;

  for (const auto& block : service_blocks) {
    const std::string svc_type = ExtractXmlTagValue(block, "serviceType");
    const std::string raw_ctrl = ExtractXmlTagValue(block, "controlURL");
    if (!IsValidUpnpServiceType(svc_type) || raw_ctrl.empty() ||
        HasControlOrWhitespace(raw_ctrl)) {
      continue;
    }

    const int rank = ClassifyUpnpServiceRank(svc_type);
    if (rank < 0) continue;

    const std::string resolved_ctrl = ResolveRelativeUrl(base_url, raw_ctrl);
    if (resolved_ctrl.empty()) continue;

    ParsedUrl ctrl_parsed;
    if (!ParseUrlComponents(resolved_ctrl, ctrl_parsed) ||
        ToLowerAscii(ctrl_parsed.scheme) != "http" ||
        !IsIpLiteral(ctrl_parsed.host)) {
      continue;
    }

    if (!seen.insert({svc_type, resolved_ctrl}).second) continue;

    UpnpServiceEndpoint ep;
    ep.service_type = svc_type;
    ep.control_url = resolved_ctrl;
    ep.priority_rank = rank;
    endpoints.push_back(std::move(ep));
  }

  std::stable_sort(
      endpoints.begin(), endpoints.end(),
      [](const UpnpServiceEndpoint& a, const UpnpServiceEndpoint& b) {
        return a.priority_rank < b.priority_rank;
      });
  return endpoints;
}

uint16_t SanitizeUpnpExternalPort(uint16_t suggested_port) {
  if (suggested_port >= 1024u) {
    return suggested_port;
  }
  thread_local std::mt19937_64 gen([]() {
    std::random_device rd;
    return (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
           static_cast<uint64_t>(
               std::chrono::steady_clock::now().time_since_epoch().count()) ^
           static_cast<uint64_t>(
               std::hash<std::thread::id>{}(std::this_thread::get_id()));
  }());
  std::uniform_int_distribution<uint16_t> dist(1024u, 65534u);
  return dist(gen);
}

PortMappingClient::PortMappingClient(std::string gateway_ip,
                                     uint16_t gateway_port, uint32_t timeout_ms,
                                     uint16_t upnp_ssdp_port)
    : gateway_ip_(std::move(gateway_ip)),
      gateway_port_(gateway_port),
      timeout_ms_(timeout_ms > 0 ? timeout_ms : 1200),
      upnp_ssdp_port_(upnp_ssdp_port > 0 ? upnp_ssdp_port
                                         : kUpnpDefaultSsdpPort) {}

PortMappingClient::~PortMappingClient() { Cancel(); }

void PortMappingClient::InvalidateCacheLocked() {
  cached_gw_.clear();
  cached_local_ip_.clear();
  has_probed_ = false;
  last_probe_time_ = {};
  has_pmp_ = false;
  pmp_saw_time_ = {};
  pmp_pub_ip_.clear();
  pmp_last_epoch_ = 0;
  has_pcp_ = false;
  pcp_saw_time_ = {};
  pcp_last_epoch_ = 0;
  has_upnp_ = false;
  upnp_saw_time_ = {};
  cached_upnp_devices_.clear();
  cached_lease_.reset();
}

void PortMappingClient::MaybeInvalidatePcpLocked(uint32_t epoch) {
  if (epoch == 0) return;
  bool regressed = false;
  if (cached_lease_.has_value() &&
      cached_lease_->protocol == PortMappingProtocol::Pcp &&
      epoch < cached_lease_->gateway_epoch) {
    regressed = true;
  }
  if (pcp_last_epoch_ != 0 && epoch < pcp_last_epoch_) {
    regressed = true;
  }
  if (regressed) {
    if (cached_lease_.has_value() &&
        cached_lease_->protocol == PortMappingProtocol::Pcp) {
      cached_lease_.reset();
    }
    has_pcp_ = false;
    pcp_saw_time_ = {};
    pcp_last_epoch_ = 0;
  }
}

void PortMappingClient::MaybeInvalidatePmpLocked(uint32_t epoch) {
  if (epoch == 0) return;
  bool regressed = false;
  if (cached_lease_.has_value() &&
      cached_lease_->protocol == PortMappingProtocol::NatPmp &&
      epoch < cached_lease_->gateway_epoch) {
    regressed = true;
  }
  if (pmp_last_epoch_ != 0 && epoch < pmp_last_epoch_) {
    regressed = true;
  }
  if (regressed) {
    if (cached_lease_.has_value() &&
        cached_lease_->protocol == PortMappingProtocol::NatPmp) {
      cached_lease_.reset();
    }
    has_pmp_ = false;
    pmp_saw_time_ = {};
    pmp_pub_ip_.clear();
    pmp_last_epoch_ = 0;
  }
}

void PortMappingClient::NoteNetworkDown() {
  std::lock_guard<std::mutex> lock(cache_mutex_);
  InvalidateCacheLocked();
}

PortMappingProbeResult PortMappingClient::ProbeServices(
    const std::string& local_ip, uint32_t timeout_ms) {
  return ProbeServicesInternal(local_ip, timeout_ms, nullptr);
}

PortMappingProbeResult PortMappingClient::ProbeServicesInternal(
    const std::string& local_ip, uint32_t timeout_ms,
    const std::atomic<bool>* extra_cancel) {
  PortMappingProbeResult res;
  auto is_stopped = [&]() -> bool {
    return cancelled_.load(std::memory_order_acquire) ||
           (extra_cancel != nullptr &&
            extra_cancel->load(std::memory_order_acquire));
  };
  if (is_stopped()) return res;

  const std::string gw =
      gateway_ip_.empty() ? DiscoverDefaultGatewayIpv4() : gateway_ip_;
  if (gw.empty()) return res;

  ScopedWsa wsa;
  if (!wsa.ok()) return res;

  sockaddr_storage pxp_addr{};
  socklen_t pxp_len = 0;
  bool gw_is_ipv4 = true;
  if (!ParseGatewayAddress(gw, gateway_port_, pxp_addr, pxp_len, gw_is_ipv4) ||
      !gw_is_ipv4) {
    return res;
  }
  res.gateway_ip = gw;

  std::string effective_local_ip = local_ip;
  if (effective_local_ip.empty()) {
    effective_local_ip = ResolveLocalIpForGateway(gw, gateway_port_);
  }

  using Clock = std::chrono::steady_clock;
  const auto now = Clock::now();
  const auto trust_window = std::chrono::milliseconds(kTrustServiceMs);

  bool have_recent_pmp = false;
  bool have_recent_pcp = false;
  bool have_recent_upnp = false;
  {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    if ((!cached_gw_.empty() && cached_gw_ != gw) ||
        (!cached_local_ip_.empty() && !effective_local_ip.empty() &&
         cached_local_ip_ != effective_local_ip)) {
      InvalidateCacheLocked();
    }
    cached_gw_ = gw;
    if (!effective_local_ip.empty()) {
      cached_local_ip_ = effective_local_ip;
    }

    have_recent_pmp = has_pmp_ && (now - pmp_saw_time_) < trust_window;
    have_recent_pcp = has_pcp_ && (now - pcp_saw_time_) < trust_window;
    have_recent_upnp = has_upnp_ && (now - upnp_saw_time_) < trust_window;

    if (have_recent_pmp) res.pmp = true;
    if (have_recent_pcp) res.pcp = true;
    if (have_recent_upnp) {
      res.upnp = true;
      res.upnp_devices = cached_upnp_devices_;
    }

    if (have_recent_pmp && have_recent_pcp && have_recent_upnp) {
      has_probed_ = true;
      last_probe_time_ = now;
      return res;
    }
  }

  ScopedSocket sock(CreateUdpSocket(AF_INET));
  if (!sock.valid()) return res;

  sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_port = 0;
  bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(sock.get(), reinterpret_cast<const sockaddr*>(&bind_addr),
           sizeof(bind_addr)) != 0) {
    return res;
  }

  auto send_udp = [&](const uint8_t* data, size_t len,
                      const sockaddr_storage& dst, socklen_t dst_len) {
    (void)sendto(sock.get(), reinterpret_cast<const char*>(data),
#ifdef _WIN32
                 static_cast<int>(len),
#else
                 len,
#endif
                 0, reinterpret_cast<const sockaddr*>(&dst), dst_len);
  };

  // 1. NAT-PMP 2-byte public address request.
  if (!have_recent_pmp) {
    const auto pmp_req = BuildNatPmpPublicAddrRequest();
    send_udp(pmp_req.data(), pmp_req.size(), pxp_addr, pxp_len);
  }

  // 2. PCP 24-byte ANNOUNCE request.
  if (!have_recent_pcp) {
    const auto pcp_req = BuildPcpAnnounceRequest(effective_local_ip);
    if (!pcp_req.empty()) {
      send_udp(pcp_req.data(), pcp_req.size(), pxp_addr, pxp_len);
    }
  }

  // 3. 3-packet UPnP SSDP discovery sequence.
  if (!have_recent_upnp) {
    static const std::string kSsdpAll =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "ST: ssdp:all\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 2\r\n\r\n";
    static const std::string kSsdpIgd1 =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 2\r\n\r\n";

    sockaddr_storage upnp_unicast{};
    socklen_t upnp_unicast_len = 0;
    bool dummy_v4 = true;
    if (ParseGatewayAddress(gw, upnp_ssdp_port_, upnp_unicast, upnp_unicast_len,
                            dummy_v4)) {
      // Packet A: unicast ssdp:all to gateway (punches host firewall).
      send_udp(reinterpret_cast<const uint8_t*>(kSsdpAll.data()),
               kSsdpAll.size(), upnp_unicast, upnp_unicast_len);
    }

    // Skip multicast in loopback / custom-port unit tests so tests stay 100%
    // isolated on localhost.
    if (upnp_ssdp_port_ == kUpnpDefaultSsdpPort && !IsLoopbackIpv4(gw)) {
#ifdef _WIN32
      DWORD ttl = 2;
#else
      unsigned char ttl = 2;
#endif
      (void)setsockopt(sock.get(), IPPROTO_IP, IP_MULTICAST_TTL,
                       reinterpret_cast<const char*>(&ttl), sizeof(ttl));
      sockaddr_storage upnp_mcast{};
      socklen_t upnp_mcast_len = 0;
      if (ParseGatewayAddress(kUpnpMulticastIp, upnp_ssdp_port_, upnp_mcast,
                              upnp_mcast_len, dummy_v4)) {
        // Packet B: multicast ssdp:all.
        send_udp(reinterpret_cast<const uint8_t*>(kSsdpAll.data()),
                 kSsdpAll.size(), upnp_mcast, upnp_mcast_len);
        // Packet C: multicast InternetGatewayDevice:1.
        send_udp(reinterpret_cast<const uint8_t*>(kSsdpIgd1.data()),
                 kSsdpIgd1.size(), upnp_mcast, upnp_mcast_len);
      }
    }
  }

  const uint32_t effective_timeout_ms = timeout_ms > 0 ? timeout_ms : 250u;
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(effective_timeout_ms);

  const std::string clean_gw = StripBrackets(TrimAscii(gw));
  bool first_reply_seen = false;
  Clock::time_point agg_deadline{};
  bool pcp_heard = have_recent_pcp;
  std::vector<UpnpDiscoveredDevice> discovered_upnp;
  std::array<uint8_t, 2048> recv_buf{};

  while (!is_stopped()) {
    const auto loop_now = Clock::now();
    if (loop_now >= deadline) break;

    if (pcp_heard && res.pmp && res.upnp) {
      if (!first_reply_seen || loop_now >= agg_deadline) {
        break;
      }
    }

    auto wait_until = deadline;
    if (pcp_heard && res.pmp && res.upnp && first_reply_seen &&
        agg_deadline < wait_until) {
      wait_until = agg_deadline;
    }

    const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            wait_until - loop_now)
                            .count();
    const int slice_ms =
        static_cast<int>(std::min<int64_t>(rem_ms > 0 ? rem_ms : 1, 25));

    const int ready = PollReadable(sock.get(), slice_ms);
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      break;
    }
    if (ready == 0) continue;

    while (!is_stopped()) {
      sockaddr_in peer{};
      socklen_t peer_len = static_cast<socklen_t>(sizeof(peer));
      const auto n = recvfrom(sock.get(),
                              reinterpret_cast<char*>(recv_buf.data()),
#ifdef _WIN32
                              static_cast<int>(recv_buf.size()),
#else
                              recv_buf.size(),
#endif
                              0, reinterpret_cast<sockaddr*>(&peer), &peer_len);
      if (n < 0) {
        const int err = LastSocketError();
        if (IsWouldBlock(err)) break;
        if (IsFatalRecvError(err)) return res;
        // Ignore transient ICMP Port Unreachable errors on unconnected socket
        // and re-check deadline in outer loop.
        break;
      }
      if (n == 0) break;

      char src_ip_buf[INET_ADDRSTRLEN] = {};
      std::string src_ip;
      if (peer.sin_family == AF_INET &&
          inet_ntop(AF_INET, &peer.sin_addr, src_ip_buf, sizeof(src_ip_buf)) !=
              nullptr) {
        src_ip = src_ip_buf;
      }
      // Strictly reject UDP replies from any host other than the default
      // gateway (prevents arbitrary LAN hosts from spoofing SSDP/PCP/NAT-PMP).
      if (src_ip.empty() || src_ip != clean_gw) {
        continue;
      }

      if (!first_reply_seen) {
        first_reply_seen = true;
        agg_deadline =
            Clock::now() + std::chrono::milliseconds(kMultiRouterAggWindowMs);
      }

      const uint16_t src_port = ntohs(peer.sin_port);
      const size_t pkt_len = static_cast<size_t>(n);

      // Demux UPnP HTTP/SSDP response (accepts non-standard reply source ports
      // from the verified gateway IP only).
      UpnpDiscoveredDevice upnp_dev;
      if (ParseUpnpSsdpResponse(recv_buf.data(), pkt_len, src_ip, upnp_dev)) {
        const std::string safe_loc =
            RewriteUrlHostIfDifferent(upnp_dev.location, clean_gw);
        if (safe_loc.empty()) {
          continue;
        }
        upnp_dev.location = safe_loc;
        res.upnp = true;
        if (discovered_upnp.size() < kMaxUpnpDiscoveredDevices) {
          discovered_upnp.push_back(std::move(upnp_dev));
        }
        continue;
      }

      // Demux binary PCP / NAT-PMP responses from gateway_port_.
      if (src_port == gateway_port_) {
        // PCP ANNOUNCE response (ver=2, op=0x80, len>=24).
        if (pkt_len >= kPcpAnnouncePacketSize && recv_buf[0] == kPcpVersion &&
            recv_buf[1] ==
                static_cast<uint8_t>(kPcpResponseFlag | kPcpOpcodeAnnounce)) {
          pcp_heard = true;
          const uint8_t pcp_rc = recv_buf[3];
          const uint32_t epoch = ReadBe32(recv_buf.data() + 8);
          {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            MaybeInvalidatePcpLocked(epoch);
            if (pcp_rc == kPcpResultSuccess) {
              has_pcp_ = true;
              pcp_saw_time_ = Clock::now();
              pcp_last_epoch_ = epoch;
            }
          }
          if (pcp_rc == kPcpResultSuccess) {
            res.pcp = true;
          } else if (pcp_rc == kPcpResultAddressMismatch ||
                     pcp_rc == kPcpResultNotAuthorized) {
            res.pcp = false;
          }
          continue;
        }

        // NAT-PMP Public Address response (ver=0, op=0x80, len==12).
        if (pkt_len == 12 && recv_buf[0] == kNatPmpVersion &&
            recv_buf[1] ==
                static_cast<uint8_t>(kNatPmpResponseFlag |
                                     kNatPmpOpcodePublicAddr)) {
          std::string ext_ip;
          uint32_t epoch = 0;
          uint16_t pmp_rc = 0xFFFF;
          if (ParseNatPmpPublicAddrResponse(recv_buf.data(), pkt_len, ext_ip,
                                            epoch, &pmp_rc)) {
            res.pmp = true;
            std::lock_guard<std::mutex> lock(cache_mutex_);
            MaybeInvalidatePmpLocked(epoch);
            has_pmp_ = true;
            pmp_saw_time_ = Clock::now();
            pmp_last_epoch_ = epoch;
            if (IsUsableExternalIp(ext_ip)) {
              pmp_pub_ip_ = ext_ip;
            }
          }
          continue;
        }
      }
    }
  }

  if (!discovered_upnp.empty()) {
    SortAndDeduplicateUpnpDevices(discovered_upnp);
    res.upnp_devices = discovered_upnp;
  }

  if (!is_stopped()) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    has_probed_ = true;
    last_probe_time_ = Clock::now();
    if (!discovered_upnp.empty()) {
      has_upnp_ = true;
      upnp_saw_time_ = last_probe_time_;
      cached_upnp_devices_ = res.upnp_devices;
    }
  }

  return res;
}

std::optional<PortMappingLease> PortMappingClient::MapUdpPort(
    const std::string& local_ip, uint16_t internal_port,
    uint32_t lifetime_sec) {
  return MapUdpPortInternal(local_ip, internal_port, lifetime_sec, 0, nullptr);
}

std::optional<PortMappingLease> PortMappingClient::MapUdpPortViaUpnp(
    const std::string& gw, const std::string& local_ip, uint16_t internal_port,
    uint16_t preferred_ext_port, uint32_t lifetime_sec,
    const std::atomic<bool>* extra_cancel) {
  auto is_stopped = [&]() -> bool {
    return cancelled_.load(std::memory_order_acquire) ||
           (extra_cancel != nullptr &&
            extra_cancel->load(std::memory_order_acquire));
  };
  if (internal_port == 0 || is_stopped()) return std::nullopt;

  using Clock = std::chrono::steady_clock;
  const auto now = Clock::now();
  const auto trust_window = std::chrono::milliseconds(kTrustServiceMs);
  const auto neg_window = std::chrono::milliseconds(kNegativeProbeSkipMs);

  std::vector<UpnpDiscoveredDevice> devices;
  bool need_probe = false;
  {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    const bool same_gw = cached_gw_.empty() || cached_gw_ == gw;
    if (same_gw && has_upnp_ && (now - upnp_saw_time_) < trust_window &&
        !cached_upnp_devices_.empty()) {
      devices = cached_upnp_devices_;
    } else if (!same_gw || !has_probed_ ||
               (now - last_probe_time_) >= neg_window) {
      need_probe = true;
    }
  }

  if (need_probe && !is_stopped()) {
    const uint32_t probe_ms = std::min<uint32_t>(timeout_ms_, 250u);
    auto probe_res = ProbeServicesInternal(local_ip, probe_ms, extra_cancel);
    devices = std::move(probe_res.upnp_devices);
  }

  if (devices.empty() || is_stopped()) return std::nullopt;

  std::string effective_local_ip = local_ip;
  if (effective_local_ip.empty()) {
    effective_local_ip = ResolveLocalIpForGateway(gw, gateway_port_);
  }
  if (effective_local_ip.empty()) return std::nullopt;

  const uint32_t http_timeout_ms = std::min<uint32_t>(
      std::max<uint32_t>(timeout_ms_, 1000u), kMaxHttpTimeoutMs);
  const uint16_t suggested_ext =
      preferred_ext_port != 0 ? preferred_ext_port : internal_port;

  for (const auto& dev : devices) {
    if (is_stopped()) return std::nullopt;
    if (dev.location.empty()) continue;

    const std::string desc_url = RewriteUrlHostIfDifferent(dev.location, gw);
    if (desc_url.empty()) continue;
    const auto desc_resp = HttpRequestTcp("GET", desc_url, "", "",
                                          http_timeout_ms, cancelled_,
                                          extra_cancel, gw);
    if (!desc_resp.ok || desc_resp.status_code < 200 ||
        desc_resp.status_code >= 300 || desc_resp.body.empty()) {
      continue;
    }

    auto services = ParseUpnpServicesFromDeviceXml(desc_resp.body, desc_url);
    std::vector<UpnpServiceEndpoint> validated_services;
    validated_services.reserve(services.size());
    for (auto& svc : services) {
      svc.control_url = RewriteUrlHostIfDifferent(svc.control_url, gw);
      if (!svc.control_url.empty()) {
        validated_services.push_back(std::move(svc));
      }
    }
    services = std::move(validated_services);
    if (services.empty()) continue;

    // 4-tier UPnP service selection:
    //   Tier 1: Connected/Up + public external IP -> pick immediately.
    //   Tier 2: Connected/Up + private/CGNAT external IP.
    //   Tier 3: Connected/Up without external IP.
    //   Tier 4: Fallback to highest-priority service.
    size_t selected_idx = 0;
    std::string selected_ext_ip;
    bool found_tier1 = false;

    std::vector<bool> connected(services.size(), false);
    std::vector<std::string> ext_ips(services.size());

    for (size_t i = 0; i < services.size(); ++i) {
      if (is_stopped()) return std::nullopt;
      connected[i] = UpnpQueryStatusConnected(services[i], http_timeout_ms,
                                              cancelled_, extra_cancel, gw);
      if (!connected[i]) continue;

      const std::string ext_ip = UpnpQueryExternalIp(
          services[i], http_timeout_ms, cancelled_, extra_cancel, gw);
      if (!IsUsableExternalIp(ext_ip)) continue;

      ext_ips[i] = ext_ip;
      if (IsPublicPortMappingIp(ext_ip)) {
        selected_idx = i;
        selected_ext_ip = ext_ip;
        found_tier1 = true;
        break;
      }
    }

    if (!found_tier1) {
      bool picked = false;
      // Tier 2: Connected/Up + usable private/CGNAT external IP.
      for (size_t i = 0; i < services.size(); ++i) {
        if (connected[i] && !ext_ips[i].empty()) {
          selected_idx = i;
          selected_ext_ip = ext_ips[i];
          picked = true;
          break;
        }
      }
      // Tier 3: Connected/Up without external IP.
      if (!picked) {
        for (size_t i = 0; i < services.size(); ++i) {
          if (connected[i]) {
            selected_idx = i;
            picked = true;
            break;
          }
        }
      }
      // Tier 4: Fallback to highest-priority service (index 0).
    }

    const auto& chosen = services[selected_idx];

    // Query and validate GetExternalIPAddress BEFORE AddPortMapping to avoid
    // permanent lease leaks (e.g. MikroTik) on invalid external IPs.
    if (selected_ext_ip.empty()) {
      selected_ext_ip = UpnpQueryExternalIp(chosen, http_timeout_ms, cancelled_,
                                            extra_cancel, gw);
    }
    if (!IsUsableExternalIp(selected_ext_ip)) {
      continue;
    }

    uint16_t mapped_port = 0;
    if (!UpnpAddPortMappingWithRetry(
            chosen.control_url, chosen.service_type, suggested_ext,
            internal_port, effective_local_ip, lifetime_sec, http_timeout_ms,
            cancelled_, extra_cancel, gw, mapped_port)) {
      continue;
    }

    PortMappingLease lease;
    lease.protocol = PortMappingProtocol::Upnp;
    lease.gateway_ip = gw;
    lease.external_ip = selected_ext_ip;
    lease.external_is_public = IsPublicPortMappingIp(selected_ext_ip);
    lease.internal_port = internal_port;
    lease.external_port = mapped_port;
    lease.lifetime_sec = (lifetime_sec > 0 ? lifetime_sec : 3600u);
    lease.upnp_control_url = chosen.control_url;
    lease.upnp_service_type = chosen.service_type;

    if (lease.valid()) {
      std::lock_guard<std::mutex> lock(cache_mutex_);
      cached_lease_ = lease;
      return lease;
    }
  }

  return std::nullopt;
}

std::optional<PortMappingLease> PortMappingClient::MapUdpPortInternal(
    const std::string& local_ip, uint16_t internal_port, uint32_t lifetime_sec,
    uint16_t preferred_ext_port, const std::atomic<bool>* extra_cancel) {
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

  // Check 5-second negative fast-skip cache (if probed within 5s and neither
  // PCP nor NAT-PMP responded, skip PCP/NAT-PMP wait and go straight to UPnP).
  using Clock = std::chrono::steady_clock;
  const auto now = Clock::now();
  const auto trust_window = std::chrono::milliseconds(kTrustServiceMs);
  const auto neg_window = std::chrono::milliseconds(kNegativeProbeSkipMs);
  bool fast_skip_pxp = false;
  bool have_recent_pmp = false;
  std::string cached_pmp_pub_ip;
  {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    if (cached_gw_ == gw) {
      const bool recent_pcp = has_pcp_ && (now - pcp_saw_time_) < trust_window;
      have_recent_pmp = has_pmp_ && (now - pmp_saw_time_) < trust_window;
      if (have_recent_pmp) {
        cached_pmp_pub_ip = pmp_pub_ip_;
      }
      if (has_probed_ && (now - last_probe_time_) < neg_window && !recent_pcp &&
          !have_recent_pmp) {
        fast_skip_pxp = true;
      }
    }
  }

  const uint16_t suggested_ext_port =
      preferred_ext_port != 0 ? preferred_ext_port : internal_port;
  std::string effective_local_ip = local_ip;

  if (!fast_skip_pxp) {
    ScopedSocket sock(CreateUdpSocket(gw_addr.ss_family));
    if (sock.valid() &&
        connect(sock.get(), reinterpret_cast<const sockaddr*>(&gw_addr),
                gw_len) == 0) {
      if (effective_local_ip.empty()) {
        effective_local_ip = QuerySocketLocalIp(sock.get(), gw_addr.ss_family);
      }

      // Step 1: Attempt PCP v2 MAP (RFC 6887).
      const auto nonce = GeneratePcpNonce();
      const auto pcp_req =
          BuildPcpMapRequest(effective_local_ip, internal_port,
                             suggested_ext_port, lifetime_sec, nonce);
      bool should_try_natpmp = true;
      if (!pcp_req.empty()) {
        PortMappingLease pcp_lease;
        bool pcp_succeeded = false;

        ExchangeUdp(
            sock.get(), pcp_req, timeout_ms_, cancelled_,
            [&](const uint8_t* data, size_t len) -> bool {
              uint8_t pcp_rc = 0xFF;
              if (ParsePcpMapResponse(data, len, nonce, pcp_lease, &pcp_rc)) {
                pcp_lease.gateway_ip = gw;
                pcp_lease.external_is_public =
                    IsPublicPortMappingIp(pcp_lease.external_ip);
                pcp_succeeded = true;
                return true;
              }
              // Explicit PCP UNSUPP_VERSION(1) or another non-zero PCP error.
              if (pcp_rc != 0xFF && pcp_rc != kPcpResultSuccess) {
                should_try_natpmp = (pcp_rc == kPcpResultUnsuppVersion);
                return true;
              }
              // RFC 6887 Section 9 / RFC 6886: NAT-PMP v0 server replying
              // UNSUPP_VERSION (version=0, R=1, result=1) to a PCP v2 request.
              if (len >= 4 && data[0] == kNatPmpVersion &&
                  (data[1] & kNatPmpResponseFlag) != 0 &&
                  ReadBe16(data + 2) == kNatPmpResultUnsuppVersion) {
                should_try_natpmp = true;
                return true;
              }
              // Otherwise (e.g., mismatched nonce): ignore per RFC 6887.
              return false;
            },
            extra_cancel);

        if (pcp_succeeded &&
            (lifetime_sec == 0 ||
             (pcp_lease.valid() &&
              IsUsableExternalIp(pcp_lease.external_ip)))) {
          std::lock_guard<std::mutex> lock(cache_mutex_);
          cached_lease_ = pcp_lease;
          return pcp_lease;
        }
        if (is_stopped()) {
          return std::nullopt;
        }
      }

      // Step 2: Automatic fallback to NAT-PMP v0 (RFC 6886, IPv4 gateways).
      if (should_try_natpmp && gw_is_ipv4 && !is_stopped()) {
        std::string external_ip;
        uint32_t pub_epoch = 0;
        bool got_public_addr = false;

        if (have_recent_pmp && IsUsableExternalIp(cached_pmp_pub_ip)) {
          external_ip = cached_pmp_pub_ip;
          got_public_addr = true;
        } else {
          const auto pub_req = BuildNatPmpPublicAddrRequest();
          ExchangeUdp(
              sock.get(), pub_req, timeout_ms_, cancelled_,
              [&](const uint8_t* data, size_t len) -> bool {
                uint16_t rc = 0xFFFF;
                if (ParseNatPmpPublicAddrResponse(data, len, external_ip,
                                                  pub_epoch, &rc)) {
                  got_public_addr = true;
                  return true;
                }
                return rc != 0xFFFF && rc != kNatPmpResultSuccess;
              },
              extra_cancel);
        }

        if (got_public_addr &&
            (lifetime_sec == 0 || IsUsableExternalIp(external_ip)) &&
            !is_stopped()) {
          PortMappingLease natpmp_lease;
          bool mapped = false;
          const auto map_req = BuildNatPmpMapRequest(
              internal_port, suggested_ext_port, lifetime_sec);
          ExchangeUdp(
              sock.get(), map_req, timeout_ms_, cancelled_,
              [&](const uint8_t* data, size_t len) -> bool {
                uint16_t rc = 0xFFFF;
                if (ParseNatPmpMapResponse(data, len, natpmp_lease, &rc)) {
                  natpmp_lease.gateway_ip = gw;
                  natpmp_lease.external_ip = external_ip;
                  natpmp_lease.external_is_public =
                      IsPublicPortMappingIp(external_ip);
                  mapped = true;
                  return true;
                }
                return rc != 0xFFFF && rc != kNatPmpResultSuccess;
              },
              extra_cancel);

          if (mapped && (lifetime_sec == 0 || natpmp_lease.valid())) {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            cached_lease_ = natpmp_lease;
            return natpmp_lease;
          }
        }
      }
    }
  }

  // Step 3: Automatic fallback to UPnP IGD v1/v2 (IPv4 gateways only).
  if (gw_is_ipv4 && lifetime_sec > 0 && !is_stopped()) {
    return MapUdpPortViaUpnp(gw, effective_local_ip, internal_port,
                             preferred_ext_port, lifetime_sec, extra_cancel);
  }

  return std::nullopt;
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

  if (current_lease.protocol == PortMappingProtocol::Upnp &&
      !current_lease.upnp_control_url.empty() &&
      !current_lease.upnp_service_type.empty()) {
    ScopedWsa wsa;
    if (wsa.ok()) {
      std::string effective_local_ip = local_ip;
      if (effective_local_ip.empty() && !gw.empty()) {
        effective_local_ip = ResolveLocalIpForGateway(gw, gateway_port_);
      }
      if (!effective_local_ip.empty()) {
        const uint32_t http_timeout_ms = std::min<uint32_t>(
            std::max<uint32_t>(timeout_ms_, 1000u), kMaxHttpTimeoutMs);
        UpnpServiceEndpoint svc;
        svc.service_type = current_lease.upnp_service_type;
        svc.control_url =
            RewriteUrlHostIfDifferent(current_lease.upnp_control_url, gw);
        if (svc.control_url.empty()) {
          return std::nullopt;
        }
        const std::string ext_ip = UpnpQueryExternalIp(
            svc, http_timeout_ms, cancelled_, extra_cancel, gw);
        if (IsUsableExternalIp(ext_ip)) {
          uint16_t mapped_port = 0;
          if (UpnpAddPortMappingWithRetry(
                  svc.control_url, svc.service_type,
                  current_lease.external_port, internal_port,
                  effective_local_ip, lifetime_sec, http_timeout_ms, cancelled_,
                  extra_cancel, gw, mapped_port)) {
            PortMappingLease renewed;
            renewed.protocol = PortMappingProtocol::Upnp;
            renewed.gateway_ip = gw;
            renewed.external_ip = ext_ip;
            renewed.external_is_public = IsPublicPortMappingIp(ext_ip);
            renewed.internal_port = internal_port;
            renewed.external_port = mapped_port;
            renewed.lifetime_sec = (lifetime_sec > 0 ? lifetime_sec : 3600u);
            renewed.upnp_control_url = svc.control_url;
            renewed.upnp_service_type = svc.service_type;
            if (renewed.valid()) {
              std::lock_guard<std::mutex> lock(cache_mutex_);
              cached_lease_ = renewed;
              return renewed;
            }
          }
        }
      }
    }
  } else if (!gw.empty()) {
    ScopedWsa wsa;
    sockaddr_storage gw_addr{};
    socklen_t gw_len = 0;
    bool gw_is_ipv4 = true;

    if (wsa.ok() &&
        ParseGatewayAddress(gw, gateway_port_, gw_addr, gw_len, gw_is_ipv4)) {
      ScopedSocket sock(CreateUdpSocket(gw_addr.ss_family));
      if (sock.valid() &&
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
                    renewed.external_is_public =
                        IsPublicPortMappingIp(renewed.external_ip);
                    ok = true;
                    return true;
                  }
                  return rc != 0xFF && rc != kPcpResultSuccess;
                },
                extra_cancel);
            if (ok && renewed.valid() &&
                IsUsableExternalIp(renewed.external_ip) &&
                renewed.gateway_epoch >= current_lease.gateway_epoch) {
              std::lock_guard<std::mutex> lock(cache_mutex_);
              cached_lease_ = renewed;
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
                  renewed.external_is_public =
                      IsPublicPortMappingIp(renewed.external_ip);
                  ok = true;
                  return true;
                }
                return rc != 0xFFFF && rc != kNatPmpResultSuccess;
              },
              extra_cancel);
          if (ok && renewed.valid() &&
              IsUsableExternalIp(renewed.external_ip) &&
              renewed.gateway_epoch >= current_lease.gateway_epoch) {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            cached_lease_ = renewed;
            return renewed;
          }
        }
      }
    }
  }

  if (is_stopped()) return std::nullopt;
  return MapUdpPortInternal(local_ip, internal_port, lifetime_sec,
                            current_lease.external_port, extra_cancel);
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

  ScopedWsa wsa;
  if (!wsa.ok()) return false;

  if (lease.protocol == PortMappingProtocol::Upnp) {
    const std::string upnp_gw =
        !lease.gateway_ip.empty()
            ? lease.gateway_ip
            : (!gateway_ip_.empty() ? gateway_ip_
                                    : DiscoverDefaultGatewayIpv4());
    const std::string safe_control_url =
        RewriteUrlHostIfDifferent(lease.upnp_control_url, upnp_gw);
    if (safe_control_url.empty() || lease.upnp_service_type.empty() ||
        lease.external_port == 0) {
      return false;
    }
    const uint32_t http_timeout_ms = std::min<uint32_t>(
        std::max<uint32_t>(timeout_ms_, 1000u), kMaxHttpTimeoutMs);
    std::ostringstream args;
    args << "<NewRemoteHost></NewRemoteHost>\r\n"
         << "<NewExternalPort>" << lease.external_port
         << "</NewExternalPort>\r\n"
         << "<NewProtocol>" << kUpnpProtocolUdp << "</NewProtocol>\r\n";
    const auto resp = SendUpnpSoapAction(
        safe_control_url, lease.upnp_service_type, "DeletePortMapping",
        args.str(), http_timeout_ms, cancelled_, nullptr, upnp_gw);
    return resp.ok && resp.status_code >= 200 && resp.status_code < 300;
  }

  const std::string gw =
      !lease.gateway_ip.empty()
          ? lease.gateway_ip
          : (!gateway_ip_.empty() ? gateway_ip_ : DiscoverDefaultGatewayIpv4());
  if (gw.empty()) return false;

  sockaddr_storage gw_addr{};
  socklen_t gw_len = 0;
  bool gw_is_ipv4 = true;
  if (!ParseGatewayAddress(gw, gateway_port_, gw_addr, gw_len, gw_is_ipv4)) {
    return false;
  }

  ScopedSocket sock(CreateUdpSocket(gw_addr.ss_family));
  if (!sock.valid()) {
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

bool IsPublicPortMappingIp(const std::string& ip) {
  const std::string clean = StripBrackets(TrimAscii(ip));
  if (clean.empty()) return false;
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) != 1) return false;
  const uint32_t host_order = ntohl(v4.s_addr);
  const uint8_t b0 = static_cast<uint8_t>((host_order >> 24) & 0xFFu);
  const uint8_t b1 = static_cast<uint8_t>((host_order >> 16) & 0xFFu);
  // Reject 0.0.0.0/8, 10.0.0.0/8, 100.64.0.0/10 (CGNAT), 127.0.0.0/8,
  // 169.254.0.0/16, 172.16.0.0/12, 192.168.0.0/16, 198.18.0.0/15 (RFC 2544),
  // 224.0.0.0/4 (multicast), and 240.0.0.0/4 (reserved).
  if (b0 == 0u || b0 == 10u || b0 == 127u || b0 >= 224u) return false;
  if (b0 == 100u && (b1 & 0xC0u) == 64u) return false;
  if (b0 == 169u && b1 == 254u) return false;
  if (b0 == 172u && b1 >= 16u && b1 <= 31u) return false;
  if (b0 == 192u && b1 == 168u) return false;
  if (b0 == 198u && (b1 == 18u || b1 == 19u)) return false;
  return IsPublicIpv4ForPrediction(clean);
}

bool IsPortMappingLeaseSafeForInjection(
    const PortMappingLease& lease,
    const std::vector<std::string>& stun_public_ips) {
  if (!lease.valid() || !lease.external_is_public ||
      !IsPublicPortMappingIp(lease.external_ip)) {
    return false;
  }
  bool has_stun_ip = false;
  bool matched = false;
  for (const auto& ip : stun_public_ips) {
    if (ip.empty()) continue;
    has_stun_ip = true;
    if (ip == lease.external_ip) {
      matched = true;
      break;
    }
  }
  if (has_stun_ip && !matched) {
    return false;
  }
  return true;
}

}  // namespace minirtc
