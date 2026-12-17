/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "stun_probe.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <random>
#include <unordered_map>
#include <unordered_set>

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
#include <icmpapi.h>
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
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/errqueue.h>
#endif
#endif

namespace minirtc {

namespace {

constexpr uint16_t kStunBindingRequest = 0x0001u;
constexpr uint16_t kStunBindingSuccessResponse = 0x0101u;
constexpr uint32_t kStunMagicCookie = 0x2112A442u;
constexpr uint16_t kStunAttrMappedAddress = 0x0001u;
constexpr uint16_t kStunAttrChangeRequest = 0x0003u;
constexpr uint16_t kStunAttrXorMappedAddress = 0x0020u;
constexpr size_t kStunHeaderSize = 20;
constexpr size_t kMaxStunMessageSize = 4096;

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

bool IsInProgress(int err) {
  return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}

int PollSocket(SocketHandle s, short events, int timeout_ms,
               short* out_revents = nullptr) {
  WSAPOLLFD pfd{};
  pfd.fd = s;
  pfd.events = events;
  const int r = WSAPoll(&pfd, 1, timeout_ms);
  if (out_revents) *out_revents = pfd.revents;
  return r;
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

bool IsInProgress(int err) {
  return err == EINPROGRESS || err == EWOULDBLOCK || err == EAGAIN;
}

int PollSocket(SocketHandle s, short events, int timeout_ms,
               short* out_revents = nullptr) {
  struct pollfd pfd {};
  pfd.fd = s;
  pfd.events = events;
  const int r = poll(&pfd, 1, timeout_ms);
  if (out_revents) *out_revents = pfd.revents;
  return r;
}
#endif

class ScopedSocket {
 public:
  explicit ScopedSocket(SocketHandle s = kInvalidSocket) : sock_(s) {}
  ~ScopedSocket() { CloseSocket(sock_); }
  ScopedSocket(const ScopedSocket&) = delete;
  ScopedSocket& operator=(const ScopedSocket&) = delete;
  ScopedSocket(ScopedSocket&& other) noexcept : sock_(other.sock_) {
    other.sock_ = kInvalidSocket;
  }
  ScopedSocket& operator=(ScopedSocket&& other) noexcept {
    if (this != &other) {
      CloseSocket(sock_);
      sock_ = other.sock_;
      other.sock_ = kInvalidSocket;
    }
    return *this;
  }

  SocketHandle get() const { return sock_; }
  bool valid() const { return sock_ != kInvalidSocket; }

 private:
  SocketHandle sock_ = kInvalidSocket;
};

void WriteBe16(uint8_t* dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  dst[1] = static_cast<uint8_t>(value & 0xFFu);
}

void WriteBe32(uint8_t* dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>((value >> 24) & 0xFFu);
  dst[1] = static_cast<uint8_t>((value >> 16) & 0xFFu);
  dst[2] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  dst[3] = static_cast<uint8_t>(value & 0xFFu);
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

bool IsCancelled(const std::atomic<bool>* cancel) {
  return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

std::string ToLowerTrimmed(const std::string& raw) {
  std::string s = TrimIceWhitespace(raw);
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

std::string StripBrackets(const std::string& host) {
  std::string clean = TrimIceWhitespace(host);
  if (clean.size() >= 2 && clean.front() == '[' && clean.back() == ']') {
    return clean.substr(1, clean.size() - 2);
  }
  return clean;
}

std::array<uint8_t, 12> GenerateTxId() {
  static std::atomic<uint64_t> counter{1};
  std::array<uint8_t, 12> tx_id{};
  std::random_device rd;
  const uint64_t seed =
      (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
      static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count()) ^
      (counter.fetch_add(1, std::memory_order_relaxed) * 0x9E3779B97F4A7C15ULL);
  std::mt19937_64 gen(seed);
  const uint64_t hi = gen();
  const uint64_t lo = gen();
  for (size_t i = 0; i < 8; ++i) {
    tx_id[i] = static_cast<uint8_t>((hi >> (56 - i * 8)) & 0xFFu);
  }
  for (size_t i = 0; i < 4; ++i) {
    tx_id[8 + i] = static_cast<uint8_t>((lo >> (56 - i * 8)) & 0xFFu);
  }
  return tx_id;
}

std::array<uint8_t, 20> GenerateHairpinPayload() {
  static std::atomic<uint64_t> counter{1};
  std::array<uint8_t, 20> payload{};
  payload[0] = static_cast<uint8_t>('C');
  payload[1] = static_cast<uint8_t>('D');
  payload[2] = static_cast<uint8_t>('H');
  payload[3] = static_cast<uint8_t>('P');
  std::random_device rd;
  const uint64_t seed =
      (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
      static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count()) ^
      (counter.fetch_add(1, std::memory_order_relaxed) * 0x9E3779B97F4A7C15ULL);
  std::mt19937_64 gen(seed);
  const uint64_t hi = gen();
  const uint64_t lo = gen();
  for (size_t i = 0; i < 8; ++i) {
    payload[4 + i] = static_cast<uint8_t>((hi >> (56 - i * 8)) & 0xFFu);
    payload[12 + i] = static_cast<uint8_t>((lo >> (56 - i * 8)) & 0xFFu);
  }
  return payload;
}

bool SockAddrToIpPort(const sockaddr* sa, std::string& ip_out,
                      uint16_t& port_out) {
  if (!sa) return false;
  char buf[INET6_ADDRSTRLEN] = {};
  if (sa->sa_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
    if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) == nullptr) {
      return false;
    }
    ip_out = buf;
    port_out = ntohs(sin->sin_port);
    return true;
  }
  if (sa->sa_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
    if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)) == nullptr) {
      return false;
    }
    ip_out = buf;
    port_out = ntohs(sin6->sin6_port);
    return true;
  }
  return false;
}

bool IsLoopbackSockAddr(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(&ss);
    const uint32_t host_ip = ntohl(sin->sin_addr.s_addr);
    return ((host_ip >> 24) & 0xFFu) == 127u;
  }
  if (ss.ss_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&ss);
    return IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr) != 0;
  }
  return false;
}

struct ResolvedAddr {
  sockaddr_storage addr{};
  socklen_t len = 0;
  std::string ip;
  uint16_t port = 0;
  std::string Key() const { return ip + "#" + std::to_string(port); }
};

int DetectLocalIpFamily(const std::string& local_ip) {
  const std::string clean = StripBrackets(local_ip);
  if (clean.empty()) return AF_UNSPEC;
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) return AF_INET;
  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) return AF_INET6;
  return -1;  // Invalid literal IP.
}

bool ResolveEndpoint(const StunEndpoint& ep, int preferred_family, int socktype,
                     std::vector<ResolvedAddr>& out, size_t max_addrs = 2) {
  if (ep.port == 0) return false;
  const std::string clean = StripBrackets(ep.host);
  if (clean.empty()) return false;

  // Literal IPv4 fast path.
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) {
    if (preferred_family != AF_UNSPEC && preferred_family != AF_INET) {
      return false;
    }
    ResolvedAddr r{};
    auto* sin = reinterpret_cast<sockaddr_in*>(&r.addr);
    sin->sin_family = AF_INET;
    sin->sin_port = htons(ep.port);
    sin->sin_addr = v4;
    r.len = static_cast<socklen_t>(sizeof(sockaddr_in));
    if (!SockAddrToIpPort(reinterpret_cast<const sockaddr*>(&r.addr), r.ip,
                          r.port)) {
      return false;
    }
    out.push_back(std::move(r));
    return true;
  }

  // Literal IPv6 fast path.
  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) {
    if (preferred_family != AF_UNSPEC && preferred_family != AF_INET6) {
      return false;
    }
    ResolvedAddr r{};
    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&r.addr);
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(ep.port);
    sin6->sin6_addr = v6;
    r.len = static_cast<socklen_t>(sizeof(sockaddr_in6));
    if (!SockAddrToIpPort(reinterpret_cast<const sockaddr*>(&r.addr), r.ip,
                          r.port)) {
      return false;
    }
    out.push_back(std::move(r));
    return true;
  }

  addrinfo hints{};
  hints.ai_family = preferred_family;
  hints.ai_socktype = socktype;
  hints.ai_protocol = (socktype == SOCK_STREAM) ? IPPROTO_TCP : IPPROTO_UDP;

  addrinfo* res = nullptr;
  const std::string port_str = std::to_string(ep.port);
  if (getaddrinfo(clean.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
    return false;
  }

  std::unordered_set<std::string> seen;
  size_t added = 0;
  for (addrinfo* cur = res; cur != nullptr && added < max_addrs;
       cur = cur->ai_next) {
    if (cur->ai_family != AF_INET && cur->ai_family != AF_INET6) continue;
    if (cur->ai_addrlen > sizeof(sockaddr_storage)) continue;
    ResolvedAddr r{};
    std::memcpy(&r.addr, cur->ai_addr, cur->ai_addrlen);
    r.len = static_cast<socklen_t>(cur->ai_addrlen);
    if (!SockAddrToIpPort(reinterpret_cast<const sockaddr*>(&r.addr), r.ip,
                          r.port)) {
      continue;
    }
    if (seen.insert(r.Key()).second) {
      out.push_back(std::move(r));
      ++added;
    }
  }
  freeaddrinfo(res);
  return added > 0;
}

bool BuildBindAddress(int family, const std::string& local_ip,
                      uint16_t local_port, sockaddr_storage& out,
                      socklen_t& out_len) {
  std::memset(&out, 0, sizeof(out));
  const std::string clean = StripBrackets(local_ip);
  if (family == AF_INET) {
    auto* sin = reinterpret_cast<sockaddr_in*>(&out);
    sin->sin_family = AF_INET;
    sin->sin_port = htons(local_port);
    if (clean.empty()) {
      sin->sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, clean.c_str(), &sin->sin_addr) != 1) {
      return false;
    }
    out_len = static_cast<socklen_t>(sizeof(sockaddr_in));
    return true;
  }
  if (family == AF_INET6) {
    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&out);
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(local_port);
    if (clean.empty()) {
      sin6->sin6_addr = in6addr_any;
    } else if (inet_pton(AF_INET6, clean.c_str(), &sin6->sin6_addr) != 1) {
      return false;
    }
    out_len = static_cast<socklen_t>(sizeof(sockaddr_in6));
    return true;
  }
  return false;
}

void ApplyUdpIcmpImmunity(SocketHandle s) {
#ifdef _WIN32
  BOOL new_behavior = FALSE;
  DWORD bytes_returned = 0;
  (void)WSAIoctl(s, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior),
                 nullptr, 0, &bytes_returned, nullptr, nullptr);
#else
  (void)s;
#endif
}

bool IsTransientUdpRecvError(int err) {
#ifdef _WIN32
  return err == WSAECONNRESET || err == WSAENETRESET ||
         err == WSAEHOSTUNREACH || err == WSAENETUNREACH;
#else
  return err == EINTR || err == ECONNREFUSED || err == ECONNRESET ||
         err == EHOSTUNREACH || err == ENETUNREACH;
#endif
}

