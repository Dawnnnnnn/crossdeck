/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#include <port_forward_protocol.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace crossdesk::port_forward {
namespace {

void WriteU16Le(char* dst, uint16_t value) {
  dst[0] = static_cast<char>(value & 0xFFu);
  dst[1] = static_cast<char>((value >> 8) & 0xFFu);
}

void WriteU32Le(char* dst, uint32_t value) {
  dst[0] = static_cast<char>(value & 0xFFu);
  dst[1] = static_cast<char>((value >> 8) & 0xFFu);
  dst[2] = static_cast<char>((value >> 16) & 0xFFu);
  dst[3] = static_cast<char>((value >> 24) & 0xFFu);
}

uint16_t ReadU16Le(const char* src) {
  const auto b0 = static_cast<uint8_t>(src[0]);
  const auto b1 = static_cast<uint8_t>(src[1]);
  return static_cast<uint16_t>(b0 | (static_cast<uint16_t>(b1) << 8));
}

uint32_t ReadU32Le(const char* src) {
  const auto b0 = static_cast<uint8_t>(src[0]);
  const auto b1 = static_cast<uint8_t>(src[1]);
  const auto b2 = static_cast<uint8_t>(src[2]);
  const auto b3 = static_cast<uint8_t>(src[3]);
  return static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8) |
         (static_cast<uint32_t>(b2) << 16) | (static_cast<uint32_t>(b3) << 24);
}

bool IsValidFrameType(uint8_t raw) {
  return raw >= static_cast<uint8_t>(FrameType::Open) &&
         raw <= static_cast<uint8_t>(FrameType::Pong);
}

bool IsValidAddressType(uint8_t raw) {
  return raw <= static_cast<uint8_t>(AddressType::Host);
}

std::string ToLowerAscii(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (unsigned char ch : input) {
    out.push_back(static_cast<char>(std::tolower(ch)));
  }
  return out;
}

bool IsReservedPort(uint16_t port,
                    const std::vector<uint16_t>& reserved_ports) {
  return std::find(reserved_ports.begin(), reserved_ports.end(), port) !=
         reserved_ports.end();
}

// Strict dotted-quad IPv4 parser: 4 decimal octets, no leading zeros, no hex/octal.
bool ParseStrictIpv4(std::string_view text, std::array<uint8_t, 4>& out) {
  if (text.size() < 7 || text.size() > 15) return false;
  std::size_t pos = 0;
  for (int part = 0; part < 4; ++part) {
    if (part > 0) {
      if (pos >= text.size() || text[pos] != '.') return false;
      ++pos;
    }
    const std::size_t start = pos;
    uint32_t value = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
      value = value * 10u + static_cast<uint32_t>(text[pos] - '0');
      ++pos;
      if (pos - start > 3) return false;
    }
    const std::size_t digits = pos - start;
    if (digits == 0) return false;
    if (digits > 1 && text[start] == '0') return false;  // Reject octal ambiguity.
    if (value > 255u) return false;
    out[static_cast<std::size_t>(part)] = static_cast<uint8_t>(value);
  }
  return pos == text.size();
}

int HexDigitValue(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
  if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
  return -1;
}

