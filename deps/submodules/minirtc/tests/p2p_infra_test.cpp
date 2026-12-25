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
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "ice_agent.h"
#include "ice_server_config.h"
#include "ice_utils.h"
#include "json_guard.h"
#include "port_mapping.h"
#include "punch_firewall.h"
#include "socks5_handshake.h"
#include "stun_fallback.h"
#include "web_input_router.h"
#include "ws_tls_verify.h"
#include "../src/signaling/tracked_join.h"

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
    // C2: No hardcoded external DNS IPv4 targets (119.29.29.29:53 / 223.5.5.5:53).
    assert(cfg.targets.empty());
  }
  {
    // C2: IPv6-only local_ip with IPv4-only targets must skip mismatched family
    // and report Healthy (NEVER falsely cancel IPv6-only P2P as Blocked!).
    FirewallProbeConfig cfg;
    cfg.enabled = true;
    cfg.delay_ms = 0;
    cfg.timeout_ms = 200;
    cfg.targets = {{"192.0.2.1", 3478}, {"198.51.100.1", 3478}};
    PunchFirewallProbe probe(cfg);
    std::promise<FirewallProbeResult> done;
    auto fut = done.get_future();
    assert(probe.Start(
        "::1", [&](const FirewallProbeResult& r) { done.set_value(r); }, true));
    assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto res = fut.get();
    assert(res.state == FirewallProbeState::Healthy);
    assert(res.total_targets == 0);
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

  // 4b. ParseStunEndpointsFromTxtRecords formats + C7 DNS poisoning filter.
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

  const auto poisoned_filtered = ParseStunEndpointsFromTxtRecords(
      {"127.0.0.1:3478 0.0.0.0:3478 [::1]:3478 10.0.0.1:3478 "
       "192.168.1.1:3478 203.0.113.5:3478"},
      3478);
  assert(poisoned_filtered.size() == 1);
  assert(poisoned_filtered[0].host == "203.0.113.5" &&
         poisoned_filtered[0].port == 3478);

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

// ============================================================================
// 6. UPnP IGD v1/v2, 3-Protocol Concurrent Probe & Network Down Tests
// ============================================================================
uint16_t FindClosedLoopbackUdpPort() {
  int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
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

class MockHttpSoapServer {
 public:
  struct Request {
    std::string method;
    std::string path;
    std::string soap_action;
    std::string body;
  };
  struct Response {
    int status_code = 200;
    std::string body;
  };
  using Handler = std::function<Response(const Request&)>;

  explicit MockHttpSoapServer(Handler handler) : handler_(std::move(handler)) {
    auto [fd, p] = CreateLoopbackTcpListener();
    listen_fd_ = fd;
    port_ = p;
    thread_ = std::thread([this]() { Serve(); });
  }

  ~MockHttpSoapServer() {
    stop_.store(true, std::memory_order_release);
    if (thread_.joinable()) thread_.join();
    if (listen_fd_ >= 0) close(listen_fd_);
  }

  uint16_t port() const { return port_; }

 private:
  static std::string ToLower(std::string s) {
    for (char& ch : s) {
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
  }

  void HandleClient(int client_fd) {
    std::string raw;
    char buf[2048];
    size_t hdr_end = std::string::npos;
    size_t content_len = 0;

    for (int iter = 0; iter < 100 && !stop_.load(std::memory_order_acquire);
         ++iter) {
      struct pollfd pfd {};
      pfd.fd = client_fd;
      pfd.events = POLLIN;
      const int r = poll(&pfd, 1, 20);
      if (r < 0) break;
      if (r == 0) continue;
      const ssize_t n = recv(client_fd, buf, sizeof(buf), 0);
      if (n <= 0) break;
      raw.append(buf, static_cast<size_t>(n));

      if (hdr_end == std::string::npos) {
        hdr_end = raw.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
          const std::string hdrs = raw.substr(0, hdr_end);
          const std::string lower = ToLower(hdrs);
          const size_t cl_pos = lower.find("content-length:");
          if (cl_pos != std::string::npos) {
            size_t vstart = cl_pos + 15;
            while (vstart < hdrs.size() && hdrs[vstart] == ' ') ++vstart;
            size_t vend = hdrs.find('\r', vstart);
            if (vend == std::string::npos) vend = hdrs.size();
            content_len = static_cast<size_t>(
                std::stoul(hdrs.substr(vstart, vend - vstart)));
          }
        }
      }
      if (hdr_end != std::string::npos &&
          raw.size() >= hdr_end + 4 + content_len) {
        break;
      }
    }

    if (hdr_end == std::string::npos) {
      close(client_fd);
      return;
    }

    Request req;
    const std::string header_block = raw.substr(0, hdr_end);
    const size_t first_nl = header_block.find("\r\n");
    const std::string req_line =
        first_nl == std::string::npos ? header_block
                                      : header_block.substr(0, first_nl);
    {
      const size_t sp1 = req_line.find(' ');
      const size_t sp2 =
          sp1 == std::string::npos ? std::string::npos
                                   : req_line.find(' ', sp1 + 1);
      if (sp1 != std::string::npos && sp2 != std::string::npos) {
        req.method = req_line.substr(0, sp1);
        req.path = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
      }
    }

    size_t pos = first_nl == std::string::npos ? header_block.size()
                                               : first_nl + 2;
    while (pos < header_block.size()) {
      size_t nl = header_block.find("\r\n", pos);
      std::string line = nl == std::string::npos
                             ? header_block.substr(pos)
                             : header_block.substr(pos, nl - pos);
      pos = nl == std::string::npos ? header_block.size() : nl + 2;
      const size_t colon = line.find(':');
      if (colon == std::string::npos) continue;
      if (ToLower(line.substr(0, colon)) == "soapaction") {
        std::string val = line.substr(colon + 1);
        while (!val.empty() && (val.front() == ' ' || val.front() == '"')) {
          val.erase(val.begin());
        }
        while (!val.empty() && (val.back() == ' ' || val.back() == '"')) {
          val.pop_back();
        }
        req.soap_action = val;
      }
    }

    req.body = raw.substr(hdr_end + 4, content_len);
    const Response resp = handler_(req);
    const char* reason = (resp.status_code == 200) ? "OK" : "Internal Server Error";
    std::string wire =
        "HTTP/1.1 " + std::to_string(resp.status_code) + " " + reason +
        "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
        "Content-Length: " +
        std::to_string(resp.body.size()) +
        "\r\nConnection: close\r\n\r\n" + resp.body;

    size_t sent = 0;
    while (sent < wire.size()) {
      const ssize_t w =
          send(client_fd, wire.data() + sent, wire.size() - sent, 0);
      if (w <= 0) break;
      sent += static_cast<size_t>(w);
    }
    close(client_fd);
  }

  void Serve() {
    while (!stop_.load(std::memory_order_acquire)) {
      struct pollfd pfd {};
      pfd.fd = listen_fd_;
      pfd.events = POLLIN;
      const int r = poll(&pfd, 1, 20);
      if (r <= 0) continue;
      sockaddr_in peer{};
      socklen_t peer_len = sizeof(peer);
      int cfd = accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer),
                       &peer_len);
      if (cfd >= 0) {
        HandleClient(cfd);
      }
    }
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  Handler handler_;
  std::thread thread_;
};

class MockMultiReplyUdpServer {
 public:
  using Callback =
      std::function<void(int fd, const sockaddr_in& peer, socklen_t peer_len,
                         const uint8_t* data, size_t len)>;

  explicit MockMultiReplyUdpServer(Callback cb) : cb_(std::move(cb)) {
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

  ~MockMultiReplyUdpServer() {
    stop_.store(true, std::memory_order_release);
    if (thread_.joinable()) thread_.join();
    if (fd_ >= 0) close(fd_);
  }

  uint16_t port() const { return port_; }

 private:
  void Serve() {
    std::array<uint8_t, 2048> buf{};
    while (!stop_.load(std::memory_order_acquire)) {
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
      cb_(fd_, peer, peer_len, buf.data(), static_cast<size_t>(n));
    }
  }

  int fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  Callback cb_;
  std::thread thread_;
};

void TestUpnpXmlAndUrlHelpers() {
  assert(std::string(PortMappingProtocolName(PortMappingProtocol::Upnp)) ==
         "UPnP");

  // DisableUdpConnReset sanity test on a real UDP socket.
  {
    int udp_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(udp_fd >= 0);
    DisableUdpConnReset(static_cast<intptr_t>(udp_fd));
    close(udp_fd);
  }

  // PCP ANNOUNCE request wire layout (24 bytes).
  {
    const auto ann = BuildPcpAnnounceRequest("192.168.1.42");
    assert(ann.size() == 24);
    assert(ann[0] == 2 && ann[1] == 0);
    for (size_t i = 2; i < 18; ++i) assert(ann[i] == 0);
    assert(ann[18] == 0xFF && ann[19] == 0xFF);
    assert(ann[20] == 192 && ann[21] == 168 && ann[22] == 1 && ann[23] == 42);
  }

  // ExtractXmlTagValue: namespaces, case-insensitivity, comments, entities.
  {
    const std::string soap =
        "<!-- <NewExternalIPAddress>0.0.0.0</NewExternalIPAddress> -->"
        "<s:Envelope><s:Body>"
        "<u:GetExternalIPAddressResponse xmlns:u=\"urn:test\">"
        "<u:NewExternalIPAddress> 198.51.100.77 </u:NewExternalIPAddress>"
        "<NewReservedPort>54321</NewReservedPort>"
        "<errorCode>725</errorCode>"
        "<desc>a &amp; b</desc>"
        "</u:GetExternalIPAddressResponse>"
        "</s:Body></s:Envelope>";
    assert(ExtractXmlTagValue(soap, "NewExternalIPAddress") == "198.51.100.77");
    assert(ExtractXmlTagValue(soap, "newexternalipaddress") == "198.51.100.77");
    assert(ExtractXmlTagValue(soap, "NewReservedPort") == "54321");
    assert(ExtractXmlTagValue(soap, "errorCode") == "725");
    assert(ExtractXmlTagValue(soap, "desc") == "a & b");
    assert(ExtractXmlTagValue(soap, "NewExternalIP").empty());
  }

  // 5-tier UPnP service priority parsing + relative URL resolution.
  {
    const std::string xml = R"(
      <root xmlns="urn:schemas-upnp-org:device-1-0">
        <device>
          <serviceList>
            <service>
              <serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1</serviceType>
              <controlURL>/ctl/CmnIf</controlURL>
            </service>
            <service>
              <serviceType>urn:schemas-upnp-org:service:WANIPConnection:0</serviceType>
              <controlURL>ctl/legacy_ip0</controlURL>
            </service>
            <service>
              <serviceType>urn:upnp-org:service:WANPPPConnection:1</serviceType>
              <controlURL>/ctl/legacy_ppp</controlURL>
            </service>
            <service>
              <serviceType>urn:schemas-upnp-org:service:WANPPPConnection:1</serviceType>
              <controlURL>/ctl/ppp1</controlURL>
            </service>
            <service>
              <serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>
              <controlURL>ctl/ip1</controlURL>
            </service>
            <service>
              <serviceType>urn:schemas-upnp-org:service:WANIPConnection:2</serviceType>
              <controlURL>/ctl/ip2</controlURL>
            </service>
          </serviceList>
        </device>
      </root>
    )";

    const auto svcs = ParseUpnpServicesFromDeviceXml(
        xml, "http://192.168.1.1:5000/igd/rootDesc.xml");
    assert(svcs.size() == 5);
    assert(svcs[0].service_type ==
           "urn:schemas-upnp-org:service:WANIPConnection:2");
    assert(svcs[0].priority_rank == 0);
    assert(svcs[0].control_url == "http://192.168.1.1:5000/ctl/ip2");

    assert(svcs[1].service_type ==
           "urn:schemas-upnp-org:service:WANIPConnection:1");
    assert(svcs[1].priority_rank == 1);
    assert(svcs[1].control_url == "http://192.168.1.1:5000/igd/ctl/ip1");

    assert(svcs[2].service_type ==
           "urn:schemas-upnp-org:service:WANPPPConnection:1");
    assert(svcs[2].priority_rank == 2);
    assert(svcs[2].control_url == "http://192.168.1.1:5000/ctl/ppp1");

    assert(svcs[3].service_type == "urn:upnp-org:service:WANPPPConnection:1");
    assert(svcs[3].priority_rank == 3);
    assert(svcs[3].control_url == "http://192.168.1.1:5000/ctl/legacy_ppp");

    assert(svcs[4].service_type ==
           "urn:schemas-upnp-org:service:WANIPConnection:0");
    assert(svcs[4].priority_rank == 4);
    assert(svcs[4].control_url == "http://192.168.1.1:5000/igd/ctl/legacy_ip0");
  }

  // Strict gateway-bound URL host validation & SSRF / CRLF rejection.
  {
    // Exact gateway match is accepted.
    assert(RewriteUrlHostIfDifferent("http://192.168.1.1:5000/rootDesc.xml",
                                     "192.168.1.1") ==
           "http://192.168.1.1:5000/rootDesc.xml");
    assert(RewriteUrlHostIfDifferent("http://10.0.0.1/igd/desc.xml?v=2",
                                     "10.0.0.1") ==
           "http://10.0.0.1/igd/desc.xml?v=2");
    // Non-gateway hosts MUST be rejected (return empty), never passed through.
    assert(RewriteUrlHostIfDifferent("http://192.168.1.254:5000/rootDesc.xml",
                                     "192.168.1.1")
               .empty());
    assert(RewriteUrlHostIfDifferent("http://10.0.0.2/igd/desc.xml?v=2",
                                     "10.0.0.1")
               .empty());
    assert(RewriteUrlHostIfDifferent("http://169.254.169.254/latest/meta-data",
                                     "192.168.1.1")
               .empty());
    // Loopback gateway MUST reject non-loopback URL hosts.
    assert(RewriteUrlHostIfDifferent("http://192.168.1.254:5000/rootDesc.xml",
                                     "127.0.0.1")
               .empty());
    // Loopback gateway DOES rewrite another loopback URL host (unit tests).
    assert(RewriteUrlHostIfDifferent("http://127.0.0.2:5000/rootDesc.xml",
                                     "127.0.0.1") ==
           "http://127.0.0.1:5000/rootDesc.xml");
    // Domain SSRF & non-http schemes MUST be rejected.
    assert(RewriteUrlHostIfDifferent("http://127.0.0.1.nip.io:8080/desc.xml",
                                     "192.168.1.1")
               .empty());
    assert(RewriteUrlHostIfDifferent("http://localhost:8080/desc.xml",
                                     "127.0.0.1")
               .empty());
    assert(RewriteUrlHostIfDifferent("https://192.168.1.1:5000/rootDesc.xml",
                                     "192.168.1.1")
               .empty());
    assert(RewriteUrlHostIfDifferent("file:///etc/passwd", "192.168.1.1")
               .empty());
    assert(RewriteUrlHostIfDifferent(
               "http://192.168.1.1@169.254.169.254/rootDesc.xml",
               "192.168.1.1")
               .empty());
    // Control characters / CRLF header injection MUST be rejected.
    assert(RewriteUrlHostIfDifferent(
               "http://192.168.1.1:5000/rootDesc.xml\r\nX-Injected: 1",
               "192.168.1.1")
               .empty());
    assert(RewriteUrlHostIfDifferent(
               "http://192.168.1.1:5000/root\nDesc.xml", "192.168.1.1")
               .empty());
    assert(RewriteUrlHostIfDifferent(
               std::string("http://192.168.1.1:5000/root") + '\0' + "Desc.xml",
               "192.168.1.1")
               .empty());
    assert(RewriteUrlHostIfDifferent(
               "http://192.168.1.1:5000/root\x7f" "Desc.xml", "192.168.1.1")
               .empty());
    // XML services with CRLF or domain SSRF in controlURL/serviceType MUST be
    // dropped.
    const std::string malicious_xml =
        "<root><device><serviceList>"
        "<service>"
        "<serviceType>urn:schemas-upnp-org:service:WANIPConnection:2\r\n"
        "X-Evil: 1</serviceType>"
        "<controlURL>/ctl/ok</controlURL>"
        "</service>"
        "<service>"
        "<serviceType>urn:schemas-upnp-org:service:WANIPConnection:2</serviceType>"
        "<controlURL>/ctl/bad\r\nHost: evil</controlURL>"
        "</service>"
        "<service>"
        "<serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
        "<controlURL>http://127.0.0.1.nip.io:8080/ssrf</controlURL>"
        "</service>"
        "</serviceList></device></root>";
    assert(ParseUpnpServicesFromDeviceXml(
               malicious_xml, "http://192.168.1.1:5000/rootDesc.xml")
               .empty());
  }

  // <1024 privileged & wildcard (0) port protection.
  {
    for (uint16_t bad : {uint16_t{0}, uint16_t{1}, uint16_t{80}, uint16_t{443},
                         uint16_t{1023}}) {
      const uint16_t safe = SanitizeUpnpExternalPort(bad);
      assert(safe >= 1024 && safe <= 65534);
    }
    assert(SanitizeUpnpExternalPort(1024) == 1024);
    assert(SanitizeUpnpExternalPort(54321) == 54321);
    assert(SanitizeUpnpExternalPort(65535) == 65535);
  }

  std::cout << "[PASS] TestUpnpXmlAndUrlHelpers\n";
}

void TestConcurrentThreeProtocolProbe() {
  // Mock PCP ANNOUNCE + NAT-PMP PublicAddr gateway.
  std::atomic<bool> force_pcp_addr_mismatch{false};
  MockUdpGateway pxp_gw(
      [&](const uint8_t* data, size_t len) -> std::vector<uint8_t> {
        // PCP ANNOUNCE request (24 bytes, ver=2, op=0).
        if (len >= 24 && data[0] == 2 && data[1] == 0) {
          std::vector<uint8_t> resp(24, 0);
          resp[0] = 2;
          resp[1] = 0x80;
          resp[3] = force_pcp_addr_mismatch.load(std::memory_order_acquire)
                        ? 12
                        : 0;
          WriteBe32(resp.data() + 8, 12345);
          return resp;
        }
        // NAT-PMP Public Address request (2 bytes, ver=0, op=0).
        if (len == 2 && data[0] == 0 && data[1] == 0) {
          std::vector<uint8_t> resp(12, 0);
          resp[0] = 0;
          resp[1] = 0x80;
          WriteBe16(resp.data() + 2, 0);
          WriteBe32(resp.data() + 4, 5678);
          resp[8] = 203;
          resp[9] = 0;
          resp[10] = 113;
          resp[11] = 10;
          return resp;
        }
        return {};
      });

  // Mock UPnP SSDP server sending IGD:1 immediately, then IGD:2 after 15ms
  // from an alternate ephemeral UDP source port (validating 50ms aggregation
  // window, alternate source port demux, IGD:2 > IGD:1 sorting, and dedup).
  MockMultiReplyUdpServer ssdp_gw(
      [](int fd, const sockaddr_in& peer, socklen_t peer_len,
         const uint8_t* data, size_t len) {
        const std::string req(reinterpret_cast<const char*>(data), len);
        if (req.find("M-SEARCH") == std::string::npos) return;

        const std::string reply_igd1 =
            "HTTP/1.1 200 OK\r\n"
            "LOCATION: http://127.0.0.1:5001/igd1.xml\r\n"
            "SERVER: MockRouter/1.0 UPnP/1.0\r\n"
            "USN: uuid:router-a::urn:schemas-upnp-org:device:"
            "InternetGatewayDevice:1\r\n\r\n";
        (void)sendto(fd, reply_igd1.data(), reply_igd1.size(), 0,
                     reinterpret_cast<const sockaddr*>(&peer), peer_len);

        // Delayed second reply (15ms) from an alternate UDP source port with
        // IGD:2 plus a duplicate (location, server) carrying IGD:1.
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        int alt_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (alt_fd >= 0) {
          const std::string reply_igd2 =
              "HTTP/1.1 200 OK\r\n"
              "location: http://127.0.0.1:5002/igd2.xml\r\n"
              "server: MockRouter/2.0 UPnP/1.1\r\n"
              "usn: uuid:router-a::urn:schemas-upnp-org:device:"
              "InternetGatewayDevice:2\r\n\r\n";
          const std::string reply_igd2_dup =
              "HTTP/1.1 200 OK\r\n"
              "LOCATION: http://127.0.0.1:5002/igd2.xml\r\n"
              "SERVER: MockRouter/2.0 UPnP/1.1\r\n"
              "USN: uuid:router-a::urn:schemas-upnp-org:device:"
              "InternetGatewayDevice:1\r\n\r\n";
          (void)sendto(alt_fd, reply_igd2.data(), reply_igd2.size(), 0,
                       reinterpret_cast<const sockaddr*>(&peer), peer_len);
          (void)sendto(alt_fd, reply_igd2_dup.data(), reply_igd2_dup.size(), 0,
                       reinterpret_cast<const sockaddr*>(&peer), peer_len);
          close(alt_fd);
        }
      });

  {
    PortMappingClient client("127.0.0.1", pxp_gw.port(), 400, ssdp_gw.port());
    const auto res = client.ProbeServices("127.0.0.1", 250);
    assert(res.gateway_ip == "127.0.0.1");
    assert(res.pcp == true);
    assert(res.pmp == true);
    assert(res.upnp == true);
    assert(res.upnp_devices.size() == 2);
    assert(res.upnp_devices[0].usn.find("InternetGatewayDevice:2") !=
           std::string::npos);
    assert(res.upnp_devices[0].location == "http://127.0.0.1:5002/igd2.xml");
    assert(res.upnp_devices[1].usn.find("InternetGatewayDevice:1") !=
           std::string::npos);
    assert(res.upnp_devices[1].location == "http://127.0.0.1:5001/igd1.xml");
  }

  // Verify PCP ADDRESS_MISMATCH (12) keeps res.pcp == false.
  {
    force_pcp_addr_mismatch.store(true, std::memory_order_release);
    PortMappingClient client("127.0.0.1", pxp_gw.port(), 400, ssdp_gw.port());
    const auto res = client.ProbeServices("127.0.0.1", 120);
    assert(res.pcp == false);
    assert(res.pmp == true);
    assert(res.upnp == true);
  }

  std::cout << "[PASS] TestConcurrentThreeProtocolProbe\n";
}

void TestMockUpnpIgdV2AddAnyAndRelease() {
  std::atomic<int> call_seq{0};
  std::atomic<int> status_calls{0};
  std::atomic<int> ext_ip_seq{0};
  std::atomic<int> add_any_seq{0};
  std::atomic<int> delete_calls{0};
  std::atomic<int> renew_preserved_port_calls{0};

  MockHttpSoapServer soap_server(
      [&](const MockHttpSoapServer::Request& req)
          -> MockHttpSoapServer::Response {
        if (req.method == "GET" && req.path == "/rootDesc.xml") {
          const std::string xml = R"(<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0">
  <device>
    <deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:2</deviceType>
    <serviceList>
      <service>
        <serviceType>urn:schemas-upnp-org:service:WANIPConnection:2</serviceType>
        <controlURL>/ctl/IPConn2</controlURL>
      </service>
    </serviceList>
  </device>
</root>)";
          return {200, xml};
        }
        if (req.method == "POST" && req.path == "/ctl/IPConn2") {
          if (req.soap_action.find("#GetStatusInfo") != std::string::npos) {
            ++status_calls;
            return {200,
                    "<s:Envelope><s:Body><u:GetStatusInfoResponse>"
                    "<NewConnectionStatus>Connected</NewConnectionStatus>"
                    "<NewLastConnectionError>ERROR_NONE</NewLastConnectionError>"
                    "<NewUptime>999</NewUptime>"
                    "</u:GetStatusInfoResponse></s:Body></s:Envelope>"};
          }
          if (req.soap_action.find("#GetExternalIPAddress") !=
              std::string::npos) {
            const int seq = ++call_seq;
            if (ext_ip_seq.load() == 0) ext_ip_seq.store(seq);
            return {200,
                    "<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
                    "<NewExternalIPAddress>198.51.100.77</NewExternalIPAddress>"
                    "</u:GetExternalIPAddressResponse></s:Body></s:Envelope>"};
          }
          if (req.soap_action.find("#AddAnyPortMapping") != std::string::npos) {
            const int seq = ++call_seq;
            if (add_any_seq.load() == 0) add_any_seq.store(seq);
            assert(req.body.find("<NewProtocol>UDP</NewProtocol>") !=
                   std::string::npos);
            assert(req.body.find(
                       "<NewPortMappingDescription>crossdesk-portmap"
                       "</NewPortMappingDescription>") != std::string::npos);
            if (ExtractXmlTagValue(req.body, "NewExternalPort") == "54321") {
              ++renew_preserved_port_calls;
            }
            return {200,
                    "<s:Envelope><s:Body><u:AddAnyPortMappingResponse>"
                    "<NewReservedPort>54321</NewReservedPort>"
                    "</u:AddAnyPortMappingResponse></s:Body></s:Envelope>"};
          }
          if (req.soap_action.find("#DeletePortMapping") != std::string::npos) {
            assert(ExtractXmlTagValue(req.body, "NewExternalPort") == "54321");
            assert(ExtractXmlTagValue(req.body, "NewProtocol") == "UDP");
            ++delete_calls;
            return {200,
                    "<s:Envelope><s:Body><u:DeletePortMappingResponse/>"
                    "</s:Body></s:Envelope>"};
          }
        }
        return {404, ""};
      });

  const std::string location =
      "http://127.0.0.1:" + std::to_string(soap_server.port()) +
      "/rootDesc.xml";
  MockMultiReplyUdpServer ssdp_gw(
      [location](int fd, const sockaddr_in& peer, socklen_t peer_len,
                 const uint8_t* data, size_t len) {
        const std::string req(reinterpret_cast<const char*>(data), len);
        if (req.find("M-SEARCH") == std::string::npos) return;
        const std::string reply =
            "HTTP/1.1 200 OK\r\n"
            "LOCATION: " +
            location +
            "\r\n"
            "SERVER: MockIGDv2/2.0\r\n"
            "USN: uuid:mock-igd2::urn:schemas-upnp-org:device:"
            "InternetGatewayDevice:2\r\n\r\n";
        (void)sendto(fd, reply.data(), reply.size(), 0,
                     reinterpret_cast<const sockaddr*>(&peer), peer_len);
      });

  // Closed port for PCP/NAT-PMP so MapUdpPort falls back to UPnP.
  const uint16_t closed_pxp_port = FindClosedLoopbackUdpPort();
  PortMappingClient client("127.0.0.1", closed_pxp_port, 200, ssdp_gw.port());

  auto lease = client.MapUdpPort("127.0.0.1", 51234, 300);
  assert(lease.has_value());
  assert(lease->valid());
  assert(lease->protocol == PortMappingProtocol::Upnp);
  assert(lease->gateway_ip == "127.0.0.1");
  assert(lease->external_ip == "198.51.100.77");
  assert(lease->external_port == 54321);
  assert(lease->internal_port == 51234);
  assert(lease->external_is_public == true);
  assert(lease->upnp_service_type ==
         "urn:schemas-upnp-org:service:WANIPConnection:2");
  assert(lease->upnp_control_url.find("/ctl/IPConn2") != std::string::npos);
  assert(status_calls.load() >= 1);
  // GetExternalIPAddress MUST happen before AddAnyPortMapping.
  assert(ext_ip_seq.load() > 0 && add_any_seq.load() > ext_ip_seq.load());

  // Verify UPnP auto-renew preserves prev_external_port (54321).
  {
    std::promise<void> renewed_once;
    auto fut = renewed_once.get_future();
    std::atomic<bool> done{false};
    client.StartAutoRenew("127.0.0.1", 51234, *lease, 40,
                          [&](const PortMappingLease& updated, uint32_t count) {
                            assert(updated.protocol == PortMappingProtocol::Upnp);
                            assert(updated.external_port == 54321);
                            if (count >= 1 && !done.exchange(true)) {
                              renewed_once.set_value();
                            }
                          });
    assert(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    client.StopAutoRenew();
    assert(renew_preserved_port_calls.load() >= 1);
  }

  // ReleaseMapping sends SOAP DeletePortMapping.
  assert(client.ReleaseMapping(*lease, "127.0.0.1") == true);
  assert(delete_calls.load() == 1);

  std::cout << "[PASS] TestMockUpnpIgdV2AddAnyAndRelease\n";
}

void TestMockUpnpError725PermanentLeaseFallback() {
  std::atomic<int> non_zero_attempts{0};
  std::atomic<int> zero_lease_attempts{0};

  MockHttpSoapServer soap_server(
      [&](const MockHttpSoapServer::Request& req)
          -> MockHttpSoapServer::Response {
        if (req.method == "GET" && req.path == "/rootDesc.xml") {
          const std::string xml = R"(<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0">
  <device>
    <serviceList>
      <service>
        <serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>
        <controlURL>/ctl/IPConn1</controlURL>
      </service>
    </serviceList>
  </device>
</root>)";
          return {200, xml};
        }
        if (req.method == "POST" && req.path == "/ctl/IPConn1") {
          if (req.soap_action.find("#GetStatusInfo") != std::string::npos) {
            return {200,
                    "<s:Envelope><s:Body><u:GetStatusInfoResponse>"
                    "<NewConnectionStatus>Up</NewConnectionStatus>"
                    "</u:GetStatusInfoResponse></s:Body></s:Envelope>"};
          }
          if (req.soap_action.find("#GetExternalIPAddress") !=
              std::string::npos) {
            // Return CGNAT 100.64.x.x to also verify CGNAT is allowed with
            // external_is_public == false.
            return {200,
                    "<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
                    "<NewExternalIPAddress>100.64.22.33</NewExternalIPAddress>"
                    "</u:GetExternalIPAddressResponse></s:Body></s:Envelope>"};
          }
          if (req.soap_action.find("#AddPortMapping") != std::string::npos) {
            const std::string dur =
                ExtractXmlTagValue(req.body, "NewLeaseDuration");
            if (dur != "0") {
              ++non_zero_attempts;
              return {500,
                      "<s:Envelope><s:Body><s:Fault>"
                      "<detail><UPnPError>"
                      "<errorCode>725</errorCode>"
                      "<errorDescription>OnlyPermanentLeasesSupported"
                      "</errorDescription>"
                      "</UPnPError></detail>"
                      "</s:Fault></s:Body></s:Envelope>"};
            }
            ++zero_lease_attempts;
            return {200,
                    "<s:Envelope><s:Body><u:AddPortMappingResponse/>"
                    "</s:Body></s:Envelope>"};
          }
        }
        return {404, ""};
      });

  const std::string location =
      "http://127.0.0.1:" + std::to_string(soap_server.port()) +
      "/rootDesc.xml";
  MockMultiReplyUdpServer ssdp_gw(
      [location](int fd, const sockaddr_in& peer, socklen_t peer_len,
                 const uint8_t* data, size_t len) {
        const std::string req(reinterpret_cast<const char*>(data), len);
        if (req.find("M-SEARCH") == std::string::npos) return;
        const std::string reply =
            "HTTP/1.1 200 OK\r\n"
            "LOCATION: " +
            location +
            "\r\n"
            "SERVER: MikroTik-Mock/1.0\r\n"
            "USN: uuid:mikrotik::urn:schemas-upnp-org:device:"
            "InternetGatewayDevice:1\r\n\r\n";
        (void)sendto(fd, reply.data(), reply.size(), 0,
                     reinterpret_cast<const sockaddr*>(&peer), peer_len);
      });

  const uint16_t closed_pxp_port = FindClosedLoopbackUdpPort();
  PortMappingClient client("127.0.0.1", closed_pxp_port, 200, ssdp_gw.port());

  // Probe first so MapUdpPort exercises the 5s negative PCP/PMP fast-skip path!
  const auto probe = client.ProbeServices("127.0.0.1", 120);
  assert(!probe.pcp && !probe.pmp && probe.upnp);

  auto lease = client.MapUdpPort("127.0.0.1", 52345, 300);
  assert(lease.has_value());
  assert(lease->valid());
  assert(lease->protocol == PortMappingProtocol::Upnp);
  assert(lease->external_ip == "100.64.22.33");
  assert(lease->external_is_public == false);
  assert(lease->external_port == 52345);
  assert(lease->lifetime_sec == 300);
  assert(non_zero_attempts.load() == 1);
  assert(zero_lease_attempts.load() == 1);

  // Also verify 4-tier UPnP service selection (prefer Connected + public IP
  // over Connected + private IP) and rejection of 0.0.0.0 before AddPortMapping.
  {
    std::atomic<int> private_add_calls{0};
    std::atomic<int> public_add_calls{0};
    std::atomic<int> zero_ip_add_calls{0};

    MockHttpSoapServer multi_svc_server(
        [&](const MockHttpSoapServer::Request& req)
            -> MockHttpSoapServer::Response {
          if (req.method == "GET" && req.path == "/multi.xml") {
            const std::string xml = R"(<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0">
  <device>
    <serviceList>
      <service>
        <serviceType>urn:schemas-upnp-org:service:WANIPConnection:2</serviceType>
        <controlURL>/ctl/priv</controlURL>
      </service>
      <service>
        <serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>
        <controlURL>/ctl/pub</controlURL>
      </service>
    </serviceList>
  </device>
</root>)";
            return {200, xml};
          }
          if (req.method == "GET" && req.path == "/zeroip.xml") {
            const std::string xml = R"(<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0">
  <device>
    <serviceList>
      <service>
        <serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>
        <controlURL>/ctl/zero</controlURL>
      </service>
    </serviceList>
  </device>
</root>)";
            return {200, xml};
          }
          if (req.path == "/ctl/priv") {
            if (req.soap_action.find("#GetStatusInfo") != std::string::npos) {
              return {200,
                      "<s:Envelope><s:Body><u:GetStatusInfoResponse>"
                      "<NewConnectionStatus>Connected</NewConnectionStatus>"
                      "</u:GetStatusInfoResponse></s:Body></s:Envelope>"};
            }
            if (req.soap_action.find("#GetExternalIPAddress") !=
                std::string::npos) {
              return {200,
                      "<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
                      "<NewExternalIPAddress>192.168.10.2</NewExternalIPAddress>"
                      "</u:GetExternalIPAddressResponse></s:Body></s:Envelope>"};
            }
            ++private_add_calls;
            return {200, "<s:Envelope><s:Body/></s:Envelope>"};
          }
          if (req.path == "/ctl/pub") {
            if (req.soap_action.find("#GetStatusInfo") != std::string::npos) {
              return {200,
                      "<s:Envelope><s:Body><u:GetStatusInfoResponse>"
                      "<NewConnectionStatus>Connected</NewConnectionStatus>"
                      "</u:GetStatusInfoResponse></s:Body></s:Envelope>"};
            }
            if (req.soap_action.find("#GetExternalIPAddress") !=
                std::string::npos) {
              return {200,
                      "<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
                      "<NewExternalIPAddress>203.0.113.88</NewExternalIPAddress>"
                      "</u:GetExternalIPAddressResponse></s:Body></s:Envelope>"};
            }
            if (req.soap_action.find("#AddPortMapping") != std::string::npos) {
              ++public_add_calls;
              // Also exercise SOAP fault 402 permanent lease fallback.
              if (ExtractXmlTagValue(req.body, "NewLeaseDuration") != "0") {
                return {500,
                        "<s:Envelope><s:Body><s:Fault><detail><UPnPError>"
                        "<errorCode>402</errorCode>"
                        "</UPnPError></detail></s:Fault></s:Body></s:Envelope>"};
              }
              return {200,
                      "<s:Envelope><s:Body><u:AddPortMappingResponse/>"
                      "</s:Body></s:Envelope>"};
            }
          }
          if (req.path == "/ctl/zero") {
            if (req.soap_action.find("#GetStatusInfo") != std::string::npos) {
              return {200,
                      "<s:Envelope><s:Body><u:GetStatusInfoResponse>"
                      "<NewConnectionStatus>Connected</NewConnectionStatus>"
                      "</u:GetStatusInfoResponse></s:Body></s:Envelope>"};
            }
            if (req.soap_action.find("#GetExternalIPAddress") !=
                std::string::npos) {
              return {200,
                      "<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
                      "<NewExternalIPAddress>0.0.0.0</NewExternalIPAddress>"
                      "</u:GetExternalIPAddressResponse></s:Body></s:Envelope>"};
            }
            ++zero_ip_add_calls;
            return {200, "<s:Envelope><s:Body/></s:Envelope>"};
          }
          return {404, ""};
        });

    std::atomic<bool> serve_zero_ip{false};
    const std::string base_http =
        "http://127.0.0.1:" + std::to_string(multi_svc_server.port());
    MockMultiReplyUdpServer multi_ssdp(
        [&](int fd, const sockaddr_in& peer, socklen_t peer_len,
            const uint8_t* data, size_t len) {
          const std::string req(reinterpret_cast<const char*>(data), len);
          if (req.find("M-SEARCH") == std::string::npos) return;
          const std::string loc =
              base_http +
              (serve_zero_ip.load(std::memory_order_acquire) ? "/zeroip.xml"
                                                             : "/multi.xml");
          const std::string reply =
              "HTTP/1.1 200 OK\r\nLOCATION: " + loc +
              "\r\nSERVER: MultiSvc/1.0\r\n"
              "USN: uuid:multi::urn:schemas-upnp-org:device:"
              "InternetGatewayDevice:2\r\n\r\n";
          (void)sendto(fd, reply.data(), reply.size(), 0,
                       reinterpret_cast<const sockaddr*>(&peer), peer_len);
        });

    PortMappingClient multi_client("127.0.0.1", closed_pxp_port, 200,
                                   multi_ssdp.port());
    auto multi_lease = multi_client.MapUdpPort("127.0.0.1", 53456, 300);
    assert(multi_lease.has_value() && multi_lease->valid());
    assert(multi_lease->protocol == PortMappingProtocol::Upnp);
    assert(multi_lease->external_ip == "203.0.113.88");
    assert(multi_lease->external_is_public == true);
    assert(private_add_calls.load() == 0);
    assert(public_add_calls.load() == 2);  // 1st failed with 402, 2nd succeeded

    // Zero external IP (0.0.0.0) must be rejected BEFORE AddPortMapping.
    serve_zero_ip.store(true, std::memory_order_release);
    multi_client.NoteNetworkDown();
    auto zero_lease = multi_client.MapUdpPort("127.0.0.1", 53457, 300);
    assert(!zero_lease.has_value());
    assert(zero_ip_add_calls.load() == 0);
  }

  std::cout << "[PASS] TestMockUpnpError725PermanentLeaseFallback\n";
}