ScopedSocket CreateBoundUdpSocket(int family, const std::string& local_ip,
                                  uint16_t local_port) {
  sockaddr_storage bind_addr{};
  socklen_t bind_len = 0;
  if (!BuildBindAddress(family, local_ip, local_port, bind_addr, bind_len)) {
    return ScopedSocket{};
  }

  ScopedSocket sock(socket(family, SOCK_DGRAM, IPPROTO_UDP));
  if (!sock.valid() || !SetNonBlocking(sock.get())) {
    return ScopedSocket{};
  }
  ApplyUdpIcmpImmunity(sock.get());

  if (bind(sock.get(), reinterpret_cast<const sockaddr*>(&bind_addr),
           bind_len) != 0) {
    return ScopedSocket{};
  }
  return sock;
}

bool UdpStunExchange(SocketHandle sock, const ResolvedAddr& server,
                     bool change_ip, bool change_port, uint32_t timeout_ms,
                     bool allow_retransmit, const std::atomic<bool>* cancel,
                     StunMappedAddress& out_mapped, std::string& out_from_ip,
                     uint16_t& out_from_port) {
  if (IsCancelled(cancel)) return false;

  const auto tx_id = GenerateTxId();
  const auto req = BuildStunBindingRequest(tx_id, change_ip, change_port);
  if (req.empty()) return false;

  auto send_once = [&]() -> bool {
    const auto sent = sendto(
        sock, reinterpret_cast<const char*>(req.data()),
#ifdef _WIN32
        static_cast<int>(req.size()),
#else
        req.size(),
#endif
        0, reinterpret_cast<const sockaddr*>(&server.addr), server.len);
    return sent >= 0 && static_cast<size_t>(sent) == req.size();
  };

  if (!send_once()) return false;

  using Clock = std::chrono::steady_clock;
  const uint32_t effective_timeout = timeout_ms > 0 ? timeout_ms : 500u;
  const auto start = Clock::now();
  const auto deadline = start + std::chrono::milliseconds(effective_timeout);
  const auto retry_at =
      start + std::chrono::milliseconds(
                  std::max<uint32_t>(40u, effective_timeout / 2));
  bool retransmitted = !allow_retransmit;

  std::array<uint8_t, 1500> recv_buf{};

  while (!IsCancelled(cancel)) {
    const auto now = Clock::now();
    if (now >= deadline) break;

    if (!retransmitted && now >= retry_at) {
      (void)send_once();
      retransmitted = true;
    }

    const auto remaining_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    int64_t wait_ms = std::min<int64_t>(remaining_ms > 0 ? remaining_ms : 1, 50);
    if (!retransmitted && retry_at > now) {
      const auto to_retry_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(retry_at - now)
              .count();
      if (to_retry_ms > 0 && to_retry_ms < wait_ms) {
        wait_ms = to_retry_ms;
      }
    }

    const int ready = PollSocket(sock, POLLIN, static_cast<int>(wait_ms));
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      return false;
    }
    if (ready == 0) continue;

    while (!IsCancelled(cancel)) {
      sockaddr_storage from{};
      socklen_t from_len = static_cast<socklen_t>(sizeof(from));
      const auto n = recvfrom(
          sock, reinterpret_cast<char*>(recv_buf.data()),
#ifdef _WIN32
          static_cast<int>(recv_buf.size()),
#else
          recv_buf.size(),
#endif
          0, reinterpret_cast<sockaddr*>(&from), &from_len);
      if (n < 0) {
        const int err = LastSocketError();
        if (IsWouldBlock(err)) break;
        if (IsTransientUdpRecvError(err)) continue;
        return false;
      }
      if (n == 0) break;

      StunMappedAddress mapped;
      if (ParseStunBindingResponse(recv_buf.data(), static_cast<size_t>(n),
                                   tx_id, mapped)) {
        out_mapped = std::move(mapped);
        out_from_ip.clear();
        out_from_port = 0;
        (void)SockAddrToIpPort(reinterpret_cast<const sockaddr*>(&from),
                               out_from_ip, out_from_port);
        return true;
      }
    }
  }

  return false;
}

bool TcpSendAll(SocketHandle sock, const uint8_t* data, size_t len,
                std::chrono::steady_clock::time_point deadline,
                const std::atomic<bool>* cancel) {
  using Clock = std::chrono::steady_clock;
  size_t sent_total = 0;
  int send_flags = 0;
#ifdef MSG_NOSIGNAL
  send_flags |= MSG_NOSIGNAL;
#endif

  while (sent_total < len && !IsCancelled(cancel)) {
    const auto now = Clock::now();
    if (now >= deadline) return false;

    const auto n = send(
        sock, reinterpret_cast<const char*>(data + sent_total),
#ifdef _WIN32
        static_cast<int>(len - sent_total),
#else
        len - sent_total,
#endif
        send_flags);
    if (n > 0) {
      sent_total += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) return false;

    const int err = LastSocketError();
#ifndef _WIN32
    if (err == EINTR) continue;
#endif
    if (!IsWouldBlock(err)) return false;

    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    const int slice_ms =
        static_cast<int>(std::min<int64_t>(rem_ms > 0 ? rem_ms : 1, 50));
    short revents = 0;
    const int ready = PollSocket(sock, POLLOUT, slice_ms, &revents);
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      return false;
    }
    if (ready > 0 && (revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
        (revents & POLLOUT) == 0) {
      return false;
    }
  }
  return sent_total == len;
}

bool TcpRecvExact(SocketHandle sock, uint8_t* dst, size_t len,
                  std::chrono::steady_clock::time_point deadline,
                  const std::atomic<bool>* cancel) {
  using Clock = std::chrono::steady_clock;
  size_t recvd = 0;

  while (recvd < len && !IsCancelled(cancel)) {
    const auto now = Clock::now();
    if (now >= deadline) return false;

    const auto n = recv(
        sock, reinterpret_cast<char*>(dst + recvd),
#ifdef _WIN32
        static_cast<int>(len - recvd),
#else
        len - recvd,
#endif
        0);
    if (n > 0) {
      recvd += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) return false;  // Peer closed cleanly before full message.

    const int err = LastSocketError();
#ifndef _WIN32
    if (err == EINTR) continue;
#endif
    if (!IsWouldBlock(err)) return false;

    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    const int slice_ms =
        static_cast<int>(std::min<int64_t>(rem_ms > 0 ? rem_ms : 1, 50));
    short revents = 0;
    const int ready = PollSocket(sock, POLLIN, slice_ms, &revents);
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      return false;
    }
    if (ready > 0 && (revents & (POLLERR | POLLNVAL)) != 0 &&
        (revents & POLLIN) == 0) {
      return false;
    }
  }
  return recvd == len;
}

bool TcpStunSingleProbe(const ResolvedAddr& server, const std::string& local_ip,
                        uint16_t bind_local_port,
                        std::chrono::steady_clock::time_point deadline,
                        const std::atomic<bool>* cancel,
                        std::string& out_local_ip, uint16_t& out_local_port,
                        StunMappedAddress& out_mapped) {
  using Clock = std::chrono::steady_clock;
  if (IsCancelled(cancel) || Clock::now() >= deadline) return false;

  const int family = server.addr.ss_family;
  sockaddr_storage bind_addr{};
  socklen_t bind_len = 0;
  if (!BuildBindAddress(family, local_ip, bind_local_port, bind_addr,
                        bind_len)) {
    return false;
  }

  ScopedSocket sock(socket(family, SOCK_STREAM, IPPROTO_TCP));
  if (!sock.valid() || !SetNonBlocking(sock.get())) {
    return false;
  }

  int opt = 1;
  (void)setsockopt(sock.get(), SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&opt), sizeof(opt));
#ifdef SO_REUSEPORT
  (void)setsockopt(sock.get(), SOL_SOCKET, SO_REUSEPORT,
                   reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif
#ifdef SO_NOSIGPIPE
  (void)setsockopt(sock.get(), SOL_SOCKET, SO_NOSIGPIPE,
                   reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif
  (void)setsockopt(sock.get(), IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&opt), sizeof(opt));

  if (bind(sock.get(), reinterpret_cast<const sockaddr*>(&bind_addr),
           bind_len) != 0) {
    return false;
  }

  const int cr = connect(
      sock.get(), reinterpret_cast<const sockaddr*>(&server.addr), server.len);
  if (cr != 0) {
    const int err = LastSocketError();
    if (!IsInProgress(err)) {
      return false;
    }

    bool connected = false;
    while (!IsCancelled(cancel)) {
      const auto now = Clock::now();
      if (now >= deadline) return false;

      const auto rem_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count();
      const int slice_ms =
          static_cast<int>(std::min<int64_t>(rem_ms > 0 ? rem_ms : 1, 50));
      short revents = 0;
      const int ready = PollSocket(sock.get(), POLLOUT, slice_ms, &revents);
      if (ready < 0) {
#ifndef _WIN32
        if (LastSocketError() == EINTR) continue;
#endif
        return false;
      }
      if (ready == 0) continue;

      int so_err = 0;
      socklen_t so_len = static_cast<socklen_t>(sizeof(so_err));
      if (getsockopt(sock.get(), SOL_SOCKET, SO_ERROR,
                     reinterpret_cast<char*>(&so_err), &so_len) != 0 ||
          so_err != 0) {
        return false;
      }
      connected = true;
      break;
    }
    if (!connected) return false;
  }

  sockaddr_storage actual_local{};
  socklen_t actual_len = static_cast<socklen_t>(sizeof(actual_local));
  if (getsockname(sock.get(), reinterpret_cast<sockaddr*>(&actual_local),
                  &actual_len) == 0) {
    (void)SockAddrToIpPort(reinterpret_cast<const sockaddr*>(&actual_local),
                           out_local_ip, out_local_port);
  }

  const auto tx_id = GenerateTxId();
  const auto req = BuildStunBindingRequest(tx_id, false, false);
  if (req.empty() || !TcpSendAll(sock.get(), req.data(), req.size(), deadline,
                                 cancel)) {
    return false;
  }

  std::array<uint8_t, kStunHeaderSize> header{};
  if (!TcpRecvExact(sock.get(), header.data(), header.size(), deadline,
                    cancel)) {
    return false;
  }

  if ((header[0] & 0xC0u) != 0) return false;
  const uint16_t msg_type = ReadBe16(header.data() + 0);
  const uint16_t msg_len = ReadBe16(header.data() + 2);
  const uint32_t cookie = ReadBe32(header.data() + 4);
  if (msg_type != kStunBindingSuccessResponse || cookie != kStunMagicCookie ||
      (msg_len & 3u) != 0 ||
      kStunHeaderSize + static_cast<size_t>(msg_len) > kMaxStunMessageSize) {
    return false;
  }

  std::vector<uint8_t> packet(kStunHeaderSize + msg_len, 0);
  std::memcpy(packet.data(), header.data(), kStunHeaderSize);
  if (msg_len > 0 && !TcpRecvExact(sock.get(), packet.data() + kStunHeaderSize,
                                   msg_len, deadline, cancel)) {
    return false;
  }

  return ParseStunBindingResponse(packet.data(), packet.size(), tx_id,
                                  out_mapped);
}

