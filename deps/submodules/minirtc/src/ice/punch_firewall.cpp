/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "punch_firewall.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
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
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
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
#endif

namespace minirtc {

namespace {

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
constexpr int kTimedOutError = WSAETIMEDOUT;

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

int LastSocketError() { return WSAGetLastError(); }

void CloseSocket(SocketHandle s) {
  if (s != kInvalidSocket) closesocket(s);
}

bool SetNonBlocking(SocketHandle s) {
  u_long mode = 1;
  return ioctlsocket(s, FIONBIO, &mode) == 0;
}

bool IsInProgressError(int err) {
  return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}

bool IsRefusedError(int err) {
  return err == WSAECONNREFUSED || err == WSAECONNRESET;
}

bool IsTimedOutError(int err) { return err == WSAETIMEDOUT; }

int PollSockets(WSAPOLLFD* fds, size_t count, int timeout_ms) {
  return WSAPoll(fds, static_cast<ULONG>(count), timeout_ms);
}
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
constexpr int kTimedOutError = ETIMEDOUT;

class ScopedWsa {
 public:
  bool ok() const { return true; }
};

int LastSocketError() { return errno; }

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

bool IsInProgressError(int err) {
  return err == EINPROGRESS || err == EWOULDBLOCK || err == EAGAIN;
}

bool IsRefusedError(int err) {
  return err == ECONNREFUSED || err == ECONNRESET;
}

bool IsTimedOutError(int err) { return err == ETIMEDOUT; }

int PollSockets(struct pollfd* fds, size_t count, int timeout_ms) {
  return poll(fds, static_cast<nfds_t>(count), timeout_ms);
}
#endif

std::string TrimWhitespace(const std::string& value) {
  const auto start = value.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) return {};
  const auto end = value.find_last_not_of(" \t\r\n");
  return value.substr(start, end - start + 1);
}

std::string ToLowerAscii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

std::string StripBrackets(const std::string& host) {
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    return host.substr(1, host.size() - 2);
  }
  return host;
}

bool ParseUint32(const std::string& text, uint32_t& out) {
  if (text.empty()) return false;
  uint32_t value = 0;
  const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
  if (res.ec != std::errc{} || res.ptr != text.data() + text.size()) {
    return false;
  }
  out = value;
  return true;
}

bool ParseTargetEntry(const std::string& raw, FirewallProbeTarget& out) {
  const std::string token = TrimWhitespace(raw);
  if (token.empty()) return false;

  std::string host;
  uint16_t port = 3478;

  if (token.front() == '[') {
    const auto close_bracket = token.find(']');
    if (close_bracket == std::string::npos) return false;
    host = token.substr(1, close_bracket - 1);
    if (host.empty()) return false;
    if (close_bracket + 1 < token.size()) {
      if (token[close_bracket + 1] != ':') return false;
      uint32_t parsed_port = 0;
      if (!ParseUint32(token.substr(close_bracket + 2), parsed_port) ||
          parsed_port == 0 || parsed_port > 65535) {
        return false;
      }
      port = static_cast<uint16_t>(parsed_port);
    }
  } else {
    const auto first_colon = token.find(':');
    const auto last_colon = token.rfind(':');
    if (first_colon != std::string::npos && first_colon == last_colon) {
      host = TrimWhitespace(token.substr(0, last_colon));
      uint32_t parsed_port = 0;
      if (host.empty() ||
          !ParseUint32(TrimWhitespace(token.substr(last_colon + 1)),
                       parsed_port) ||
          parsed_port == 0 || parsed_port > 65535) {
        return false;
      }
      port = static_cast<uint16_t>(parsed_port);
    } else {
      // Bare IPv6 literal without brackets or bare IPv4/hostname (default port 53).
      host = token;
    }
  }

  if (host.empty() || host.find_first_of(" \t\r\n") != std::string::npos) {
    return false;
  }
  out.host = std::move(host);
  out.port = port;
  return true;
}

int DetectIpAddressFamily(const std::string& ip) {
  const std::string clean = StripBrackets(TrimWhitespace(ip));
  if (clean.empty()) return AF_UNSPEC;
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) return AF_INET;
  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) return AF_INET6;
  return AF_UNSPEC;
}

