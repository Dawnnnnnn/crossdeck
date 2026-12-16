/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "port_mapping.h"
#include "punch_firewall.h"
#include "stun_fallback.h"

namespace {

using namespace minirtc;

void WriteBe16(uint8_t* dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
  dst[1] = static_cast<uint8_t>(v & 0xFF);
}

void WriteBe32(uint8_t* dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
  dst[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
  dst[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
  dst[3] = static_cast<uint8_t>(v & 0xFF);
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

struct ScopedEnv {
  std::string name;
  bool had_old = false;
  std::string old_value;

  ScopedEnv(const char* env_name, const char* value) : name(env_name) {
    if (const char* cur = std::getenv(env_name)) {
      had_old = true;
      old_value = cur;
    }
    if (value) {
      setenv(env_name, value, 1);
    } else {
      unsetenv(env_name);
    }
  }

  ~ScopedEnv() {
    if (had_old) {
      setenv(name.c_str(), old_value.c_str(), 1);
    } else {
      unsetenv(name.c_str());
    }
  }
};

// Opens a bound listening TCP socket on 127.0.0.1:0 and returns (fd, port).
std::pair<int, uint16_t> CreateLoopbackTcpListener() {
  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(fd >= 0);
  int opt = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
  assert(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
  assert(listen(fd, 8) == 0);

  socklen_t len = sizeof(addr);
  assert(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
  return {fd, ntohs(addr.sin_port)};
}

// Reserves an ephemeral loopback TCP port and immediately closes it so
// connects receive ECONNREFUSED.
uint16_t FindClosedLoopbackTcpPort() {
  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(fd >= 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
  assert(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
  socklen_t len = sizeof(addr);
  assert(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
  const uint16_t port = ntohs(addr.sin_port);
  close(fd);
  return port;
}

// ============================================================================
// 1. Firewall Probe Tests
// ============================================================================
void TestFirewallProbeConfigEnv() {
  {
    ScopedEnv e1("MINIRTC_PUNCH_FIREWALL_PROBE", nullptr);
    ScopedEnv e2("MINIRTC_PUNCH_FIREWALL_PROBES", nullptr);
    ScopedEnv e3("MINIRTC_PUNCH_FIREWALL_DELAY_MS", nullptr);
    ScopedEnv e4("MINIRTC_PUNCH_FIREWALL_TIMEOUT_MS", nullptr);

    const auto cfg = FirewallProbeConfig::FromEnvironment();
    assert(cfg.enabled == true);
    assert(cfg.delay_ms == 10000);
    assert(cfg.timeout_ms == 5000);
    assert(cfg.targets.size() == 2);
    assert(cfg.targets[0].host == "119.29.29.29" && cfg.targets[0].port == 53);
    assert(cfg.targets[1].host == "223.5.5.5" && cfg.targets[1].port == 53);
  }
  {
    ScopedEnv e1("MINIRTC_PUNCH_FIREWALL_PROBE", "0");
    ScopedEnv e2("MINIRTC_PUNCH_FIREWALL_PROBES", "1.1.1.1:443, [::1]:8053");
    ScopedEnv e3("MINIRTC_PUNCH_FIREWALL_DELAY_MS", "2500");
    ScopedEnv e4("MINIRTC_PUNCH_FIREWALL_TIMEOUT_MS", "1800");

    const auto cfg = FirewallProbeConfig::FromEnvironment();
    assert(cfg.enabled == false);
    assert(cfg.delay_ms == 2500);
    assert(cfg.timeout_ms == 1800);
    assert(cfg.targets.size() == 2);
    assert(cfg.targets[0].host == "1.1.1.1" && cfg.targets[0].port == 443);
    assert(cfg.targets[1].host == "::1" && cfg.targets[1].port == 8053);
  }
  std::cout << "[PASS] TestFirewallProbeConfigEnv\n";
}

void TestFirewallProbeReachableAndRefused() {
  // 1a. Reachable local listening TCP socket.
  auto [listen_fd, listen_port] = CreateLoopbackTcpListener();

  int err = -1;
  bool refused = true;
  const bool ok_open = PunchFirewallProbe::ProbeSingleTarget(
      "127.0.0.1", FirewallProbeTarget{"127.0.0.1", listen_port}, 1000, &err,
      &refused);
  assert(ok_open == true);
  assert(refused == false);
  assert(err == 0);

  // Full async probe on open listener -> Healthy.
  {
    FirewallProbeConfig cfg;
    cfg.enabled = true;
    cfg.delay_ms = 0;
    cfg.timeout_ms = 1000;
    cfg.targets = {{"127.0.0.1", listen_port}};

    PunchFirewallProbe probe(cfg);
    std::promise<FirewallProbeResult> done;
    auto fut = done.get_future();
    assert(probe.Start(
        "127.0.0.1",
        [&](const FirewallProbeResult& r) { done.set_value(r); }, true));
    assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto res = fut.get();
    assert(res.state == FirewallProbeState::Healthy);
    assert(res.total_targets == 1);
    assert(res.reachable_targets == 1);
    assert(res.refused_targets == 0);
    assert(probe.state() == FirewallProbeState::Healthy);
  }

  close(listen_fd);

  // 1b. Closed local port -> ECONNREFUSED still treated as Healthy!
  const uint16_t closed_port = FindClosedLoopbackTcpPort();
  err = 0;
  refused = false;
  const bool ok_closed = PunchFirewallProbe::ProbeSingleTarget(
      "127.0.0.1", FirewallProbeTarget{"127.0.0.1", closed_port}, 1000, &err,
      &refused);
  assert(ok_closed == true);
  assert(refused == true);
  assert(err != 0);

  {
    FirewallProbeConfig cfg;
    cfg.enabled = true;
    cfg.delay_ms = 0;
    cfg.timeout_ms = 1000;
    cfg.targets = {{"127.0.0.1", closed_port}};

    PunchFirewallProbe probe(cfg);
    std::promise<FirewallProbeResult> done;
    auto fut = done.get_future();
    assert(probe.Start(
        "", [&](const FirewallProbeResult& r) { done.set_value(r); }, true));
    assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto res = fut.get();
    assert(res.state == FirewallProbeState::Healthy);
    assert(res.total_targets == 1);
    assert(res.reachable_targets == 0);
    assert(res.refused_targets == 1);
    assert(probe.state() == FirewallProbeState::Healthy);
  }

  std::cout << "[PASS] TestFirewallProbeReachableAndRefused\n";
}

void TestFirewallProbeBlockedAndCancel() {
  // 1c. Unreachable / blackhole target (RFC 5737 TEST-NET-1) with short timeout
  // -> Blocked (either ETIMEDOUT or ENETUNREACH/EHOSTUNREACH, reachable==0 &&
  // refused==0).
  {
    FirewallProbeConfig cfg;
    cfg.enabled = true;
    cfg.delay_ms = 0;
    cfg.timeout_ms = 150;
    cfg.targets = {{"192.0.2.1", 81}, {"198.51.100.1", 81}};

    PunchFirewallProbe probe(cfg);
    std::promise<FirewallProbeResult> done;
    auto fut = done.get_future();
    assert(probe.Start(
        "", [&](const FirewallProbeResult& r) { done.set_value(r); }, true));
    assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto res = fut.get();
    assert(res.state == FirewallProbeState::Blocked);
    assert(res.total_targets == 2);
    assert(res.reachable_targets == 0);
    assert(res.refused_targets == 0);
    assert(probe.state() == FirewallProbeState::Blocked);
  }

  // 1d. Delayed async probe cancelled promptly (<200ms) without invoking callback.
  {
    FirewallProbeConfig cfg;
    cfg.enabled = true;
    cfg.delay_ms = 10000;
    cfg.timeout_ms = 5000;
    cfg.targets = {{"192.0.2.1", 81}};

    std::atomic<bool> callback_invoked{false};
    PunchFirewallProbe probe(cfg);
    assert(probe.Start(
        "",
        [&](const FirewallProbeResult&) { callback_invoked.store(true); },
        false));
    assert(probe.state() == FirewallProbeState::Probing);

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto t0 = std::chrono::steady_clock::now();
    probe.Cancel();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    assert(elapsed_ms < 200);
    assert(!callback_invoked.load());
    assert(probe.state() == FirewallProbeState::Idle);
  }

  std::cout << "[PASS] TestFirewallProbeBlockedAndCancel\n";
}

// ============================================================================
// 2. Multi-STUN Fallback Tests
// ============================================================================
void TestStunFallback() {
  // Built-in default pool and environment controls.
  {
    ScopedEnv e1("MINIRTC_FALLBACK_STUN_SERVERS", nullptr);
    ScopedEnv e2("MINIRTC_STUN_FALLBACK", nullptr);
    ScopedEnv e3("MINIRTC_FALLBACK_TCP_STUN_SERVERS", nullptr);
    const auto defaults = DefaultFallbackStunServers();
    assert(defaults.size() == 6);
    assert(defaults[0].host == "stun.miwifi.com" && defaults[0].port == 3478);
    assert(defaults[1].host == "stun.chat.bilibili.com" &&
           defaults[1].port == 3478);
    assert(defaults[2].host == "stun.hitv.com" && defaults[2].port == 3478);
    assert(defaults[3].host == "stun.qq.com" && defaults[3].port == 3478);
    assert(defaults[4].host == "stun.cloudflare.com" &&
           defaults[4].port == 3478);
    assert(defaults[5].host == "stun.l.google.com" &&
           defaults[5].port == 19302);
    assert(StunFallbackEnabledByEnvironment() == true);

    const auto tcp_defaults = DefaultFallbackTcpStunServers();
    assert(tcp_defaults.size() == 5);
    assert(tcp_defaults[0].host == "stun.hot-chilli.net" &&
           tcp_defaults[0].port == 3478);
    assert(tcp_defaults[1].host == "stun.fitauto.ru" &&
           tcp_defaults[1].port == 3478);
    assert(tcp_defaults[2].host == "turn.cloudflare.com" &&
           tcp_defaults[2].port == 3478);
    assert(tcp_defaults[3].host == "fwa.lifesizecloud.com" &&
           tcp_defaults[3].port == 3478);
    assert(tcp_defaults[4].host == "global.turn.twilio.com" &&
           tcp_defaults[4].port == 3478);
  }
  {
    ScopedEnv e1("MINIRTC_FALLBACK_STUN_SERVERS",
                 "stun.a.test:3478, stun.b.test:19302, stun.a.test:3478");
    ScopedEnv e2("MINIRTC_STUN_FALLBACK", "0");
    ScopedEnv e3("MINIRTC_FALLBACK_TCP_STUN_SERVERS",
                 "tcp1.stun.test:3478, tcp2.stun.test:5349");
    const auto env_pool = DefaultFallbackStunServers();
    assert(env_pool.size() == 2);
    assert(env_pool[0].host == "stun.a.test" && env_pool[0].port == 3478);
    assert(env_pool[1].host == "stun.b.test" && env_pool[1].port == 19302);
    assert(StunFallbackEnabledByEnvironment() == false);

    const auto tcp_env_pool = DefaultFallbackTcpStunServers();
    assert(tcp_env_pool.size() == 2);
    assert(tcp_env_pool[0].host == "tcp1.stun.test" &&
           tcp_env_pool[0].port == 3478);
    assert(tcp_env_pool[1].host == "tcp2.stun.test" &&
           tcp_env_pool[1].port == 5349);
  }

  ScopedEnv clear_pool("MINIRTC_FALLBACK_STUN_SERVERS", nullptr);

  // 2a. Empty configured -> padded with 3 fallback STUNs.
  {
    const auto res = AugmentStunServers({}, {}, true, 3, 8);
    assert(res.configured_distinct == 0);
    assert(res.added_fallback == 3);
    assert(res.turn_isolated == false);
    assert(res.endpoints.size() == 3);
    assert(res.endpoints[0].host == "stun.miwifi.com");
    assert(res.endpoints[1].host == "stun.chat.bilibili.com");
    assert(res.endpoints[2].host == "stun.hitv.com");
  }

  // 2b. Single TURN-colocated STUN -> turn_isolated=true and pads 3 independent
  // fallback STUNs.
  {
    const std::vector<StunEndpoint> configured = {{"TURN.Example.COM", 3478}};
    const std::vector<std::string> turn_hosts = {"turn.example.com"};
    const auto res = AugmentStunServers(configured, turn_hosts, true, 3, 8);
    assert(res.turn_isolated == true);
    assert(res.configured_distinct == 0);
    assert(res.added_fallback == 3);
    assert(res.endpoints.size() == 4);
    assert(res.endpoints[0].host == "turn.example.com");

    std::unordered_set<std::string> independent;
    for (const auto& ep : res.endpoints) {
      if (ep.host != "turn.example.com") independent.insert(ep.host);
    }
    assert(independent.size() == 3);
  }

  // 2c. Already 3 distinct independent STUNs -> no fallback added.
  {
    const std::vector<StunEndpoint> configured = {
        {"stun1.custom.net", 3478},
        {"stun2.custom.net", 3478},
        {"stun3.custom.net", 3478},
    };
    const auto res =
        AugmentStunServers(configured, {"turn.other.net"}, true, 3, 8);
    assert(res.turn_isolated == false);
    assert(res.configured_distinct == 3);
    assert(res.added_fallback == 0);
    assert(res.endpoints.size() == 3);
  }

  // 2d. max_total truncation.
  {
    const std::vector<StunEndpoint> configured = {
        {"s1.net", 3478}, {"s2.net", 3478}, {"s3.net", 3478},
        {"s4.net", 3478}, {"s5.net", 3478},
    };
    const auto res = AugmentStunServers(configured, {}, true, 3, 4);
    assert(res.endpoints.size() == 4);
    assert(res.configured_distinct == 4);
    assert(res.added_fallback == 0);

    // Also test max_total capping fallback additions.
    const auto res_cap =
        AugmentStunServers({{"turn.only.net", 3478}}, {"turn.only.net"}, true,
                           3, 2);
    assert(res_cap.turn_isolated == true);
    assert(res_cap.endpoints.size() == 2);
    assert(res_cap.added_fallback == 1);
  }

  // 2e. allow_fallback=false adds nothing.
  {
    const auto res = AugmentStunServers({}, {}, false, 3, 8);
    assert(res.endpoints.empty());
    assert(res.configured_distinct == 0);
    assert(res.added_fallback == 0);

    const auto res_turn = AugmentStunServers({{"turn.only.net", 3478}},
                                             {"turn.only.net"}, false, 3, 8);
    assert(res_turn.turn_isolated == true);
    assert(res_turn.endpoints.size() == 1);
    assert(res_turn.added_fallback == 0);
  }

  // 2f. Header-only template adapter.
  {
    struct DummyServer {
      std::string host;
      uint16_t port = 3478;
      bool turn = false;
    };
    const std::vector<DummyServer> servers = {
        {"turn.solo.org", 3478, true},
        {"turn.solo.org", 3478, false},
    };
    const auto res = AugmentStunServersFromEndpoints(servers, true, 3, 8);
    assert(res.turn_isolated == true);
    assert(res.added_fallback == 3);
    assert(res.endpoints.size() == 4);
  }

  std::cout << "[PASS] TestStunFallback\n";
}

// ============================================================================
// 3. PCP & NAT-PMP Codec + Mock UDP Server Tests
// ============================================================================
void TestPortMappingCodecs() {
  assert(std::string(PortMappingProtocolName(PortMappingProtocol::None)) ==
         "none");
  assert(std::string(PortMappingProtocolName(PortMappingProtocol::Pcp)) ==
         "PCP");
  assert(std::string(PortMappingProtocolName(PortMappingProtocol::NatPmp)) ==
         "NAT-PMP");

  // 3a. PCP MAP Request byte-level check (IPv4-mapped IPv6).
  const std::array<uint8_t, 12> nonce = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB,
                                         0xCD, 0xEF, 0x10, 0x20, 0x30, 0x40};
  const auto pcp_req =
      BuildPcpMapRequest("192.168.1.42", 50000, 50001, 300, nonce);
  assert(pcp_req.size() == 60);
  assert(pcp_req[0] == 2);   // version = 2
  assert(pcp_req[1] == 1);   // R=0, opcode=MAP(1)
  assert(pcp_req[2] == 0 && pcp_req[3] == 0);
  assert(ReadBe32(pcp_req.data() + 4) == 300);
  for (size_t i = 8; i < 18; ++i) assert(pcp_req[i] == 0);
  assert(pcp_req[18] == 0xFF && pcp_req[19] == 0xFF);
  assert(pcp_req[20] == 192 && pcp_req[21] == 168 && pcp_req[22] == 1 &&
         pcp_req[23] == 42);
  assert(std::memcmp(pcp_req.data() + 24, nonce.data(), 12) == 0);
  assert(pcp_req[36] == 17);  // UDP
  assert(ReadBe16(pcp_req.data() + 40) == 50000);
  assert(ReadBe16(pcp_req.data() + 42) == 50001);
  for (size_t i = 44; i < 54; ++i) assert(pcp_req[i] == 0);
  assert(pcp_req[54] == 0xFF && pcp_req[55] == 0xFF);
  for (size_t i = 56; i < 60; ++i) assert(pcp_req[i] == 0);

  // 3b. PCP MAP Response parsing (valid, wrong nonce, error code, IPv6).
  std::vector<uint8_t> pcp_resp(60, 0);
  pcp_resp[0] = 2;
  pcp_resp[1] = 0x80 | 1;
  pcp_resp[3] = 0;  // SUCCESS
  WriteBe32(pcp_resp.data() + 4, 300);
  WriteBe32(pcp_resp.data() + 8, 987654);
  std::memcpy(pcp_resp.data() + 24, nonce.data(), 12);
  pcp_resp[36] = 17;
  WriteBe16(pcp_resp.data() + 40, 50000);
  WriteBe16(pcp_resp.data() + 42, 60000);
  pcp_resp[54] = 0xFF;
  pcp_resp[55] = 0xFF;
  pcp_resp[56] = 203;
  pcp_resp[57] = 0;
  pcp_resp[58] = 113;
  pcp_resp[59] = 7;

  PortMappingLease parsed;
  uint8_t rc = 0xFF;
  assert(ParsePcpMapResponse(pcp_resp.data(), pcp_resp.size(), nonce, parsed,
                             &rc));
  assert(rc == 0);
  assert(parsed.protocol == PortMappingProtocol::Pcp);
  assert(parsed.lifetime_sec == 300);
  assert(parsed.gateway_epoch == 987654);
  assert(parsed.internal_port == 50000);
  assert(parsed.external_port == 60000);
  assert(parsed.external_ip == "203.0.113.7");
  assert(parsed.pcp_nonce == nonce);
  assert(parsed.valid());

  // Wrong nonce must be rejected.
  auto bad_nonce = nonce;
  bad_nonce[0] ^= 0xFF;
  PortMappingLease rejected;
  assert(!ParsePcpMapResponse(pcp_resp.data(), pcp_resp.size(), bad_nonce,
                              rejected, &rc));

  // UNSUPP_VERSION error code extraction.
  auto err_resp = pcp_resp;
  err_resp[3] = 1;  // UNSUPP_VERSION
  rc = 0xFF;
  assert(
      !ParsePcpMapResponse(err_resp.data(), err_resp.size(), nonce, rejected,
                           &rc));
  assert(rc == 1);

  // Pure IPv6 external address in PCP response.
  auto v6_resp = pcp_resp;
  std::memset(v6_resp.data() + 44, 0, 16);
  in6_addr v6_ext{};
  assert(inet_pton(AF_INET6, "2001:db8::99", &v6_ext) == 1);
  std::memcpy(v6_resp.data() + 44, &v6_ext, 16);
  PortMappingLease v6_lease;
  assert(ParsePcpMapResponse(v6_resp.data(), v6_resp.size(), nonce, v6_lease));
  assert(v6_lease.external_ip == "2001:db8::99");
  assert(v6_lease.valid());

  // 3c. NAT-PMP Public Address & Map codecs.
  const auto pub_req = BuildNatPmpPublicAddrRequest();
  assert(pub_req.size() == 2 && pub_req[0] == 0 && pub_req[1] == 0);

  std::vector<uint8_t> pub_resp(12, 0);
  pub_resp[0] = 0;
  pub_resp[1] = 0x80;
  WriteBe16(pub_resp.data() + 2, 0);
  WriteBe32(pub_resp.data() + 4, 12345);
  pub_resp[8] = 198;
  pub_resp[9] = 51;
  pub_resp[10] = 100;
  pub_resp[11] = 22;

  std::string ext_ip;
  uint32_t epoch = 0;
  uint16_t natpmp_rc = 0xFFFF;
  assert(ParseNatPmpPublicAddrResponse(pub_resp.data(), pub_resp.size(), ext_ip,
                                       epoch, &natpmp_rc));
  assert(natpmp_rc == 0);
  assert(epoch == 12345);
  assert(ext_ip == "198.51.100.22");

  const auto map_req = BuildNatPmpMapRequest(40000, 40001, 600);
  assert(map_req.size() == 12);
  assert(map_req[0] == 0 && map_req[1] == 1);
  assert(map_req[2] == 0 && map_req[3] == 0);
  assert(ReadBe16(map_req.data() + 4) == 40000);
  assert(ReadBe16(map_req.data() + 6) == 40001);
  assert(ReadBe32(map_req.data() + 8) == 600);

  std::vector<uint8_t> map_resp(16, 0);
  map_resp[0] = 0;
  map_resp[1] = 0x80 | 1;
  WriteBe16(map_resp.data() + 2, 0);
  WriteBe32(map_resp.data() + 4, 54321);
  WriteBe16(map_resp.data() + 8, 40000);
  WriteBe16(map_resp.data() + 10, 41234);
  WriteBe32(map_resp.data() + 12, 600);

  PortMappingLease nat_lease;
  assert(ParseNatPmpMapResponse(map_resp.data(), map_resp.size(), nat_lease,
                                &natpmp_rc));
  assert(natpmp_rc == 0);
  assert(nat_lease.protocol == PortMappingProtocol::NatPmp);
  assert(nat_lease.gateway_epoch == 54321);
  assert(nat_lease.internal_port == 40000);
  assert(nat_lease.external_port == 41234);
  assert(nat_lease.lifetime_sec == 600);

  // Sanity test DiscoverDefaultGatewayIpv4() (never crashes; if non-empty,
  // valid IPv4).
  const std::string gw = DiscoverDefaultGatewayIpv4();
  if (!gw.empty()) {
    in_addr v4{};
    assert(inet_pton(AF_INET, gw.c_str(), &v4) == 1);
  }

  std::cout << "[PASS] TestPortMappingCodecs (discovered_gw="
            << (gw.empty() ? "<none>" : gw) << ")\n";
}

class MockUdpGateway {
 public:
  using Handler =
      std::function<std::vector<uint8_t>(const uint8_t*, size_t)>;

  explicit MockUdpGateway(Handler handler) : handler_(std::move(handler)) {
    fd_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(fd_ >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    port_ = ntohs(addr.sin_port);

    thread_ = std::thread([this]() { Serve(); });
  }

  ~MockUdpGateway() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (fd_ >= 0) close(fd_);
  }

  uint16_t port() const { return port_; }

 private:
  void Serve() {
    std::array<uint8_t, 1200> buf{};
    while (!stop_.load()) {
      struct pollfd pfd {};
      pfd.fd = fd_;
      pfd.events = POLLIN;
      const int r = poll(&pfd, 1, 20);
      if (r <= 0) continue;

      sockaddr_in peer{};
      socklen_t peer_len = sizeof(peer);
      const ssize_t n =
          recvfrom(fd_, buf.data(), buf.size(), 0,
                   reinterpret_cast<sockaddr*>(&peer), &peer_len);
      if (n <= 0) continue;
      auto reply = handler_(buf.data(), static_cast<size_t>(n));
      if (!reply.empty()) {
        (void)sendto(fd_, reply.data(), reply.size(), 0,
                     reinterpret_cast<const sockaddr*>(&peer), peer_len);
      }
    }
  }

  int fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  Handler handler_;
  std::thread thread_;
};

void TestMockPcpServerSuccessAndRelease() {
  std::atomic<int> map_requests{0};
  std::atomic<int> release_requests{0};

  MockUdpGateway gw([&](const uint8_t* data, size_t len) -> std::vector<uint8_t> {
    if (len < 60 || data[0] != 2 || data[1] != 1) return {};
    const uint32_t req_lifetime = ReadBe32(data + 4);
    const uint16_t int_port = ReadBe16(data + 40);
    if (req_lifetime == 0) {
      ++release_requests;
    } else {
      ++map_requests;
    }

    std::vector<uint8_t> resp(60, 0);
    resp[0] = 2;
    resp[1] = 0x80 | 1;
    resp[3] = 0;  // SUCCESS
    WriteBe32(resp.data() + 4, req_lifetime);
    WriteBe32(resp.data() + 8, 7777);
    std::memcpy(resp.data() + 24, data + 24, 12);  // echo nonce
    resp[36] = 17;
    WriteBe16(resp.data() + 40, int_port);
    WriteBe16(resp.data() + 42, req_lifetime == 0 ? 0 : static_cast<uint16_t>(int_port + 1000));
    resp[54] = 0xFF;
    resp[55] = 0xFF;
    resp[56] = 203;
    resp[57] = 0;
    resp[58] = 113;
    resp[59] = 55;
    return resp;
  });

  PortMappingClient client("127.0.0.1", gw.port(), 500);
  auto lease = client.MapUdpPort("127.0.0.1", 51000, 300);
  assert(lease.has_value());
  assert(lease->valid());
  assert(lease->protocol == PortMappingProtocol::Pcp);
  assert(lease->gateway_ip == "127.0.0.1");
  assert(lease->external_ip == "203.0.113.55");
  assert(lease->internal_port == 51000);
  assert(lease->external_port == 52000);
  assert(lease->lifetime_sec == 300);
  assert(lease->gateway_epoch == 7777);
  assert(map_requests.load() == 1);

  // Release mapping (lifetime=0 with matching nonce).
  assert(client.ReleaseMapping(*lease, "127.0.0.1") == true);
  assert(release_requests.load() == 1);

  // Also test MapUdpPortAsync.
  std::promise<std::optional<PortMappingLease>> async_done;
  auto fut = async_done.get_future();
  client.MapUdpPortAsync(
      "127.0.0.1", 51002, 180,
      [&](std::optional<PortMappingLease> l) { async_done.set_value(l); });
  assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  auto async_lease = fut.get();
  assert(async_lease.has_value());
  assert(async_lease->protocol == PortMappingProtocol::Pcp);
  assert(async_lease->external_port == 52002);

  std::cout << "[PASS] TestMockPcpServerSuccessAndRelease\n";
}

void TestMockPcpFallbackToNatPmp() {
  std::atomic<int> pcp_unsupp_sent{0};
  std::atomic<int> natpmp_pub_sent{0};
  std::atomic<int> natpmp_map_sent{0};
  std::atomic<int> natpmp_rel_sent{0};

  MockUdpGateway gw([&](const uint8_t* data, size_t len) -> std::vector<uint8_t> {
    // Reject PCP v2 with UNSUPP_VERSION(1).
    if (len >= 60 && data[0] == 2 && data[1] == 1) {
      ++pcp_unsupp_sent;
      std::vector<uint8_t> resp(60, 0);
      resp[0] = 2;
      resp[1] = 0x80 | 1;
      resp[3] = 1;  // UNSUPP_VERSION
      return resp;
    }
    // NAT-PMP v0 public address request.
    if (len == 2 && data[0] == 0 && data[1] == 0) {
      ++natpmp_pub_sent;
      std::vector<uint8_t> resp(12, 0);
      resp[0] = 0;
      resp[1] = 0x80;
      WriteBe16(resp.data() + 2, 0);
      WriteBe32(resp.data() + 4, 4242);
      resp[8] = 198;
      resp[9] = 51;
      resp[10] = 100;
      resp[11] = 88;
      return resp;
    }
    // NAT-PMP v0 UDP map/release request.
    if (len == 12 && data[0] == 0 && data[1] == 1) {
      const uint16_t int_port = ReadBe16(data + 4);
      const uint32_t lifetime = ReadBe32(data + 8);
      if (lifetime == 0) {
        ++natpmp_rel_sent;
      } else {
        ++natpmp_map_sent;
      }
      std::vector<uint8_t> resp(16, 0);
      resp[0] = 0;
      resp[1] = 0x80 | 1;
      WriteBe16(resp.data() + 2, 0);
      WriteBe32(resp.data() + 4, 4243);
      WriteBe16(resp.data() + 8, int_port);
      WriteBe16(resp.data() + 10, lifetime == 0 ? 0 : static_cast<uint16_t>(int_port + 200));
      WriteBe32(resp.data() + 12, lifetime);
      return resp;
    }
    return {};
  });

  PortMappingClient client("127.0.0.1", gw.port(), 500);
  auto lease = client.MapUdpPort("127.0.0.1", 45000, 240);
  assert(lease.has_value());
  assert(lease->valid());
  assert(lease->protocol == PortMappingProtocol::NatPmp);
  assert(lease->gateway_ip == "127.0.0.1");
  assert(lease->external_ip == "198.51.100.88");
  assert(lease->internal_port == 45000);
  assert(lease->external_port == 45200);
  assert(lease->lifetime_sec == 240);
  assert(pcp_unsupp_sent.load() == 1);
  assert(natpmp_pub_sent.load() == 1);
  assert(natpmp_map_sent.load() == 1);

  assert(client.ReleaseMapping(*lease, "127.0.0.1") == true);
  assert(natpmp_rel_sent.load() == 1);

  std::cout << "[PASS] TestMockPcpFallbackToNatPmp\n";
}

void TestMockPcpWrongNonceRejected() {
  MockUdpGateway gw([&](const uint8_t* data, size_t len) -> std::vector<uint8_t> {
    if (len < 60 || data[0] != 2 || data[1] != 1) return {};
    std::vector<uint8_t> resp(60, 0);
    resp[0] = 2;
    resp[1] = 0x80 | 1;
    resp[3] = 0;  // SUCCESS
    WriteBe32(resp.data() + 4, 300);
    WriteBe32(resp.data() + 8, 100);
    // Deliberately corrupt nonce!
    for (size_t i = 0; i < 12; ++i) {
      resp[24 + i] = static_cast<uint8_t>(data[24 + i] ^ 0xAA);
    }
    resp[36] = 17;
    WriteBe16(resp.data() + 40, ReadBe16(data + 40));
    WriteBe16(resp.data() + 42, 61000);
    resp[54] = 0xFF;
    resp[55] = 0xFF;
    resp[56] = 203;
    resp[57] = 0;
    resp[58] = 113;
    resp[59] = 99;
    return resp;
  });

  PortMappingClient client("127.0.0.1", gw.port(), 150);
  auto lease = client.MapUdpPort("127.0.0.1", 52000, 300);
  assert(!lease.has_value());

  std::cout << "[PASS] TestMockPcpWrongNonceRejected\n";
}

// ============================================================================
// 4. DNS TXT Discovery & Expansion Tests
// ============================================================================
std::vector<uint8_t> BuildMockDnsTxtResponse(
    const uint8_t* query, size_t query_len,
    const std::vector<std::vector<std::string>>& txt_rr_chunks) {
  assert(query_len >= 12);
  std::vector<uint8_t> resp(query, query + query_len);
  // Set QR=1, AA=1, RD=1, RA=1, RCODE=0.
  WriteBe16(resp.data() + 2, 0x8580u);
  WriteBe16(resp.data() + 6, static_cast<uint16_t>(txt_rr_chunks.size()));
  WriteBe16(resp.data() + 8, 0u);
  WriteBe16(resp.data() + 10, 0u);

  for (const auto& chunks : txt_rr_chunks) {
    // Use RFC 1035 compression pointer to QNAME at offset 12 (0xC00C).
    resp.push_back(0xC0u);
    resp.push_back(0x0Cu);
    // TYPE = TXT (16), CLASS = IN (1), TTL = 60.
    resp.push_back(0x00u);
    resp.push_back(0x10u);
    resp.push_back(0x00u);
    resp.push_back(0x01u);
    resp.push_back(0x00u);
    resp.push_back(0x00u);
    resp.push_back(0x00u);
    resp.push_back(0x3Cu);

    std::vector<uint8_t> rdata;
    for (const auto& s : chunks) {
      assert(s.size() <= 255);
      rdata.push_back(static_cast<uint8_t>(s.size()));
      rdata.insert(rdata.end(), s.begin(), s.end());
    }
    resp.push_back(static_cast<uint8_t>((rdata.size() >> 8) & 0xFFu));
    resp.push_back(static_cast<uint8_t>(rdata.size() & 0xFFu));
    resp.insert(resp.end(), rdata.begin(), rdata.end());
  }
  return resp;
}

void TestDnsTxtDiscovery() {
  // 4a. BuildDnsTxtQuery & ParseDnsTxtResponse (compression pointers +
  // multi-chunk TXT concatenation + corrupt loop rejection).
  const uint16_t tx_id = 0xBEEFu;
  const auto query = BuildDnsTxtQuery("stun.test.local.", tx_id);
  assert(query.size() == 12 + (1 + 4 + 1 + 4 + 1 + 5 + 1) + 4);
  assert(ReadBe16(query.data()) == tx_id);
  assert(ReadBe16(query.data() + 4) == 1u);
  assert(ReadBe16(query.data() + query.size() - 4) == 16u);  // TXT
  assert(ReadBe16(query.data() + query.size() - 2) == 1u);   // IN

  assert(BuildDnsTxtQuery("", tx_id).empty());
  assert(BuildDnsTxtQuery("bad..domain", tx_id).empty());

  const auto resp = BuildMockDnsTxtResponse(
      query.data(), query.size(),
      {{"stun.alpha.", "example:3478 stun://stun.beta.example:19302"},
       {"stun:stun.gamma.example; [2001:db8::1]:3479, bare.example"}});
  const auto parsed_txts =
      ParseDnsTxtResponse(resp.data(), resp.size(), tx_id);
  assert(parsed_txts.size() == 2);
  assert(parsed_txts[0] ==
         "stun.alpha.example:3478 stun://stun.beta.example:19302");
  assert(parsed_txts[1] ==
         "stun:stun.gamma.example; [2001:db8::1]:3479, bare.example");

  // Wrong tx_id rejected.
  assert(ParseDnsTxtResponse(resp.data(), resp.size(), 0x1234u).empty());

  // Malicious compression pointer loop must terminate safely and return empty.
  std::vector<uint8_t> loop_pkt(20, 0);
  WriteBe16(loop_pkt.data() + 0, tx_id);
  WriteBe16(loop_pkt.data() + 2, 0x8180u);
  WriteBe16(loop_pkt.data() + 4, 1u);
  loop_pkt[12] = 0xC0u;
  loop_pkt[13] = 0x0Cu;  // Points directly back to itself!
  assert(ParseDnsTxtResponse(loop_pkt.data(), loop_pkt.size(), tx_id).empty());

  // 4b. ParseStunEndpointsFromTxtRecords formats.
  const auto parsed_eps = ParseStunEndpointsFromTxtRecords(parsed_txts, 3478);
  assert(parsed_eps.size() == 5);
  assert(parsed_eps[0].host == "stun.alpha.example" &&
         parsed_eps[0].port == 3478);
  assert(parsed_eps[1].host == "stun.beta.example" &&
         parsed_eps[1].port == 19302);
  assert(parsed_eps[2].host == "stun.gamma.example" &&
         parsed_eps[2].port == 3478);
  assert(parsed_eps[3].host == "2001:db8::1" && parsed_eps[3].port == 3479);
  assert(parsed_eps[4].host == "bare.example" && parsed_eps[4].port == 3478);

  // 4c. Real loopback UDP Mock DNS server answering TXT query.
  MockUdpGateway mock_dns(
      [&](const uint8_t* data, size_t len) -> std::vector<uint8_t> {
        if (len < 16) return {};
        return BuildMockDnsTxtResponse(
            data, len,
            {{"stun1.mock.cn:3478", " stun2.mock.cn:19302"}});
      });

  const std::string dns_srv = "127.0.0.1:" + std::to_string(mock_dns.port());
  const auto live_txts = QueryDnsTxtRecords("stun.test.local", 500, {dns_srv});
  assert(live_txts.size() == 1);
  assert(live_txts[0] == "stun1.mock.cn:3478 stun2.mock.cn:19302");

  // 4d. ExpandStunEndpointSpecs expanding txt: entries via custom resolver.
  const DnsTxtResolver custom_resolver =
      [](const std::string& domain, uint32_t) -> std::vector<std::string> {
    if (domain == "stun.example.com") {
      return {"stun.one.net:3478, stun://stun.two.net:5349"};
    }
    return {};
  };
  const std::vector<StunEndpoint> specs = {
      {"static.first.net", 3478},
      {"txt:stun.example.com", 0},
      {"TXT:stun.example.com", 0},  // Duplicate expansion should deduplicate.
      {"static.last.net", 19302},
  };
  const auto expanded = ExpandStunEndpointSpecs(specs, 500, custom_resolver);
  assert(expanded.size() == 4);
  assert(expanded[0].host == "static.first.net" && expanded[0].port == 3478);
  assert(expanded[1].host == "stun.one.net" && expanded[1].port == 3478);
  assert(expanded[2].host == "stun.two.net" && expanded[2].port == 5349);
  assert(expanded[3].host == "static.last.net" && expanded[3].port == 19302);

  std::cout << "[PASS] TestDnsTxtDiscovery\n";
}

// ============================================================================
// 5. PCP / NAT-PMP Auto-Renew Lifecycle Tests
// ============================================================================
void TestPortMappingAutoRenewLifecycle() {
  std::atomic<int> pcp_requests{0};
  std::atomic<int> matching_nonce_renews{0};
  std::array<uint8_t, 12> initial_nonce{};
  std::atomic<bool> initial_nonce_set{false};

  MockUdpGateway gw([&](const uint8_t* data, size_t len) -> std::vector<uint8_t> {
    if (len < 60 || data[0] != 2 || data[1] != 1) return {};
    const int req_num = ++pcp_requests;
    const uint32_t req_lifetime = ReadBe32(data + 4);
    const uint16_t int_port = ReadBe16(data + 40);
    const uint16_t suggested_ext = ReadBe16(data + 42);

    if (initial_nonce_set.load(std::memory_order_acquire) &&
        std::memcmp(data + 24, initial_nonce.data(), 12) == 0 &&
        suggested_ext == 52500) {
      ++matching_nonce_renews;
    }

    std::vector<uint8_t> resp(60, 0);
    resp[0] = 2;
    resp[1] = 0x80 | 1;
    resp[3] = 0;  // SUCCESS
    WriteBe32(resp.data() + 4, req_lifetime);
    WriteBe32(resp.data() + 8, static_cast<uint32_t>(1000 + req_num));
    std::memcpy(resp.data() + 24, data + 24, 12);
    resp[36] = 17;
    WriteBe16(resp.data() + 40, int_port);
    WriteBe16(resp.data() + 42, 52500);
    resp[54] = 0xFF;
    resp[55] = 0xFF;
    resp[56] = 203;
    resp[57] = 0;
    resp[58] = 113;
    resp[59] = 66;
    return resp;
  });

  // 5a. Periodic auto-renew fires >= 2 times, preserves nonce & preferred port,
  // and Cancel() / destructor exits cleanly in < 200ms.
  {
    PortMappingClient client("127.0.0.1", gw.port(), 400);
    auto lease = client.MapUdpPort("127.0.0.1", 51500, 300);
    assert(lease.has_value() && lease->valid());
    initial_nonce = lease->pcp_nonce;
    initial_nonce_set.store(true, std::memory_order_release);

    std::atomic<uint32_t> cb_last_count{0};
    std::promise<void> reached_two;
    auto fut = reached_two.get_future();
    std::atomic<bool> promised{false};

    client.StartAutoRenew(
        "127.0.0.1", 51500, *lease, 60,
        [&](const PortMappingLease& updated, uint32_t count) {
          assert(updated.valid());
          assert(updated.external_port == 52500);
          cb_last_count.store(count, std::memory_order_release);
          if (count >= 2 && !promised.exchange(true)) {
            reached_two.set_value();
          }
        });

    assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    assert(client.renew_count() >= 2);
    assert(cb_last_count.load(std::memory_order_acquire) >= 2);
    assert(matching_nonce_renews.load() >= 2);

    const auto t0 = std::chrono::steady_clock::now();
    client.Cancel();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    assert(elapsed_ms < 200);
  }

  // 5b. Calling StopAutoRenew() from inside on_renewed callback must not
  // deadlock, and destructor must exit promptly.
  {
    PortMappingClient client("127.0.0.1", gw.port(), 400);
    auto lease = client.MapUdpPort("127.0.0.1", 51501, 300);
    assert(lease.has_value() && lease->valid());

    std::promise<void> stopped_inside;
    auto fut = stopped_inside.get_future();
    client.StartAutoRenew(
        "127.0.0.1", 51501, *lease, 50,
        [&](const PortMappingLease&, uint32_t count) {
          if (count == 1) {
            client.StopAutoRenew();
            stopped_inside.set_value();
          }
        });

    assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    assert(client.renew_count() == 1);
  }

  // 5c. Default 80%-of-lifetime interval (240s) wakes immediately on
  // StopAutoRenew() (< 50ms).
  {
    PortMappingClient client("127.0.0.1", gw.port(), 400);
    auto lease = client.MapUdpPort("127.0.0.1", 51502, 300);
    assert(lease.has_value() && lease->valid());

    client.StartAutoRenew("127.0.0.1", 51502, *lease, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto t0 = std::chrono::steady_clock::now();
    client.StopAutoRenew();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    assert(elapsed_ms < 50);
  }

  // 5d. Gateway epoch rollback during renew triggers fallback to full
  // MapUdpPort with a fresh nonce.
  {
    std::atomic<int> req_idx{0};
    MockUdpGateway reboot_gw(
        [&](const uint8_t* data, size_t len) -> std::vector<uint8_t> {
          if (len < 60 || data[0] != 2 || data[1] != 1) return {};
          const int n = ++req_idx;
          std::vector<uint8_t> resp(60, 0);
          resp[0] = 2;
          resp[1] = 0x80 | 1;
          resp[3] = 0;
          WriteBe32(resp.data() + 4, ReadBe32(data + 4));
          // Req 1 (initial): epoch 5000; Req 2 (renew): epoch 10 (rebooted!);
          // Req 3 (fallback MapUdpPort): epoch 11.
          const uint32_t epoch = (n == 1) ? 5000u : static_cast<uint32_t>(8 + n);
          WriteBe32(resp.data() + 8, epoch);
          std::memcpy(resp.data() + 24, data + 24, 12);
          resp[36] = 17;
          WriteBe16(resp.data() + 40, ReadBe16(data + 40));
          WriteBe16(resp.data() + 42, (n >= 3) ? 53000 : 52600);
          resp[54] = 0xFF;
          resp[55] = 0xFF;
          resp[56] = 203;
          resp[57] = 0;
          resp[58] = 113;
          resp[59] = 67;
          return resp;
        });

    PortMappingClient client("127.0.0.1", reboot_gw.port(), 400);
    auto lease = client.MapUdpPort("127.0.0.1", 51503, 300);
    assert(lease.has_value() && lease->valid());
    const auto old_nonce = lease->pcp_nonce;

    std::promise<PortMappingLease> renewed_p;
    auto fut = renewed_p.get_future();
    std::atomic<bool> done{false};
    client.StartAutoRenew(
        "127.0.0.1", 51503, *lease, 50,
        [&](const PortMappingLease& updated, uint32_t count) {
          if (count == 1 && !done.exchange(true)) {
            renewed_p.set_value(updated);
          }
        });
    assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto updated = fut.get();
    assert(updated.external_port == 53000);
    assert(updated.pcp_nonce != old_nonce);
    client.Cancel();
  }

  std::cout << "[PASS] TestPortMappingAutoRenewLifecycle\n";
}

}  // namespace

int main() {
  TestFirewallProbeConfigEnv();
  TestFirewallProbeReachableAndRefused();
  TestFirewallProbeBlockedAndCancel();
  TestStunFallback();
  TestPortMappingCodecs();
  TestMockPcpServerSuccessAndRelease();
  TestMockPcpFallbackToNatPmp();
  TestMockPcpWrongNonceRejected();
  TestDnsTxtDiscovery();
  TestPortMappingAutoRenewLifecycle();
  std::cout << "ALL P2P INFRA TESTS PASSED!\n";
  return 0;
}