// Strict RFC 4291 IPv6 parser supporting :: compression and embedded dotted IPv4.
// Rejects zone identifiers ('%') and malformed tokens.
bool ParseStrictIpv6(std::string_view text, std::array<uint8_t, 16>& out) {
  if (text.size() < 2 || text.size() > 45) return false;
  if (text.find('%') != std::string_view::npos) return false;

  std::array<uint16_t, 8> head{};
  std::array<uint16_t, 8> tail{};
  std::size_t head_count = 0;
  std::size_t tail_count = 0;
  bool seen_compress = false;

  std::size_t pos = 0;
  if (text[0] == ':') {
    if (text.size() < 2 || text[1] != ':') return false;
    seen_compress = true;
    pos = 2;
    if (pos == text.size()) {
      out.fill(0);
      return true;
    }
  }

  while (pos < text.size()) {
    // Check for embedded IPv4 tail (e.g., ::ffff:192.168.1.1).
    const std::size_t colon = text.find(':', pos);
    const std::string_view token =
        colon == std::string_view::npos ? text.substr(pos)
                                        : text.substr(pos, colon - pos);
    if (token.empty()) return false;

    if (token.find('.') != std::string_view::npos) {
      if (colon != std::string_view::npos) return false;  // IPv4 must be last.
      std::array<uint8_t, 4> v4{};
      if (!ParseStrictIpv4(token, v4)) return false;
      const uint16_t hi =
          static_cast<uint16_t>((static_cast<uint16_t>(v4[0]) << 8) | v4[1]);
      const uint16_t lo =
          static_cast<uint16_t>((static_cast<uint16_t>(v4[2]) << 8) | v4[3]);
      if (seen_compress) {
        if (head_count + tail_count + 2 > 8) return false;
        tail[tail_count++] = hi;
        tail[tail_count++] = lo;
      } else {
        if (head_count + 2 > 8) return false;
        head[head_count++] = hi;
        head[head_count++] = lo;
      }
      pos = text.size();
      break;
    }

    if (token.size() > 4) return false;
    uint16_t group = 0;
    for (char ch : token) {
      const int digit = HexDigitValue(ch);
      if (digit < 0) return false;
      group = static_cast<uint16_t>((group << 4) | static_cast<uint16_t>(digit));
    }

    if (seen_compress) {
      if (head_count + tail_count + 1 > 8) return false;
      tail[tail_count++] = group;
    } else {
      if (head_count + 1 > 8) return false;
      head[head_count++] = group;
    }

    if (colon == std::string_view::npos) {
      pos = text.size();
      break;
    }

    pos = colon + 1;
    if (pos >= text.size()) return false;  // Trailing single ':'.
    if (text[pos] == ':') {
      if (seen_compress) return false;  // Only one "::" allowed.
      seen_compress = true;
      ++pos;
      if (pos == text.size()) break;
    }
  }

  if (seen_compress) {
    if (head_count + tail_count >= 8) return false;  // "::" must compress >= 1 group.
  } else if (head_count != 8) {
    return false;
  }

  std::array<uint16_t, 8> groups{};
  for (std::size_t i = 0; i < head_count; ++i) groups[i] = head[i];
  const std::size_t tail_offset = 8 - tail_count;
  for (std::size_t i = 0; i < tail_count; ++i) groups[tail_offset + i] = tail[i];

  for (std::size_t i = 0; i < 8; ++i) {
    out[i * 2] = static_cast<uint8_t>((groups[i] >> 8) & 0xFFu);
    out[i * 2 + 1] = static_cast<uint8_t>(groups[i] & 0xFFu);
  }
  return true;
}

bool IsIpv4MappedV6(const std::array<uint8_t, 16>& v6) {
  for (std::size_t i = 0; i < 10; ++i) {
    if (v6[i] != 0) return false;
  }
  return v6[10] == 0xFF && v6[11] == 0xFF;
}

bool IsIpv4TranslatedOrNat64OrCompatibleV6(const std::array<uint8_t, 16>& v6) {
  // IPv4-compatible ::/96 (excluding :: and ::1).
  bool first_12_zero = true;
  for (std::size_t i = 0; i < 12; ++i) {
    if (v6[i] != 0) {
      first_12_zero = false;
      break;
    }
  }
  if (first_12_zero) {
    const bool is_unspec = (v6[12] == 0 && v6[13] == 0 && v6[14] == 0 && v6[15] == 0);
    const bool is_loopback = (v6[12] == 0 && v6[13] == 0 && v6[14] == 0 && v6[15] == 1);
    if (!is_unspec && !is_loopback) return true;
  }
  // IPv4-translated ::ffff:0:0:0/96 (RFC 2765).
  bool translated = true;
  for (std::size_t i = 0; i < 8; ++i) {
    if (v6[i] != 0) translated = false;
  }
  if (translated && v6[8] == 0xFF && v6[9] == 0xFF && v6[10] == 0 && v6[11] == 0) {
    return true;
  }
  // NAT64 well-known prefix 64:ff9b::/96 and local-use 64:ff9b:1::/48.
  if (v6[0] == 0x00 && v6[1] == 0x64 && v6[2] == 0xFF && v6[3] == 0x9B) {
    bool wk_zero = true;
    for (std::size_t i = 4; i < 12; ++i) {
      if (v6[i] != 0) wk_zero = false;
    }
    if (wk_zero) return true;
    if (v6[4] == 0x00 && v6[5] == 0x01) return true;
  }
  // 6to4 2002::/16 embeds arbitrary IPv4 addresses.
  if (v6[0] == 0x20 && v6[1] == 0x02) return true;
  return false;
}

