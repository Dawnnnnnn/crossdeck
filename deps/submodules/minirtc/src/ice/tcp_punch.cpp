/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "tcp_punch.h"

#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <random>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace minirtc {
namespace {

constexpr uint8_t kHandshakeMagic[4] = {0xf3, 0x54, 0x50, 0x31};  // \xf3TP1
constexpr uint8_t kHandshakeVersion = 1;
constexpr uint8_t kRoleOffer = 0x01;
constexpr uint8_t kRoleAnswer = 0x02;
constexpr uint8_t kHandshakeDomain[4] = {0x54, 0x43, 0x50, 0x31};  // "TCP1"
constexpr size_t kHandshakeHeaderSize = 44;
constexpr size_t kHandshakeTagSize = 16;

constexpr size_t kMaxConcurrentConnects = 8;
constexpr size_t kMaxConcurrentHandshakes = 16;
constexpr int kPollStepMs = 20;

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidNativeSocket = INVALID_SOCKET;

struct WinsockGuard {
  WinsockGuard() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
  }
};

void EnsureWinsockInitialized() {
  static WinsockGuard guard;
  (void)guard;
}

int LastSocketError() { return WSAGetLastError(); }

bool IsWouldBlock(int err) {
  return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}

bool IsConnectInProgress(int err) {
  return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}

bool IsIntr(int err) { return err == WSAEINTR; }

void CloseNativeSocket(NativeSocket& sock) {
  if (sock != kInvalidNativeSocket) {
    closesocket(sock);
    sock = kInvalidNativeSocket;
  }
}

int NativeToPublicFd(NativeSocket sock) {
  return sock == kInvalidNativeSocket ? -1 : static_cast<int>(sock);
}

bool SetNonBlocking(NativeSocket sock, bool non_blocking) {
  u_long mode = non_blocking ? 1UL : 0UL;
  return ioctlsocket(sock, FIONBIO, &mode) == 0;
}

int PollSockets(pollfd* fds, size_t count, int timeout_ms) {
  if (count == 0) {
    if (timeout_ms > 0) {
      Sleep(static_cast<DWORD>(timeout_ms));
    }
    return 0;
  }
  return WSAPoll(fds, static_cast<ULONG>(count), timeout_ms);
}

#else
using NativeSocket = int;
constexpr NativeSocket kInvalidNativeSocket = -1;

void EnsureWinsockInitialized() {}

int LastSocketError() { return errno; }

bool IsWouldBlock(int err) {
  return err == EAGAIN || err == EWOULDBLOCK;
}

bool IsConnectInProgress(int err) {
  return err == EINPROGRESS || err == EAGAIN || err == EWOULDBLOCK;
}

bool IsIntr(int err) { return err == EINTR; }

void CloseNativeSocket(NativeSocket& sock) {
  if (sock != kInvalidNativeSocket) {
    ::close(sock);
    sock = kInvalidNativeSocket;
  }
}

int NativeToPublicFd(NativeSocket sock) { return sock; }

bool SetNonBlocking(NativeSocket sock, bool non_blocking) {
  const int flags = fcntl(sock, F_GETFL, 0);
  if (flags < 0) return false;
  const int next = non_blocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  return fcntl(sock, F_SETFL, next) == 0;
}

int PollSockets(pollfd* fds, size_t count, int timeout_ms) {
  if (count == 0) {
    if (timeout_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
    }
    return 0;
  }
  return ::poll(fds, static_cast<nfds_t>(count), timeout_ms);
}
#endif

bool IsZeroKey(const punch::Key& key) {
  return std::all_of(key.begin(), key.end(),
                     [](uint8_t b) { return b == 0; });
}

bool ComputeHmacSha256(const uint8_t* data, size_t len, const punch::Key& key,
                       std::array<uint8_t, 32>& out) {
  unsigned out_len = 0;
  if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data, len,
            out.data(), &out_len) ||
      out_len != out.size()) {
    return false;
  }
  return true;
}

void FillRandomBytes(uint8_t* dst, size_t len) {
  if (RAND_bytes(dst, static_cast<int>(len)) == 1) return;
  std::random_device rd;
  for (size_t i = 0; i < len; ++i) {
    dst[i] = static_cast<uint8_t>(rd() & 0xffu);
  }
}