bool DecodeStunMappedAttribute(const uint8_t* val, size_t val_len, bool is_xor,
                               const uint8_t* packet_header,
                               StunMappedAddress& out) {
  if (!val || val_len < 8) return false;
  const uint8_t family = val[1];
  uint16_t port = ReadBe16(val + 2);
  if (is_xor) {
    port = static_cast<uint16_t>(port ^ static_cast<uint16_t>(kStunMagicCookie >> 16));
  }
  if (port == 0) return false;

  char ip_buf[INET6_ADDRSTRLEN] = {};
  if (family == 0x01u) {
    if (val_len != 8) return false;
    uint8_t ip4[4] = {};
    for (size_t i = 0; i < 4; ++i) {
      ip4[i] = is_xor ? static_cast<uint8_t>(val[4 + i] ^ packet_header[4 + i])
                      : val[4 + i];
    }
    in_addr addr{};
    std::memcpy(&addr, ip4, 4);
    if (inet_ntop(AF_INET, &addr, ip_buf, sizeof(ip_buf)) == nullptr) {
      return false;
    }
    out.ip = ip_buf;
    out.port = port;
    return true;
  }

  if (family == 0x02u) {
    if (val_len != 20) return false;
    uint8_t ip6[16] = {};
    for (size_t i = 0; i < 16; ++i) {
      // RFC 5389 Section 15.2: XOR with magic cookie (bytes 4..7) + tx_id (8..19).
      ip6[i] = is_xor ? static_cast<uint8_t>(val[4 + i] ^ packet_header[4 + i])
                      : val[4 + i];
    }
    in6_addr addr6{};
    std::memcpy(&addr6, ip6, 16);
    if (inet_ntop(AF_INET6, &addr6, ip_buf, sizeof(ip_buf)) == nullptr) {
      return false;
    }
    out.ip = ip_buf;
    out.port = port;
    return true;
  }

  return false;
}

}  // namespace

const char* NatFilterTypeName(NatFilterType type) {
  switch (type) {
    case NatFilterType::FullCone:
      return "full-cone";
    case NatFilterType::Restricted:
      return "restricted";
    case NatFilterType::PortRestricted:
      return "port-restricted";
    case NatFilterType::Unknown:
    default:
      return "unknown";
  }
}

NatFilterType ParseNatFilterType(const std::string& name) {
  const std::string lower = ToLowerTrimmed(name);
  if (lower == "full-cone") return NatFilterType::FullCone;
  if (lower == "restricted") return NatFilterType::Restricted;
  if (lower == "port-restricted") return NatFilterType::PortRestricted;
  return NatFilterType::Unknown;
}

const char* TcpNatTypeName(TcpNatType type) {
  switch (type) {
    case TcpNatType::None:
      return "none";
    case TcpNatType::Cone:
      return "cone";
    case TcpNatType::Symmetric:
      return "symmetric";
    case TcpNatType::Blocked:
      return "blocked";
    case TcpNatType::LinearSymmetric:
      return "linear-symmetric";
    case TcpNatType::Unknown:
    default:
      return "unknown";
  }
}

TcpNatType ParseTcpNatType(const std::string& name) {
  const std::string lower = ToLowerTrimmed(name);
  if (lower == "none") return TcpNatType::None;
  if (lower == "cone") return TcpNatType::Cone;
  if (lower == "symmetric") return TcpNatType::Symmetric;
  if (lower == "blocked") return TcpNatType::Blocked;
  if (lower == "linear-symmetric") return TcpNatType::LinearSymmetric;
  return TcpNatType::Unknown;
}

const char* HairpinStateName(HairpinState state) {
  switch (state) {
    case HairpinState::Supported:
      return "supported";
    case HairpinState::Unsupported:
      return "unsupported";
    case HairpinState::Unknown:
    default:
      return "unknown";
  }
}

std::vector<uint8_t> BuildStunBindingRequest(
    const std::array<uint8_t, 12>& tx_id, bool change_ip, bool change_port) {
  const bool has_change_req = change_ip || change_port;
  const uint16_t attr_bytes = has_change_req ? 8u : 0u;

  std::vector<uint8_t> pkt(kStunHeaderSize + attr_bytes, 0);
  WriteBe16(pkt.data() + 0, kStunBindingRequest);
  WriteBe16(pkt.data() + 2, attr_bytes);
  WriteBe32(pkt.data() + 4, kStunMagicCookie);
  std::memcpy(pkt.data() + 8, tx_id.data(), tx_id.size());

  if (has_change_req) {
    WriteBe16(pkt.data() + 20, kStunAttrChangeRequest);
    WriteBe16(pkt.data() + 22, 4u);
    const uint32_t flags = (change_ip ? 0x04u : 0u) |
                           (change_port ? 0x02u : 0u);
    WriteBe32(pkt.data() + 24, flags);
  }
  return pkt;
}

bool ParseStunBindingResponse(const uint8_t* data, size_t len,
                              const std::array<uint8_t, 12>& expected_tx_id,
                              StunMappedAddress& out) {
  if (!data || len < kStunHeaderSize) return false;
  if (ReadBe16(data + 0) != kStunBindingSuccessResponse) return false;

  const uint16_t msg_len = ReadBe16(data + 2);
  if ((msg_len & 3u) != 0) return false;
  if (static_cast<size_t>(msg_len) > len - kStunHeaderSize) return false;

  if (ReadBe32(data + 4) != kStunMagicCookie) return false;
  if (std::memcmp(data + 8, expected_tx_id.data(), expected_tx_id.size()) != 0) {
    return false;
  }

  const size_t msg_end = kStunHeaderSize + static_cast<size_t>(msg_len);
  size_t offset = kStunHeaderSize;

  StunMappedAddress xor_mapped;
  StunMappedAddress plain_mapped;

  while (offset < msg_end) {
    if (offset + 4 > msg_end) return false;
    const uint16_t attr_type = ReadBe16(data + offset + 0);
    const uint16_t attr_len = ReadBe16(data + offset + 2);
    offset += 4;
    if (attr_len > msg_end - offset) return false;

    const size_t padded_len = (static_cast<size_t>(attr_len) + 3u) & ~size_t(3u);
    if (padded_len > msg_end - offset) return false;

    if (attr_type == kStunAttrXorMappedAddress && !xor_mapped.valid()) {
      StunMappedAddress candidate;
      if (DecodeStunMappedAttribute(data + offset, attr_len, true, data,
                                    candidate)) {
        xor_mapped = std::move(candidate);
      }
    } else if (attr_type == kStunAttrMappedAddress && !plain_mapped.valid()) {
      StunMappedAddress candidate;
      if (DecodeStunMappedAttribute(data + offset, attr_len, false, data,
                                    candidate)) {
        plain_mapped = std::move(candidate);
      }
    }

    offset += padded_len;
  }

  if (xor_mapped.valid()) {
    out = std::move(xor_mapped);
    return true;
  }
  if (plain_mapped.valid()) {
    out = std::move(plain_mapped);
    return true;
  }
  return false;
}

NatFilterProbeResult ProbeNatFilter(const std::vector<StunEndpoint>& servers,
                                    const std::string& local_ip,
                                    uint32_t timeout_ms,
                                    const std::atomic<bool>* cancel) {
  NatFilterProbeResult result;
  if (servers.empty() || IsCancelled(cancel)) return result;

  ScopedWsa wsa;
  if (!wsa.ok()) return result;

  const int local_family = DetectLocalIpFamily(local_ip);
  if (local_family < 0) return result;
  const int preferred_family =
      (local_family == AF_UNSPEC) ? AF_INET : local_family;

  ScopedSocket sock = CreateBoundUdpSocket(preferred_family, local_ip, 0);
  if (!sock.valid()) return result;

  const uint32_t step_timeout = timeout_ms > 0 ? timeout_ms : 600u;
  std::unordered_set<std::string> seen_servers;
  size_t reachable_servers = 0;

  for (const auto& ep : servers) {
    if (reachable_servers >= 3 || IsCancelled(cancel)) break;

    std::vector<ResolvedAddr> resolved;
    if (!ResolveEndpoint(ep, preferred_family, SOCK_DGRAM, resolved, 1)) {
      continue;
    }

    for (const auto& srv : resolved) {
      if (reachable_servers >= 3 || IsCancelled(cancel)) break;
      if (!seen_servers.insert(srv.Key()).second) continue;

      // Step 1: Baseline Binding Request (change_ip=false, change_port=false).
      StunMappedAddress mapped;
      std::string from_ip;
      uint16_t from_port = 0;
      if (!UdpStunExchange(sock.get(), srv, false, false, step_timeout, true,
                           cancel, mapped, from_ip, from_port)) {
        continue;
      }

      ++reachable_servers;
      result.baseline_ok = true;
      if (!result.mapped.valid()) {
        result.mapped = mapped;
      }

      if (IsCancelled(cancel)) break;

      // Step 2: CHANGE-REQUEST (change_ip=true, change_port=true) with 1 retry.
      StunMappedAddress both_mapped;
      std::string both_from_ip;
      uint16_t both_from_port = 0;
      if (UdpStunExchange(sock.get(), srv, true, true, step_timeout, true,
                          cancel, both_mapped, both_from_ip, both_from_port)) {
        const bool ip_changed = (both_from_ip != srv.ip);
        const bool port_changed = (both_from_port != srv.port);
        if (ip_changed || (IsLoopbackSockAddr(srv.addr) && port_changed)) {
          result.change_both_ok = true;
          result.filter = NatFilterType::FullCone;
          return result;
        }
        if (!ip_changed && !port_changed) {
          // Server ignored CHANGE-REQUEST (RFC 5389 only); try next server.
          continue;
        }
        // Non-loopback server only changed port (no secondary IP available).
        result.change_port_ok = true;
        continue;
      }

      if (IsCancelled(cancel)) break;

      // Step 3: CHANGE-REQUEST (change_ip=false, change_port=true) with 1 retry.
      StunMappedAddress port_mapped;
      std::string port_from_ip;
      uint16_t port_from_port = 0;
      if (UdpStunExchange(sock.get(), srv, false, true, step_timeout, true,
                          cancel, port_mapped, port_from_ip, port_from_port)) {
        const bool ip_changed = (port_from_ip != srv.ip);
        const bool port_changed = (port_from_port != srv.port);
        if (port_changed || ip_changed) {
          result.change_port_ok = true;
          result.filter = NatFilterType::Restricted;
          return result;
        }
        // Server ignored CHANGE-REQUEST; move on to next server.
        continue;
      }
    }
  }

  if (result.filter == NatFilterType::Unknown && !IsCancelled(cancel)) {
    if (result.change_port_ok) {
      result.filter = NatFilterType::Restricted;
    } else if (result.baseline_ok) {
      result.filter = NatFilterType::PortRestricted;
    }
  }
  return result;
}