bool IsAwsMetadataV6(const std::array<uint8_t, 16>& v6) {
  // fd00:ec2::254
  static constexpr std::array<uint8_t, 16> kEc2Metadata = {
      0xFD, 0x00, 0x0E, 0xC2, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x54};
  return v6 == kEc2Metadata;
}

bool LooksLikeAmbiguousNumericHost(std::string_view host) {
  // Reject non-canonical numeric forms that OS resolvers may interpret as IPv4
  // (e.g. "0177.0.0.1", "0x7f000001", "2130706433", "127.1", "127.0.1").
  if (host.empty()) return true;
  bool all_numeric_or_hex_labels = true;
  std::size_t pos = 0;
  std::size_t label_count = 0;
  while (pos <= host.size()) {
    const std::size_t dot = host.find('.', pos);
    const std::string_view label =
        dot == std::string_view::npos ? host.substr(pos)
                                      : host.substr(pos, dot - pos);
    if (label.empty()) return true;
    ++label_count;
    bool label_num = true;
    if (label.size() >= 3 && label[0] == '0' &&
        (label[1] == 'x' || label[1] == 'X')) {
      for (std::size_t i = 2; i < label.size(); ++i) {
        if (HexDigitValue(label[i]) < 0) {
          label_num = false;
          break;
        }
      }
    } else {
      for (char ch : label) {
        if (ch < '0' || ch > '9') {
          label_num = false;
          break;
        }
      }
    }
    if (!label_num) {
      all_numeric_or_hex_labels = false;
      break;
    }
    if (dot == std::string_view::npos) break;
    pos = dot + 1;
  }
  return all_numeric_or_hex_labels && label_count <= 4;
}

bool IsValidDnsHostname(std::string_view host) {
  if (host.empty() || host.size() > kMaxTargetHostLength) return false;
  if (host.front() == '.' || host.back() == '.') return false;
  if (LooksLikeAmbiguousNumericHost(host)) return false;

  std::size_t pos = 0;
  std::size_t label_start = 0;
  while (pos <= host.size()) {
    if (pos == host.size() || host[pos] == '.') {
      const std::size_t len = pos - label_start;
      if (len == 0 || len > 63) return false;
      if (host[label_start] == '-' || host[pos - 1] == '-') return false;
      label_start = pos + 1;
    } else {
      const unsigned char ch = static_cast<unsigned char>(host[pos]);
      const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                      (ch >= '0' && ch <= '9') || ch == '-';
      if (!ok) return false;
    }
    ++pos;
  }
  return true;
}

}  // namespace

const char* PortForwardModeName(PortForwardMode mode) {
  switch (mode) {
    case PortForwardMode::Disabled:
      return "disabled";
    case PortForwardMode::LoopbackOnly:
      return "loopback_only";
    case PortForwardMode::Lan:
      return "lan";
  }
  return "disabled";
}

std::optional<PortForwardMode> ParsePortForwardMode(std::string_view text) {
  const std::string lower = ToLowerAscii(text);
  if (lower == "disabled" || lower == "off" || lower == "0") {
    return PortForwardMode::Disabled;
  }
  if (lower == "loopback_only" || lower == "loopback" || lower == "1") {
    return PortForwardMode::LoopbackOnly;
  }
  if (lower == "lan" || lower == "2") {
    return PortForwardMode::Lan;
  }
  return std::nullopt;
}