std::vector<uint8_t> BuildHandshakeWithKey(bool offer, const punch::Key& key,
                                           const punch::Id& generation) {
  if (punch::IsZero(generation) || IsZeroKey(key)) return {};

  std::vector<uint8_t> frame(kTcpPunchHandshakeSize, 0);
  std::memcpy(frame.data(), kHandshakeMagic, sizeof(kHandshakeMagic));
  frame[4] = kHandshakeVersion;
  frame[5] = offer ? kRoleOffer : kRoleAnswer;
  frame[6] = 0;
  frame[7] = 0;
  std::memcpy(frame.data() + 8, generation.data(), generation.size());
  FillRandomBytes(frame.data() + 24, 16);
  std::memcpy(frame.data() + 40, kHandshakeDomain, sizeof(kHandshakeDomain));

  std::array<uint8_t, 32> mac{};
  if (!ComputeHmacSha256(frame.data(), kHandshakeHeaderSize, key, mac)) {
    return {};
  }
  std::memcpy(frame.data() + kHandshakeHeaderSize, mac.data(),
              kHandshakeTagSize);
  OPENSSL_cleanse(mac.data(), mac.size());
  return frame;
}

bool VerifyHandshakeWithKey(const uint8_t* data, size_t len, bool expect_offer,
                            const punch::Key& key,
                            const punch::Id& generation) {
  if (!data || len != kTcpPunchHandshakeSize || punch::IsZero(generation) ||
      IsZeroKey(key)) {
    return false;
  }
  if (std::memcmp(data, kHandshakeMagic, sizeof(kHandshakeMagic)) != 0) {
    return false;
  }
  if (data[4] != kHandshakeVersion) return false;
  const uint8_t expected_role = expect_offer ? kRoleOffer : kRoleAnswer;
  if (data[5] != expected_role) return false;
  if (data[6] != 0 || data[7] != 0) return false;
  if (std::memcmp(data + 8, generation.data(), generation.size()) != 0) {
    return false;
  }
  if (std::memcmp(data + 40, kHandshakeDomain, sizeof(kHandshakeDomain)) != 0) {
    return false;
  }

  std::array<uint8_t, 32> expected_mac{};
  if (!ComputeHmacSha256(data, kHandshakeHeaderSize, key, expected_mac)) {
    return false;
  }
  const bool ok =
      CRYPTO_memcmp(expected_mac.data(), data + kHandshakeHeaderSize,
                    kHandshakeTagSize) == 0;
  OPENSSL_cleanse(expected_mac.data(), expected_mac.size());
  return ok;
}

struct ParsedSockAddr {
  int family = AF_UNSPEC;
  sockaddr_storage storage{};
  socklen_t length = 0;
};

bool ParseIpPort(const std::string& ip, uint16_t port, ParsedSockAddr& out) {
  std::memset(&out.storage, 0, sizeof(out.storage));
  out.family = AF_UNSPEC;
  out.length = 0;

  if (ip.empty()) return false;

  in_addr v4{};
  if (inet_pton(AF_INET, ip.c_str(), &v4) == 1) {
    auto* sa = reinterpret_cast<sockaddr_in*>(&out.storage);
    sa->sin_family = AF_INET;
    sa->sin_port = htons(port);
    sa->sin_addr = v4;
    out.family = AF_INET;
    out.length = sizeof(sockaddr_in);
    return true;
  }

  in6_addr v6{};
  if (inet_pton(AF_INET6, ip.c_str(), &v6) == 1) {
    auto* sa6 = reinterpret_cast<sockaddr_in6*>(&out.storage);
    sa6->sin6_family = AF_INET6;
    sa6->sin6_port = htons(port);
    sa6->sin6_addr = v6;
    out.family = AF_INET6;
    out.length = sizeof(sockaddr_in6);
    return true;
  }

  return false;
}

bool MakeAnySockAddr(int family, uint16_t port, ParsedSockAddr& out) {
  std::memset(&out.storage, 0, sizeof(out.storage));
  if (family == AF_INET) {
    auto* sa = reinterpret_cast<sockaddr_in*>(&out.storage);
    sa->sin_family = AF_INET;
    sa->sin_port = htons(port);
    sa->sin_addr.s_addr = htonl(INADDR_ANY);
    out.family = AF_INET;
    out.length = sizeof(sockaddr_in);
    return true;
  }
  if (family == AF_INET6) {
    auto* sa6 = reinterpret_cast<sockaddr_in6*>(&out.storage);
    sa6->sin6_family = AF_INET6;
    sa6->sin6_port = htons(port);
    sa6->sin6_addr = in6addr_any;
    out.family = AF_INET6;
    out.length = sizeof(sockaddr_in6);
    return true;
  }
  return false;
}