CrossSocketStepResult ProbeCrossSocketStep(
    const std::vector<StunEndpoint>& servers, uint16_t reference_port,
    const std::string& local_ip, uint32_t timeout_ms,
    const std::atomic<bool>* cancel) {
  CrossSocketStepResult result;
  if (servers.empty() || IsCancelled(cancel)) return result;

  ScopedWsa wsa;
  if (!wsa.ok()) return result;

  const int local_family = DetectLocalIpFamily(local_ip);
  if (local_family < 0) return result;
  const int preferred_family =
      (local_family == AF_UNSPEC) ? AF_UNSPEC : local_family;

  std::vector<ResolvedAddr> candidates;
  std::unordered_set<std::string> seen;
  for (const auto& ep : servers) {
    if (IsCancelled(cancel)) return result;
    std::vector<ResolvedAddr> resolved;
    if (!ResolveEndpoint(ep, preferred_family, SOCK_DGRAM, resolved, 1)) {
      continue;
    }
    for (auto& r : resolved) {
      if (seen.insert(r.Key()).second) {
        candidates.push_back(std::move(r));
      }
    }
    if (candidates.size() >= 4) break;
  }
  if (candidates.empty()) return result;

  const uint32_t step_timeout = timeout_ms > 0 ? timeout_ms : 500u;
  const size_t need_sockets = (reference_port != 0) ? 2u : 3u;

  // Keep opened sockets alive until all probes complete so the OS allocates
  // distinct ephemeral local ports instead of reusing a recently closed port.
  std::vector<ScopedSocket> held_sockets;
  held_sockets.reserve(need_sockets);
  bool all_port_preserving = true;

  size_t preferred_server_idx = candidates.size();

  for (size_t s_idx = 0; s_idx < need_sockets; ++s_idx) {
    if (IsCancelled(cancel)) return result;

    bool got_sample = false;
    auto try_server = [&](size_t srv_idx) -> bool {
      const auto& srv = candidates[srv_idx];
      ScopedSocket sock = CreateBoundUdpSocket(srv.addr.ss_family, local_ip, 0);
      if (!sock.valid()) return false;

      uint16_t bound_port = 0;
      sockaddr_storage local_ss{};
      socklen_t local_len = sizeof(local_ss);
      if (getsockname(sock.get(), reinterpret_cast<sockaddr*>(&local_ss),
                      &local_len) == 0) {
        if (local_ss.ss_family == AF_INET) {
          bound_port = ntohs(reinterpret_cast<const sockaddr_in*>(&local_ss)->sin_port);
        } else if (local_ss.ss_family == AF_INET6) {
          bound_port = ntohs(reinterpret_cast<const sockaddr_in6*>(&local_ss)->sin6_port);
        }
      }

      StunMappedAddress mapped;
      std::string from_ip;
      uint16_t from_port = 0;
      if (!UdpStunExchange(sock.get(), srv, false, false, step_timeout, true,
                           cancel, mapped, from_ip, from_port)) {
        return false;
      }
      if (bound_port == 0 || mapped.port != bound_port) {
        all_port_preserving = false;
      }
      result.samples.push_back(std::move(mapped));
      held_sockets.push_back(std::move(sock));
      preferred_server_idx = srv_idx;
      return true;
    };

    if (preferred_server_idx < candidates.size()) {
      got_sample = try_server(preferred_server_idx);
    }
    if (!got_sample) {
      for (size_t i = 0; i < candidates.size() && !IsCancelled(cancel); ++i) {
        if (i == preferred_server_idx) continue;
        if (try_server(i)) {
          got_sample = true;
          break;
        }
      }
    }
    if (!got_sample) {
      return result;
    }
  }

  std::vector<uint16_t> ordered_ports;
  ordered_ports.reserve(need_sockets + (reference_port != 0 ? 1u : 0u));
  if (reference_port != 0) {
    ordered_ports.push_back(reference_port);
  }
  for (const auto& sample : result.samples) {
    ordered_ports.push_back(sample.port);
  }
  if (ordered_ports.size() < 3) {
    return result;
  }

  result.confirmed = true;
  result.port_preserving = !result.samples.empty() && all_port_preserving;

  // Detect multi-egress (different external IPs across sockets).
  const std::string& first_ip = result.samples.front().ip;
  for (size_t i = 1; i < result.samples.size(); ++i) {
    if (result.samples[i].ip != first_ip) {
      result.linear = false;
      result.port_step = 0;
      result.port_jitter = 0;
      return result;
    }
  }

  bool all_pos = true;
  bool all_neg = true;
  int min_abs = 100000;
  int max_abs = 0;

  for (size_t i = 1; i < ordered_ports.size(); ++i) {
    const int d = static_cast<int>(ordered_ports[i]) -
                  static_cast<int>(ordered_ports[i - 1]);
    all_pos &= (d >= 1 && d <= 100);
    all_neg &= (d <= -1 && d >= -100);
    const int ad = std::abs(d);
    if (ad < min_abs) min_abs = ad;
    if (ad > max_abs) max_abs = ad;
  }

  const int jitter = max_abs - min_abs;
  if ((all_pos || all_neg) && jitter <= 4) {
    result.linear = true;
    result.port_step = all_pos ? min_abs : -min_abs;
    result.port_jitter = jitter;
  } else {
    result.linear = false;
    result.port_step = 0;
    result.port_jitter = 0;
  }

  return result;
}

std::optional<StunMappedAddress> RefreshFreshMappedEndpoint(
    const std::vector<StunEndpoint>& servers, const std::string& local_ip,
    uint32_t timeout_ms, const std::atomic<bool>* cancel) {
  if (servers.empty() || IsCancelled(cancel)) return std::nullopt;

  ScopedWsa wsa;
  if (!wsa.ok()) return std::nullopt;

  const int local_family = DetectLocalIpFamily(local_ip);
  if (local_family < 0) return std::nullopt;

  using Clock = std::chrono::steady_clock;
  const uint32_t total_budget = timeout_ms > 0 ? timeout_ms : 450u;
  const auto deadline = Clock::now() + std::chrono::milliseconds(total_budget);

  const size_t max_servers = std::min<size_t>(servers.size(), 2u);
  std::unordered_set<std::string> seen;
  size_t tried = 0;

  for (size_t i = 0; i < servers.size() && tried < max_servers; ++i) {
    if (IsCancelled(cancel)) return std::nullopt;
    const auto now = Clock::now();
    if (now >= deadline) break;

    std::vector<ResolvedAddr> resolved;
    if (!ResolveEndpoint(servers[i], local_family, SOCK_DGRAM, resolved, 1)) {
      continue;
    }

    for (const auto& srv : resolved) {
      if (tried >= max_servers || IsCancelled(cancel)) break;
      if (!seen.insert(srv.Key()).second) continue;

      const auto cur = Clock::now();
      if (cur >= deadline) break;

      const auto rem_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - cur)
              .count();
      const size_t left = max_servers - tried;
      const uint32_t per_server_ms = static_cast<uint32_t>(
          std::max<int64_t>(50, rem_ms / static_cast<int64_t>(left)));
      ++tried;

      ScopedSocket sock = CreateBoundUdpSocket(srv.addr.ss_family, local_ip, 0);
      if (!sock.valid()) continue;

      StunMappedAddress mapped;
      std::string from_ip;
      uint16_t from_port = 0;
      if (UdpStunExchange(sock.get(), srv, false, false, per_server_ms,
                          per_server_ms >= 120u, cancel, mapped, from_ip,
                          from_port)) {
        return mapped;
      }
    }
  }

  return std::nullopt;
}