void TestPortMappingNoteNetworkDown() {
  std::atomic<int> pcp_probe_packets{0};
  std::atomic<int> pmp_probe_packets{0};
  std::atomic<int> release_packets{0};

  MockUdpGateway pxp_gw(
      [&](const uint8_t* data, size_t len) -> std::vector<uint8_t> {
        if (len >= 24 && data[0] == 2 && data[1] == 0) {
          ++pcp_probe_packets;
          std::vector<uint8_t> resp(24, 0);
          resp[0] = 2;
          resp[1] = 0x80;
          resp[3] = 0;
          WriteBe32(resp.data() + 8, 900);
          return resp;
        }
        if (len == 2 && data[0] == 0 && data[1] == 0) {
          ++pmp_probe_packets;
          std::vector<uint8_t> resp(12, 0);
          resp[0] = 0;
          resp[1] = 0x80;
          WriteBe16(resp.data() + 2, 0);
          WriteBe32(resp.data() + 4, 900);
          resp[8] = 198;
          resp[9] = 51;
          resp[10] = 100;
          resp[11] = 44;
          return resp;
        }
        if (len >= 60 && data[0] == 2 && data[1] == 1 &&
            ReadBe32(data + 4) == 0) {
          ++release_packets;
        }
        return {};
      });

  std::atomic<int> ssdp_probe_packets{0};
  MockMultiReplyUdpServer ssdp_gw(
      [&](int fd, const sockaddr_in& peer, socklen_t peer_len,
          const uint8_t* data, size_t len) {
        const std::string req(reinterpret_cast<const char*>(data), len);
        if (req.find("M-SEARCH") == std::string::npos) return;
        ++ssdp_probe_packets;
        const std::string reply =
            "HTTP/1.1 200 OK\r\n"
            "LOCATION: http://127.0.0.1:5999/rootDesc.xml\r\n"
            "SERVER: MockRouter/1.0\r\n"
            "USN: uuid:netdown::urn:schemas-upnp-org:device:"
            "InternetGatewayDevice:2\r\n\r\n";
        (void)sendto(fd, reply.data(), reply.size(), 0,
                     reinterpret_cast<const sockaddr*>(&peer), peer_len);
      });

  PortMappingClient client("127.0.0.1", pxp_gw.port(), 400, ssdp_gw.port());

  // First probe populates 10-minute positive service caches.
  const auto p1 = client.ProbeServices("127.0.0.1", 250);
  assert(p1.pcp && p1.pmp && p1.upnp);
  assert(pcp_probe_packets.load() == 1);
  assert(pmp_probe_packets.load() == 1);
  assert(ssdp_probe_packets.load() == 1);

  // Second probe immediately serves from cache without sending packets.
  const auto t_cached = std::chrono::steady_clock::now();
  const auto p2 = client.ProbeServices("127.0.0.1", 250);
  const auto cached_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_cached)
          .count();
  assert(p2.pcp && p2.pmp && p2.upnp);
  assert(cached_ms < 50);
  assert(pcp_probe_packets.load() == 1);
  assert(pmp_probe_packets.load() == 1);
  assert(ssdp_probe_packets.load() == 1);

  // NoteNetworkDown() clears caches cleanly without hanging or sending release.
  const auto t_down = std::chrono::steady_clock::now();
  client.NoteNetworkDown();
  const auto down_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_down)
          .count();
  assert(down_ms < 50);
  assert(release_packets.load() == 0);

  // Next probe after NoteNetworkDown() must re-probe over the network.
  const auto p3 = client.ProbeServices("127.0.0.1", 250);
  assert(p3.pcp && p3.pmp && p3.upnp);
  assert(pcp_probe_packets.load() == 2);
  assert(pmp_probe_packets.load() == 2);
  assert(ssdp_probe_packets.load() == 2);

  std::cout << "[PASS] TestPortMappingNoteNetworkDown\n";
}

