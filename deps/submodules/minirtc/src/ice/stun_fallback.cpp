/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "nat_traversal.h"
#include "stun_fallback.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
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
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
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
#endif

namespace minirtc {

namespace {

std::string Trim(const std::string& value) {
  return TrimIceWhitespace(value);
}

std::string NormalizeHost(const std::string& raw) {
  std::string host = Trim(raw);
  if (host.empty()) return {};
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  if (host.empty() || host.find_first_of(" \t\r\n") != std::string::npos) {
    return {};
  }
  const auto zone = host.find('%');
  std::transform(host.begin(),
                 zone == std::string::npos ? host.end() : host.begin() + zone,
                 host.begin(), [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return host;
}

std::string ToLowerAscii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

bool ParsePort(const std::string& text, uint16_t& port_out) {
  if (text.empty()) return false;
  uint32_t value = 0;
  const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
  if (res.ec != std::errc{} || res.ptr != text.data() + text.size() ||
      value == 0 || value > 65535) {
    return false;
  }
  port_out = static_cast<uint16_t>(value);
  return true;
}

bool ParseStunEntry(const std::string& raw, StunEndpoint& out,
                    uint16_t default_port = 3478) {
  std::string token = Trim(raw);
  if (token.empty()) return false;

  const std::string lower = ToLowerAscii(token);
  if (token.size() > 7 && lower.compare(0, 7, "stun://") == 0) {
    token.erase(0, 7);
  } else if (token.size() > 5 && lower.compare(0, 5, "stun:") == 0) {
    token.erase(0, 5);
  }
  while (!token.empty() && token.back() == '/') {
    token.pop_back();
  }
  token = Trim(token);
  if (token.empty()) return false;

  std::string host;
  uint16_t port = default_port;

  if (token.front() == '[') {
    const auto close_bracket = token.find(']');
    if (close_bracket == std::string::npos) return false;
    host = NormalizeHost(token.substr(1, close_bracket - 1));
    if (host.empty()) return false;
    if (close_bracket + 1 < token.size()) {
      if (token[close_bracket + 1] != ':') return false;
      if (!ParsePort(Trim(token.substr(close_bracket + 2)), port)) return false;
    }
  } else {
    const auto first_colon = token.find(':');
    const auto last_colon = token.rfind(':');
    if (first_colon != std::string::npos && first_colon == last_colon) {
      host = NormalizeHost(token.substr(0, last_colon));
      if (host.empty() || !ParsePort(Trim(token.substr(last_colon + 1)), port)) {
        return false;
      }
    } else {
      host = NormalizeHost(token);
      if (host.empty()) return false;
    }
  }

  if (port == 0) return false;
  out.host = std::move(host);
  out.port = port;
  return true;
}

std::vector<StunEndpoint> BuiltinFallbackStunServers() {
  return {
      {"stun.miwifi.com", 3478},
      {"stun.chat.bilibili.com", 3478},
      {"stun.hitv.com", 3478},
      {"stun.qq.com", 3478},
      {"stun.cloudflare.com", 3478},
      {"stun.l.google.com", 19302},
  };
}

std::vector<StunEndpoint> BuiltinFallbackTcpStunServers() {
  return {
      {"stun.hot-chilli.net", 3478},
      {"stun.fitauto.ru", 3478},
      {"turn.cloudflare.com", 3478},
      {"fwa.lifesizecloud.com", 3478},
      {"global.turn.twilio.com", 3478},
  };
}

#ifdef _WIN32
using DnsSocketHandle = SOCKET;
constexpr DnsSocketHandle kInvalidDnsSocket = INVALID_SOCKET;

class ScopedDnsWsa {
 public:
  ScopedDnsWsa() {
    WSADATA data{};
    initialized_ = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
  }
  ~ScopedDnsWsa() {
    if (initialized_) WSACleanup();
  }
  bool ok() const { return initialized_; }

 private:
  bool initialized_ = false;
};

void CloseDnsSocket(DnsSocketHandle s) {
  if (s != kInvalidDnsSocket) closesocket(s);
}

bool SetDnsSocketNonBlocking(DnsSocketHandle s) {
  u_long mode = 1;
  return ioctlsocket(s, FIONBIO, &mode) == 0;
}

int LastDnsSocketError() { return WSAGetLastError(); }

bool IsDnsWouldBlock(int err) { return err == WSAEWOULDBLOCK; }
#else
using DnsSocketHandle = int;
constexpr DnsSocketHandle kInvalidDnsSocket = -1;

class ScopedDnsWsa {
 public:
  bool ok() const { return true; }
};

void CloseDnsSocket(DnsSocketHandle s) {
  if (s != kInvalidDnsSocket) close(s);
}

bool SetDnsSocketNonBlocking(DnsSocketHandle s) {
  const int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return false;
  if (fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) return false;
  (void)fcntl(s, F_SETFD, FD_CLOEXEC);
  return true;
}

int LastDnsSocketError() { return errno; }

bool IsDnsWouldBlock(int err) { return err == EAGAIN || err == EWOULDBLOCK; }
#endif

class ScopedDnsSocket {
 public:
  explicit ScopedDnsSocket(DnsSocketHandle s = kInvalidDnsSocket) : sock_(s) {}
  ~ScopedDnsSocket() { CloseDnsSocket(sock_); }
  ScopedDnsSocket(const ScopedDnsSocket&) = delete;
  ScopedDnsSocket& operator=(const ScopedDnsSocket&) = delete;
  ScopedDnsSocket(ScopedDnsSocket&& other) noexcept : sock_(other.sock_) {
    other.sock_ = kInvalidDnsSocket;
  }
  ScopedDnsSocket& operator=(ScopedDnsSocket&& other) noexcept {
    if (this != &other) {
      CloseDnsSocket(sock_);
      sock_ = other.sock_;
      other.sock_ = kInvalidDnsSocket;
    }
    return *this;
  }
  DnsSocketHandle get() const { return sock_; }
  bool valid() const { return sock_ != kInvalidDnsSocket; }

 private:
  DnsSocketHandle sock_ = kInvalidDnsSocket;
};

void WriteBe16(uint8_t* dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>((value >> 8) & 0xFF);
  dst[1] = static_cast<uint8_t>(value & 0xFF);
}

uint16_t ReadBe16(const uint8_t* src) {
  return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                               static_cast<uint16_t>(src[1]));
}

uint16_t GenerateDnsTxId() {
  std::random_device rd;
  const uint64_t seed =
      (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
      static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count());
  std::mt19937_64 gen(seed);
  return static_cast<uint16_t>(gen() & 0xFFFFu);
}

bool SkipDnsName(const uint8_t* data, size_t len, size_t& offset) {
  size_t cur = offset;
  bool jumped = false;
  size_t end_offset = 0;
  size_t jumps = 0;
  size_t labels = 0;

  while (true) {
    if (cur >= len) return false;
    const uint8_t label = data[cur];
    if (label == 0) {
      if (!jumped) end_offset = cur + 1;
      offset = end_offset;
      return true;
    }
    const uint8_t tag = static_cast<uint8_t>(label & 0xC0u);
    if (tag == 0xC0u) {
      if (cur + 1 >= len) return false;
      const size_t ptr =
          (static_cast<size_t>(label & 0x3Fu) << 8) | data[cur + 1];
      if (ptr >= len) return false;
      if (!jumped) {
        end_offset = cur + 2;
        jumped = true;
      }
      if (++jumps > 16) return false;
      cur = ptr;
      continue;
    }
    if (tag != 0) return false;
    if (++labels > 128) return false;
    const size_t next = cur + 1 + static_cast<size_t>(label);
    if (next > len) return false;
    cur = next;
  }
}

bool ParseDnsServerSockaddr(const std::string& spec, sockaddr_storage& out,
                            socklen_t& out_len) {
  StunEndpoint ep;
  if (!ParseStunEntry(spec, ep, 53)) return false;

  std::memset(&out, 0, sizeof(out));
  in_addr v4{};
  if (inet_pton(AF_INET, ep.host.c_str(), &v4) == 1) {
    auto* sin = reinterpret_cast<sockaddr_in*>(&out);
    sin->sin_family = AF_INET;
    sin->sin_port = htons(ep.port);
    sin->sin_addr = v4;
    out_len = static_cast<socklen_t>(sizeof(sockaddr_in));
    return true;
  }

  in6_addr v6{};
  if (inet_pton(AF_INET6, ep.host.c_str(), &v6) == 1) {
    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&out);
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(ep.port);
    sin6->sin6_addr = v6;
    out_len = static_cast<socklen_t>(sizeof(sockaddr_in6));
    return true;
  }

  return false;
}

std::vector<std::string> DiscoverSystemDnsServers() {
  std::vector<std::string> servers;
  std::unordered_set<std::string> seen;

  auto add_server = [&](const std::string& raw) {
    const std::string norm = NormalizeHost(raw);
    if (norm.empty()) return;
    sockaddr_storage ss{};
    socklen_t ss_len = 0;
    if (!ParseDnsServerSockaddr(norm, ss, ss_len)) return;
    if (seen.insert(norm).second) {
      servers.push_back(norm);
    }
  };

#ifndef _WIN32
  std::ifstream resolv("/etc/resolv.conf");
  if (resolv.is_open()) {
    std::string line;
    while (std::getline(resolv, line) && servers.size() < 3) {
      const auto comment = line.find_first_of("#;");
      if (comment != std::string::npos) line.erase(comment);
      std::istringstream iss(line);
      std::string key, addr;
      if (iss >> key >> addr && key == "nameserver") {
        add_server(addr);
      }
    }
  }
#endif

  add_server("223.5.5.5");
  add_server("119.29.29.29");
  add_server("8.8.8.8");
  return servers;
}

}  // namespace

std::vector<StunEndpoint> DefaultFallbackStunServers() {
  if (const char* env_servers = std::getenv("MINIRTC_FALLBACK_STUN_SERVERS")) {
    std::vector<StunEndpoint> parsed;
    std::unordered_set<std::string> seen;
    std::istringstream ss(env_servers);
    std::string item;
    while (std::getline(ss, item, ',')) {
      StunEndpoint ep;
      if (!ParseStunEntry(item, ep)) continue;
      const std::string key = ep.ToString();
      if (seen.insert(key).second) {
        parsed.push_back(std::move(ep));
      }
    }
    if (!parsed.empty()) {
      return parsed;
    }
  }
  return BuiltinFallbackStunServers();
}

std::vector<StunEndpoint> DefaultFallbackTcpStunServers() {
  if (const char* env_servers =
          std::getenv("MINIRTC_FALLBACK_TCP_STUN_SERVERS")) {
    std::vector<StunEndpoint> parsed;
    std::unordered_set<std::string> seen;
    std::istringstream ss(env_servers);
    std::string item;
    while (std::getline(ss, item, ',')) {
      StunEndpoint ep;
      if (!ParseStunEntry(item, ep)) continue;
      const std::string key = ep.ToString();
      if (seen.insert(key).second) {
        parsed.push_back(std::move(ep));
      }
    }
    if (!parsed.empty()) {
      return parsed;
    }
  }
  return BuiltinFallbackTcpStunServers();
}

bool StunFallbackEnabledByEnvironment() {
  const char* env = std::getenv("MINIRTC_STUN_FALLBACK");
  if (!env) return true;
  const std::string v = ToLowerAscii(Trim(env));
  if (v == "0" || v == "false" || v == "off" || v == "no") {
    return false;
  }
  return true;
}

StunAugmentResult AugmentStunServers(
    const std::vector<StunEndpoint>& configured,
    const std::vector<std::string>& turn_hosts,
    bool allow_fallback,
    size_t min_distinct,
    size_t max_total,
    const std::vector<StunEndpoint>* custom_fallback_pool) {
  StunAugmentResult result;
  if (max_total == 0) return result;

  std::unordered_set<std::string> turn_host_set;
  turn_host_set.reserve(turn_hosts.size());
  for (const auto& host : turn_hosts) {
    const std::string norm = NormalizeHost(host);
    if (!norm.empty()) {
      turn_host_set.insert(norm);
    }
  }

  std::unordered_set<std::string> seen_endpoints;
  std::unordered_set<std::string> all_hosts;
  std::unordered_set<std::string> independent_hosts;

  for (const auto& raw_ep : configured) {
    if (result.endpoints.size() >= max_total) break;
    const std::string host = NormalizeHost(raw_ep.host);
    if (host.empty() || raw_ep.port == 0) continue;

    StunEndpoint normalized{host, raw_ep.port};
    const std::string ep_key = normalized.ToString();
    if (!seen_endpoints.insert(ep_key).second) continue;

    result.endpoints.push_back(std::move(normalized));
    all_hosts.insert(host);
    if (turn_host_set.find(host) == turn_host_set.end()) {
      independent_hosts.insert(host);
    }
  }

  result.configured_distinct = independent_hosts.size();
  result.turn_isolated =
      !all_hosts.empty() && (all_hosts.size() > independent_hosts.size());

  if (!allow_fallback || independent_hosts.size() >= min_distinct ||
      result.endpoints.size() >= max_total) {
    return result;
  }

  const std::vector<StunEndpoint> default_pool =
      custom_fallback_pool ? std::vector<StunEndpoint>{}
                           : DefaultFallbackStunServers();
  const auto& pool = custom_fallback_pool ? *custom_fallback_pool : default_pool;

  for (const auto& raw_ep : pool) {
    if (independent_hosts.size() >= min_distinct ||
        result.endpoints.size() >= max_total) {
      break;
    }
    const std::string host = NormalizeHost(raw_ep.host);
    if (host.empty() || raw_ep.port == 0) continue;
    if (turn_host_set.find(host) != turn_host_set.end()) continue;
    if (all_hosts.find(host) != all_hosts.end()) continue;

    StunEndpoint normalized{host, raw_ep.port};
    const std::string ep_key = normalized.ToString();
    if (!seen_endpoints.insert(ep_key).second) continue;

    result.endpoints.push_back(std::move(normalized));
    all_hosts.insert(host);
    independent_hosts.insert(host);
    ++result.added_fallback;
  }

  return result;
}

std::vector<uint8_t> BuildDnsTxtQuery(const std::string& domain,
                                      uint16_t tx_id) {
  std::string clean = Trim(domain);
  if (!clean.empty() && clean.back() == '.') {
    clean.pop_back();
  }
  if (clean.empty() || clean.size() > 253) {
    return {};
  }

  std::vector<uint8_t> pkt;
  pkt.reserve(12 + clean.size() + 6);
  pkt.resize(12, 0);
  WriteBe16(pkt.data() + 0, tx_id);
  WriteBe16(pkt.data() + 2, 0x0100u);  // Standard query, RD=1.
  WriteBe16(pkt.data() + 4, 1u);       // QDCOUNT = 1.

  size_t pos = 0;
  while (pos < clean.size()) {
    const size_t dot = clean.find('.', pos);
    const size_t end = (dot == std::string::npos) ? clean.size() : dot;
    const size_t label_len = end - pos;
    if (label_len == 0 || label_len > 63) {
      return {};
    }
    pkt.push_back(static_cast<uint8_t>(label_len));
    for (size_t i = pos; i < end; ++i) {
      const unsigned char c = static_cast<unsigned char>(clean[i]);
      if (c <= 0x20u || c >= 0x7Fu) {
        return {};
      }
      pkt.push_back(static_cast<uint8_t>(std::tolower(c)));
    }
    if (dot == std::string::npos) break;
    pos = dot + 1;
    if (pos == clean.size()) return {};
  }

  pkt.push_back(0x00u);  // Root label terminator.
  // QTYPE = TXT (16), QCLASS = IN (1).
  pkt.push_back(0x00u);
  pkt.push_back(0x10u);
  pkt.push_back(0x00u);
  pkt.push_back(0x01u);
  return pkt;
}

std::vector<std::string> ParseDnsTxtResponse(const uint8_t* data, size_t len,
                                             uint16_t expected_tx_id) {
  std::vector<std::string> results;
  if (!data || len < 12) return results;

  if (ReadBe16(data + 0) != expected_tx_id) return results;
  const uint16_t flags = ReadBe16(data + 2);
  if ((flags & 0x8000u) == 0) return results;  // Not a response.
  if ((flags & 0x000Fu) != 0) return results;  // Non-zero RCODE.

  const uint16_t qdcount = ReadBe16(data + 4);
  const uint16_t ancount = ReadBe16(data + 6);

  size_t offset = 12;
  for (uint16_t i = 0; i < qdcount; ++i) {
    if (!SkipDnsName(data, len, offset)) return {};
    if (offset + 4 > len) return {};
    offset += 4;  // QTYPE + QCLASS
  }

  for (uint16_t i = 0; i < ancount; ++i) {
    if (!SkipDnsName(data, len, offset)) break;
    if (offset + 10 > len) break;
    const uint16_t rr_type = ReadBe16(data + offset + 0);
    const uint16_t rr_class = ReadBe16(data + offset + 2);
    const uint16_t rdlength = ReadBe16(data + offset + 8);
    offset += 10;
    if (offset + rdlength > len) break;

    if (rr_type == 16u && rr_class == 1u) {
      std::string txt;
      size_t p = offset;
      const size_t rr_end = offset + rdlength;
      bool valid_txt = true;
      while (p < rr_end) {
        const uint8_t chunk_len = data[p++];
        if (p + chunk_len > rr_end) {
          valid_txt = false;
          break;
        }
        txt.append(reinterpret_cast<const char*>(data + p), chunk_len);
        p += chunk_len;
      }
      if (valid_txt) {
        results.push_back(std::move(txt));
      }
    }
    offset += rdlength;
  }

  return results;
}

std::vector<std::string> QueryDnsTxtRecords(
    const std::string& domain, uint32_t timeout_ms,
    const std::vector<std::string>& dns_servers) {
  const uint16_t tx_id = GenerateDnsTxId();
  const auto query = BuildDnsTxtQuery(domain, tx_id);
  if (query.empty()) return {};

  ScopedDnsWsa wsa;
  if (!wsa.ok()) return {};

  const std::vector<std::string> server_list =
      dns_servers.empty() ? DiscoverSystemDnsServers() : dns_servers;
  if (server_list.empty()) return {};

  using Clock = std::chrono::steady_clock;
  const uint32_t effective_timeout =
      std::min<uint32_t>(timeout_ms > 0 ? timeout_ms : 1200u, 1500u);
  const auto total_deadline =
      Clock::now() + std::chrono::milliseconds(effective_timeout);

  struct PendingDnsQuery {
    ScopedDnsSocket sock;
    bool retransmitted = false;
  };
  std::vector<PendingDnsQuery> pending;
  pending.reserve(server_list.size());

  auto send_query = [&](DnsSocketHandle s) -> bool {
    const auto sent = send(s, reinterpret_cast<const char*>(query.data()),
#ifdef _WIN32
                           static_cast<int>(query.size()),
#else
                           query.size(),
#endif
                           0);
    return sent >= 0 && static_cast<size_t>(sent) == query.size();
  };

  for (size_t idx = 0; idx < server_list.size() && pending.size() < 4; ++idx) {
    sockaddr_storage srv_addr{};
    socklen_t srv_len = 0;
    if (!ParseDnsServerSockaddr(server_list[idx], srv_addr, srv_len)) {
      continue;
    }
    ScopedDnsSocket sock(socket(srv_addr.ss_family, SOCK_DGRAM, IPPROTO_UDP));
    if (!sock.valid() || !SetDnsSocketNonBlocking(sock.get())) {
      continue;
    }
    if (connect(sock.get(), reinterpret_cast<const sockaddr*>(&srv_addr),
                srv_len) != 0) {
      continue;
    }
    if (!send_query(sock.get())) continue;
    pending.push_back(PendingDnsQuery{std::move(sock), false});
  }
  if (pending.empty()) return {};

  const auto retry_at =
      Clock::now() +
      std::chrono::milliseconds(std::max<uint32_t>(150u, effective_timeout / 3));
  std::array<uint8_t, 2048> recv_buf{};

  while (!pending.empty()) {
    const auto cur = Clock::now();
    if (cur >= total_deadline) break;

    if (cur >= retry_at) {
      for (auto& q : pending) {
        if (!q.retransmitted) {
          (void)send_query(q.sock.get());
          q.retransmitted = true;
        }
      }
    }

    const auto rem =
        std::chrono::duration_cast<std::chrono::milliseconds>(total_deadline -
                                                              cur)
            .count();
    const int slice_ms =
        static_cast<int>(std::min<int64_t>(rem > 0 ? rem : 1, 50));

#ifdef _WIN32
    std::vector<WSAPOLLFD> pfds(pending.size());
#else
    std::vector<struct pollfd> pfds(pending.size());
#endif
    for (size_t i = 0; i < pending.size(); ++i) {
      pfds[i].fd = pending[i].sock.get();
      pfds[i].events = POLLIN;
      pfds[i].revents = 0;
    }
#ifdef _WIN32
    const int ready =
        WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), slice_ms);
#else
    const int ready =
        poll(pfds.data(), static_cast<nfds_t>(pfds.size()), slice_ms);
#endif
    if (ready < 0) {
#ifndef _WIN32
      if (LastDnsSocketError() == EINTR) continue;
#endif
      break;
    }
    if (ready == 0) continue;