bool ResolveTargetAddress(const FirewallProbeTarget& target,
                          int preferred_family,
                          sockaddr_storage& out_addr,
                          socklen_t& out_len,
                          bool* out_family_mismatch = nullptr) {
  if (out_family_mismatch) *out_family_mismatch = false;
  if (target.host.empty() || target.port == 0) return false;
  const std::string host = StripBrackets(TrimWhitespace(target.host));
  if (host.empty()) return false;

  std::memset(&out_addr, 0, sizeof(out_addr));

  // Fast path: IPv4 literal.
  in_addr ipv4{};
  if (inet_pton(AF_INET, host.c_str(), &ipv4) == 1) {
    if (preferred_family != AF_UNSPEC && preferred_family != AF_INET) {
      if (out_family_mismatch) *out_family_mismatch = true;
      return false;
    }
    auto* sin = reinterpret_cast<sockaddr_in*>(&out_addr);
    sin->sin_family = AF_INET;
    sin->sin_port = htons(target.port);
    sin->sin_addr = ipv4;
    out_len = static_cast<socklen_t>(sizeof(sockaddr_in));
    return true;
  }

  // Fast path: IPv6 literal.
  in6_addr ipv6{};
  if (inet_pton(AF_INET6, host.c_str(), &ipv6) == 1) {
    if (preferred_family != AF_UNSPEC && preferred_family != AF_INET6) {
      if (out_family_mismatch) *out_family_mismatch = true;
      return false;
    }
    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&out_addr);
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(target.port);
    sin6->sin6_addr = ipv6;
    out_len = static_cast<socklen_t>(sizeof(sockaddr_in6));
    return true;
  }

  // Fallback: bounded DNS resolution matching preferred_family.
  struct ResolveState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool found = false;
    bool family_mismatch = false;
    sockaddr_storage addr{};
    socklen_t len = 0;
  };
  auto st = std::make_shared<ResolveState>();
  const uint16_t port = target.port;
  std::thread([st, host, port, preferred_family]() {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* res = nullptr;
    const std::string port_str = std::to_string(port);
    bool found = false;
    bool saw_other_family = false;
    sockaddr_storage addr{};
    socklen_t len = 0;
    if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) == 0 && res) {
      for (addrinfo* cur = res; cur != nullptr; cur = cur->ai_next) {
        if ((cur->ai_family != AF_INET && cur->ai_family != AF_INET6) ||
            !cur->ai_addr || cur->ai_addrlen > sizeof(addr)) {
          continue;
        }
        if (preferred_family != AF_UNSPEC &&
            cur->ai_family != preferred_family) {
          saw_other_family = true;
          continue;
        }
        std::memcpy(&addr, cur->ai_addr, cur->ai_addrlen);
        len = static_cast<socklen_t>(cur->ai_addrlen);
        found = true;
        break;
      }
      freeaddrinfo(res);
    }
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->found = found;
      st->family_mismatch = (!found && saw_other_family);
      st->addr = addr;
      st->len = len;
      st->done = true;
    }
    st->cv.notify_one();
  }).detach();

  std::unique_lock<std::mutex> lock(st->mu);
  st->cv.wait_for(lock, std::chrono::milliseconds(1500),
                  [&]() { return st->done; });
  if (!st->done || !st->found) {
    if (out_family_mismatch && st->done && st->family_mismatch) {
      *out_family_mismatch = true;
    }
    return false;
  }
  out_addr = st->addr;
  out_len = st->len;
  return true;
}

void TryBindLocalSource(SocketHandle sock, int family,
                        const std::string& local_ip) {
  if (local_ip.empty()) return;
  const std::string clean_ip = StripBrackets(TrimWhitespace(local_ip));
  if (clean_ip.empty()) return;

  if (family == AF_INET) {
    sockaddr_in local_addr{};
    local_addr.sin_family = AF_INET;
    local_addr.sin_port = 0;
    if (inet_pton(AF_INET, clean_ip.c_str(), &local_addr.sin_addr) == 1) {
      // Best-effort source bind; if bind fails, fall back cleanly to OS route.
      (void)bind(sock, reinterpret_cast<const sockaddr*>(&local_addr),
                 static_cast<socklen_t>(sizeof(local_addr)));
    }
  } else if (family == AF_INET6) {
    sockaddr_in6 local_addr{};
    local_addr.sin6_family = AF_INET6;
    local_addr.sin6_port = 0;
    if (inet_pton(AF_INET6, clean_ip.c_str(), &local_addr.sin6_addr) == 1) {
      (void)bind(sock, reinterpret_cast<const sockaddr*>(&local_addr),
                 static_cast<socklen_t>(sizeof(local_addr)));
    }
  }
}