X509* CreateTestCertWithSan(const char* san_value) {
  EVP_PKEY* pkey = nullptr;
  EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
  assert(pctx != nullptr);
  assert(EVP_PKEY_keygen_init(pctx) == 1);
  assert(EVP_PKEY_CTX_set_rsa_keygen_bits(pctx, 2048) == 1);
  assert(EVP_PKEY_keygen(pctx, &pkey) == 1);
  EVP_PKEY_CTX_free(pctx);

  X509* cert = X509_new();
  assert(cert != nullptr);
  assert(X509_set_version(cert, 2) == 1);
  ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
  X509_gmtime_adj(X509_get_notBefore(cert), -60);
  X509_gmtime_adj(X509_get_notAfter(cert), 3600);
  assert(X509_set_pubkey(cert, pkey) == 1);

  X509_NAME* name = X509_get_subject_name(cert);
  X509_NAME_add_entry_by_txt(
      name, "CN", MBSTRING_ASC,
      reinterpret_cast<const unsigned char*>("test-peer"), -1, -1, 0);
  X509_set_issuer_name(cert, name);

  X509V3_CTX v3ctx;
  X509V3_set_ctx_nodb(&v3ctx);
  X509V3_set_ctx(&v3ctx, cert, cert, nullptr, nullptr, 0);
  X509_EXTENSION* ext = X509V3_EXT_conf_nid(
      nullptr, &v3ctx, NID_subject_alt_name, const_cast<char*>(san_value));
  assert(ext != nullptr);
  assert(X509_add_ext(cert, ext, -1) == 1);
  X509_EXTENSION_free(ext);

  assert(X509_sign(cert, pkey, EVP_sha256()) > 0);
  EVP_PKEY_free(pkey);
  return cert;
}

