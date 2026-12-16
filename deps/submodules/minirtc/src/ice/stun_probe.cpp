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
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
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
    return sent == static_cast<decltype(sent)>(req.size());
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
        if (IsWouldBlock(LastSocketError())) break;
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
  return TcpNatType::Unknown;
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

  size_t preferred_server_idx = candidates.size();

  for (size_t s_idx = 0; s_idx < need_sockets; ++s_idx) {
    if (IsCancelled(cancel)) return result;

    bool got_sample = false;
    auto try_server = [&](size_t srv_idx) -> bool {
      const auto& srv = candidates[srv_idx];
      ScopedSocket sock = CreateBoundUdpSocket(srv.addr.ss_family, local_ip, 0);
      if (!sock.valid()) return false;

      StunMappedAddress mapped;
      std::string from_ip;
      uint16_t from_port = 0;
      if (!UdpStunExchange(sock.get(), srv, false, false, step_timeout, true,
                           cancel, mapped, from_ip, from_port)) {
        return false;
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
  for (size_t i = 1; i < observed.size(); ++i) {
    if (observed[i].ip != observed[0].ip ||
        observed[i].port != observed[0].port) {
      all_same_endpoint = false;
      break;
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
    result.nat_type =
        all_same_endpoint ? TcpNatType::Cone : TcpNatType::Symmetric;
  } else {
    result.nat_type = TcpNatType::Unknown;
  }

  return result;
}

}  // namespace minirtc