    for (size_t i = 0; i < pending.size();) {
      if ((pfds[i].revents & (POLLIN | POLLERR | POLLHUP)) == 0) {
        ++i;
        continue;
      }
      bool drop_socket = false;
      while (true) {
        const auto n =
            recv(pending[i].sock.get(),
                 reinterpret_cast<char*>(recv_buf.data()),
#ifdef _WIN32
                 static_cast<int>(recv_buf.size()),
#else
                 recv_buf.size(),
#endif
                 0);
        if (n < 0) {
          if (IsDnsWouldBlock(LastDnsSocketError())) break;
          drop_socket = true;
          break;
        }
        if (n == 0) {
          drop_socket = true;
          break;
        }
        const size_t pkt_len = static_cast<size_t>(n);
        if (pkt_len >= 12 && ReadBe16(recv_buf.data()) == tx_id &&
            (ReadBe16(recv_buf.data() + 2) & 0x8000u) != 0) {
          auto records =
              ParseDnsTxtResponse(recv_buf.data(), pkt_len, tx_id);
          if (!records.empty()) {
            return records;
          }
          drop_socket = true;
          break;
        }
      }
      if (drop_socket) {
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
        pfds.erase(pfds.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        ++i;
      }
    }
  }

  return {};
}

std::vector<StunEndpoint> ParseStunEndpointsFromTxtRecords(
    const std::vector<std::string>& txt_records, uint16_t default_port) {
  std::vector<StunEndpoint> endpoints;
  std::unordered_set<std::string> seen;

  for (const auto& record : txt_records) {
    size_t pos = 0;
    while (pos < record.size()) {
      const size_t start =
          record.find_first_not_of(" \t\r\n,;", pos);
      if (start == std::string::npos) break;
      const size_t end = record.find_first_of(" \t\r\n,;", start);
      const std::string token = (end == std::string::npos)
                                    ? record.substr(start)
                                    : record.substr(start, end - start);
      StunEndpoint ep;
      if (ParseStunEntry(token, ep, default_port)) {
        // Reject poisoned loopback / unspecified / RFC1918 / link-local IPs
        // returned inside DNS TXT records while keeping hostnames and valid
        // public IP literals (including RFC 5737 & global IPv6).
        if (DetectIpFamily(ep.host) != 0 && !IsPublicAddressForPunch(ep.host)) {
          if (end == std::string::npos) break;
          pos = end + 1;
          continue;
        }
        const std::string key = ep.ToString();
        if (seen.insert(key).second) {
          endpoints.push_back(std::move(ep));
        }
      }
      if (end == std::string::npos) break;
      pos = end + 1;
    }
  }

  return endpoints;
}