struct TargetProbeOutcome {
  bool done = false;
  bool healthy = false;
  bool refused = false;
  bool timed_out = false;
  bool skipped_family = false;
  int err = 0;
};

void ProbeTargetsConcurrent(const std::string& local_ip,
                            const std::vector<FirewallProbeTarget>& targets,
                            uint32_t timeout_ms,
                            const std::atomic<bool>* cancel_flag,
                            std::vector<TargetProbeOutcome>& outcomes) {
  outcomes.assign(targets.size(), TargetProbeOutcome{});
  if (targets.empty()) return;

  ScopedWsa wsa;
  if (!wsa.ok()) {
    for (auto& o : outcomes) {
      o.done = true;
      o.err = LastSocketError();
    }
    return;
  }

  struct PendingSocket {
    size_t index = 0;
    SocketHandle sock = kInvalidSocket;
  };
  std::vector<PendingSocket> pending;
  pending.reserve(targets.size());

  auto cleanup_all = [&]() {
    for (auto& p : pending) {
      CloseSocket(p.sock);
      p.sock = kInvalidSocket;
    }
    pending.clear();
  };

  const int preferred_family = DetectIpAddressFamily(local_ip);
  for (size_t i = 0; i < targets.size(); ++i) {
    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
      cleanup_all();
      return;
    }

    sockaddr_storage addr{};
    socklen_t addr_len = 0;
    bool family_mismatch = false;
    if (!ResolveTargetAddress(targets[i], preferred_family, addr, addr_len,
                              &family_mismatch)) {
      outcomes[i].done = true;
      outcomes[i].skipped_family = family_mismatch;
      outcomes[i].err = family_mismatch ? 0 : EINVAL;
      continue;
    }

    SocketHandle sock =
        socket(addr.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kInvalidSocket) {
      outcomes[i].done = true;
      outcomes[i].err = LastSocketError();
      continue;
    }

    if (!SetNonBlocking(sock)) {
      outcomes[i].done = true;
      outcomes[i].err = LastSocketError();
      CloseSocket(sock);
      continue;
    }

    TryBindLocalSource(sock, addr.ss_family, local_ip);

    const int rc =
        connect(sock, reinterpret_cast<const sockaddr*>(&addr), addr_len);
    if (rc == 0) {
      outcomes[i].done = true;
      outcomes[i].healthy = true;
      outcomes[i].refused = false;
      outcomes[i].err = 0;
      CloseSocket(sock);
      continue;
    }

    const int err = LastSocketError();
    if (IsInProgressError(err)) {
      pending.push_back(PendingSocket{i, sock});
    } else if (IsRefusedError(err)) {
      outcomes[i].done = true;
      outcomes[i].healthy = true;
      outcomes[i].refused = true;
      outcomes[i].err = err;
      CloseSocket(sock);
    } else {
      outcomes[i].done = true;
      outcomes[i].healthy = false;
      outcomes[i].refused = false;
      outcomes[i].timed_out = IsTimedOutError(err);
      outcomes[i].err = err;
      CloseSocket(sock);
    }
  }

  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);

  while (!pending.empty()) {
    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
      cleanup_all();
      return;
    }

    const auto now = Clock::now();
    if (now >= deadline) break;

    const auto remaining_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    int slice_ms = static_cast<int>(
        std::min<int64_t>(remaining_ms > 0 ? remaining_ms : 1, 50));
    if (!cancel_flag) {
      slice_ms = static_cast<int>(
          std::min<int64_t>(remaining_ms > 0 ? remaining_ms : 1, 30000));
    }

#ifdef _WIN32
    std::vector<WSAPOLLFD> fds(pending.size());
#else
    std::vector<struct pollfd> fds(pending.size());