TcpStunProbeResult ProbeTcpStun(const std::vector<StunEndpoint>& servers,
                                const std::string& local_ip,
                                uint16_t preferred_local_port,
                                uint32_t timeout_ms,
                                const std::atomic<bool>* cancel) {
  TcpStunProbeResult result;
  if (servers.empty() || IsCancelled(cancel)) return result;

  ScopedWsa wsa;
  if (!wsa.ok()) return result;

  const int local_family = DetectLocalIpFamily(local_ip);
  if (local_family < 0) return result;

  std::vector<ResolvedAddr> targets;
  std::unordered_set<std::string> seen_targets;
  for (const auto& ep : servers) {
    if (IsCancelled(cancel)) return result;
    std::vector<ResolvedAddr> resolved;
    if (!ResolveEndpoint(ep, local_family, SOCK_STREAM, resolved, 1)) {
      continue;
    }
    for (auto& r : resolved) {
      if (seen_targets.insert(r.Key()).second) {
        targets.push_back(std::move(r));
      }
    }
    if (targets.size() >= 6) break;
  }

  if (targets.empty()) {
    if (!IsCancelled(cancel)) {
      result.nat_type = TcpNatType::Blocked;
    }
    return result;
  }

  using Clock = std::chrono::steady_clock;
  const uint32_t total_budget = timeout_ms > 0 ? timeout_ms : 1200u;
  const auto total_deadline =
      Clock::now() + std::chrono::milliseconds(total_budget);

  uint16_t selected_local_port = preferred_local_port;
  size_t attempted_servers = 0;
  size_t first_success_target_idx = targets.size();
  std::vector<StunMappedAddress> observed;
  std::unordered_set<std::string> seen_ips;

  for (size_t idx = 0; idx < targets.size(); ++idx) {
    if (result.successful_servers >= 3 || IsCancelled(cancel)) break;
    const auto now = Clock::now();
    if (now >= total_deadline) break;

    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(total_deadline -
                                                              now)
            .count();
    const size_t left = targets.size() - idx;
    const int64_t slice_ms = std::max<int64_t>(
        80, std::min<int64_t>(rem_ms, rem_ms / static_cast<int64_t>(left)));
    const auto srv_deadline =
        std::min(total_deadline, now + std::chrono::milliseconds(slice_ms));

    ++attempted_servers;
    std::string probe_local_ip;
    uint16_t probe_local_port = 0;
    StunMappedAddress mapped;
    if (!TcpStunSingleProbe(targets[idx], local_ip, selected_local_port,
                            srv_deadline, cancel, probe_local_ip,
                            probe_local_port, mapped)) {
      continue;
    }

    if (first_success_target_idx == targets.size()) {
      first_success_target_idx = idx;
    }
    if (selected_local_port == 0 && probe_local_port != 0) {
      selected_local_port = probe_local_port;
    }
    if (result.local_ip.empty() && !probe_local_ip.empty()) {
      result.local_ip = probe_local_ip;
    }
    if (result.local_port == 0 && probe_local_port != 0) {
      result.local_port = probe_local_port;
    }

    ++result.successful_servers;
    if (result.mapped_ip.empty()) {
      result.mapped_ip = mapped.ip;
      result.mapped_port = mapped.port;
      seen_ips.insert(mapped.ip);
    } else if (seen_ips.insert(mapped.ip).second) {
      result.extra_ips.push_back(mapped.ip);
    }
    observed.push_back(std::move(mapped));
  }

  if (result.successful_servers == 0) {
    if (!IsCancelled(cancel) && attempted_servers > 0) {
      result.nat_type = TcpNatType::Blocked;
    } else {
      result.nat_type = TcpNatType::Unknown;
    }
    return result;
  }

  bool all_same_endpoint = true;
  bool all_same_ip = true;
  for (size_t i = 1; i < observed.size(); ++i) {
    if (observed[i].ip != observed[0].ip) {
      all_same_ip = false;
      all_same_endpoint = false;
    } else if (observed[i].port != observed[0].port) {
      all_same_endpoint = false;
    }
  }

  if (all_same_endpoint && !result.local_ip.empty() && result.local_port != 0 &&
      result.mapped_ip == result.local_ip &&
      result.mapped_port == result.local_port &&
      IsPublicAddressForPunch(result.local_ip)) {
    result.nat_type = TcpNatType::None;
    return result;
  }

  if (result.successful_servers >= 2) {
    if (all_same_endpoint) {
      result.nat_type = TcpNatType::Cone;
      return result;
    }

    result.nat_type = TcpNatType::Symmetric;

    if (all_same_ip && !IsCancelled(cancel)) {
      std::vector<uint16_t> ordered_ports;
      ordered_ports.reserve(observed.size() + 1);
      for (const auto& obs : observed) {
        ordered_ports.push_back(obs.port);
      }

      // If only 2 servers responded with the same public IP but different
      // ports, run 1 quick extra TCP STUN query to the first server on a fresh
      // ephemeral local port to collect a 3rd ordered sample when budget allows.
      if (ordered_ports.size() == 2 &&
          first_success_target_idx < targets.size()) {
        const auto now = Clock::now();
        if (now < total_deadline) {
          const auto rem_ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  total_deadline - now)
                  .count();
          if (rem_ms >= 20) {
            const auto extra_deadline =
                std::min(total_deadline,
                         now + std::chrono::milliseconds(
                                   std::min<int64_t>(rem_ms, 350)));
            std::string extra_local_ip;
            uint16_t extra_local_port = 0;
            StunMappedAddress extra_mapped;
            if (TcpStunSingleProbe(targets[first_success_target_idx], local_ip,
                                   0, extra_deadline, cancel, extra_local_ip,
                                   extra_local_port, extra_mapped)) {
              if (extra_mapped.ip == observed[0].ip) {
                ordered_ports.push_back(extra_mapped.port);
              } else {
                all_same_ip = false;
                if (seen_ips.insert(extra_mapped.ip).second) {
                  result.extra_ips.push_back(extra_mapped.ip);
                }
              }
            }
          }
        }
      }

      if (all_same_ip && ordered_ports.size() >= 3) {
        const int32_t d1 = static_cast<int32_t>(ordered_ports[1]) -
                           static_cast<int32_t>(ordered_ports[0]);
        const int32_t d2 = static_cast<int32_t>(ordered_ports[2]) -
                           static_cast<int32_t>(ordered_ports[1]);
        const bool same_sign = (d1 > 0 && d2 > 0) || (d1 < 0 && d2 < 0);
        const int32_t diff = std::abs(d2 - d1);
        const int32_t avg_step = (d1 + d2) / 2;

        if (d1 != 0 && d2 != 0 && same_sign) {
          if (diff <= 4 && std::abs(avg_step) >= 1 &&
              std::abs(avg_step) <= 64) {
            result.nat_type = TcpNatType::LinearSymmetric;
            result.port_step = avg_step;
            result.port_jitter = diff;
            result.mapped_port = ordered_ports.back();
          } else if (std::abs(d1) >= 1 && std::abs(d1) <= 16 &&
                     std::abs(d2) >= 1 && std::abs(d2) <= 64) {
            result.nat_type = TcpNatType::LinearSymmetric;
            result.port_step = (std::abs(d1) <= std::abs(d2)) ? d1 : d2;
            result.port_jitter =
                std::max<int32_t>(2, std::min<int32_t>(diff, 8));
            result.mapped_port = ordered_ports.back();
          }
        }
      }
    }
  } else {
    result.nat_type = TcpNatType::Unknown;
  }

  return result;
}

HairpinProbeResult ProbeNatHairpinning(
    const std::vector<StunEndpoint>& servers, const std::string& local_ip,
    uint32_t timeout_ms, const std::atomic<bool>* cancel) {
  HairpinProbeResult result;
  if (servers.empty() || IsCancelled(cancel)) return result;

  ScopedWsa wsa;
  if (!wsa.ok()) return result;

  const int local_family = DetectLocalIpFamily(local_ip);
  if (local_family < 0 || local_family == AF_INET6) return result;

  ScopedSocket sock = CreateBoundUdpSocket(AF_INET, local_ip, 0);
  if (!sock.valid()) return result;

  std::vector<ResolvedAddr> resolved_servers;
  std::unordered_set<std::string> seen_servers;
  for (const auto& ep : servers) {
    if (IsCancelled(cancel) || resolved_servers.size() >= 3) break;
    std::vector<ResolvedAddr> addrs;
    if (!ResolveEndpoint(ep, AF_INET, SOCK_DGRAM, addrs, 1)) {
      continue;
    }
    for (auto& a : addrs) {
      if (resolved_servers.size() >= 3) break;
      if (seen_servers.insert(a.Key()).second) {
        resolved_servers.push_back(std::move(a));
      }
    }
  }
  if (resolved_servers.empty() || IsCancelled(cancel)) return result;

  using Clock = std::chrono::steady_clock;
  const uint32_t effective_timeout = (timeout_ms > 0) ? timeout_ms : 250u;
  const uint32_t stun_budget_ms = std::min<uint32_t>(effective_timeout, 400u);
  const auto stun_deadline =
      Clock::now() + std::chrono::milliseconds(stun_budget_ms);

  for (size_t i = 0; i < resolved_servers.size() && !IsCancelled(cancel); ++i) {
    const auto now = Clock::now();
    if (now >= stun_deadline) break;
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(stun_deadline -
                                                              now)
            .count();
    if (rem_ms <= 0) break;
    const size_t left = resolved_servers.size() - i;
    const uint32_t per_server_ms = static_cast<uint32_t>(
        std::min<int64_t>(rem_ms, std::max<int64_t>(50, rem_ms /
                                                            static_cast<int64_t>(
                                                                left))));
    StunMappedAddress mapped;
    std::string from_ip;
    uint16_t from_port = 0;
    if (UdpStunExchange(sock.get(), resolved_servers[i], false, false,
                        per_server_ms, per_server_ms >= 100u, cancel, mapped,
                        from_ip, from_port)) {
      result.mapped = std::move(mapped);
      break;
    }
  }

  if (!result.mapped.valid() || IsCancelled(cancel)) {
    return result;
  }

  sockaddr_in target_addr{};
  target_addr.sin_family = AF_INET;
  target_addr.sin_port = htons(result.mapped.port);
  if (inet_pton(AF_INET, result.mapped.ip.c_str(), &target_addr.sin_addr) !=
      1) {
    return result;
  }

  const auto payload = GenerateHairpinPayload();
  auto send_probe = [&]() -> bool {
    const auto sent = sendto(
        sock.get(), reinterpret_cast<const char*>(payload.data()),
#ifdef _WIN32
        static_cast<int>(payload.size()),
#else
        payload.size(),
#endif
        0, reinterpret_cast<const sockaddr*>(&target_addr),
        static_cast<socklen_t>(sizeof(target_addr)));
    return sent >= 0 && static_cast<size_t>(sent) == payload.size();
  };

  const auto hairpin_start = Clock::now();
  const auto hairpin_deadline =
      hairpin_start + std::chrono::milliseconds(effective_timeout);
  const auto second_send_at = hairpin_start + std::chrono::milliseconds(25);

  (void)send_probe();
  bool sent_second = false;

  std::array<uint8_t, 1500> recv_buf{};
  while (!IsCancelled(cancel)) {
    const auto now = Clock::now();
    if (now >= hairpin_deadline) break;

    if (!sent_second && now >= second_send_at) {
      (void)send_probe();
      sent_second = true;
    }

    const auto after_send = Clock::now();
    if (after_send >= hairpin_deadline) break;

    auto wake_at = hairpin_deadline;
    if (!sent_second && second_send_at < wake_at) {
      wake_at = second_send_at;
    }
    const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            wake_at - after_send)
                            .count();
    const int wait_ms =
        static_cast<int>(std::min<int64_t>(std::max<int64_t>(rem_ms, 1), 25));

    const int ready = PollSocket(sock.get(), POLLIN, wait_ms);
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      break;
    }
    if (ready == 0) continue;

    while (!IsCancelled(cancel)) {
      sockaddr_storage from{};
      socklen_t from_len = static_cast<socklen_t>(sizeof(from));
      const auto n = recvfrom(
          sock.get(), reinterpret_cast<char*>(recv_buf.data()),
#ifdef _WIN32
          static_cast<int>(recv_buf.size()),
#else
          recv_buf.size(),
#endif
          0, reinterpret_cast<sockaddr*>(&from), &from_len);
      if (n < 0) {
        const int err = LastSocketError();
        if (IsWouldBlock(err)) break;
        if (IsTransientUdpRecvError(err)) continue;
        break;
      }
      if (static_cast<size_t>(n) == payload.size() &&
          std::memcmp(recv_buf.data(), payload.data(), payload.size()) == 0) {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - hairpin_start)
                .count();
        result.state = HairpinState::Supported;
        result.rtt_ms =
            static_cast<uint32_t>(std::max<int64_t>(0, elapsed));
        return result;
      }
    }
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           Clock::now() - hairpin_start)
                           .count();
  result.rtt_ms = static_cast<uint32_t>(std::max<int64_t>(0, elapsed));
  if (!IsCancelled(cancel)) {
    result.state = HairpinState::Unsupported;
  }
  return result;
}

