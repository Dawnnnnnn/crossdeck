/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _TCP_PUNCH_H_
#define _TCP_PUNCH_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "punch_protocol.h"

namespace minirtc {

constexpr size_t kTcpPunchHandshakeSize = 60;

struct TcpPunchEndpoint {
  std::string ip;
  uint16_t port = 0;
  bool valid() const { return !ip.empty() && port != 0; }
};

struct TcpPunchConfig {
  bool offer = false;
  std::string local_ip;       // Optional bind IP (e.g. "0.0.0.0" or specific NIC IP)
  uint16_t local_port = 0;    // Pre-allocated local TCP port (shared via SO_REUSEADDR/SO_REUSEPORT)
  std::vector<TcpPunchEndpoint> peer_endpoints;  // Supports multi-egress IPs + predicted ports
  punch::Keys keys;           // Shared HMAC keys (offer_probe / answer_probe)
  punch::Id generation{};     // Shared 16-byte session generation ID
  uint32_t timeout_ms = 8000;
  uint32_t retry_interval_ms = 80;
  uint32_t max_connect_attempts = 64;
  bool enable_listener = true;  // Also bind/listen on same local_ip:local_port to accept peer connect()
  uint32_t handshake_timeout_ms = 1500;
  uint32_t start_delay_ms = 0;          // RTT/2 synchronized launch delay
  // Opt-in only: on stateful Linux nf_conntrack_tcp NATs, a low-TTL SYN that
  // triggers ICMP Time Exceeded followed by a new socket with a different ISN
  // causes nf_conntrack to mark subsequent ACK/PSH packets INVALID (bypassing
  // SNAT). Keep disabled by default for TCP; UDP low-TTL pre-warm stays on.
  bool enable_low_ttl_prewarm = false;
  uint8_t low_ttl_hops = 3;
  int32_t peer_port_step = 0;          // Non-zero when peer is TCP LinearSymmetric: expand predicted target ports
  uint32_t estimated_rtt_ms = 0;       // Optional control/path RTT hint for sizing connect_timeout_ms >= max(1800ms, 4*rtt)
};

struct TcpPunchResult {
  bool connected = false;
  int fd = -1;  // Ownership transfers to caller when connected==true (platform socket cast to int / SOCKET)
  std::string local_ip;
  uint16_t local_port = 0;
  std::string remote_ip;
  uint16_t remote_port = 0;
  bool via_accept = false;
  bool low_ttl_prewarmed = false;
  uint32_t rst_backoffs = 0;
  uint32_t connect_attempts = 0;
  std::string error;
};

// Fixed-size 60-byte authenticated TCP punch handshake packet
// (44-byte header + 16-byte HMAC-SHA256 tag).
// Both peers exchange exactly 1 frame (60 bytes) on the freshly connected TCP
// stream; once both sides finish reading 60 bytes and verify HMAC + generation,
// the TCP byte stream is cleanly aligned at offset 0 for RFC 4571 ICE checks.
std::vector<uint8_t> BuildTcpPunchHandshake(bool offer, const punch::Keys& keys,
                                            const punch::Id& generation);
bool VerifyTcpPunchHandshake(const uint8_t* data, size_t len, bool expect_offer,
                             const punch::Keys& keys,
                             const punch::Id& generation);

class TcpPunchEngine {
 public:
  TcpPunchEngine();
  ~TcpPunchEngine();

  TcpPunchEngine(const TcpPunchEngine&) = delete;
  TcpPunchEngine& operator=(const TcpPunchEngine&) = delete;

  // Synchronous blocking run (cancellable via Stop()).
  TcpPunchResult Run(const TcpPunchConfig& config);

  // Asynchronous background execution; invokes callback once on
  // completion/failure/stop. If Stop() cancels before delivery or callback is
  // empty, engine closes result.fd cleanly.
  bool Start(const TcpPunchConfig& config,
             std::function<void(TcpPunchResult)> on_complete);

  void Stop();
  bool running() const;

 private:
  struct RunParams;
  TcpPunchResult RunInternal(const RunParams& params);

  std::atomic<bool> stopped_{false};
  std::atomic<bool> running_{false};
  mutable std::mutex state_mutex_;
  std::thread worker_;
};

// Helper to close a TcpPunchResult::fd cleanly across POSIX/Windows.
void CloseTcpPunchFd(int& fd);

}  // namespace minirtc

#endif  // _TCP_PUNCH_H_