const char* ErrorCodeName(ErrorCode code) {
  switch (code) {
    case ErrorCode::Ok:
      return "ok";
    case ErrorCode::PolicyDenied:
      return "policy_denied";
    case ErrorCode::TargetForbidden:
      return "target_forbidden";
    case ErrorCode::ConnectRefused:
      return "connect_refused";
    case ErrorCode::ConnectTimeout:
      return "connect_timeout";
    case ErrorCode::LimitExceeded:
      return "limit_exceeded";
    case ErrorCode::ProtocolError:
      return "protocol_error";
  }
  return "protocol_error";
}

bool IsValidErrorCode(uint32_t raw) {
  return raw <= static_cast<uint32_t>(ErrorCode::ProtocolError);
}

std::vector<char> EncodeFrame(FrameType type, uint32_t stream_id, uint16_t flags,
                              uint32_t arg, const char* payload,
                              std::size_t payload_size) {
  if (!IsValidFrameType(static_cast<uint8_t>(type))) return {};
  if (payload_size > kMaxPayloadBytes) return {};
  if (payload_size > 0 && payload == nullptr) return {};

  const bool is_ping_pong = (type == FrameType::Ping || type == FrameType::Pong);
  if (!is_ping_pong && stream_id == 0) return {};

  switch (type) {
    case FrameType::Open:
      if (payload_size < 5) return {};
      if (arg == 0 || arg > kMaxStreamWindowBytes) return {};
      break;
    case FrameType::OpenAck:
      if (payload_size != 0) return {};
      if (flags != 0 && flags != kOpenAckFlagFailed) return {};
      if (flags == 0) {
        if (arg == 0 || arg > kMaxStreamWindowBytes) return {};
      } else {
        if (!IsValidErrorCode(arg) || arg == static_cast<uint32_t>(ErrorCode::Ok)) {
          return {};
        }
      }
      break;
    case FrameType::Data:
      if (payload_size == 0) return {};
      break;
    case FrameType::WindowUpdate:
      if (payload_size != 0) return {};
      if (arg == 0 || arg > kMaxStreamWindowBytes) return {};
      break;
    case FrameType::HalfClose:
      if (payload_size != 0) return {};
      break;
    case FrameType::Close:
    case FrameType::Reset:
      if (payload_size != 0) return {};
      if (!IsValidErrorCode(arg)) return {};
      break;
    case FrameType::Ping:
    case FrameType::Pong:
      if (payload_size > kMaxPingPayloadBytes) return {};
      break;
  }

  std::vector<char> out(kFrameHeaderSize + payload_size);
  out[0] = static_cast<char>(kFrameMagic[0]);
  out[1] = static_cast<char>(kFrameMagic[1]);
  out[2] = static_cast<char>(kProtocolVersion);
  out[3] = static_cast<char>(type);
  WriteU32Le(out.data() + 4, stream_id);
  WriteU16Le(out.data() + 8, flags);
  WriteU16Le(out.data() + 10, static_cast<uint16_t>(payload_size));
  WriteU32Le(out.data() + 12, arg);
  if (payload_size > 0) {
    std::memcpy(out.data() + kFrameHeaderSize, payload, payload_size);
  }
  return out;
}