std::vector<StunEndpoint> ResolveStunTxtDomain(
    const std::string& domain, uint32_t timeout_ms,
    const DnsTxtResolver& custom_resolver) {
  const std::string clean = Trim(domain);
  if (clean.empty()) return {};

  const std::vector<std::string> records =
      custom_resolver ? custom_resolver(clean, timeout_ms)
                      : QueryDnsTxtRecords(clean, timeout_ms);
  return ParseStunEndpointsFromTxtRecords(records, 3478);
}

std::vector<StunEndpoint> ExpandStunEndpointSpecs(
    const std::vector<StunEndpoint>& configured, uint32_t txt_timeout_ms,
    const DnsTxtResolver& custom_resolver) {
  std::vector<StunEndpoint> expanded;
  std::unordered_set<std::string> seen;

  auto append_unique = [&](StunEndpoint ep) {
    if (ep.host.empty() || ep.port == 0) return;
    const std::string key = ep.ToString();
    if (seen.insert(key).second) {
      expanded.push_back(std::move(ep));
    }
  };

  for (const auto& raw_ep : configured) {
    const std::string trimmed = Trim(raw_ep.host);
    if (trimmed.empty()) continue;

    if (trimmed.size() > 4 &&
        ToLowerAscii(trimmed.substr(0, 4)) == "txt:") {
      const std::string domain = Trim(trimmed.substr(4));
      if (domain.empty()) continue;
      auto resolved =
          ResolveStunTxtDomain(domain, txt_timeout_ms, custom_resolver);
      for (auto& ep : resolved) {
        append_unique(std::move(ep));
      }
      continue;
    }

    const std::string host = NormalizeHost(trimmed);
    const uint16_t port = raw_ep.port != 0 ? raw_ep.port : 3478;
    if (!host.empty()) {
      append_unique(StunEndpoint{host, port});
    }
  }

  return expanded;
}

}  // namespace minirtc