ConcurrentStunProbeResult ProbeStunConcurrent(
    const std::vector<StunEndpoint>& servers, const std::string& local_ip,
    uint32_t timeout_ms, size_t enough_servers,
    const std::atomic<bool>* cancel) {
  using Clock = std::chrono::steady_clock;
  const auto probe_start = Clock::now();
  ConcurrentStunProbeResult result;

  auto finish = [&]() -> ConcurrentStunProbeResult {
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() -
                                                              probe_start)
            .count();
    result.elapsed_ms = static_cast<uint32_t>(std::max<int64_t>(0, elapsed));
    return result;
  };

  if (servers.empty() || IsCancelled(cancel)) return finish();

  ScopedWsa wsa;
  if (!wsa.ok()) return finish();

  const int local_family = DetectLocalIpFamily(local_ip);
  if (local_family < 0) return finish();

  struct ConcurrentTarget {
    StunEndpoint endpoint;
    ResolvedAddr resolved;
    bool responded = false;
    size_t next_try = 0;
  };

  constexpr size_t kMaxServers = 8;
  constexpr size_t kMaxTries = 3;
  constexpr uint32_t kTryDelaysMs[kMaxTries] = {0u, 100u, 200u};

  int socket_family = local_family;
  std::vector<ConcurrentTarget> targets;
  targets.reserve(kMaxServers);
  std::unordered_set<std::string> seen_targets;

  for (const auto& ep : servers) {
    if (targets.size() >= kMaxServers || IsCancelled(cancel)) break;
    std::vector<ResolvedAddr> resolved;
    if (!ResolveEndpoint(ep, socket_family, SOCK_DGRAM, resolved, 1)) {
      continue;
    }
    for (auto& r : resolved) {
      if (targets.size() >= kMaxServers) break;
      if (socket_family == AF_UNSPEC) {
        socket_family = r.addr.ss_family;
      } else if (r.addr.ss_family != socket_family) {
        continue;
      }
      if (!seen_targets.insert(r.Key()).second) continue;
      ConcurrentTarget ct;
      ct.endpoint = ep;
      ct.resolved = std::move(r);
      targets.push_back(std::move(ct));
    }
  }

  if (targets.empty() || socket_family == AF_UNSPEC || IsCancelled(cancel)) {
    return finish();
  }

  ScopedSocket sock = CreateBoundUdpSocket(socket_family, local_ip, 0);
  if (!sock.valid()) return finish();

  struct TxIdHash {
    size_t operator()(const std::array<uint8_t, 12>& tx) const noexcept {
      uint64_t h1 = 14695981039346656037ULL;
      for (uint8_t b : tx) {
        h1 ^= static_cast<uint64_t>(b);
        h1 *= 1099511628211ULL;
      }
      return static_cast<size_t>(h1);
    }
  };

  struct InFlightProbe {
    size_t target_idx = 0;
    Clock::time_point sent_at;
  };

  std::unordered_map<std::array<uint8_t, 12>, InFlightProbe, TxIdHash>
      in_flight;
  in_flight.reserve(targets.size() * kMaxTries);

  const uint32_t effective_timeout = timeout_ms > 0 ? timeout_ms : 1500u;
  const size_t effective_enough =
      (enough_servers == 0) ? targets.size()
                            : std::min(enough_servers, targets.size());

  const auto loop_start = Clock::now();
  auto deadline = loop_start + std::chrono::milliseconds(effective_timeout);
  bool early_stop_armed = false;
  size_t distinct_responded = 0;
  uint32_t max_observed_rtt_ms = 0;
  uint32_t seq_counter = 0;

  std::array<uint8_t, 1500> recv_buf{};

  while (!IsCancelled(cancel)) {
    const auto now = Clock::now();
    if (now >= deadline || distinct_responded >= targets.size()) break;

    // Transmit any scheduled staggered probes whose send time has arrived.
    auto next_send_at = deadline;
    for (size_t i = 0; i < targets.size(); ++i) {
      auto& t = targets[i];
      if (t.responded || t.next_try >= kMaxTries) continue;
      const auto scheduled_at =
          loop_start + std::chrono::milliseconds(kTryDelaysMs[t.next_try]);
      if (now >= scheduled_at) {
        const auto tx_id = GenerateTxId();
        const auto req = BuildStunBindingRequest(tx_id, false, false);
        const auto send_time = Clock::now();
        if (!req.empty()) {
          const auto sent = sendto(
              sock.get(), reinterpret_cast<const char*>(req.data()),
#ifdef _WIN32
              static_cast<int>(req.size()),
#else
              req.size(),
#endif
              0, reinterpret_cast<const sockaddr*>(&t.resolved.addr),
              t.resolved.len);
          if (sent >= 0 && static_cast<size_t>(sent) == req.size()) {
            in_flight.emplace(tx_id, InFlightProbe{i, send_time});
          }
        }
        ++t.next_try;
        if (t.next_try < kMaxTries) {
          const auto following_at =
              loop_start + std::chrono::milliseconds(kTryDelaysMs[t.next_try]);
          if (following_at < next_send_at) next_send_at = following_at;
        }
      } else if (scheduled_at < next_send_at) {
        next_send_at = scheduled_at;
      }
    }

    const auto after_send = Clock::now();
    if (after_send >= deadline) break;

    const auto wake_target = std::min(deadline, next_send_at);
    const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            wake_target - after_send)
                            .count();
    const int wait_ms =
        static_cast<int>(std::min<int64_t>(std::max<int64_t>(rem_ms, 1), 50));

    const int ready = PollSocket(sock.get(), POLLIN, wait_ms);
    if (ready < 0) {
#ifndef _WIN32
      if (LastSocketError() == EINTR) continue;
#endif
      break;
    }
    if (ready == 0) continue;

    while (!IsCancelled(cancel)) {
      sockaddr_storage from{};
      socklen_t from_len = static_cast<socklen_t>(sizeof(from));
      const auto n = recvfrom(
          sock.get(), reinterpret_cast<char*>(recv_buf.data()),
#ifdef _WIN32
          static_cast<int>(recv_buf.size()),
#else
          recv_buf.size(),
#endif
          0, reinterpret_cast<sockaddr*>(&from), &from_len);
      if (n < 0) {
        const int err = LastSocketError();
        if (IsWouldBlock(err)) break;
        if (IsTransientUdpRecvError(err)) continue;
        break;
      }
      if (static_cast<size_t>(n) < kStunHeaderSize) continue;

      std::array<uint8_t, 12> resp_tx_id{};
      std::memcpy(resp_tx_id.data(), recv_buf.data() + 8, resp_tx_id.size());
      const auto it = in_flight.find(resp_tx_id);
      if (it == in_flight.end()) continue;

      StunMappedAddress mapped;
      if (!ParseStunBindingResponse(recv_buf.data(), static_cast<size_t>(n),
                                    resp_tx_id, mapped)) {
        continue;
      }

      const size_t target_idx = it->second.target_idx;
      const auto sent_at = it->second.sent_at;
      in_flight.erase(it);

      if (targets[target_idx].responded) continue;
      targets[target_idx].responded = true;
      ++distinct_responded;

      const auto recv_time = Clock::now();
      const auto rtt = std::chrono::duration_cast<std::chrono::milliseconds>(
                           recv_time - sent_at)
                           .count();
      const uint32_t rtt_ms = static_cast<uint32_t>(std::max<int64_t>(0, rtt));
      if (rtt_ms > max_observed_rtt_ms) {
        max_observed_rtt_ms = rtt_ms;
      }

      StunServerObservation obs;
      obs.server = targets[target_idx].endpoint;
      obs.server_ip = targets[target_idx].resolved.ip;
      obs.mapped = std::move(mapped);
      obs.rtt_ms = rtt_ms;
      obs.sequence = ++seq_counter;
      result.observations.push_back(std::move(obs));

      if (distinct_responded >= targets.size()) {
        break;
      }
      if (!early_stop_armed && distinct_responded >= effective_enough) {
        const uint32_t tail_ms = std::clamp<uint32_t>(
            max_observed_rtt_ms * 2u, 50u, 300u);
        const auto early_deadline =
            recv_time + std::chrono::milliseconds(tail_ms);
        if (early_deadline < deadline) {
          deadline = early_deadline;
        }
        early_stop_armed = true;
      }
    }
  }

  result.udp_reachable = !result.observations.empty();
  if (!result.observations.empty()) {
    size_t best_idx = 0;
    for (size_t i = 1; i < result.observations.size(); ++i) {
      if (result.observations[i].rtt_ms < result.observations[best_idx].rtt_ms) {
        best_idx = i;
      }
      if (result.observations[i].mapped.ip !=
              result.observations[0].mapped.ip ||
          result.observations[i].mapped.port !=
              result.observations[0].mapped.port) {
        result.mapping_varies_by_dest = true;
      }
    }

    result.best_mapped = result.observations[best_idx].mapped;

    auto make_mapped_key = [](const StunMappedAddress& m) {
      return m.ip + "#" + std::to_string(m.port);
    };

    std::unordered_map<std::string, size_t> counts;
    std::vector<StunMappedAddress> unique_in_order;
    for (const auto& obs : result.observations) {
      const std::string key = make_mapped_key(obs.mapped);
      auto [it, inserted] = counts.emplace(key, 0u);
      if (inserted) {
        unique_in_order.push_back(obs.mapped);
      }
      ++it->second;
    }

    const std::string best_key = make_mapped_key(result.best_mapped);
    result.stable_mapped.push_back(result.best_mapped);
    for (const auto& m : unique_in_order) {
      const std::string key = make_mapped_key(m);
      if (key == best_key) continue;
      if (counts[key] > 1u) {
        result.stable_mapped.push_back(m);
      }
    }

    std::unordered_set<std::string> seen_ips;
    seen_ips.insert(result.best_mapped.ip);
    for (const auto& obs : result.observations) {
      if (result.extra_ips.size() >= 3u) break;
      if (obs.mapped.ip.empty()) continue;
      if (!IsPublicAddressForPunch(obs.mapped.ip)) continue;
      if (seen_ips.insert(obs.mapped.ip).second) {
        result.extra_ips.push_back(obs.mapped.ip);
      }
    }
  }

  return finish();
}

const char* CaptivePortalStateName(CaptivePortalState state) {
  switch (state) {
    case CaptivePortalState::Clear:
      return "clear";
    case CaptivePortalState::Detected:
      return "detected";
    case CaptivePortalState::Unknown:
    default:
      return "unknown";
  }
}

std::vector<CaptivePortalProbeTarget> DefaultCaptivePortalTargets() {
  return {
      {"connect.rom.miui.com", 80, "/generate_204"},
      {"connectivitycheck.gstatic.com", 80, "/generate_204"},
  };
}