void TestUpnpSsdpSpoofAndSsrfRejection() {
  const uint16_t closed_pxp_port = FindClosedLoopbackTcpPort();

  // 1. Domain SSRF & CRLF in SSDP LOCATION must be rejected before any HTTP
  // request is issued.
  {
    std::atomic<int> http_hits{0};
    MockHttpSoapServer trap_http(
        [&](const MockHttpSoapServer::Request&) -> MockHttpSoapServer::Response {
          ++http_hits;
          return {200, "<root/>"};
        });

    MockMultiReplyUdpServer evil_ssdp(
        [&](int fd, const sockaddr_in& peer, socklen_t peer_len,
            const uint8_t* data, size_t len) {
          const std::string req(reinterpret_cast<const char*>(data), len);
          if (req.find("M-SEARCH") == std::string::npos) return;
          const std::string r1 =
              "HTTP/1.1 200 OK\r\n"
              "LOCATION: http://127.0.0.1.nip.io:" +
              std::to_string(trap_http.port()) +
              "/rootDesc.xml\r\n"
              "USN: uuid:ssrf::urn:schemas-upnp-org:device:"
              "InternetGatewayDevice:2\r\n\r\n";
          const std::string r2 =
              "HTTP/1.1 200 OK\r\n"
              "LOCATION: http://169.254.169.254/latest/meta-data\r\n"
              "USN: uuid:meta::urn:schemas-upnp-org:device:"
              "InternetGatewayDevice:2\r\n\r\n";
          (void)sendto(fd, r1.data(), r1.size(), 0,
                       reinterpret_cast<const sockaddr*>(&peer), peer_len);
          (void)sendto(fd, r2.data(), r2.size(), 0,
                       reinterpret_cast<const sockaddr*>(&peer), peer_len);
        });

    PortMappingClient client("127.0.0.1", closed_pxp_port, 200,
                             evil_ssdp.port());
    const auto probe = client.ProbeServices("127.0.0.1", 150);
    assert(probe.upnp == false);
    assert(probe.upnp_devices.empty());
    assert(http_hits.load() == 0);
  }

  // 2. Spoofed SSDP source IP (src_ip 127.0.0.1 != gateway_ip 127.0.0.2) must
  // be strictly rejected (runs wherever 127.0.0.2 is bindable, e.g. Linux).
  {
    int gw_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(gw_fd >= 0);
    sockaddr_in gw_sa{};
    gw_sa.sin_family = AF_INET;
    gw_sa.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.2", &gw_sa.sin_addr) == 1);
    if (bind(gw_fd, reinterpret_cast<sockaddr*>(&gw_sa), sizeof(gw_sa)) == 0) {
      socklen_t gw_len = sizeof(gw_sa);
      assert(getsockname(gw_fd, reinterpret_cast<sockaddr*>(&gw_sa), &gw_len) ==
             0);
      const uint16_t gw_port = ntohs(gw_sa.sin_port);

      std::atomic<bool> stop_spoof{false};
      std::thread spoof_thread([&]() {
        int spoof_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in spoof_sa{};
        spoof_sa.sin_family = AF_INET;
        spoof_sa.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &spoof_sa.sin_addr);
        if (spoof_fd >= 0 &&
            bind(spoof_fd, reinterpret_cast<sockaddr*>(&spoof_sa),
                 sizeof(spoof_sa)) == 0) {
          std::array<uint8_t, 1024> buf{};
          while (!stop_spoof.load(std::memory_order_acquire)) {
            struct pollfd pfd {};
            pfd.fd = gw_fd;
            pfd.events = POLLIN;
            if (poll(&pfd, 1, 20) <= 0) continue;
            sockaddr_in peer{};
            socklen_t peer_len = sizeof(peer);
            const ssize_t n =
                recvfrom(gw_fd, buf.data(), buf.size(), 0,
                         reinterpret_cast<sockaddr*>(&peer), &peer_len);
            if (n > 0) {
              const std::string reply =
                  "HTTP/1.1 200 OK\r\n"
                  "LOCATION: http://127.0.0.2:5001/rootDesc.xml\r\n"
                  "USN: uuid:spoof::urn:schemas-upnp-org:device:"
                  "InternetGatewayDevice:2\r\n\r\n";
              (void)sendto(spoof_fd, reply.data(), reply.size(), 0,
                           reinterpret_cast<sockaddr*>(&peer), peer_len);
            }
          }
        }
        if (spoof_fd >= 0) close(spoof_fd);
      });

      PortMappingClient client("127.0.0.2", closed_pxp_port, 200, gw_port);
      const auto probe = client.ProbeServices("127.0.0.2", 150);
      stop_spoof.store(true, std::memory_order_release);
      spoof_thread.join();
      assert(probe.upnp == false);
      assert(probe.upnp_devices.empty());
    }
    close(gw_fd);
  }

  std::cout << "[PASS] TestUpnpSsdpSpoofAndSsrfRejection\n";
}