#endif
    for (size_t i = 0; i < pending.size(); ++i) {
      fds[i].fd = pending[i].sock;
      fds[i].events = POLLOUT;
      fds[i].revents = 0;
    }

    const int ready = PollSockets(fds.data(), fds.size(), slice_ms);
    if (ready < 0) {
      const int poll_err = LastSocketError();
#ifndef _WIN32
      if (poll_err == EINTR) continue;
#endif
      for (auto& p : pending) {
        outcomes[p.index].done = true;
        outcomes[p.index].err = poll_err;
      }
      cleanup_all();
      return;
    }

    if (ready == 0) continue;

    std::vector<PendingSocket> still_pending;
    still_pending.reserve(pending.size());

    for (size_t i = 0; i < pending.size(); ++i) {
      const auto revents = fds[i].revents;
      if (revents == 0) {
        still_pending.push_back(pending[i]);
        continue;
      }

      auto& o = outcomes[pending[i].index];
      o.done = true;

      if (revents & POLLNVAL) {
        o.healthy = false;
        o.err = EBADF;
      } else {
        int so_err = 0;
        socklen_t so_err_len = static_cast<socklen_t>(sizeof(so_err));
        if (getsockopt(pending[i].sock, SOL_SOCKET, SO_ERROR,
                       reinterpret_cast<char*>(&so_err), &so_err_len) != 0) {
          so_err = LastSocketError();
        }
        o.err = so_err;
        if (so_err == 0) {
          o.healthy = true;
          o.refused = false;
        } else if (IsRefusedError(so_err)) {
          o.healthy = true;
          o.refused = true;
        } else {
          o.healthy = false;
          o.refused = false;
          o.timed_out = IsTimedOutError(so_err);
        }
      }

      CloseSocket(pending[i].sock);
    }

    pending = std::move(still_pending);
  }

  for (auto& p : pending) {
    auto& o = outcomes[p.index];
    o.done = true;
    o.healthy = false;
    o.refused = false;
    o.timed_out = true;
    o.err = kTimedOutError;
    CloseSocket(p.sock);
  }
  pending.clear();
}

}  // namespace

FirewallProbeConfig FirewallProbeConfig::FromEnvironment() {
  FirewallProbeConfig config;

  if (const char* env_enabled = std::getenv("MINIRTC_PUNCH_FIREWALL_PROBE")) {
    const std::string v = ToLowerAscii(TrimWhitespace(env_enabled));
    if (v == "0" || v == "false" || v == "off" || v == "no") {
      config.enabled = false;
    } else if (v == "1" || v == "true" || v == "on" || v == "yes") {
      config.enabled = true;
    }
  }

  if (const char* env_delay = std::getenv("MINIRTC_PUNCH_FIREWALL_DELAY_MS")) {
    uint32_t parsed = 0;
    if (ParseUint32(TrimWhitespace(env_delay), parsed)) {
      config.delay_ms = parsed;
    }
  }

  if (const char* env_timeout =
          std::getenv("MINIRTC_PUNCH_FIREWALL_TIMEOUT_MS")) {
    uint32_t parsed = 0;
    if (ParseUint32(TrimWhitespace(env_timeout), parsed) && parsed > 0) {
      config.timeout_ms = parsed;
    }
  }

  if (const char* env_probes = std::getenv("MINIRTC_PUNCH_FIREWALL_PROBES")) {
    std::vector<FirewallProbeTarget> parsed_targets;
    std::istringstream ss(env_probes);
    std::string item;
    while (std::getline(ss, item, ',')) {
      FirewallProbeTarget target;
      if (ParseTargetEntry(item, target)) {
        parsed_targets.push_back(std::move(target));
      }
    }
    if (!parsed_targets.empty()) {
      config.targets = std::move(parsed_targets);
    }
  }

  return config;
}

PunchFirewallProbe::PunchFirewallProbe(FirewallProbeConfig config)
    : config_(std::move(config)) {}

PunchFirewallProbe::~PunchFirewallProbe() { Cancel(); }

bool PunchFirewallProbe::Start(
    const std::string& local_ip,
    std::function<void(const FirewallProbeResult&)> on_complete,
    bool immediate) {
  if (!config_.enabled || config_.targets.empty()) return false;

  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    if (state_ == FirewallProbeState::Probing) return false;
  }

  if (worker_.joinable()) {
    worker_.join();
  }

  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    cancelled_.store(false, std::memory_order_release);
    state_ = FirewallProbeState::Probing;
    result_ = FirewallProbeResult{};
    result_.state = FirewallProbeState::Probing;
    result_.total_targets = config_.targets.size();
  }

  worker_ = std::thread(&PunchFirewallProbe::RunProbe, this, local_ip,
                        std::move(on_complete), immediate);
  worker_id_.store(worker_.get_id(), std::memory_order_release);
  return true;
}

