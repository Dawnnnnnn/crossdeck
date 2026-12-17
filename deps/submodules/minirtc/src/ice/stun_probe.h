/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _STUN_PROBE_H_
#define _STUN_PROBE_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "ice_utils.h"

namespace minirtc {

enum class NatFilterType : uint8_t {
  Unknown = 0,
  FullCone = 1,
  Restricted = 2,
  PortRestricted = 3,
};

const char* NatFilterTypeName(NatFilterType type);
NatFilterType ParseNatFilterType(const std::string& name);

enum class TcpNatType : uint8_t {
  Unknown = 0,
  None = 1,
  Cone = 2,
  Symmetric = 3,
  Blocked = 4,
  LinearSymmetric = 5,
};

const char* TcpNatTypeName(TcpNatType type);
TcpNatType ParseTcpNatType(const std::string& name);

struct StunMappedAddress {
  std::string ip;
  uint16_t port = 0;
  bool valid() const { return !ip.empty() && port != 0; }
};

struct NatFilterProbeResult {
  NatFilterType filter = NatFilterType::Unknown;
  StunMappedAddress mapped;
  bool change_both_ok = false;
  bool change_port_ok = false;
  bool baseline_ok = false;
  bool rfc5780_supported = false;
};

struct CrossSocketStepResult {
  bool confirmed = false;
  bool linear = false;
  bool port_preserving = false;
  int port_step = 0;
  int port_jitter = 0;
  std::vector<StunMappedAddress> samples;
};

struct TcpStunProbeResult {
  TcpNatType nat_type = TcpNatType::Unknown;
  std::string local_ip;
  uint16_t local_port = 0;
  std::string mapped_ip;
  uint16_t mapped_port = 0;
  int32_t port_step = 0;
  int32_t port_jitter = 0;
  std::vector<std::string> extra_ips;
  size_t successful_servers = 0;
};

enum class HairpinState : uint8_t {
  Unknown = 0,
  Unsupported = 1,
  Supported = 2,
};
const char* HairpinStateName(HairpinState state);

struct HairpinProbeResult {
  HairpinState state = HairpinState::Unknown;
  StunMappedAddress mapped;
  uint32_t rtt_ms = 0;
};

HairpinProbeResult ProbeNatHairpinning(
    const std::vector<StunEndpoint>& servers,
    const std::string& local_ip = {},
    uint32_t timeout_ms = 250,
    const std::atomic<bool>* cancel = nullptr);

// RFC 5389 / 5780 STUN Binding Request / Response codec.
std::vector<uint8_t> BuildStunBindingRequest(
    const std::array<uint8_t, 12>& tx_id, bool change_ip = false,
    bool change_port = false);

bool ParseStunBindingResponse(const uint8_t* data, size_t len,
                              const std::array<uint8_t, 12>& expected_tx_id,
                              StunMappedAddress& out);

bool ParseStunBindingResponse(const uint8_t* data, size_t len,
                              const std::array<uint8_t, 12>& expected_tx_id,
                              StunMappedAddress& out,
                              StunMappedAddress* out_other_address);

// Validates that an IP returned by DNS resolution for a public STUN hostname is
// not a poisoned loopback, unspecified, link-local, RFC1918, or reserved IP.
// Explicit IP literals configured directly by callers bypass this filter.
bool IsSafeDnsResolvedIp(const std::string& ip);

NatFilterProbeResult ProbeNatFilter(const std::vector<StunEndpoint>& servers,
                                    const std::string& local_ip = {},
                                    uint32_t timeout_ms = 600,
                                    const std::atomic<bool>* cancel = nullptr);

CrossSocketStepResult ProbeCrossSocketStep(
    const std::vector<StunEndpoint>& servers, uint16_t reference_port,
    const std::string& local_ip = {}, uint32_t timeout_ms = 500,
    const std::atomic<bool>* cancel = nullptr);

std::optional<StunMappedAddress> RefreshFreshMappedEndpoint(
    const std::vector<StunEndpoint>& servers, const std::string& local_ip = {},
    uint32_t timeout_ms = 450, const std::atomic<bool>* cancel = nullptr);

TcpStunProbeResult ProbeTcpStun(const std::vector<StunEndpoint>& servers,
                                const std::string& local_ip = {},
                                uint16_t preferred_local_port = 0,
                                uint32_t timeout_ms = 1200,
                                const std::atomic<bool>* cancel = nullptr);

struct StunServerObservation {
  StunEndpoint server;
  std::string server_ip;
  StunMappedAddress mapped;
  uint32_t rtt_ms = 0;
  uint32_t sequence = 0;
};

struct ConcurrentStunProbeResult {
  bool udp_reachable = false;
  bool mapping_varies_by_dest = false;
  StunMappedAddress best_mapped;                 // Lowest-RTT valid mapped address
  std::vector<StunMappedAddress> stable_mapped;  // best_mapped + others seen count > 1
  std::vector<std::string> extra_ips;
  std::vector<StunServerObservation> observations;  // Ordered by arrival sequence
  uint32_t elapsed_ms = 0;
};

ConcurrentStunProbeResult ProbeStunConcurrent(
    const std::vector<StunEndpoint>& servers,
    const std::string& local_ip = {},
    uint32_t timeout_ms = 1500,
    size_t enough_servers = 3,
    const std::atomic<bool>* cancel = nullptr);

enum class CaptivePortalState : uint8_t {
  Unknown = 0,
  Clear = 1,     // Got expected HTTP 204 No Content
  Detected = 2,  // Intercepted (3xx redirect or 200 HTML portal page)
};

const char* CaptivePortalStateName(CaptivePortalState state);

struct CaptivePortalProbeTarget {
  std::string host;
  uint16_t port = 80;
  std::string path = "/generate_204";
};

struct CaptivePortalProbeResult {
  CaptivePortalState state = CaptivePortalState::Unknown;
  int http_status = 0;
  std::string redirect_location;
  std::string detail;
};

std::vector<CaptivePortalProbeTarget> DefaultCaptivePortalTargets();
CaptivePortalProbeResult ProbeCaptivePortal(
    const std::vector<CaptivePortalProbeTarget>& targets = {},
    uint32_t timeout_ms = 1500,
    const std::atomic<bool>* cancel = nullptr);

// Cross-platform unprivileged ICMP Time-Exceeded NAT depth calibration.
// Measures how many private/CGNAT router hops sit before the first public hop
// so low-TTL anti-poisoning pre-warm penetrates double/triple NAT accurately.
struct NatDepthProbeResult {
  uint8_t nat_hops = 0;            // 0 = unknown/direct public, >=1 = NAT layers
  bool double_nat = false;         // true when nat_hops >= 2
  uint8_t recommended_low_ttl = 0; // 0 = use default fallback
  std::vector<std::string> hop_ips;
};

NatDepthProbeResult ComputeNatDepthFromHops(
    const std::vector<std::string>& hop_ips);

NatDepthProbeResult ProbeNatDepth(
    const std::vector<StunEndpoint>& servers,
    const std::string& local_ip = {},
    uint8_t max_hops = 10,
    uint32_t timeout_ms = 600,
    const std::atomic<bool>* cancel = nullptr);

}  // namespace minirtc

#endif