bool SockAddrToIpPort(const sockaddr_storage& ss, std::string& ip_out,
                      uint16_t& port_out) {
  char buf[INET6_ADDRSTRLEN] = {};
  if (ss.ss_family == AF_INET) {
    const auto* sa = reinterpret_cast<const sockaddr_in*>(&ss);
    if (!inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) return false;
    ip_out = buf;
    port_out = ntohs(sa->sin_port);
    return true;
  }
  if (ss.ss_family == AF_INET6) {
    const auto* sa6 = reinterpret_cast<const sockaddr_in6*>(&ss);
    if (!inet_ntop(AF_INET6, &sa6->sin6_addr, buf, sizeof(buf))) return false;
    ip_out = buf;
    port_out = ntohs(sa6->sin6_port);
    return true;
  }
  return false;
}

void ConfigureCommonSocketOptions(NativeSocket sock, int family,
                                  bool set_reuse) {
  int one = 1;
#ifndef _WIN32
  const int fd_flags = fcntl(sock, F_GETFD, 0);
  if (fd_flags >= 0) {
    fcntl(sock, F_SETFD, fd_flags | FD_CLOEXEC);
  }
#ifdef SO_NOSIGPIPE
  setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
#endif

  if (set_reuse) {
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&one), sizeof(one));
#if !defined(_WIN32) && defined(SO_REUSEPORT)
    setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
  }

  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY,
             reinterpret_cast<const char*>(&one), sizeof(one));

  if (family == AF_INET6) {
    setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY,
               reinterpret_cast<const char*>(&one), sizeof(one));
  }

  SetNonBlocking(sock, true);
}

int GetSocketError(NativeSocket sock) {
  int err = 0;
  socklen_t len = sizeof(err);
  if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err),
                 &len) != 0) {
    return LastSocketError();
  }
  return err;
}

ptrdiff_t SendNonBlocking(NativeSocket sock, const uint8_t* buf, size_t len) {
#ifdef _WIN32
  return static_cast<ptrdiff_t>(
      ::send(sock, reinterpret_cast<const char*>(buf), static_cast<int>(len), 0));
#elif defined(MSG_NOSIGNAL)
  return static_cast<ptrdiff_t>(::send(sock, buf, len, MSG_NOSIGNAL));
#else
  return static_cast<ptrdiff_t>(::send(sock, buf, len, 0));
#endif
}

ptrdiff_t RecvNonBlocking(NativeSocket sock, uint8_t* buf, size_t len) {
#ifdef _WIN32
  return static_cast<ptrdiff_t>(
      ::recv(sock, reinterpret_cast<char*>(buf), static_cast<int>(len), 0));
#else
  return static_cast<ptrdiff_t>(::recv(sock, buf, len, 0));
#endif
}

struct PeerTarget {
  std::string ip;
  uint16_t port = 0;
  ParsedSockAddr addr;
};

struct ConnectingConn {
  NativeSocket fd = kInvalidNativeSocket;
  std::string target_ip;
  uint16_t target_port = 0;
  std::chrono::steady_clock::time_point deadline;
};

struct HandshakingConn {
  NativeSocket fd = kInvalidNativeSocket;
  bool via_accept = false;
  std::string target_ip;
  uint16_t target_port = 0;
  std::array<uint8_t, kTcpPunchHandshakeSize> send_buf{};
  size_t send_offset = 0;
  std::array<uint8_t, kTcpPunchHandshakeSize> recv_buf{};
  size_t recv_offset = 0;
  bool recv_verified = false;
  std::chrono::steady_clock::time_point deadline;
};

}  // namespace

struct TcpPunchEngine::RunParams {
  bool offer = false;
  std::string local_ip;
  uint16_t local_port = 0;
  std::vector<TcpPunchEndpoint> peer_endpoints;
  punch::Key offer_probe{};
  punch::Key answer_probe{};
  punch::Id generation{};
  uint32_t timeout_ms = 8000;
  uint32_t retry_interval_ms = 80;
  uint32_t max_connect_attempts = 64;
  bool enable_listener = true;
  uint32_t handshake_timeout_ms = 1500;