void TestSecurityHardeningSuite() {
  // 1. CWE-297: TLS 1.2+ minimum version, no renegotiation, and strict DNS/IP
  // SAN verification.
  {
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    assert(ctx != nullptr);
    assert(ConfigureHardenedTlsContext(ctx));
    assert(SSL_CTX_get_min_proto_version(ctx) == TLS1_2_VERSION);
    const uint64_t opts = SSL_CTX_get_options(ctx);
    assert((opts & SSL_OP_NO_TLSv1) != 0);
    assert((opts & SSL_OP_NO_TLSv1_1) != 0);
#ifdef SSL_OP_NO_RENEGOTIATION
    assert((opts & SSL_OP_NO_RENEGOTIATION) != 0);
#endif
    SSL_CTX_free(ctx);

    X509* dns_cert = CreateTestCertWithSan("DNS:api.crossdesk.cn");
    int err = 0;
    assert(VerifyTlsLeafCertificateHost(
        dns_cert, ExtractTlsHostFromUri("wss://api.crossdesk.cn:9099/ws"),
        &err));
    assert(!VerifyTlsLeafCertificateHost(
        dns_cert, ExtractTlsHostFromUri("wss://evil.example.com:9099/ws"),
        &err));
    assert(err == X509_V_ERR_HOSTNAME_MISMATCH);
    assert(!VerifyTlsLeafCertificateHost(
        dns_cert, ExtractTlsHostFromUri("wss://192.0.2.10:9099/ws"), &err));
    X509_free(dns_cert);

    X509* ip_cert = CreateTestCertWithSan("IP:192.0.2.10,IP:2001:db8::1");
    assert(VerifyTlsLeafCertificateHost(
        ip_cert, ExtractTlsHostFromUri("wss://192.0.2.10:9099/"), &err));
    assert(VerifyTlsLeafCertificateHost(
        ip_cert, ExtractTlsHostFromUri("wss://[2001:db8::1]:9099/ws"), &err));
    assert(!VerifyTlsLeafCertificateHost(
        ip_cert, ExtractTlsHostFromUri("wss://198.51.100.10:9099/"), &err));
    assert(!VerifyTlsLeafCertificateHost(
        ip_cert, ExtractTlsHostFromUri("wss://[2001:db8::2]:9099/"), &err));
    assert(ExtractTlsHostFromUri("").empty());
    assert(ExtractTlsHostFromUri("wss://api.crossdesk.cn\r\n/").empty());
    assert(ExtractTlsHostFromUri("wss://[2001:db8::1").empty());

    // TURNS peer identity extraction: supports DNS SNI AND IPv4/IPv6 literals
    // set via X509_VERIFY_PARAM_set1_ip_asc (RFC 6066 omits SNI for IP literals).
    SSL_CTX* turn_ctx = SSL_CTX_new(TLS_client_method());
    assert(turn_ctx != nullptr);
    {
      SSL* s_empty = SSL_new(turn_ctx);
      assert(ExtractSslExpectedPeerUri(s_empty, "turns").empty());
      SSL_free(s_empty);

      SSL* s_dns = SSL_new(turn_ctx);
      assert(SSL_set_tlsext_host_name(s_dns, "turn.crossdesk.cn") == 1);
      assert(ExtractSslExpectedPeerUri(s_dns, "turns") ==
             "turns://turn.crossdesk.cn");
      SSL_free(s_dns);

      SSL* s_v4 = SSL_new(turn_ctx);
      assert(X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(s_v4),
                                           "192.0.2.10") == 1);
      const std::string v4_uri = ExtractSslExpectedPeerUri(s_v4, "turns");
      assert(v4_uri == "turns://192.0.2.10");
      assert(VerifyTlsLeafCertificateHost(
          ip_cert, ExtractTlsHostFromUri(v4_uri), &err));
      SSL_free(s_v4);

      SSL* s_v6 = SSL_new(turn_ctx);
      assert(X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(s_v6),
                                           "2001:db8::1") == 1);
      const std::string v6_uri = ExtractSslExpectedPeerUri(s_v6, "turns");
      assert(v6_uri == "turns://[2001:db8::1]");
      assert(VerifyTlsLeafCertificateHost(
          ip_cert, ExtractTlsHostFromUri(v6_uri), &err));
      SSL_free(s_v6);
    }
    SSL_CTX_free(turn_ctx);
    X509_free(ip_cert);
  }

  // 2. SRTP & audio/data plaintext downgrade prevention.
  {
    const std::string sdp_with_ad =
        "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=x-minirtc-audio-data-srtp:1\r\n";
    const std::string sdp_without_ad =
        "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n";

    // Cloud mode: missing fingerprint MUST be rejected when local SRTP is on.
    auto r_no_fp_cloud = EvaluateSrtpNegotiation(
        /*local_enable_srtp=*/true, /*remote_has_fingerprint=*/false,
        sdp_with_ad, /*direct_mode=*/false, false);
    assert(!r_no_fp_cloud.accepted);

    // Direct mode: missing fingerprint MUST be rejected with direct error.
    auto r_no_fp_direct = EvaluateSrtpNegotiation(
        true, false, sdp_with_ad, true, false);
    assert(!r_no_fp_direct.accepted && r_no_fp_direct.direct_crypto_error);

    // Cloud mode: missing audio/data SRTP MUST be rejected by default.
    {
      ScopedEnv env("MINIRTC_ALLOW_LEGACY_PLAINTEXT_AUDIO_DATA", nullptr);
      auto r_no_ad = EvaluateSrtpNegotiation(true, true, sdp_without_ad, false);
      assert(!r_no_ad.accepted);
    }
    // Cloud mode: explicit opt-in allows legacy audio/data plaintext.
    {
      ScopedEnv env("MINIRTC_ALLOW_LEGACY_PLAINTEXT_AUDIO_DATA", "1");
      auto r_opt_in =
          EvaluateSrtpNegotiation(true, true, sdp_without_ad, false);
      assert(r_opt_in.accepted && r_opt_in.enable_srtp &&
             !r_opt_in.audio_data_srtp);
      // Direct mode STILL refuses plaintext audio/data even with opt-in!
      auto r_direct_opt_in =
          EvaluateSrtpNegotiation(true, true, sdp_without_ad, true);
      assert(!r_direct_opt_in.accepted && r_direct_opt_in.direct_crypto_error);
    }
    // Modern peers (v1.7.x+) with fingerprint + audio/data SRTP succeed.
    auto r_ok = EvaluateSrtpNegotiation(true, true, sdp_with_ad, false, false);
    assert(r_ok.accepted && r_ok.enable_srtp && r_ok.audio_data_srtp &&
           !r_ok.srtcp);

    // SEC-P1-01: Upgraded peers advertising a=x-minirtc-srtcp:1 enable SRTCP;
    // malformed or duplicate SRTCP attributes are rejected.
    const std::string sdp_with_srtcp =
        sdp_with_ad + std::string(kSrtcpAttribute) + "\r\n";
    auto r_srtcp =
        EvaluateSrtpNegotiation(true, true, sdp_with_srtcp, false, false);
    assert(r_srtcp.accepted && r_srtcp.enable_srtp && r_srtcp.audio_data_srtp &&
           r_srtcp.srtcp);

    const std::string sdp_bad_srtcp =
        sdp_with_ad + "a=x-minirtc-srtcp:0\r\n";
    auto r_bad_srtcp =
        EvaluateSrtpNegotiation(true, true, sdp_bad_srtcp, false, false);
    assert(!r_bad_srtcp.accepted);

    const std::string sdp_dup_srtcp =
        sdp_with_srtcp + std::string(kSrtcpAttribute) + "\r\n";
    auto r_dup_srtcp =
        EvaluateSrtpNegotiation(true, true, sdp_dup_srtcp, false, false);
    assert(!r_dup_srtcp.accepted);

    // SEC-P1-01: Authenticated in-band PMTU key derivation & HMAC-SHA256 tag.
    assert(SupportsPmtuAuth(std::string("v=0\r\n") + kPmtuAuthAttribute +
                            "\r\n"));
    assert(!SupportsPmtuAuth("v=0\r\n"));

    punch::Keys punch_keys{};
    punch::Id generation{};
    for (size_t i = 0; i < punch_keys.offer_control.size(); ++i) {
      punch_keys.offer_control[i] = static_cast<uint8_t>(0x10 + i);
      punch_keys.answer_control[i] = static_cast<uint8_t>(0x50 + i);
      punch_keys.offer_probe[i] = static_cast<uint8_t>(0x90 + i);
      punch_keys.answer_probe[i] = static_cast<uint8_t>(0xC0 + i);
    }
    for (size_t i = 0; i < generation.size(); ++i) {
      generation[i] = static_cast<uint8_t>(0xA0 + i);
    }

    punch::Key offer_tx{};
    punch::Key offer_rx{};
    punch::Key answer_tx{};
    punch::Key answer_rx{};
    assert(IceAgent::DerivePmtuAuthKeysFromPunch(punch_keys, generation, true,
                                                 offer_tx, offer_rx));
    assert(IceAgent::DerivePmtuAuthKeysFromPunch(punch_keys, generation, false,
                                                 answer_tx, answer_rx));
    assert(offer_tx == answer_rx);
    assert(offer_rx == answer_tx);
    assert(offer_tx != offer_rx);

    std::vector<uint8_t> probe(32, 0x00);
    probe[0] = 0x50;  // 'P'
    probe[1] = 0x4D;  // 'M'
    probe[2] = 0x54;  // 'T'
    probe[3] = 0x55;  // 'U'
    probe[4] = 0x01;  // probe
    probe[5] = 0x00;  // flags
    // Unauthenticated packet must fail verification.
    assert(!IceAgent::VerifyPmtuAuthTag(probe.data(), probe.size(), 16,
                                        answer_rx));
    // Authenticated packet verifies with matching peer rx key.
    assert(IceAgent::AppendPmtuAuthTag(probe, offer_tx));
    assert(IceAgent::VerifyPmtuAuthTag(probe.data(), probe.size(), 16,
                                       answer_rx));
    // Wrong-direction key fails.
    assert(!IceAgent::VerifyPmtuAuthTag(probe.data(), probe.size(), 16,
                                        offer_rx));
    // Bit-flip in payload or tag fails.
    auto tampered = probe;
    tampered[7] ^= 0x01;
    assert(!IceAgent::VerifyPmtuAuthTag(tampered.data(), tampered.size(), 16,
                                        answer_rx));
    auto tampered_tag = probe;
    tampered_tag.back() ^= 0x80;
    assert(!IceAgent::VerifyPmtuAuthTag(tampered_tag.data(),
                                        tampered_tag.size(), 16, answer_rx));
    // Truncated packet fails.
    assert(!IceAgent::VerifyPmtuAuthTag(probe.data(), probe.size() - 1, 16,
                                        answer_rx));
  }

  // 3. MINIRTC_STUN_FALLBACK=0 blocks third-party TCP STUN endpoints.
  {
    ScopedEnv env("MINIRTC_STUN_FALLBACK", "0");
    assert(!StunFallbackEnabledByEnvironment());
    std::vector<IceServerEndpoint> configured;
    IceServerEndpoint self_turn;
    self_turn.host = "192.0.2.50";
    self_turn.port = 3478;
    self_turn.turn = true;
    configured.push_back(self_turn);

    const auto tcp_eps = BuildTcpStunEndpointsFromServers(
        configured, StunFallbackEnabledByEnvironment());
    assert(tcp_eps.size() == 1);
    assert(tcp_eps[0].host == "192.0.2.50" && tcp_eps[0].port == 3478);

    const auto empty_eps = BuildTcpStunEndpointsFromServers(
        std::vector<IceServerEndpoint>{}, StunFallbackEnabledByEnvironment());
    assert(empty_eps.empty());

    const auto fallback_eps = BuildTcpStunEndpointsFromServers(configured, true);
    assert(fallback_eps.size() > 1);
  }

  // 4. ICE server config blocks cloud metadata / link-local / unspecified while
  // preserving RFC 5737 and private self-hosted TURN servers.
  {
    IceServerEndpoint ep;
    assert(!ParseIceServerUrl("turn:169.254.169.254:3478", ep));
    assert(!ParseIceServerUrl("stun:169.254.0.1:3478", ep));
    assert(!ParseIceServerUrl("stun:[fe80::1]:3478", ep));
    assert(!ParseIceServerUrl("stun:[fe80::1%eth0]:3478", ep));
    assert(!ParseIceServerUrl("stun:0.0.0.0:3478", ep));
    assert(!ParseIceServerUrl("stun:[::]:3478", ep));
    assert(!ParseIceServerUrl("turn:[::ffff:169.254.169.254]:3478", ep));
    assert(!ParseIceServerUrl("stun:224.0.0.1:3478", ep));
    assert(!ParseIceServerUrl("stun:metadata.google.internal:3478", ep));

    assert(ParseIceServerUrl("stun:192.0.2.1:3478", ep));
    assert(ParseIceServerUrl("turn:198.51.100.10:3478?transport=tcp", ep));
    assert(ParseIceServerUrl("turn:10.0.0.5:3478?transport=udp", ep));
    assert(ParseIceServerUrl("turn:192.168.1.50:3478", ep));
  }

  // 5. Bounded JSON depth & wire size guard prevents stack-overflow DoS.
  {
    assert(IsBoundedJsonPayload("{\"type\":\"login\",\"user_id\":\"123\"}"));
    // Brackets inside JSON strings do not count toward container depth.
    std::string quoted_brackets = "{\"s\":\"" + std::string(100, '[') + "\"}";
    assert(IsBoundedJsonPayload(quoted_brackets));

    std::string depth32 = std::string(32, '[') + std::string(32, ']');
    assert(IsBoundedJsonPayload(depth32));

    std::string depth33 = std::string(33, '[') + std::string(33, ']');
    assert(!IsBoundedJsonPayload(depth33));

    std::string deep_dos = std::string(50000, '[') + std::string(50000, ']');
    assert(!IsBoundedJsonPayload(deep_dos));

    std::string oversized(kMaxSignalingJsonBytes + 1, ' ');
    assert(!IsBoundedJsonPayload(oversized));

    std::string with_nul = "{\"a\":\"b";
    with_nul.push_back('\0');
    with_nul += "\"}";
    assert(!IsBoundedJsonPayload(with_nul));

    // SEC-P1-03: WebInputRouter drops deeply nested JSON before json::parse.
    int routed = 0;
    WebInputRouter router([&](const std::string&) { ++routed; });
    std::string deep_input;
    for (int i = 0; i < 64; ++i) deep_input += "{\"x\":";
    deep_input += "0";
    for (int i = 0; i < 64; ++i) deep_input += "}";
    router.Deliver(deep_input, false);
    assert(routed == 0);
    router.Deliver("{\"type\":\"mouse\",\"x\":1,\"y\":2}", false);
    assert(routed == 1);
  }

  // 6. TrackedJoin rejects replacement offers once completed/connected while
  // keeping inbound host offers (id == 0) accepted.
  {
    TrackedJoin host_join;
    assert(host_join.id == 0);
    assert(host_join.AcceptsOffer("any-viewer"));

    TrackedJoin ctrl_join;
    ctrl_join.id = 42;
    ctrl_join.target = "host-1";
    ctrl_join.deadline = TrackedJoin::Clock::now() + std::chrono::seconds(30);
    ctrl_join.phase = MiniRtcJoinProgressSubmitted;
    assert(ctrl_join.AcceptsOffer("host-1"));
    assert(!ctrl_join.AcceptsOffer("other-host"));
    ctrl_join.phase = MiniRtcJoinProgressNegotiating;
    assert(ctrl_join.AcceptsOffer("host-1"));
    ctrl_join.MarkCompleted();
    assert(!ctrl_join.AcceptsOffer("host-1"));
  }

  std::cout << "[PASS] TestSecurityHardeningSuite\n";
}