namespace {

bool ParseHttpStatusCode(const std::string& status_line, int& out_status) {
  if (status_line.compare(0, 5, "HTTP/") != 0) return false;
  const size_t sp = status_line.find(' ');
  if (sp == std::string::npos) return false;
  size_t pos = sp;
  while (pos < status_line.size() && status_line[pos] == ' ') ++pos;
  if (pos + 3 > status_line.size()) return false;
  if (!std::isdigit(static_cast<unsigned char>(status_line[pos])) ||
      !std::isdigit(static_cast<unsigned char>(status_line[pos + 1])) ||
      !std::isdigit(static_cast<unsigned char>(status_line[pos + 2]))) {
    return false;
  }
  out_status = (status_line[pos] - '0') * 100 +
               (status_line[pos + 1] - '0') * 10 +
               (status_line[pos + 2] - '0');
  return out_status >= 100 && out_status <= 599;
}

bool FindHttpHeaderEnd(const std::string& buf, size_t& out_hdr_end,
                       size_t& out_body_start) {
  const size_t crlfcrlf = buf.find("\r\n\r\n");
  const size_t lflf = buf.find("\n\n");
  if (crlfcrlf == std::string::npos && lflf == std::string::npos) {
    return false;
  }
  if (crlfcrlf != std::string::npos &&
      (lflf == std::string::npos || crlfcrlf < lflf)) {
    out_hdr_end = crlfcrlf;
    out_body_start = crlfcrlf + 4;
  } else {
    out_hdr_end = lflf;
    out_body_start = lflf + 2;
  }
  return true;
}

bool IsRedirectStatus(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 ||
         status == 308;
}

bool ProbeSingleCaptivePortalTarget(
    const CaptivePortalProbeTarget& target,
    std::chrono::steady_clock::time_point deadline,
    const std::atomic<bool>* cancel, CaptivePortalProbeResult& out) {
  using Clock = std::chrono::steady_clock;
  if (IsCancelled(cancel) || Clock::now() >= deadline) return false;
  if (target.host.empty() || target.port == 0) return false;

  std::vector<ResolvedAddr> addrs;
  StunEndpoint ep{target.host, target.port};
  if (!ResolveEndpoint(ep, AF_UNSPEC, SOCK_STREAM, addrs, 2)) {
    return false;
  }

  for (const auto& addr : addrs) {
    if (IsCancelled(cancel) || Clock::now() >= deadline) return false;

    ScopedSocket sock(socket(addr.addr.ss_family, SOCK_STREAM, IPPROTO_TCP));
    if (!sock.valid() || !SetNonBlocking(sock.get())) {
      continue;
    }

    int opt = 1;
#ifdef SO_NOSIGPIPE
    (void)setsockopt(sock.get(), SOL_SOCKET, SO_NOSIGPIPE,
                     reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif
    (void)setsockopt(sock.get(), IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&opt), sizeof(opt));

    const int cr = connect(
        sock.get(), reinterpret_cast<const sockaddr*>(&addr.addr), addr.len);
    if (cr != 0) {
      const int err = LastSocketError();
      if (!IsInProgress(err)) continue;

      bool connected = false;
      while (!IsCancelled(cancel)) {
        const auto now = Clock::now();
        if (now >= deadline) return false;
        const auto rem_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                  now)
                .count();
        const int slice_ms = static_cast<int>(
            std::min<int64_t>(std::max<int64_t>(rem_ms, 1), 50));
        short revents = 0;
        const int ready = PollSocket(sock.get(), POLLOUT, slice_ms, &revents);
        if (ready < 0) {
#ifndef _WIN32
          if (LastSocketError() == EINTR) continue;
#endif
          break;
        }
        if (ready == 0) continue;

        int so_err = 0;
        socklen_t so_len = static_cast<socklen_t>(sizeof(so_err));
        if (getsockopt(sock.get(), SOL_SOCKET, SO_ERROR,
                       reinterpret_cast<char*>(&so_err), &so_len) != 0 ||
            so_err != 0) {
          break;
        }
        connected = true;
        break;
      }
      if (!connected) continue;
    }

    const std::string clean_host = StripBrackets(target.host);
    const std::string host_header =
        (clean_host.find(':') != std::string::npos ? ("[" + clean_host + "]")
                                                   : clean_host) +
        (target.port == 80 ? std::string()
                           : (":" + std::to_string(target.port)));
    std::string path = target.path.empty() ? "/" : target.path;
    if (path[0] != '/') path.insert(path.begin(), '/');

    const std::string req = "GET " + path + " HTTP/1.1\r\nHost: " +
                            host_header + "\r\nConnection: close\r\n\r\n";
    if (!TcpSendAll(sock.get(), reinterpret_cast<const uint8_t*>(req.data()),
                    req.size(), deadline, cancel)) {
      continue;
    }

    constexpr size_t kMaxHttpRead = 4096;
    std::string resp;
    resp.reserve(1024);

    bool headers_parsed = false;
    size_t body_start = 0;
    int http_status = 0;
    std::string location;
    bool has_content_length = false;
    size_t content_length = 0;
    bool peer_closed = false;

    while (!IsCancelled(cancel) && resp.size() < kMaxHttpRead) {
      const auto now = Clock::now();
      if (now >= deadline) break;

      char tmp[512];
      const size_t to_read =
          std::min<size_t>(sizeof(tmp), kMaxHttpRead - resp.size());
      const auto n = recv(sock.get(), tmp,
#ifdef _WIN32
                          static_cast<int>(to_read),
#else
                          to_read,
#endif
                          0);
      if (n > 0) {
        resp.append(tmp, static_cast<size_t>(n));
      } else if (n == 0) {
        peer_closed = true;
      } else {
        const int err = LastSocketError();
#ifndef _WIN32
        if (err == EINTR) continue;
#endif
        if (!IsWouldBlock(err)) {
          peer_closed = true;
        } else {
          const auto rem_ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                    now)
                  .count();
          const int slice_ms = static_cast<int>(
              std::min<int64_t>(std::max<int64_t>(rem_ms, 1), 50));
          short revents = 0;
          const int ready = PollSocket(sock.get(), POLLIN, slice_ms, &revents);
          if (ready < 0) {
#ifndef _WIN32
            if (LastSocketError() == EINTR) continue;
#endif
            peer_closed = true;
          } else if (ready > 0 &&
                     (revents & (POLLERR | POLLNVAL)) != 0 &&
                     (revents & POLLIN) == 0) {
            peer_closed = true;
          }
          if (!peer_closed) continue;
        }
      }

      if (!headers_parsed) {
        size_t hdr_end = 0;
        if (FindHttpHeaderEnd(resp, hdr_end, body_start)) {
          headers_parsed = true;
          const std::string header_block = resp.substr(0, hdr_end);
          size_t line_start = 0;
          bool first_line = true;
          while (line_start <= header_block.size()) {
            size_t nl = header_block.find('\n', line_start);
            std::string line = (nl == std::string::npos)
                                   ? header_block.substr(line_start)
                                   : header_block.substr(line_start,
                                                         nl - line_start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (first_line) {
              first_line = false;
              if (!ParseHttpStatusCode(line, http_status)) {
                http_status = 0;
                break;
              }
            } else {
              const size_t colon = line.find(':');
              if (colon != std::string::npos) {
                const std::string name = ToLowerTrimmed(line.substr(0, colon));
                const std::string value =
                    TrimIceWhitespace(line.substr(colon + 1));
                if (name == "location" && location.empty()) {
                  location = value;
                } else if (name == "content-length" && !value.empty()) {
                  char* end_ptr = nullptr;
                  const unsigned long long parsed =
                      std::strtoull(value.c_str(), &end_ptr, 10);
                  if (end_ptr != value.c_str() && *end_ptr == '\0') {
                    has_content_length = true;
                    content_length = static_cast<size_t>(parsed);
                  }
                }
              }
            }
            if (nl == std::string::npos) break;
            line_start = nl + 1;
          }
        }
      }

      if (headers_parsed) {
        if (http_status == 204) {
          out.state = CaptivePortalState::Clear;
          out.http_status = 204;
          out.redirect_location.clear();
          out.detail = "http-204-clear";
          return true;
        }
        if (IsRedirectStatus(http_status)) {
          out.state = CaptivePortalState::Detected;
          out.http_status = http_status;
          out.redirect_location = location;
          out.detail = "http-redirect";
          return true;
        }
        if (http_status == 200) {
          const size_t body_bytes =
              resp.size() > body_start ? (resp.size() - body_start) : 0u;
          if (body_bytes > 0 || (has_content_length && content_length > 0)) {
            out.state = CaptivePortalState::Detected;
            out.http_status = 200;
            out.redirect_location.clear();
            out.detail = "http-200-body";
            return true;
          }
          if (has_content_length && content_length == 0) {
            out.http_status = 200;
            out.detail = "http-200-empty";
            break;
          }
        } else if (http_status != 0) {
          out.http_status = http_status;
          out.detail = "http-unexpected-status";
          break;
        } else {
          break;
        }
      }

      if (peer_closed) break;
    }
  }

  return false;
}

}  // namespace

CaptivePortalProbeResult ProbeCaptivePortal(
    const std::vector<CaptivePortalProbeTarget>& targets, uint32_t timeout_ms,
    const std::atomic<bool>* cancel) {
  CaptivePortalProbeResult result;
  if (IsCancelled(cancel)) return result;

  ScopedWsa wsa;
  if (!wsa.ok()) return result;

  const auto effective_targets =
      targets.empty() ? DefaultCaptivePortalTargets() : targets;
  if (effective_targets.empty()) return result;

  using Clock = std::chrono::steady_clock;
  const uint32_t total_budget = timeout_ms > 0 ? timeout_ms : 1500u;
  const auto total_deadline =
      Clock::now() + std::chrono::milliseconds(total_budget);

  for (size_t i = 0; i < effective_targets.size(); ++i) {
    if (IsCancelled(cancel)) break;
    const auto now = Clock::now();
    if (now >= total_deadline) break;

    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(total_deadline -
                                                              now)
            .count();
    const size_t left = effective_targets.size() - i;
    const int64_t slice_ms = std::max<int64_t>(
        100, std::min<int64_t>(rem_ms, rem_ms / static_cast<int64_t>(left)));
    const auto target_deadline =
        std::min(total_deadline, now + std::chrono::milliseconds(slice_ms));

    CaptivePortalProbeResult single;
    if (ProbeSingleCaptivePortalTarget(effective_targets[i], target_deadline,
                                       cancel, single)) {
      return single;
    }
    if (result.http_status == 0 && single.http_status != 0) {
      result.http_status = single.http_status;
      result.detail = single.detail;
    }
  }

  return result;
}

// ---------------------------------------------------------------------------
// Cross-platform Unprivileged NAT Depth Calibration (ICMP Time-Exceeded)
// ---------------------------------------------------------------------------

namespace {

bool IsIpv4Literal(const std::string& ip) {
  if (ip.empty()) return false;
  in_addr addr{};
  return inet_pton(AF_INET, ip.c_str(), &addr) == 1;
}

bool IsLoopbackIpv4(const std::string& ip) {
  return ip.rfind("127.", 0) == 0;
}

#if defined(__APPLE__)
uint16_t IcmpChecksum(const uint8_t* data, size_t len) {
  uint32_t sum = 0;
  size_t i = 0;
  while (i + 1 < len) {
    sum += (static_cast<uint32_t>(data[i]) << 8) | data[i + 1];
    i += 2;
  }
  if (i < len) sum += static_cast<uint32_t>(data[i]) << 8;
  while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
  return static_cast<uint16_t>(~sum & 0xffffu);
}
#endif

}  // namespace

NatDepthProbeResult ComputeNatDepthFromHops(
    const std::vector<std::string>& hop_ips) {
  NatDepthProbeResult res;
  res.hop_ips = hop_ips;
  uint8_t last_non_public_hop = 0;
  for (size_t i = 0; i < hop_ips.size() && i < 15; ++i) {
    const std::string& ip = hop_ips[i];
    if (!IsIpv4Literal(ip) || IsLoopbackIpv4(ip)) continue;
    if (IsPublicIpv4ForPrediction(ip)) {
      break;
    }
    last_non_public_hop = static_cast<uint8_t>(i + 1);
  }
  if (last_non_public_hop > 0) {
    res.nat_hops = last_non_public_hop;
    res.double_nat = (last_non_public_hop >= 2);
    res.recommended_low_ttl =
        static_cast<uint8_t>(std::clamp<int>(last_non_public_hop + 1, 2, 10));
  }
  return res;
}