bool DecodeFrame(const char* data, std::size_t size, FrameView* output) {
  if (!data || !output || size < kFrameHeaderSize) return false;
  if (static_cast<uint8_t>(data[0]) != kFrameMagic[0] ||
      static_cast<uint8_t>(data[1]) != kFrameMagic[1]) {
    return false;
  }
  const uint8_t version = static_cast<uint8_t>(data[2]);
  if (version != kProtocolVersion) return false;

  const uint8_t raw_type = static_cast<uint8_t>(data[3]);
  if (!IsValidFrameType(raw_type)) return false;

  const FrameType type = static_cast<FrameType>(raw_type);
  const uint32_t stream_id = ReadU32Le(data + 4);
  const uint16_t flags = ReadU16Le(data + 8);
  const uint16_t payload_len = ReadU16Le(data + 10);
  const uint32_t arg = ReadU32Le(data + 12);

  if (payload_len > kMaxPayloadBytes) return false;
  if (size != kFrameHeaderSize + payload_len) return false;

  const bool is_ping_pong = (type == FrameType::Ping || type == FrameType::Pong);
  if (!is_ping_pong && stream_id == 0) return false;

  switch (type) {
    case FrameType::Open:
      if (payload_len < 5) return false;
      if (arg == 0 || arg > kMaxStreamWindowBytes) return false;
      break;
    case FrameType::OpenAck:
      if (payload_len != 0) return false;
      if (flags != 0 && flags != kOpenAckFlagFailed) return false;
      if (flags == 0) {
        if (arg == 0 || arg > kMaxStreamWindowBytes) return false;
      } else if (!IsValidErrorCode(arg) ||
                 arg == static_cast<uint32_t>(ErrorCode::Ok)) {
        return false;
      }
      break;
    case FrameType::Data:
      if (payload_len == 0) return false;
      break;
    case FrameType::WindowUpdate:
      if (payload_len != 0) return false;
      if (arg == 0 || arg > kMaxStreamWindowBytes) return false;
      break;
    case FrameType::HalfClose:
      if (payload_len != 0) return false;
      break;
    case FrameType::Close:
    case FrameType::Reset:
      if (payload_len != 0) return false;
      if (!IsValidErrorCode(arg)) return false;
      break;
    case FrameType::Ping:
    case FrameType::Pong:
      if (payload_len > kMaxPingPayloadBytes) return false;
      break;
  }

  output->header.version = version;
  output->header.type = type;
  output->header.stream_id = stream_id;
  output->header.flags = flags;
  output->header.payload_len = payload_len;
  output->header.arg = arg;
  output->payload = payload_len > 0 ? data + kFrameHeaderSize : nullptr;
  output->payload_size = payload_len;
  return true;
}

std::vector<char> EncodeOpen(uint32_t stream_id, const OpenRequest& request) {
  if (stream_id == 0 || request.port == 0) return {};
  if (!IsValidAddressType(static_cast<uint8_t>(request.addr_type))) return {};
  if (request.initial_window == 0 ||
      request.initial_window > kMaxStreamWindowBytes) {
    return {};
  }
  if (!IsValidTargetHostSyntax(request.host)) return {};

  std::vector<char> payload(5 + request.host.size());
  payload[0] = static_cast<char>(request.addr_type);
  WriteU16Le(payload.data() + 1, request.port);
  WriteU16Le(payload.data() + 3, static_cast<uint16_t>(request.host.size()));
  std::memcpy(payload.data() + 5, request.host.data(), request.host.size());

  return EncodeFrame(FrameType::Open, stream_id, 0, request.initial_window,
                     payload.data(), payload.size());
}

bool DecodeOpen(const FrameView& frame, OpenRequest* output) {
  if (!output || frame.header.type != FrameType::Open ||
      !frame.payload || frame.payload_size < 5) {
    return false;
  }
  const uint8_t raw_addr_type = static_cast<uint8_t>(frame.payload[0]);
  if (!IsValidAddressType(raw_addr_type)) return false;

  const uint16_t port = ReadU16Le(frame.payload + 1);
  const uint16_t host_len = ReadU16Le(frame.payload + 3);
  if (port == 0 || host_len == 0 || host_len > kMaxTargetHostLength) {
    return false;
  }
  if (frame.payload_size != 5u + host_len) return false;

  std::string host(frame.payload + 5, host_len);
  if (!IsValidTargetHostSyntax(host)) return false;

  output->addr_type = static_cast<AddressType>(raw_addr_type);
  output->port = port;
  output->host = std::move(host);
  output->initial_window = frame.header.arg;
  return true;
}

std::vector<char> EncodeOpenAckOk(uint32_t stream_id, uint32_t initial_window) {
  return EncodeFrame(FrameType::OpenAck, stream_id, 0, initial_window);
}

