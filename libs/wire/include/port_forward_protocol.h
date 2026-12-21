/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#ifndef _PORT_FORWARD_PROTOCOL_H_
#define _PORT_FORWARD_PROTOCOL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk::port_forward {

inline constexpr uint8_t kProtocolVersion = 1;
inline constexpr std::array<uint8_t, 2> kFrameMagic = {0x54, 0x4E};  // "TN"
inline constexpr std::size_t kFrameHeaderSize = 16;
inline constexpr std::size_t kMaxPayloadBytes = 16 * 1024;
inline constexpr std::size_t kMaxPingPayloadBytes = 64;
inline constexpr std::size_t kMaxTargetHostLength = 253;

inline constexpr uint32_t kDefaultStreamWindowBytes = 256 * 1024;
inline constexpr uint32_t kMaxStreamWindowBytes = 512 * 1024;
inline constexpr uint32_t kWindowUpdateThresholdBytes = 64 * 1024;
inline constexpr std::size_t kMaxSessionQueuedBytes = 4 * 1024 * 1024;
inline constexpr std::size_t kMaxStreamsPerSession = 64;
inline constexpr uint32_t kMaxOpensPerSecond = 20;
inline constexpr int kDefaultConnectTimeoutMs = 10000;
inline constexpr int kDefaultHalfCloseTimeoutMs = 30000;

inline constexpr uint16_t kOpenAckFlagFailed = 0x0001;

enum class PortForwardMode : uint8_t {
  Disabled = 0,
  LoopbackOnly = 1,
  Lan = 2,
};

inline constexpr bool IsValidPortForwardMode(int value) {
  return value >= static_cast<int>(PortForwardMode::Disabled) &&
         value <= static_cast<int>(PortForwardMode::Lan);
}

const char* PortForwardModeName(PortForwardMode mode);
std::optional<PortForwardMode> ParsePortForwardMode(std::string_view text);

enum class FrameType : uint8_t {
  Open = 0x01,
  OpenAck = 0x02,
  Data = 0x03,
  WindowUpdate = 0x04,
  HalfClose = 0x05,
  Close = 0x06,
  Reset = 0x07,
  Ping = 0x08,
  Pong = 0x09,
};

enum class ErrorCode : uint32_t {
  Ok = 0,
  PolicyDenied = 1,
  TargetForbidden = 2,
  ConnectRefused = 3,
  ConnectTimeout = 4,
  LimitExceeded = 5,
  ProtocolError = 6,
};

const char* ErrorCodeName(ErrorCode code);
bool IsValidErrorCode(uint32_t raw);

enum class AddressType : uint8_t {
  Loopback = 0,
  Ip = 1,
  Host = 2,
};

struct FrameHeader {
  uint8_t version = kProtocolVersion;
  FrameType type = FrameType::Reset;
  uint32_t stream_id = 0;
  uint16_t flags = 0;
  uint16_t payload_len = 0;
  uint32_t arg = 0;
};

struct FrameView {
  FrameHeader header{};
  const char* payload = nullptr;
  std::size_t payload_size = 0;
};

struct OpenRequest {
  AddressType addr_type = AddressType::Loopback;
  uint16_t port = 0;
  std::string host;
  uint32_t initial_window = kDefaultStreamWindowBytes;
};

// Generic frame encoder/decoder with strict bounds and invariant checks.
std::vector<char> EncodeFrame(FrameType type, uint32_t stream_id, uint16_t flags,
                              uint32_t arg, const char* payload = nullptr,
                              std::size_t payload_size = 0);

bool DecodeFrame(const char* data, std::size_t size, FrameView* output);

// Typed frame helpers.
std::vector<char> EncodeOpen(uint32_t stream_id, const OpenRequest& request);
bool DecodeOpen(const FrameView& frame, OpenRequest* output);

std::vector<char> EncodeOpenAckOk(uint32_t stream_id, uint32_t initial_window);
std::vector<char> EncodeOpenAckError(uint32_t stream_id, ErrorCode error);
std::vector<char> EncodeData(uint32_t stream_id, const char* data,
                             std::size_t size);
std::vector<char> EncodeWindowUpdate(uint32_t stream_id, uint32_t delta_bytes);
std::vector<char> EncodeHalfClose(uint32_t stream_id);
std::vector<char> EncodeClose(uint32_t stream_id,
                              ErrorCode reason = ErrorCode::Ok);
std::vector<char> EncodeReset(uint32_t stream_id, ErrorCode error);
std::vector<char> EncodePing(uint32_t nonce, const char* payload = nullptr,
                             std::size_t payload_size = 0);
std::vector<char> EncodePong(uint32_t nonce, const char* payload = nullptr,
                             std::size_t payload_size = 0);

// Strict numeric IP parsing and SSRF / DNS-rebinding protection helpers.
// IPv4-mapped IPv6 addresses (::ffff:a.b.c.d / ::ffff:xxxx:xxxx) are unwrapped
// to IPv4 so IPv4 policy checks apply uniformly.
struct ParsedIp {
  bool is_ipv6 = false;
  std::array<uint8_t, 4> v4{};
  std::array<uint8_t, 16> v6{};
  bool was_ipv4_mapped = false;
};

bool ParseNumericIp(std::string_view text, ParsedIp* output);
std::string FormatNumericIp(const ParsedIp& ip);

bool IsLoopbackIp(const ParsedIp& ip);
bool IsForbiddenMetadataOrSpecialIp(const ParsedIp& ip);
bool IsAllowedLanIp(const ParsedIp& ip);
bool IsValidTargetHostSyntax(std::string_view host);
bool IsAllowedLocalBindHost(std::string_view host,
                            std::string* canonical_ip = nullptr);

struct TargetValidationResult {
  ErrorCode error = ErrorCode::Ok;
  // True only in Lan mode when host is a valid non-literal hostname requiring
  // DNS resolution followed by per-address ValidateResolvedIp checks.
  bool needs_dns = false;
  // Numeric IP strings ready for direct endpoint connect without DNS lookup.
  std::vector<std::string> resolved_ips;
};

// Validates a target host/port before connection or DNS resolution.
// In LoopbackOnly mode, DNS is never permitted; only literal "127.0.0.1",
// "::1" (or "[::1]"), and "localhost" are accepted and mapped directly to
// numeric loopback addresses.
TargetValidationResult ValidateTargetRequest(
    PortForwardMode mode, std::string_view host, uint16_t port,
    const std::vector<uint16_t>& reserved_loopback_ports = {});

// Validates an already-resolved numeric IP string against the active mode,
// unwrapping IPv4-mapped IPv6 addresses and blocking metadata/link-local/
// unspecified/multicast/broadcast ranges as well as reserved loopback ports.
ErrorCode ValidateResolvedIp(
    PortForwardMode mode, std::string_view ip_text, uint16_t port,
    const std::vector<uint16_t>& reserved_loopback_ports = {},
    std::string* canonical_ip = nullptr);

}  // namespace crossdesk::port_forward

#endif  // _PORT_FORWARD_PROTOCOL_H_