NatDepthProbeResult ProbeNatDepth(
    const std::vector<StunEndpoint>& servers,
    const std::string& local_ip,
    uint8_t max_hops,
    uint32_t timeout_ms,
    const std::atomic<bool>* cancel) {
  NatDepthProbeResult empty_res;
  if (servers.empty() || max_hops == 0 || IsCancelled(cancel)) return empty_res;
  const uint8_t bounded_hops = std::clamp<uint8_t>(max_hops, 1, 8);
  const uint32_t total_budget = timeout_ms > 0 ? timeout_ms : 450u;

  ScopedWsa wsa;
  if (!wsa.ok()) return empty_res;

  // Resolve the first public IPv4 target from our STUN endpoints.
  ResolvedAddr target{};
  bool have_target = false;
  for (const auto& ep : servers) {
    if (IsCancelled(cancel)) return empty_res;
    std::vector<ResolvedAddr> resolved;
    if (!ResolveEndpoint(ep, AF_INET, SOCK_DGRAM, resolved, 1)) continue;
    for (const auto& r : resolved) {
      if (r.addr.ss_family == AF_INET) {
        target = r;
        have_target = true;
        break;
      }
    }
    if (have_target) break;
  }
  if (!have_target) return empty_res;

  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::milliseconds(total_budget);
  std::vector<std::string> hops(bounded_hops);

#if defined(__linux__)
  ScopedSocket sock = CreateBoundUdpSocket(AF_INET, local_ip, 0);
  if (!sock.valid()) return empty_res;
  int recverr = 1;
  if (setsockopt(sock.get(), IPPROTO_IP, IP_RECVERR, &recverr,
                 sizeof(recverr)) != 0) {
    return empty_res;
  }
  const uint8_t probe_bytes[12] = {0x7a, 0x11, 0x4d, 0x52, 0x4e, 0x44,
                                   0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
  for (uint8_t ttl = 1; ttl <= bounded_hops; ++ttl) {
    if (IsCancelled(cancel)) break;
    const auto now = Clock::now();
    if (now >= deadline) break;
    const int64_t rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    const uint8_t left = static_cast<uint8_t>(bounded_hops - ttl + 1);
    const int hop_wait_ms = static_cast<int>(
        std::clamp<int64_t>(rem_ms / left, 35, 160));

    int ttl_val = static_cast<int>(ttl);
    if (setsockopt(sock.get(), IPPROTO_IP, IP_TTL, &ttl_val,
                   sizeof(ttl_val)) != 0) {
      break;
    }
    sockaddr_in dst = *reinterpret_cast<const sockaddr_in*>(&target.addr);
    dst.sin_port = htons(static_cast<uint16_t>(33434u + ttl));
    (void)sendto(sock.get(), probe_bytes, sizeof(probe_bytes), 0,
                 reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));

    const auto hop_deadline =
        Clock::now() + std::chrono::milliseconds(hop_wait_ms);
    bool reached_public = false;
    while (!IsCancelled(cancel)) {
      const auto cur = Clock::now();
      if (cur >= hop_deadline) break;
      const int wait = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              hop_deadline - cur)
              .count());
      pollfd pfd{};
      pfd.fd = sock.get();
      pfd.events = POLLERR | POLLIN;
      const int pr = poll(&pfd, 1, std::max(1, wait));
      if (pr <= 0) break;
      if (pfd.revents & POLLERR) {
        uint8_t err_data[64] = {};
        uint8_t cbuf[512] = {};
        iovec iov{};
        iov.iov_base = err_data;
        iov.iov_len = sizeof(err_data);
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        const ssize_t rn = recvmsg(sock.get(), &msg, MSG_ERRQUEUE);
        if (rn < 0) break;
        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&msg, cmsg)) {
          if (cmsg->cmsg_level == IPPROTO_IP &&
              cmsg->cmsg_type == IP_RECVERR) {
            const auto* ee =
                reinterpret_cast<const sock_extended_err*>(CMSG_DATA(cmsg));
            if (ee->ee_origin == SO_EE_ORIGIN_ICMP) {
              const auto* off =
                  reinterpret_cast<const sockaddr_in*>(SO_EE_OFFENDER(ee));
              char ip_buf[INET_ADDRSTRLEN] = {};
              if (off && off->sin_family == AF_INET &&
                  inet_ntop(AF_INET, &off->sin_addr, ip_buf, sizeof(ip_buf))) {
                hops[ttl - 1] = ip_buf;
                if (IsPublicIpv4ForPrediction(hops[ttl - 1]) ||
                    ee->ee_type == 3) {
                  reached_public = true;
                }
              }
            }
          }
        }
        if (!hops[ttl - 1].empty()) break;
      } else if (pfd.revents & POLLIN) {
        uint8_t drain[64];
        (void)recv(sock.get(), drain, sizeof(drain), 0);
        reached_public = true;
        break;
      }
    }
    if (reached_public) break;
  }
#elif defined(__APPLE__)
  int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
  if (fd < 0) return empty_res;
  ScopedSocket sock(fd);
  SetNonBlocking(sock.get());
  if (!local_ip.empty() && IsIpv4Literal(local_ip)) {
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    if (inet_pton(AF_INET, local_ip.c_str(), &bind_addr.sin_addr) == 1) {
      (void)::bind(sock.get(), reinterpret_cast<const sockaddr*>(&bind_addr),
                   sizeof(bind_addr));
    }
  }
  const uint16_t echo_ident =
      static_cast<uint16_t>(::getpid() & 0xffffu);
  for (uint8_t ttl = 1; ttl <= bounded_hops; ++ttl) {
    if (IsCancelled(cancel)) break;
    const auto now = Clock::now();
    if (now >= deadline) break;
    const int64_t rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    const uint8_t left = static_cast<uint8_t>(bounded_hops - ttl + 1);
    const int hop_wait_ms = static_cast<int>(
        std::clamp<int64_t>(rem_ms / left, 35, 160));

    int ttl_val = static_cast<int>(ttl);
    if (setsockopt(sock.get(), IPPROTO_IP, IP_TTL, &ttl_val,
                   sizeof(ttl_val)) != 0) {
      break;
    }
    uint8_t pkt[16] = {};
    pkt[0] = 8;  // ICMP Echo Request
    pkt[1] = 0;
    pkt[4] = static_cast<uint8_t>(echo_ident >> 8);
    pkt[5] = static_cast<uint8_t>(echo_ident & 0xffu);
    pkt[6] = 0;
    pkt[7] = ttl;
    const uint16_t csum = IcmpChecksum(pkt, sizeof(pkt));
    pkt[2] = static_cast<uint8_t>(csum >> 8);
    pkt[3] = static_cast<uint8_t>(csum & 0xffu);

    sockaddr_in dst = *reinterpret_cast<const sockaddr_in*>(&target.addr);
    dst.sin_port = 0;
    (void)sendto(sock.get(), pkt, sizeof(pkt), 0,
                 reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));

    const auto hop_deadline =
        Clock::now() + std::chrono::milliseconds(hop_wait_ms);
    bool reached_public = false;
    while (!IsCancelled(cancel)) {
      const auto cur = Clock::now();
      if (cur >= hop_deadline) break;
      const int wait = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              hop_deadline - cur)
              .count());
      pollfd pfd{};
      pfd.fd = sock.get();
      pfd.events = POLLIN;
      if (poll(&pfd, 1, std::max(1, wait)) <= 0) break;
      uint8_t rbuf[256] = {};
      sockaddr_in from{};
      socklen_t from_len = sizeof(from);
      const ssize_t rn =
          recvfrom(sock.get(), rbuf, sizeof(rbuf), 0,
                   reinterpret_cast<sockaddr*>(&from), &from_len);
      if (rn < 8) break;
      size_t off = 0;
      if (rn >= 20 && (rbuf[0] >> 4) == 4) {
        const size_t ihl = static_cast<size_t>(rbuf[0] & 0x0fu) * 4u;
        if (ihl >= 20 && ihl + 8 <= static_cast<size_t>(rn)) off = ihl;
      }
      const uint8_t icmp_type = rbuf[off];
      if (icmp_type == 11 || icmp_type == 0) {
        char ip_buf[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &from.sin_addr, ip_buf, sizeof(ip_buf))) {
          hops[ttl - 1] = ip_buf;
          if (icmp_type == 0 || IsPublicIpv4ForPrediction(hops[ttl - 1])) {
            reached_public = true;
          }
          break;
        }
      }
    }
    if (reached_public) break;
  }
#elif defined(_WIN32)
  (void)local_ip;
  HANDLE icmp = IcmpCreateFile();
  if (icmp == INVALID_HANDLE_VALUE) return empty_res;
  const auto* dst_in = reinterpret_cast<const sockaddr_in*>(&target.addr);
  const IPAddr dest_addr = dst_in->sin_addr.s_addr;
  char send_data[12] = {'C', 'D', 'N', 'D', 1, 2, 3, 4, 5, 6, 7, 8};
  alignas(8) unsigned char reply_buf[sizeof(ICMP_ECHO_REPLY) + 64] = {};
  for (uint8_t ttl = 1; ttl <= bounded_hops; ++ttl) {
    if (IsCancelled(cancel)) break;
    const auto now = Clock::now();
    if (now >= deadline) break;
    const int64_t rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    const uint8_t left = static_cast<uint8_t>(bounded_hops - ttl + 1);
    const DWORD hop_wait_ms = static_cast<DWORD>(
        std::clamp<int64_t>(rem_ms / left, 35, 160));
    IP_OPTION_INFORMATION opt{};
    opt.Ttl = ttl;
    const DWORD cnt = IcmpSendEcho(
        icmp, dest_addr, send_data, static_cast<WORD>(sizeof(send_data)), &opt,
        reply_buf, static_cast<DWORD>(sizeof(reply_buf)), hop_wait_ms);
    if (cnt > 0) {
      const auto* rep = reinterpret_cast<const ICMP_ECHO_REPLY*>(reply_buf);
      if (rep->Status == IP_TTL_EXPIRED_TRANSIT || rep->Status == IP_SUCCESS) {
        in_addr hop_addr{};
        hop_addr.s_addr = rep->Address;
        char ip_buf[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &hop_addr, ip_buf, sizeof(ip_buf))) {
          hops[ttl - 1] = ip_buf;
          if (rep->Status == IP_SUCCESS ||
              IsPublicIpv4ForPrediction(hops[ttl - 1])) {
            break;
          }
        }
      }
    }
  }
  IcmpCloseHandle(icmp);
#else
  (void)local_ip;
  (void)deadline;
#endif

  return ComputeNatDepthFromHops(hops);
}

}  // namespace minirtc