std::vector<char> EncodeOpenAckError(uint32_t stream_id, ErrorCode error) {
  if (error == ErrorCode::Ok) return {};
  return EncodeFrame(FrameType::OpenAck, stream_id, kOpenAckFlagFailed,
                     static_cast<uint32_t>(error));
}

std::vector<char> EncodeData(uint32_t stream_id, const char* data,
                             std::size_t size) {
  return EncodeFrame(FrameType::Data, stream_id, 0, 0, data, size);
}

std::vector<char> EncodeWindowUpdate(uint32_t stream_id, uint32_t delta_bytes) {
  return EncodeFrame(FrameType::WindowUpdate, stream_id, 0, delta_bytes);
}

std::vector<char> EncodeHalfClose(uint32_t stream_id) {
  return EncodeFrame(FrameType::HalfClose, stream_id, 0, 0);
}

std::vector<char> EncodeClose(uint32_t stream_id, ErrorCode reason) {
  return EncodeFrame(FrameType::Close, stream_id, 0,
                     static_cast<uint32_t>(reason));
}

std::vector<char> EncodeReset(uint32_t stream_id, ErrorCode error) {
  return EncodeFrame(FrameType::Reset, stream_id, 0,
                     static_cast<uint32_t>(error));
}

std::vector<char> EncodePing(uint32_t nonce, const char* payload,
                             std::size_t payload_size) {
  return EncodeFrame(FrameType::Ping, 0, 0, nonce, payload, payload_size);
}

std::vector<char> EncodePong(uint32_t nonce, const char* payload,
                             std::size_t payload_size) {
  return EncodeFrame(FrameType::Pong, 0, 0, nonce, payload, payload_size);
}

bool ParseNumericIp(std::string_view text, ParsedIp* output) {
  if (!output || text.empty()) return false;
  if (text.front() == '[' && text.back() == ']') {
    if (text.size() < 4) return false;
    text = text.substr(1, text.size() - 2);
    if (text.find('[') != std::string_view::npos ||
        text.find(']') != std::string_view::npos) {
      return false;
    }
    // Bracketed notation is only valid for IPv6 literals.
    if (text.find(':') == std::string_view::npos) return false;
  }

  ParsedIp parsed{};
  if (text.find(':') == std::string_view::npos) {
    if (!ParseStrictIpv4(text, parsed.v4)) return false;
    parsed.is_ipv6 = false;
    *output = parsed;
    return true;
  }

  if (!ParseStrictIpv6(text, parsed.v6)) return false;
  if (IsIpv4MappedV6(parsed.v6)) {
    parsed.is_ipv6 = false;
    parsed.was_ipv4_mapped = true;
    parsed.v4 = {parsed.v6[12], parsed.v6[13], parsed.v6[14], parsed.v6[15]};
    parsed.v6.fill(0);
  } else {
    parsed.is_ipv6 = true;
  }
  *output = parsed;
  return true;
}

std::string FormatNumericIp(const ParsedIp& ip) {
  if (!ip.is_ipv6) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", ip.v4[0], ip.v4[1], ip.v4[2],
                  ip.v4[3]);
    return std::string(buf);
  }

  // RFC 5952 canonical zero compression.
  std::array<uint16_t, 8> g{};
  for (std::size_t i = 0; i < 8; ++i) {
    g[i] = static_cast<uint16_t>((static_cast<uint16_t>(ip.v6[i * 2]) << 8) |
                                 ip.v6[i * 2 + 1]);
  }
  std::size_t best_start = 8;
  std::size_t best_len = 0;
  std::size_t cur_start = 0;
  std::size_t cur_len = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    if (g[i] == 0) {
      if (cur_len == 0) cur_start = i;
      ++cur_len;
      if (cur_len > best_len && cur_len >= 2) {
        best_start = cur_start;
        best_len = cur_len;
      }
    } else {
      cur_len = 0;
    }
  }

  std::string out;
  out.reserve(39);
  for (std::size_t i = 0; i < 8; ++i) {
    if (best_len >= 2 && i == best_start) {
      out += "::";
      i += best_len - 1;
      continue;
    }
    if (!out.empty() && out.back() != ':') out.push_back(':');
    char hex[8]{};
    std::snprintf(hex, sizeof(hex), "%x", g[i]);
    out += hex;
  }
  return out;
}