void PunchFirewallProbe::Cancel() {
  cancelled_.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    if (state_ == FirewallProbeState::Probing) {
      state_ = FirewallProbeState::Idle;
      result_.state = FirewallProbeState::Idle;
    }
    cv_.notify_all();
  }

  if (worker_id_.load(std::memory_order_acquire) ==
      std::this_thread::get_id()) {
    return;
  }

  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  if (worker_.joinable()) {
    worker_.join();
  }
  worker_id_.store(std::thread::id{}, std::memory_order_release);
}

FirewallProbeState PunchFirewallProbe::state() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return state_;
}

FirewallProbeResult PunchFirewallProbe::result() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return result_;
}

bool PunchFirewallProbe::ProbeSingleTarget(const std::string& local_ip,
                                           const FirewallProbeTarget& target,
                                           uint32_t timeout_ms,
                                           int* out_errno,
                                           bool* out_refused) {
  if (out_errno) *out_errno = 0;
  if (out_refused) *out_refused = false;

  std::vector<FirewallProbeTarget> single{target};
  std::vector<TargetProbeOutcome> outcomes;
  ProbeTargetsConcurrent(local_ip, single, timeout_ms, nullptr, outcomes);
  if (outcomes.empty()) return false;

  if (out_errno) *out_errno = outcomes[0].err;
  if (out_refused) *out_refused = outcomes[0].refused;
  return outcomes[0].healthy;
}

void PunchFirewallProbe::RunProbe(
    std::string local_ip,
    std::function<void(const FirewallProbeResult&)> on_complete,
    bool immediate) {
  if (!immediate && config_.delay_ms > 0) {
    std::unique_lock<std::mutex> lock(state_mutex_);
    cv_.wait_for(lock, std::chrono::milliseconds(config_.delay_ms), [this] {
      return cancelled_.load(std::memory_order_acquire);
    });
    if (cancelled_.load(std::memory_order_acquire)) return;
  }

  if (cancelled_.load(std::memory_order_acquire)) return;

  std::vector<TargetProbeOutcome> outcomes;
  ProbeTargetsConcurrent(local_ip, config_.targets, config_.timeout_ms,
                         &cancelled_, outcomes);

  if (cancelled_.load(std::memory_order_acquire)) return;

  FirewallProbeResult final_result;
  size_t tested_targets = 0;
  std::ostringstream detail;

  for (size_t i = 0; i < config_.targets.size(); ++i) {
    if (i > 0) detail << "; ";
    const auto& t = config_.targets[i];
    const auto& o = outcomes[i];
    detail << t.host << ":" << t.port << "=";
    if (o.skipped_family) {
      detail << "skipped-family";
      continue;
    }
    ++tested_targets;
    if (o.healthy && !o.refused) {
      ++final_result.reachable_targets;
      detail << "connected";
    } else if (o.healthy && o.refused) {
      ++final_result.refused_targets;
      detail << "refused(err=" << o.err << ")";
    } else if (o.timed_out) {
      ++final_result.timed_out_targets;
      detail << "timeout(err=" << o.err << ")";
    } else {
      detail << "unreachable(err=" << o.err << ")";
    }
  }

  final_result.total_targets = tested_targets;
  // Never falsely classify as Blocked when zero targets matched the active
  // address family (e.g., IPv6-only host with IPv4-only targets).
  if (tested_targets == 0) {
    final_result.state = FirewallProbeState::Healthy;
  } else {
    final_result.state =
        (final_result.reachable_targets == 0 &&
         final_result.refused_targets == 0)
            ? FirewallProbeState::Blocked
            : FirewallProbeState::Healthy;
  }
  final_result.detail = detail.str();

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (cancelled_.load(std::memory_order_acquire)) return;
    state_ = final_result.state;
    result_ = final_result;
  }

  if (on_complete) {
    on_complete(final_result);
  }
}

}  // namespace minirtc