void TestWave2DtlsAndSocks5SecurityHardening() {
  // 1. SEC-P2-01: Verify DTLS 1.2 minimum version rejects DTLS 1.0 downgrade,
  //    SSL_VERIFY_FAIL_IF_NO_PEER_CERT rejects unauthenticated peers, and valid
  //    DTLS 1.2 + SRTP_AEAD_AES_128_GCM peers succeed with matching key export.
  auto make_self_signed = []() -> std::pair<EVP_PKEY*, X509*> {
    EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    assert(kctx != nullptr);
    assert(EVP_PKEY_keygen_init(kctx) == 1);
    assert(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, NID_X9_62_prime256v1) == 1);
    EVP_PKEY* pkey = nullptr;
    assert(EVP_PKEY_keygen(kctx, &pkey) == 1 && pkey != nullptr);
    EVP_PKEY_CTX_free(kctx);

    X509* cert = X509_new();
    assert(cert != nullptr);
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_get_notBefore(cert), -60);
    X509_gmtime_adj(X509_get_notAfter(cert), 3600);
    X509_set_pubkey(cert, pkey);
    X509_NAME* name = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("minirtc-test"),
                               -1, -1, 0);
    X509_set_issuer_name(cert, name);
    assert(X509_sign(cert, pkey, EVP_sha256()) > 0);
    return {pkey, cert};
  };

  struct MemDgramQueue {
    std::vector<std::vector<uint8_t>> rx;
    MemDgramQueue* peer = nullptr;
  };
  static BIO_METHOD* dgram_method = []() {
    BIO_METHOD* m = BIO_meth_new(BIO_TYPE_DGRAM, "mem_dgram_test");
    BIO_meth_set_write(m, [](BIO* b, const char* data, int len) -> int {
      auto* q = static_cast<MemDgramQueue*>(BIO_get_data(b));
      if (!q || !q->peer || !data || len <= 0) return -1;
      q->peer->rx.emplace_back(
          reinterpret_cast<const uint8_t*>(data),
          reinterpret_cast<const uint8_t*>(data) + len);
      return len;
    });
    BIO_meth_set_read(m, [](BIO* b, char* out, int outl) -> int {
      auto* q = static_cast<MemDgramQueue*>(BIO_get_data(b));
      BIO_clear_retry_flags(b);
      if (!q || q->rx.empty()) {
        BIO_set_retry_read(b);
        return -1;
      }
      auto pkt = std::move(q->rx.front());
      q->rx.erase(q->rx.begin());
      const int n = std::min<int>(outl, static_cast<int>(pkt.size()));
      std::memcpy(out, pkt.data(), static_cast<size_t>(n));
      return n;
    });
    BIO_meth_set_ctrl(m, [](BIO*, int cmd, long, void*) -> long {
      switch (cmd) {
        case BIO_CTRL_FLUSH:
        case BIO_CTRL_DGRAM_SET_CONNECTED:
        case BIO_CTRL_DGRAM_SET_MTU:
          return 1;
        case BIO_CTRL_DGRAM_QUERY_MTU:
        case BIO_CTRL_DGRAM_GET_MTU:
          return 1200;
        default:
          return 0;
      }
    });
    BIO_meth_set_create(m, [](BIO* b) -> int {
      BIO_set_init(b, 1);
      return 1;
    });
    return m;
  }();

  auto pump_dtls = [](SSL* cli, SSL* srv) -> bool {
    for (int step = 0; step < 64; ++step) {
      if (SSL_is_init_finished(cli) && SSL_is_init_finished(srv)) return true;
      int rc = SSL_is_init_finished(cli) ? 1 : SSL_do_handshake(cli);
      if (rc <= 0) {
        int err = SSL_get_error(cli, rc);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return false;
      }
      int rs = SSL_is_init_finished(srv) ? 1 : SSL_do_handshake(srv);
      if (rs <= 0) {
        int err = SSL_get_error(srv, rs);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return false;
      }
    }
    return SSL_is_init_finished(cli) && SSL_is_init_finished(srv);
  };

  auto [srv_key, srv_cert] = make_self_signed();
  auto [cli_key, cli_cert] = make_self_signed();

  static constexpr char kDtlsCipherList[] =
      "ECDHE-ECDSA-AES128-GCM-SHA256:"
      "ECDHE-RSA-AES128-GCM-SHA256:"
      "ECDHE-ECDSA-AES256-GCM-SHA384:"
      "ECDHE-RSA-AES256-GCM-SHA384:"
      "ECDHE-ECDSA-CHACHA20-POLY1305:"
      "ECDHE-RSA-CHACHA20-POLY1305";

  auto make_hardened_ctx = [&](EVP_PKEY* key, X509* cert, bool attach_cert) {
    SSL_CTX* ctx = SSL_CTX_new(DTLS_method());
    assert(ctx != nullptr);
    assert(SSL_CTX_set_min_proto_version(ctx, DTLS1_2_VERSION) == 1);
    assert(SSL_CTX_set_cipher_list(ctx, kDtlsCipherList) == 1);
    assert(SSL_CTX_set_tlsext_use_srtp(ctx, "SRTP_AEAD_AES_128_GCM") == 0);
    if (attach_cert) {
      assert(SSL_CTX_use_certificate(ctx, cert) == 1);
      assert(SSL_CTX_use_PrivateKey(ctx, key) == 1);
    }
    SSL_CTX_set_verify(
        ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    SSL_CTX_set_cert_verify_callback(
        ctx, [](X509_STORE_CTX*, void*) { return 1; }, nullptr);
    return ctx;
  };

  auto make_ssl = [](SSL_CTX* ctx, MemDgramQueue* q, bool is_client) {
    SSL* ssl = SSL_new(ctx);
    assert(ssl != nullptr);
    BIO* bio = BIO_new(dgram_method);
    assert(bio != nullptr);
    BIO_set_data(bio, q);
    SSL_set_bio(ssl, bio, bio);
    SSL_set_mtu(ssl, 1200);
    if (is_client)
      SSL_set_connect_state(ssl);
    else
      SSL_set_accept_state(ssl);
    return ssl;
  };

  // 1a. DTLS 1.0 client downgrade must be rejected by DTLS 1.2 server.
  {
    MemDgramQueue q_cli, q_srv;
    q_cli.peer = &q_srv;
    q_srv.peer = &q_cli;
    SSL_CTX* srv_ctx = make_hardened_ctx(srv_key, srv_cert, true);
    SSL_CTX* cli_ctx = SSL_CTX_new(DTLS_method());
    assert(cli_ctx != nullptr);
    assert(SSL_CTX_set_min_proto_version(cli_ctx, DTLS1_VERSION) == 1);
    assert(SSL_CTX_set_max_proto_version(cli_ctx, DTLS1_VERSION) == 1);
    assert(SSL_CTX_use_certificate(cli_ctx, cli_cert) == 1);
    assert(SSL_CTX_use_PrivateKey(cli_ctx, cli_key) == 1);
    SSL* srv = make_ssl(srv_ctx, &q_srv, false);
    SSL* cli = make_ssl(cli_ctx, &q_cli, true);
    assert(!pump_dtls(cli, srv));
    SSL_free(cli);
    SSL_free(srv);
    SSL_CTX_free(cli_ctx);
    SSL_CTX_free(srv_ctx);
  }

  // 1b. Client without certificate must fail due to SSL_VERIFY_FAIL_IF_NO_PEER_CERT.
  {
    MemDgramQueue q_cli, q_srv;
    q_cli.peer = &q_srv;
    q_srv.peer = &q_cli;
    SSL_CTX* srv_ctx = make_hardened_ctx(srv_key, srv_cert, true);
    SSL_CTX* cli_ctx = make_hardened_ctx(cli_key, cli_cert, false);
    SSL* srv = make_ssl(srv_ctx, &q_srv, false);
    SSL* cli = make_ssl(cli_ctx, &q_cli, true);
    assert(!pump_dtls(cli, srv));
    SSL_free(cli);
    SSL_free(srv);
    SSL_CTX_free(cli_ctx);
    SSL_CTX_free(srv_ctx);
  }

  // 1c. Authenticated DTLS 1.2 peer with AEAD cipher & SRTP_AEAD_AES_128_GCM succeeds.
  {
    MemDgramQueue q_cli, q_srv;
    q_cli.peer = &q_srv;
    q_srv.peer = &q_cli;
    SSL_CTX* srv_ctx = make_hardened_ctx(srv_key, srv_cert, true);
    SSL_CTX* cli_ctx = make_hardened_ctx(cli_key, cli_cert, true);
    SSL* srv = make_ssl(srv_ctx, &q_srv, false);
    SSL* cli = make_ssl(cli_ctx, &q_cli, true);
    assert(pump_dtls(cli, srv));
    assert(SSL_version(srv) == DTLS1_2_VERSION);
    assert(SSL_version(cli) == DTLS1_2_VERSION);
    const SRTP_PROTECTION_PROFILE* prof = SSL_get_selected_srtp_profile(srv);
    assert(prof && prof->name &&
           std::strcmp(prof->name, "SRTP_AEAD_AES_128_GCM") == 0);
    std::array<uint8_t, 56> mat_srv{}, mat_cli{};
    static constexpr char kLabel[] = "EXTRACTOR-dtls_srtp";
    assert(SSL_export_keying_material(srv, mat_srv.data(), mat_srv.size(),
                                      kLabel, sizeof(kLabel) - 1, nullptr, 0,
                                      0) == 1);
    assert(SSL_export_keying_material(cli, mat_cli.data(), mat_cli.size(),
                                      kLabel, sizeof(kLabel) - 1, nullptr, 0,
                                      0) == 1);
    assert(mat_srv == mat_cli);
    OPENSSL_cleanse(mat_srv.data(), mat_srv.size());
    OPENSSL_cleanse(mat_cli.data(), mat_cli.size());
    SSL_free(cli);
    SSL_free(srv);
    SSL_CTX_free(cli_ctx);
    SSL_CTX_free(srv_ctx);
  }

  X509_free(cli_cert);
  EVP_PKEY_free(cli_key);
  X509_free(srv_cert);
  EVP_PKEY_free(srv_key);

  // 2. SEC-P3-01: Socks5Handshake rejects username or password > 255 bytes
  //    (and null proxy) before sending any truncated RFC 1929 auth packet.
  {
    asio::io_context ioc;
    asio::ip::tcp::socket sock(ioc);

    auto test_reject = [&](NetworkProxyPtr proxy) {
      bool called = false;
      std::error_code got_ec;
      int got_code = 0;
      auto hs = std::make_shared<Socks5Handshake>(
          sock, std::move(proxy), "example.com", 443,
          [&](std::error_code ec, int code) {
            called = true;
            got_ec = ec;
            got_code = code;
          });
      hs->Start();
      assert(called);
      assert(got_ec == std::make_error_code(std::errc::protocol_error));
      assert(got_code == -1000);
    };

    test_reject(nullptr);

    auto long_user = std::make_shared<NetworkProxy>();
    long_user->username.assign(256, 'u');
    long_user->password = "ok";
    test_reject(long_user);

    auto long_pass = std::make_shared<NetworkProxy>();
    long_pass->username = "ok";
    long_pass->password.assign(256, 'p');
    test_reject(long_pass);
  }

  // 3. SEC-P2-01 & SEC-P2-02 source contracts.
  auto read_text = [](const std::filesystem::path& path) -> std::string {
    std::ifstream in(path, std::ios::binary);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  };
  const auto root = std::filesystem::path(__FILE__).parent_path().parent_path();

  const std::string ice_src = read_text(root / "src/ice/ice_agent.cpp");
  assert(ice_src.find("SSL_CTX_set_min_proto_version(ssl_ctx_, DTLS1_2_VERSION)") !=
         std::string::npos);
  assert(ice_src.find("SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT") !=
         std::string::npos);
  assert(ice_src.find("Unsupported SRTP protection profile") != std::string::npos);
  assert(ice_src.find("ScopedKeyCleanse") != std::string::npos);

  const std::string ws_src = read_text(root / "src/ws/ws_client.cpp");
  assert(ws_src.find("FailClosedOpenSslVerifyCallback") != std::string::npos);
  assert(ws_src.find("enforce_fail_closed();") != std::string::npos);

  const std::string ws_tls_src = read_text(root / "src/ws/ws_client_tls.cpp");
  assert(ws_tls_src.find("kSecPolicyAppleSSL") != std::string::npos);
  assert(ws_tls_src.find("kSecTrustSettingsResultDeny") != std::string::npos);
  assert(ws_tls_src.find("IsMacCertificateDeniedForSsl") != std::string::npos);

  std::cout << "[PASS] TestWave2DtlsAndSocks5SecurityHardening\n";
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
  TestUpnpXmlAndUrlHelpers();
  TestConcurrentThreeProtocolProbe();
  TestMockUpnpIgdV2AddAnyAndRelease();
  TestMockUpnpError725PermanentLeaseFallback();
  TestPortMappingNoteNetworkDown();
  TestUpnpSsdpSpoofAndSsrfRejection();
  TestSecurityHardeningSuite();
  TestWave2DtlsAndSocks5SecurityHardening();
  std::cout << "ALL P2P INFRA TESTS PASSED!\n";
  return 0;
}