bool IsLoopbackIp(const ParsedIp& ip) {
  if (!ip.is_ipv6) {
    return ip.v4[0] == 127;
  }
  for (std::size_t i = 0; i < 15; ++i) {
    if (ip.v6[i] != 0) return false;
  }
  return ip.v6[15] == 1;
}

bool IsForbiddenMetadataOrSpecialIp(const ParsedIp& ip) {
  if (!ip.is_ipv6) {
    const uint8_t a = ip.v4[0];
    const uint8_t b = ip.v4[1];
    const uint8_t c = ip.v4[2];
    const uint8_t d = ip.v4[3];
    // 0.0.0.0/8 (unspecified / "this network")
    if (a == 0) return true;
    // 169.254.0.0/16 (link-local & cloud metadata 169.254.169.254)
    if (a == 169 && b == 254) return true;
    // 100.100.100.200/32 (cloud metadata endpoint inside CGNAT block)
    if (a == 100 && b == 100 && c == 100 && d == 200) return true;
    // 224.0.0.0/4 (multicast) and 240.0.0.0/4 (reserved / broadcast)
    if (a >= 224) return true;
    return false;
  }

  // ::/128 (unspecified)
  bool all_zero = true;
  for (uint8_t byte : ip.v6) {
    if (byte != 0) {
      all_zero = false;
      break;
    }
  }
  if (all_zero) return true;

  // fe80::/10 (link-local)
  if (ip.v6[0] == 0xFE && (ip.v6[1] & 0xC0u) == 0x80u) return true;
  // ff00::/8 (multicast)
  if (ip.v6[0] == 0xFF) return true;
  // fd00:ec2::254 (cloud IPv6 metadata)
  if (IsAwsMetadataV6(ip.v6)) return true;
  // Embedded IPv4 transition prefixes (NAT64 / IPv4-compatible / 6to4 / translated)
  if (IsIpv4TranslatedOrNat64OrCompatibleV6(ip.v6)) return true;
  return false;
}

bool IsAllowedLanIp(const ParsedIp& ip) {
  if (IsForbiddenMetadataOrSpecialIp(ip)) return false;
  if (IsLoopbackIp(ip)) return true;

  if (!ip.is_ipv6) {
    const uint8_t a = ip.v4[0];
    const uint8_t b = ip.v4[1];
    // RFC 1918 private networks: 10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16
    if (a == 10) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    if (a == 192 && b == 168) return true;
    // RFC 6598 shared private space 100.64.0.0/10 (metadata 100.100.100.200
    // is already blocked above).
    if (a == 100 && b >= 64 && b <= 127) return true;
    return false;
  }

  // IPv6 Unique Local Address fc00::/7 (fd00:ec2::254 already blocked above).
  return (ip.v6[0] & 0xFEu) == 0xFCu;
}

bool IsValidTargetHostSyntax(std::string_view host) {
  if (host.empty() || host.size() > kMaxTargetHostLength) return false;
  for (unsigned char ch : host) {
    if (ch <= 0x20 || ch >= 0x7F) return false;
  }
  ParsedIp parsed{};
  if (ParseNumericIp(host, &parsed)) return true;
  return IsValidDnsHostname(host);
}

bool IsAllowedLocalBindHost(std::string_view host, std::string* canonical_ip) {
  if (host.empty() || host == "127.0.0.1") {
    if (canonical_ip) *canonical_ip = "127.0.0.1";
    return true;
  }
  if (host == "::1" || host == "[::1]") {
    if (canonical_ip) *canonical_ip = "::1";
    return true;
  }
  return false;
}