  static RunParams FromConfig(const TcpPunchConfig& cfg) {
    RunParams p;
    p.offer = cfg.offer;
    p.local_ip = cfg.local_ip;
    p.local_port = cfg.local_port;
    p.peer_endpoints = cfg.peer_endpoints;
    p.offer_probe = cfg.keys.offer_probe;
    p.answer_probe = cfg.keys.answer_probe;
    p.generation = cfg.generation;
    p.timeout_ms = cfg.timeout_ms;
    p.retry_interval_ms = cfg.retry_interval_ms;
    p.max_connect_attempts = cfg.max_connect_attempts;
    p.enable_listener = cfg.enable_listener;
    p.handshake_timeout_ms = cfg.handshake_timeout_ms;
    return p;
  }

  ~RunParams() {
    OPENSSL_cleanse(offer_probe.data(), offer_probe.size());
    OPENSSL_cleanse(answer_probe.data(), answer_probe.size());
  }
};

std::vector<uint8_t> BuildTcpPunchHandshake(bool offer, const punch::Keys& keys,
                                            const punch::Id& generation) {
  const punch::Key& key = offer ? keys.offer_probe : keys.answer_probe;
  return BuildHandshakeWithKey(offer, key, generation);
}

bool VerifyTcpPunchHandshake(const uint8_t* data, size_t len, bool expect_offer,
                             const punch::Keys& keys,
                             const punch::Id& generation) {
  const punch::Key& key = expect_offer ? keys.offer_probe : keys.answer_probe;
  return VerifyHandshakeWithKey(data, len, expect_offer, key, generation);
}

void CloseTcpPunchFd(int& fd) {
  if (fd < 0) return;
#ifdef _WIN32
  closesocket(static_cast<SOCKET>(fd));
#else
  ::close(fd);
#endif
  fd = -1;
}

TcpPunchEngine::TcpPunchEngine() { EnsureWinsockInitialized(); }

TcpPunchEngine::~TcpPunchEngine() { Stop(); }

bool TcpPunchEngine::running() const {
  return running_.load(std::memory_order_acquire);
}

void TcpPunchEngine::Stop() {
  stopped_.store(true, std::memory_order_release);
  std::thread to_join;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (worker_.joinable()) {
      if (worker_.get_id() == std::this_thread::get_id()) {
        worker_.detach();
      } else {
        to_join = std::move(worker_);
      }
    }
  }
  if (to_join.joinable()) {
    to_join.join();
  }
}

TcpPunchResult TcpPunchEngine::Run(const TcpPunchConfig& config) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true,
                                        std::memory_order_acq_rel)) {
    TcpPunchResult busy;
    busy.error = "tcp punch engine already running";
    return busy;
  }
  stopped_.store(false, std::memory_order_release);

  struct RunningReset {
    std::atomic<bool>& flag;
    ~RunningReset() { flag.store(false, std::memory_order_release); }
  } reset{running_};

  const RunParams params = RunParams::FromConfig(config);
  return RunInternal(params);
}

bool TcpPunchEngine::Start(const TcpPunchConfig& config,
                           std::function<void(TcpPunchResult)> on_complete) {
  std::thread old_worker;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (running_.load(std::memory_order_acquire)) return false;
    if (worker_.joinable()) {
      if (worker_.get_id() == std::this_thread::get_id()) {
        worker_.detach();
      } else {
        old_worker = std::move(worker_);
      }
    }
  }
  if (old_worker.joinable()) {
    old_worker.join();
  }

  std::lock_guard<std::mutex> lock(state_mutex_);
  if (running_.load(std::memory_order_acquire)) return false;

  stopped_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);

  auto params = std::make_shared<RunParams>(RunParams::FromConfig(config));
  worker_ = std::thread([this, params = std::move(params),
                         cb = std::move(on_complete)]() mutable {
    TcpPunchResult result = RunInternal(*params);
    if (stopped_.load(std::memory_order_acquire)) {
      CloseTcpPunchFd(result.fd);
      result.connected = false;
      result.error = "stopped";
    }
    running_.store(false, std::memory_order_release);
    if (cb) {
      cb(std::move(result));
    } else {
      CloseTcpPunchFd(result.fd);
    }
  });
  return true;
}

TcpPunchResult TcpPunchEngine::RunInternal(const RunParams& params) {
  TcpPunchResult result;
  using Clock = std::chrono::steady_clock;

  const punch::Key& local_key =
      params.offer ? params.offer_probe : params.answer_probe;
  const punch::Key& peer_key =
      params.offer ? params.answer_probe : params.offer_probe;
  if (punch::IsZero(params.generation) || IsZeroKey(local_key) ||
      IsZeroKey(peer_key)) {
    result.error = "invalid punch keys or generation";
    return result;
  }

  ParsedSockAddr explicit_local{};
  const bool has_local_ip = !params.local_ip.empty();
  if (has_local_ip &&
      !ParseIpPort(params.local_ip, params.local_port, explicit_local)) {
    result.error = "invalid local_ip";
    return result;
  }

  std::vector<PeerTarget> targets;
  targets.reserve(params.peer_endpoints.size());
  for (const auto& ep : params.peer_endpoints) {
    if (!ep.valid()) continue;
    ParsedSockAddr parsed{};
    if (!ParseIpPort(ep.ip, ep.port, parsed)) continue;
    if (has_local_ip && parsed.family != explicit_local.family) continue;
    targets.push_back(PeerTarget{ep.ip, ep.port, parsed});
  }

  if (targets.empty() && (!params.enable_listener || params.local_port == 0)) {
    result.error = "no valid peer endpoints and listener disabled";
    return result;
  }

  std::vector<NativeSocket> listeners;
  std::vector<ConnectingConn> connecting;
  std::vector<HandshakingConn> handshaking;

  auto cleanup_all = [&]() {
    for (auto& s : listeners) CloseNativeSocket(s);
    listeners.clear();
    for (auto& c : connecting) CloseNativeSocket(c.fd);
    connecting.clear();
    for (auto& h : handshaking) CloseNativeSocket(h.fd);
    handshaking.clear();
  };

  auto open_listener = [&](const ParsedSockAddr& bind_sa) {
    NativeSocket sock = ::socket(bind_sa.family, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kInvalidNativeSocket) return;
    ConfigureCommonSocketOptions(sock, bind_sa.family, true);
    if (::bind(sock, reinterpret_cast<const sockaddr*>(&bind_sa.storage),
               bind_sa.length) != 0 ||
        ::listen(sock, 16) != 0) {
      // On platforms where another socket already bound this port (e.g.
      // EADDRINUSE), silently fall back to outbound simultaneous connect().
      CloseNativeSocket(sock);
      return;
    }
    listeners.push_back(sock);
  };

  if (params.enable_listener && params.local_port != 0) {
    if (has_local_ip) {
      open_listener(explicit_local);
    } else {
      bool want_v4 = false;
      bool want_v6 = false;
      for (const auto& t : targets) {
        if (t.addr.family == AF_INET) want_v4 = true;
        if (t.addr.family == AF_INET6) want_v6 = true;
      }
      if (!want_v4 && !want_v6) want_v4 = true;
      if (want_v4) {
        ParsedSockAddr any4{};
        if (MakeAnySockAddr(AF_INET, params.local_port, any4)) {
          open_listener(any4);
        }
      }
      if (want_v6) {
        ParsedSockAddr any6{};
        if (MakeAnySockAddr(AF_INET6, params.local_port, any6)) {
          open_listener(any6);
        }
      }
    }
  }

  if (targets.empty() && listeners.empty()) {
    result.error = "listener bind failed and no peer endpoints configured";
    return result;
  }

  const uint32_t timeout_ms = std::max<uint32_t>(params.timeout_ms, 50);
  const uint32_t retry_ms = std::max<uint32_t>(params.retry_interval_ms, 10);
  const uint32_t hs_timeout_ms =
      std::max<uint32_t>(params.handshake_timeout_ms, 100);
  const uint32_t connect_timeout_ms = std::min<uint32_t>(timeout_ms, 2500);

  const auto start_time = Clock::now();
  const auto overall_deadline =
      start_time + std::chrono::milliseconds(timeout_ms);

  // When both peers listen and dial simultaneously, give the offer side a
  // tiny head start (40ms) so loopback/cone NATs avoid redundant races while
  // still launching simultaneous-open SYNs well inside NAT SYN timeouts.
  auto next_connect_at = start_time;
  if (!params.offer && !listeners.empty()) {
    next_connect_at +=
        std::chrono::milliseconds(std::min<uint32_t>(retry_ms, 40));
  }

  std::mt19937 jitter_rng(std::random_device{}());
  const uint32_t max_jitter = std::min<uint32_t>(15, std::max<uint32_t>(1, retry_ms / 4));
  std::uniform_int_distribution<uint32_t> jitter_dist(0, max_jitter);

  auto begin_handshake = [&](NativeSocket sock, bool via_accept,
                             const std::string& target_ip,
                             uint16_t target_port,
                             Clock::time_point now) {
    if (handshaking.size() >= kMaxConcurrentHandshakes) {
      CloseNativeSocket(sock);
      return;
    }
    const auto frame =
        BuildHandshakeWithKey(params.offer, local_key, params.generation);
    if (frame.size() != kTcpPunchHandshakeSize) {
      CloseNativeSocket(sock);
      return;
    }
    HandshakingConn hc;
    hc.fd = sock;
    hc.via_accept = via_accept;
    hc.target_ip = target_ip;
    hc.target_port = target_port;
    std::memcpy(hc.send_buf.data(), frame.data(), kTcpPunchHandshakeSize);
    hc.deadline = now + std::chrono::milliseconds(hs_timeout_ms);

    // Attempt immediate non-blocking write of our 60-byte handshake frame.
    const ptrdiff_t sent =
        SendNonBlocking(hc.fd, hc.send_buf.data(), kTcpPunchHandshakeSize);
    if (sent > 0) {
      hc.send_offset = static_cast<size_t>(sent);
    } else if (sent < 0) {
      const int err = LastSocketError();
      if (!IsWouldBlock(err) && !IsIntr(err)) {
        CloseNativeSocket(hc.fd);
        return;
      }
    }
    handshaking.push_back(std::move(hc));
  };

  auto has_active_target = [&](const PeerTarget& target) {
    for (const auto& c : connecting) {
      if (c.target_port == target.port && c.target_ip == target.ip) return true;
    }
    for (const auto& h : handshaking) {
      if (h.target_port == target.port && h.target_ip == target.ip) {
        return true;
      }
    }
    return false;
  };

  uint32_t connect_attempts = 0;
  size_t next_target_idx = 0;

  while (!stopped_.load(std::memory_order_acquire)) {
    const auto now = Clock::now();
    if (now >= overall_deadline) {
      result.error = "tcp punch timed out";
      break;
    }

    // Expire stalled outbound connects and handshakes.
    for (size_t i = 0; i < connecting.size();) {
      if (now >= connecting[i].deadline) {
        CloseNativeSocket(connecting[i].fd);
        connecting.erase(connecting.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        ++i;
      }
    }
    for (size_t i = 0; i < handshaking.size();) {
      if (now >= handshaking[i].deadline) {
        CloseNativeSocket(handshaking[i].fd);
        handshaking.erase(handshaking.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        ++i;
      }
    }

    // Spawn periodic outbound non-blocking simultaneous-open connect().
    if (!targets.empty() &&
        connect_attempts < params.max_connect_attempts &&
        connecting.size() < kMaxConcurrentConnects && now >= next_connect_at) {
      for (size_t tried = 0; tried < targets.size(); ++tried) {
        const auto& target = targets[next_target_idx % targets.size()];
        ++next_target_idx;
        if (has_active_target(target)) continue;

        ++connect_attempts;
        NativeSocket sock =
            ::socket(target.addr.family, SOCK_STREAM, IPPROTO_TCP);
        if (sock != kInvalidNativeSocket) {
          ConfigureCommonSocketOptions(sock, target.addr.family, true);
          bool bind_ok = true;
          if (has_local_ip || params.local_port != 0) {
            ParsedSockAddr bind_sa{};
            if (has_local_ip) {
              bind_sa = explicit_local;
            } else {
              bind_ok =
                  MakeAnySockAddr(target.addr.family, params.local_port, bind_sa);
            }
            if (bind_ok &&
                ::bind(sock, reinterpret_cast<const sockaddr*>(&bind_sa.storage),
                       bind_sa.length) != 0) {
              bind_ok = false;
            }
          }

          if (!bind_ok) {
            CloseNativeSocket(sock);
          } else {
            const int rc = ::connect(
                sock, reinterpret_cast<const sockaddr*>(&target.addr.storage),
                target.addr.length);
            if (rc == 0) {
              begin_handshake(sock, false, target.ip, target.port, now);
            } else {
              const int err = LastSocketError();
              if (IsConnectInProgress(err)) {
                ConnectingConn cc;
                cc.fd = sock;
                cc.target_ip = target.ip;
                cc.target_port = target.port;
                cc.deadline =
                    now + std::chrono::milliseconds(connect_timeout_ms);
                connecting.push_back(std::move(cc));
              } else {
                CloseNativeSocket(sock);
              }
            }
          }
        }
        break;
      }
      next_connect_at =
          now + std::chrono::milliseconds(retry_ms + jitter_dist(jitter_rng));
    }

    // Build pollfd table.
    std::vector<pollfd> pfds;
    pfds.reserve(listeners.size() + connecting.size() + handshaking.size());
    const size_t listeners_offset = 0;
    for (NativeSocket s : listeners) {
      pollfd p{};
      p.fd = s;
      p.events = POLLIN;
      pfds.push_back(p);
    }
    const size_t connecting_offset = pfds.size();
    for (const auto& c : connecting) {
      pollfd p{};
      p.fd = c.fd;
      p.events = POLLOUT;
      pfds.push_back(p);
    }
    const size_t handshaking_offset = pfds.size();
    for (const auto& h : handshaking) {
      pollfd p{};
      p.fd = h.fd;
      p.events = 0;
      if (h.send_offset < kTcpPunchHandshakeSize) p.events |= POLLOUT;
      if (!h.recv_verified) p.events |= POLLIN;
      pfds.push_back(p);
    }

    const auto remaining_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            overall_deadline - Clock::now())
            .count();
    if (remaining_ms <= 0) {
      result.error = "tcp punch timed out";
      break;
    }
    const int wait_ms = static_cast<int>(
        std::min<long long>(kPollStepMs, std::max<long long>(1, remaining_ms)));

    const int poll_rc = PollSockets(pfds.data(), pfds.size(), wait_ms);
    if (poll_rc < 0) {
      const int err = LastSocketError();
      if (IsIntr(err)) continue;
      result.error = "poll failed";
      break;
    }
    if (poll_rc == 0) continue;

    const auto after_poll = Clock::now();

    // 1. Accept incoming peer connections on listener sockets.
    for (size_t i = 0; i < listeners.size(); ++i) {
      const short revents = pfds[listeners_offset + i].revents;
      if (!(revents & POLLIN)) continue;
      while (true) {
        sockaddr_storage peer_ss{};
        socklen_t peer_len = sizeof(peer_ss);
        NativeSocket accepted =
            ::accept(listeners[i], reinterpret_cast<sockaddr*>(&peer_ss),
                     &peer_len);
        if (accepted == kInvalidNativeSocket) {
          const int err = LastSocketError();
          if (IsWouldBlock(err) || IsIntr(err)) break;
          break;
        }
        ConfigureCommonSocketOptions(accepted, peer_ss.ss_family, false);
        std::string peer_ip;
        uint16_t peer_port = 0;
        SockAddrToIpPort(peer_ss, peer_ip, peer_port);
        begin_handshake(accepted, true, peer_ip, peer_port, after_poll);
      }
    }

    // 2. Complete outbound non-blocking connects.
    std::vector<ConnectingConn> still_connecting;
    still_connecting.reserve(connecting.size());
    for (size_t i = 0; i < connecting.size(); ++i) {
      auto& cc = connecting[i];
      const short revents = pfds[connecting_offset + i].revents;
      if (revents == 0) {
        still_connecting.push_back(std::move(cc));
        continue;
      }
      if (revents & POLLNVAL) {
        CloseNativeSocket(cc.fd);
        continue;
      }
      const int so_err = GetSocketError(cc.fd);
      if (so_err == 0 && (revents & POLLOUT)) {
        NativeSocket connected_fd = cc.fd;
        cc.fd = kInvalidNativeSocket;
        begin_handshake(connected_fd, false, cc.target_ip, cc.target_port,
                        after_poll);
      } else {
        CloseNativeSocket(cc.fd);
      }
    }
    connecting = std::move(still_connecting);

    // 3. Drive 60-byte bidirectional HMAC handshake on established connections.
    // Note: newly appended handshaking entries (at index >= old_hs_count) had no
    // pollfd slot in this iteration and are preserved for the next poll tick.
    size_t polled_hs_count = pfds.size() - handshaking_offset;
    for (size_t i = 0; i < polled_hs_count;) {
      auto& hc = handshaking[i];
      const short revents = pfds[handshaking_offset + i].revents;
      bool dead = (revents & POLLNVAL) != 0;

      if (!dead && hc.send_offset < kTcpPunchHandshakeSize &&
          (revents & (POLLOUT | POLLERR | POLLHUP))) {
        const ptrdiff_t sent = SendNonBlocking(
            hc.fd, hc.send_buf.data() + hc.send_offset,
            kTcpPunchHandshakeSize - hc.send_offset);
        if (sent > 0) {
          hc.send_offset += static_cast<size_t>(sent);
        } else if (sent < 0) {
          const int err = LastSocketError();
          if (!IsWouldBlock(err) && !IsIntr(err)) dead = true;
        }
      }

      if (!dead && !hc.recv_verified &&
          (revents & (POLLIN | POLLHUP | POLLERR))) {
        // Strictly cap recv length to exact remaining handshake bytes so any
        // subsequent RFC 4571 ICE bytes remain intact in kernel recv buffer.
        const size_t want = kTcpPunchHandshakeSize - hc.recv_offset;
        const ptrdiff_t got =
            RecvNonBlocking(hc.fd, hc.recv_buf.data() + hc.recv_offset, want);
        if (got > 0) {
          hc.recv_offset += static_cast<size_t>(got);
          if (hc.recv_offset >= sizeof(kHandshakeMagic) &&
              std::memcmp(hc.recv_buf.data(), kHandshakeMagic,
                          sizeof(kHandshakeMagic)) != 0) {
            // Fast-reject non-protocol / rogue scanner streams immediately.
            dead = true;
          } else if (hc.recv_offset == kTcpPunchHandshakeSize) {
            if (VerifyHandshakeWithKey(hc.recv_buf.data(),
                                       kTcpPunchHandshakeSize, !params.offer,
                                       peer_key, params.generation)) {
              hc.recv_verified = true;
            } else {
              // Reject invalid/rogue peer without aborting the punch engine.
              dead = true;
            }
          }
        } else if (got == 0) {
          dead = true;
        } else {
          const int err = LastSocketError();
          if (!IsWouldBlock(err) && !IsIntr(err)) dead = true;
        }
      }

      if (!dead && hc.recv_verified &&
          hc.send_offset == kTcpPunchHandshakeSize) {
        NativeSocket winner = hc.fd;
        const bool via_accept = hc.via_accept;
        hc.fd = kInvalidNativeSocket;

        // Restore blocking mode on winning socket for caller convenience;
        // libnice's promote_tcp_fd sets non-blocking explicitly.
        SetNonBlocking(winner, false);

        sockaddr_storage local_ss{};
        socklen_t local_len = sizeof(local_ss);
        if (::getsockname(winner, reinterpret_cast<sockaddr*>(&local_ss),
                          &local_len) == 0) {
          SockAddrToIpPort(local_ss, result.local_ip, result.local_port);
        }
        sockaddr_storage remote_ss{};
        socklen_t remote_len = sizeof(remote_ss);
        if (::getpeername(winner, reinterpret_cast<sockaddr*>(&remote_ss),
                          &remote_len) == 0) {
          SockAddrToIpPort(remote_ss, result.remote_ip, result.remote_port);
        }

        cleanup_all();
        result.connected = true;
        result.fd = NativeToPublicFd(winner);
        result.via_accept = via_accept;
        result.error.clear();
        return result;
      }

      if (dead) {
        CloseNativeSocket(hc.fd);
        handshaking.erase(handshaking.begin() + static_cast<std::ptrdiff_t>(i));
        pfds.erase(pfds.begin() +
                   static_cast<std::ptrdiff_t>(handshaking_offset + i));
        --polled_hs_count;
        continue;
      }
      ++i;
    }
  }

  cleanup_all();
  if (stopped_.load(std::memory_order_acquire) && result.error.empty()) {
    result.error = "stopped";
  }
  return result;
}

}  // namespace minirtc