TargetValidationResult ValidateTargetRequest(
    PortForwardMode mode, std::string_view host, uint16_t port,
    const std::vector<uint16_t>& reserved_loopback_ports) {
  TargetValidationResult result{};
  if (mode == PortForwardMode::Disabled) {
    result.error = ErrorCode::PolicyDenied;
    return result;
  }
  if (port == 0 || host.empty() || host.size() > kMaxTargetHostLength) {
    result.error = ErrorCode::TargetForbidden;
    return result;
  }
  for (unsigned char ch : host) {
    if (ch <= 0x20 || ch >= 0x7F) {
      result.error = ErrorCode::TargetForbidden;
      return result;
    }
  }

  const std::string lower = ToLowerAscii(host);
  if (lower == "localhost") {
    if (IsReservedPort(port, reserved_loopback_ports)) {
      result.error = ErrorCode::TargetForbidden;
      return result;
    }
    result.error = ErrorCode::Ok;
    result.needs_dns = false;
    result.resolved_ips = {"127.0.0.1", "::1"};
    return result;
  }

  if (mode == PortForwardMode::LoopbackOnly) {
    if (host == "127.0.0.1") {
      if (IsReservedPort(port, reserved_loopback_ports)) {
        result.error = ErrorCode::TargetForbidden;
        return result;
      }
      result.error = ErrorCode::Ok;
      result.resolved_ips = {"127.0.0.1"};
      return result;
    }
    if (host == "::1" || host == "[::1]") {
      if (IsReservedPort(port, reserved_loopback_ports)) {
        result.error = ErrorCode::TargetForbidden;
        return result;
      }
      result.error = ErrorCode::Ok;
      result.resolved_ips = {"::1"};
      return result;
    }
    result.error = ErrorCode::TargetForbidden;
    return result;
  }

  // PortForwardMode::Lan
  ParsedIp parsed{};
  if (ParseNumericIp(host, &parsed)) {
    std::string canonical;
    const ErrorCode err =
        ValidateResolvedIp(mode, host, port, reserved_loopback_ports, &canonical);
    result.error = err;
    if (err == ErrorCode::Ok) {
      result.resolved_ips.push_back(std::move(canonical));
    }
    return result;
  }

  if (!IsValidDnsHostname(host)) {
    result.error = ErrorCode::TargetForbidden;
    return result;
  }

  result.error = ErrorCode::Ok;
  result.needs_dns = true;
  return result;
}

ErrorCode ValidateResolvedIp(
    PortForwardMode mode, std::string_view ip_text, uint16_t port,
    const std::vector<uint16_t>& reserved_loopback_ports,
    std::string* canonical_ip) {
  if (mode == PortForwardMode::Disabled) return ErrorCode::PolicyDenied;
  if (port == 0) return ErrorCode::TargetForbidden;

  ParsedIp ip{};
  if (!ParseNumericIp(ip_text, &ip)) return ErrorCode::TargetForbidden;

  if (IsForbiddenMetadataOrSpecialIp(ip)) return ErrorCode::TargetForbidden;

  if (mode == PortForwardMode::LoopbackOnly) {
    // Only exact 127.0.0.1 or ::1 (not IPv4-mapped or other 127.x.y.z).
    if (ip.was_ipv4_mapped) return ErrorCode::TargetForbidden;
    const bool exact_v4 = !ip.is_ipv6 && ip.v4[0] == 127 && ip.v4[1] == 0 &&
                          ip.v4[2] == 0 && ip.v4[3] == 1;
    const bool exact_v6 = ip.is_ipv6 && IsLoopbackIp(ip);
    if (!exact_v4 && !exact_v6) return ErrorCode::TargetForbidden;
  } else {
    if (!IsAllowedLanIp(ip)) return ErrorCode::TargetForbidden;
  }

  if (IsLoopbackIp(ip) && IsReservedPort(port, reserved_loopback_ports)) {
    return ErrorCode::TargetForbidden;
  }

  if (canonical_ip) {
    *canonical_ip = FormatNumericIp(ip);
  }
  return ErrorCode::Ok;
}

}  // namespace crossdesk::port_forward
