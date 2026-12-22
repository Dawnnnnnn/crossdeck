/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _PRIVACY_UIACCESS_PROTOCOL_H_
#define _PRIVACY_UIACCESS_PROTOCOL_H_

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <Windows.h>

#include "privacy_band_ipc.h"
#endif

#include "privacy_uiaccess_policy.h"

namespace crossdesk {

inline constexpr uint32_t kPrivacyUiAccessMagic = 0x43535531u;  // 'CSU1'
inline constexpr uint32_t kPrivacyUiAccessVersion = 1u;
inline constexpr uint32_t kPrivacyUiAccessBand = kPrivacyBandUiAccess;  // 2
inline constexpr size_t kPrivacyOverlayMaxIpcBytes = 2048;
inline constexpr size_t kPrivacyOverlayMaxHintBytes = 384;
inline constexpr size_t kPrivacyOverlayMaxJsonDepth = 8;

inline constexpr char kPrivacyOverlayStatusCommand[] = "privacy-overlay-status";
inline constexpr char kPrivacyOverlayStopCommand[] = "privacy-overlay-stop";
inline constexpr char kPrivacyOverlayStartCommandPrefix[] =
    "privacy-overlay-start:";
inline constexpr char kPrivacyOverlayUpdateCommandPrefix[] =
    "privacy-overlay-update:";

#ifdef _WIN32
inline constexpr wchar_t kPrivacyOverlayServicePipeName[] =
    L"\\\\.\\pipe\\CrossDeckService";
inline constexpr wchar_t kPrivacyUiAccessWindowClass[] =
    L"CrossDeck.UiAccessPrivacy";
inline constexpr wchar_t kPrivacyUiAccessSharedPrefix[] =
    L"Global\\CrossDeckPrivacyUiaShared-";
inline constexpr wchar_t kPrivacyUiAccessStopPrefix[] =
    L"Global\\CrossDeckPrivacyUiaStop-";
inline constexpr wchar_t kPrivacyUiAccessReadyPrefix[] =
    L"Global\\CrossDeckPrivacyUiaReady-";
inline constexpr wchar_t kPrivacyUiAccessUpdatePrefix[] =
    L"Global\\CrossDeckPrivacyUiaUpdate-";
#endif

// Mirrors PrivacyCoverStyle (0=branded, 1=unlock_hint, 2=black) without
// requiring Windows headers for cross-platform protocol testing.
enum class PrivacyUiAccessCoverStyle : int32_t {
  branded = 0,
  unlock_hint = 1,
  black = 2,
};

#ifdef _WIN32
static_assert(static_cast<int32_t>(PrivacyUiAccessCoverStyle::branded) ==
                  static_cast<int32_t>(PrivacyCoverStyle::branded),
              "PrivacyUiAccessCoverStyle::branded mismatch");
static_assert(static_cast<int32_t>(PrivacyUiAccessCoverStyle::unlock_hint) ==
                  static_cast<int32_t>(PrivacyCoverStyle::unlock_hint),
              "PrivacyUiAccessCoverStyle::unlock_hint mismatch");
static_assert(static_cast<int32_t>(PrivacyUiAccessCoverStyle::black) ==
                  static_cast<int32_t>(PrivacyCoverStyle::black),
              "PrivacyUiAccessCoverStyle::black mismatch");

inline uint64_t PrivacyHwndToU64(HWND hwnd) {
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
}

inline HWND PrivacyU64ToHwnd(uint64_t value) {
  return reinterpret_cast<HWND>(static_cast<uintptr_t>(value));
}

// Shared memory layout between CrossDeckService (SY), CrossDeck.exe (SY/BA),
// and crossdeck_session_helper.exe --privacy-uiaccess-overlay (user + UIAccess).
struct PrivacyUiAccessShared {
  uint32_t magic = kPrivacyUiAccessMagic;
  uint32_t version = kPrivacyUiAccessVersion;
  uint32_t size = sizeof(PrivacyUiAccessShared);
  DWORD session_id = 0xFFFFFFFFu;
  DWORD owner_pid = 0;
  DWORD overlay_pid = 0;
  volatile LONG sequence = 0;
  volatile LONG error = ERROR_IO_PENDING;
  volatile LONG active = 0;
  volatile LONG uiaccess_verified = 0;
  volatile LONG window_band = 0;
  volatile LONG topology_pending = 0;
  alignas(8) volatile LONG64 heartbeat = 0;
  volatile LONG text_generation = 0;
  wchar_t operation[128]{};
  wchar_t unlock_hint[128]{};
  wchar_t locked_hint[128]{};
  volatile LONG cover_style =
      static_cast<LONG>(PrivacyUiAccessCoverStyle::unlock_hint);
  uint32_t count = 0;
  PrivacyBandWindow windows[kPrivacyMaxMonitors]{};
};
#endif

struct PrivacyOverlayTextPayload {
  PrivacyUiAccessCoverStyle style = PrivacyUiAccessCoverStyle::unlock_hint;
  std::string unlock_hint;
  std::string locked_hint;
};

struct PrivacyOverlayStartReply {
  bool ok = false;
  bool ready = false;
  bool pending = false;
  std::string tier;
  uint32_t pid = 0;
  uint32_t session_id = 0xFFFFFFFFu;
  uint32_t band = 0;
  std::string shared_name;
  std::string ready_event_name;
  std::string error;
  uint32_t code = 0;
};

struct PrivacyOverlayStatusReply {
  bool ok = false;
  bool supported = false;
  bool active = false;
  std::string tier;
  uint32_t pid = 0;
  uint32_t session_id = 0xFFFFFFFFu;
  uint32_t band = 0;
  std::string reason;
  std::string error;
  uint32_t code = 0;
};

struct PrivacyOverlaySimpleReply {
  bool ok = false;
  std::string error;
  uint32_t code = 0;
};

inline bool IsPrivacyOverlayIpcCommand(std::string_view command) {
  return command == kPrivacyOverlayStatusCommand ||
         command == kPrivacyOverlayStopCommand ||
         command.rfind(kPrivacyOverlayStartCommandPrefix, 0) == 0 ||
         command.rfind(kPrivacyOverlayUpdateCommandPrefix, 0) == 0;
}

namespace privacy_json_detail {

inline bool IsJsonNestingBounded(std::string_view input,
                                 size_t max_depth = kPrivacyOverlayMaxJsonDepth) {
  bool in_string = false;
  bool escaped = false;
  size_t depth = 0;
  for (const char ch : input) {
    if (ch == '\0') return false;
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        in_string = false;
      }
      continue;
    }
    if (ch == '"') {
      in_string = true;
    } else if (ch == '{' || ch == '[') {
      if (++depth > max_depth) return false;
    } else if (ch == '}' || ch == ']') {
      if (depth == 0) return false;
      --depth;
    }
  }
  return !in_string && depth == 0;
}

inline std::string EscapeJsonString(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 8);
  for (const unsigned char ch : value) {
    switch (ch) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (ch < 0x20) {
          static constexpr char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(ch >> 4) & 0x0F]);
          out.push_back(kHex[ch & 0x0F]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  return out;
}

inline void SkipWhitespace(std::string_view input, size_t& pos) {
  while (pos < input.size() &&
         (input[pos] == ' ' || input[pos] == '\t' || input[pos] == '\r' ||
          input[pos] == '\n')) {
    ++pos;
  }
}

inline bool ParseHex4(std::string_view input, size_t pos, uint32_t& out) {
  if (pos + 4 > input.size()) return false;
  uint32_t value = 0;
  for (size_t i = 0; i < 4; ++i) {
    const unsigned char c = static_cast<unsigned char>(input[pos + i]);
    value <<= 4;
    if (c >= '0' && c <= '9') {
      value |= static_cast<uint32_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      value |= static_cast<uint32_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      value |= static_cast<uint32_t>(c - 'A' + 10);
    } else {
      return false;
    }
  }
  out = value;
  return true;
}

inline void AppendUtf8CodePoint(std::string& out, uint32_t cp) {
  if (cp <= 0x7Fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0x10FFFFu) {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

inline bool ParseJsonString(std::string_view input, size_t& pos,
                            std::string& out) {
  out.clear();
  if (pos >= input.size() || input[pos] != '"') return false;
  ++pos;
  while (pos < input.size()) {
    const unsigned char ch = static_cast<unsigned char>(input[pos++]);
    if (ch == '"') return true;
    if (ch < 0x20) return false;
    if (ch != '\\') {
      out.push_back(static_cast<char>(ch));
      continue;
    }
    if (pos >= input.size()) return false;
    const char esc = input[pos++];
    switch (esc) {
      case '"':
        out.push_back('"');
        break;
      case '\\':
        out.push_back('\\');
        break;
      case '/':
        out.push_back('/');
        break;
      case 'b':
        out.push_back('\b');
        break;
      case 'f':
        out.push_back('\f');
        break;
      case 'n':
        out.push_back('\n');
        break;
      case 'r':
        out.push_back('\r');
        break;
      case 't':
        out.push_back('\t');
        break;
      case 'u': {
        uint32_t code = 0;
        if (!ParseHex4(input, pos, code)) return false;
        pos += 4;
        if (code == 0) return false;  // Disallow embedded NUL.
        if (code >= 0xD800u && code <= 0xDBFFu) {
          if (pos + 6 > input.size() || input[pos] != '\\' ||
              input[pos + 1] != 'u') {
            return false;
          }
          uint32_t low = 0;
          if (!ParseHex4(input, pos + 2, low) || low < 0xDC00u ||
              low > 0xDFFFu) {
            return false;
          }
          pos += 6;
          code = 0x10000u + (((code - 0xD800u) << 10) | (low - 0xDC00u));
        } else if (code >= 0xDC00u && code <= 0xDFFFu) {
          return false;
        }
        AppendUtf8CodePoint(out, code);
        break;
      }
      default:
        return false;
    }
  }
  return false;
}

inline bool ParseJsonBool(std::string_view input, size_t& pos, bool& out) {
  if (input.substr(pos, 4) == "true") {
    out = true;
    pos += 4;
    return true;
  }
  if (input.substr(pos, 5) == "false") {
    out = false;
    pos += 5;
    return true;
  }
  return false;
}

inline bool ParseJsonUint64(std::string_view input, size_t& pos,
                            uint64_t& out) {
  if (pos >= input.size() || !std::isdigit(static_cast<unsigned char>(input[pos]))) {
    return false;
  }
  uint64_t value = 0;
  size_t digits = 0;
  while (pos < input.size() &&
         std::isdigit(static_cast<unsigned char>(input[pos]))) {
    const uint64_t digit = static_cast<uint64_t>(input[pos] - '0');
    if (value > ((std::numeric_limits<uint64_t>::max)() - digit) / 10u) {
      return false;
    }
    value = value * 10u + digit;
    ++pos;
    ++digits;
  }
  if (digits == 0) return false;
  out = value;
  return true;
}

inline bool SkipJsonValue(std::string_view input, size_t& pos) {
  SkipWhitespace(input, pos);
  if (pos >= input.size()) return false;
  const char ch = input[pos];
  if (ch == '"') {
    std::string ignored;
    return ParseJsonString(input, pos, ignored);
  }
  if (ch == 't' || ch == 'f') {
    bool ignored = false;
    return ParseJsonBool(input, pos, ignored);
  }
  if (input.substr(pos, 4) == "null") {
    pos += 4;
    return true;
  }
  if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch))) {
    if (ch == '-') ++pos;
    if (pos >= input.size() ||
        !std::isdigit(static_cast<unsigned char>(input[pos]))) {
      return false;
    }
    while (pos < input.size() &&
           std::isdigit(static_cast<unsigned char>(input[pos]))) {
      ++pos;
    }
    if (pos < input.size() && input[pos] == '.') {
      ++pos;
      if (pos >= input.size() ||
          !std::isdigit(static_cast<unsigned char>(input[pos]))) {
        return false;
      }
      while (pos < input.size() &&
             std::isdigit(static_cast<unsigned char>(input[pos]))) {
        ++pos;
      }
    }
    return true;
  }
  return false;
}

template <typename FieldHandler>
inline bool ParseFlatJsonObject(std::string_view input,
                                FieldHandler&& handle_field) {
  if (input.empty() || input.size() > kPrivacyOverlayMaxIpcBytes ||
      !IsJsonNestingBounded(input)) {
    return false;
  }
  size_t pos = 0;
  SkipWhitespace(input, pos);
  if (pos >= input.size() || input[pos] != '{') return false;
  ++pos;
  SkipWhitespace(input, pos);
  if (pos < input.size() && input[pos] == '}') {
    ++pos;
    SkipWhitespace(input, pos);
    return pos == input.size();
  }
  while (pos < input.size()) {
    std::string key;
    if (!ParseJsonString(input, pos, key)) return false;
    SkipWhitespace(input, pos);
    if (pos >= input.size() || input[pos] != ':') return false;
    ++pos;
    SkipWhitespace(input, pos);
    if (!handle_field(key, input, pos)) return false;
    SkipWhitespace(input, pos);
    if (pos >= input.size()) return false;
    if (input[pos] == '}') {
      ++pos;
      SkipWhitespace(input, pos);
      return pos == input.size();
    }
    if (input[pos] != ',') return false;
    ++pos;
    SkipWhitespace(input, pos);
  }
  return false;
}

inline bool IsValidCoverStyleInt(uint64_t style) {
  return style <= static_cast<uint64_t>(PrivacyUiAccessCoverStyle::black);
}

inline std::string BuildOverlayTextCommand(std::string_view prefix,
                                           const PrivacyOverlayTextPayload& p) {
  std::string out(prefix);
  out += "{\"style\":";
  out += std::to_string(static_cast<int32_t>(p.style));
  out += ",\"unlock_hint\":\"";
  out += EscapeJsonString(p.unlock_hint);
  out += "\",\"locked_hint\":\"";
  out += EscapeJsonString(p.locked_hint);
  out += "\"}";
  return out;
}

inline bool ParseOverlayTextCommand(std::string_view command,
                                    std::string_view prefix,
                                    PrivacyOverlayTextPayload& out) {
  out = {};
  if (command.size() > kPrivacyOverlayMaxIpcBytes ||
      command.rfind(prefix, 0) != 0) {
    return false;
  }
  const std::string_view payload = command.substr(prefix.size());
  bool has_style = false;
  bool has_unlock = false;
  bool has_locked = false;
  const bool parsed = ParseFlatJsonObject(
      payload,
      [&](const std::string& key, std::string_view input, size_t& pos) {
        if (key == "style") {
          uint64_t value = 0;
          if (!ParseJsonUint64(input, pos, value) ||
              !IsValidCoverStyleInt(value)) {
            return false;
          }
          out.style = static_cast<PrivacyUiAccessCoverStyle>(value);
          has_style = true;
          return true;
        }
        if (key == "unlock_hint") {
          if (!ParseJsonString(input, pos, out.unlock_hint) ||
              out.unlock_hint.size() > kPrivacyOverlayMaxHintBytes) {
            return false;
          }
          has_unlock = true;
          return true;
        }
        if (key == "locked_hint") {
          if (!ParseJsonString(input, pos, out.locked_hint) ||
              out.locked_hint.size() > kPrivacyOverlayMaxHintBytes) {
            return false;
          }
          has_locked = true;
          return true;
        }
        return SkipJsonValue(input, pos);
      });
  if (!parsed || !has_style || !has_unlock || !has_locked) {
    out = {};
    return false;
  }
  return true;
}

}  // namespace privacy_json_detail

inline std::string BuildPrivacyOverlayStartCommand(
    const PrivacyOverlayTextPayload& payload) {
  return privacy_json_detail::BuildOverlayTextCommand(
      kPrivacyOverlayStartCommandPrefix, payload);
}

inline bool ParsePrivacyOverlayStartCommand(std::string_view command,
                                            PrivacyOverlayTextPayload& out) {
  return privacy_json_detail::ParseOverlayTextCommand(
      command, kPrivacyOverlayStartCommandPrefix, out);
}

inline std::string BuildPrivacyOverlayUpdateCommand(
    const PrivacyOverlayTextPayload& payload) {
  return privacy_json_detail::BuildOverlayTextCommand(
      kPrivacyOverlayUpdateCommandPrefix, payload);
}

inline bool ParsePrivacyOverlayUpdateCommand(std::string_view command,
                                             PrivacyOverlayTextPayload& out) {
  return privacy_json_detail::ParseOverlayTextCommand(
      command, kPrivacyOverlayUpdateCommandPrefix, out);
}

inline std::string BuildPrivacyOverlayErrorJson(std::string_view error,
                                                uint32_t code = 0) {
  std::string out = "{\"ok\":false,\"error\":\"";
  out += privacy_json_detail::EscapeJsonString(error);
  out += "\"";
  if (code != 0) {
    out += ",\"code\":";
    out += std::to_string(code);
  }
  out += "}";
  return out;
}

inline std::string BuildPrivacyOverlayStartReplyJson(
    const PrivacyOverlayStartReply& reply) {
  if (!reply.ok) {
    return BuildPrivacyOverlayErrorJson(
        reply.error.empty() ? "privacy_overlay_start_failed" : reply.error,
        reply.code);
  }
  std::string out = "{\"ok\":true,\"ready\":";
  out += reply.ready ? "true" : "false";
  out += ",\"pending\":";
  out += reply.pending ? "true" : "false";
  out += ",\"tier\":\"";
  out += privacy_json_detail::EscapeJsonString(
      reply.tier.empty() ? PrivacyOverlayTierName(PrivacyOverlayTier::uiaccess_zbid2)
                         : reply.tier);
  out += "\",\"pid\":";
  out += std::to_string(reply.pid);
  out += ",\"session_id\":";
  out += std::to_string(reply.session_id);
  out += ",\"band\":";
  out += std::to_string(reply.band);
  out += ",\"shared_name\":\"";
  out += privacy_json_detail::EscapeJsonString(reply.shared_name);
  out += "\",\"ready_event_name\":\"";
  out += privacy_json_detail::EscapeJsonString(reply.ready_event_name);
  out += "\"}";
  return out;
}

inline bool ParsePrivacyOverlayStartReplyJson(std::string_view json,
                                              PrivacyOverlayStartReply& out) {
  using namespace privacy_json_detail;
  out = {};
  bool has_ok = false;
  const bool parsed = ParseFlatJsonObject(
      json, [&](const std::string& key, std::string_view input, size_t& pos) {
        if (key == "ok") {
          has_ok = true;
          return ParseJsonBool(input, pos, out.ok);
        }
        if (key == "ready") return ParseJsonBool(input, pos, out.ready);
        if (key == "pending") return ParseJsonBool(input, pos, out.pending);
        if (key == "tier") return ParseJsonString(input, pos, out.tier);
        if (key == "pid") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.pid = static_cast<uint32_t>(v);
          return true;
        }
        if (key == "session_id") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.session_id = static_cast<uint32_t>(v);
          return true;
        }
        if (key == "band") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.band = static_cast<uint32_t>(v);
          return true;
        }
        if (key == "shared_name") {
          return ParseJsonString(input, pos, out.shared_name);
        }
        if (key == "ready_event_name") {
          return ParseJsonString(input, pos, out.ready_event_name);
        }
        if (key == "error") return ParseJsonString(input, pos, out.error);
        if (key == "code") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.code = static_cast<uint32_t>(v);
          return true;
        }
        return SkipJsonValue(input, pos);
      });
  return parsed && has_ok;
}

inline std::string BuildPrivacyOverlayStatusReplyJson(
    const PrivacyOverlayStatusReply& reply) {
  if (!reply.ok) {
    return BuildPrivacyOverlayErrorJson(
        reply.error.empty() ? "privacy_overlay_status_failed" : reply.error,
        reply.code);
  }
  std::string out = "{\"ok\":true,\"supported\":";
  out += reply.supported ? "true" : "false";
  out += ",\"active\":";
  out += reply.active ? "true" : "false";
  out += ",\"tier\":\"";
  out += privacy_json_detail::EscapeJsonString(reply.tier);
  out += "\",\"pid\":";
  out += std::to_string(reply.pid);
  out += ",\"session_id\":";
  out += std::to_string(reply.session_id);
  out += ",\"band\":";
  out += std::to_string(reply.band);
  out += ",\"reason\":\"";
  out += privacy_json_detail::EscapeJsonString(reply.reason);
  out += "\"}";
  return out;
}

inline bool ParsePrivacyOverlayStatusReplyJson(std::string_view json,
                                               PrivacyOverlayStatusReply& out) {
  using namespace privacy_json_detail;
  out = {};
  bool has_ok = false;
  const bool parsed = ParseFlatJsonObject(
      json, [&](const std::string& key, std::string_view input, size_t& pos) {
        if (key == "ok") {
          has_ok = true;
          return ParseJsonBool(input, pos, out.ok);
        }
        if (key == "supported") return ParseJsonBool(input, pos, out.supported);
        if (key == "active") return ParseJsonBool(input, pos, out.active);
        if (key == "tier") return ParseJsonString(input, pos, out.tier);
        if (key == "pid") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.pid = static_cast<uint32_t>(v);
          return true;
        }
        if (key == "session_id") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.session_id = static_cast<uint32_t>(v);
          return true;
        }
        if (key == "band") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.band = static_cast<uint32_t>(v);
          return true;
        }
        if (key == "reason") return ParseJsonString(input, pos, out.reason);
        if (key == "error") return ParseJsonString(input, pos, out.error);
        if (key == "code") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.code = static_cast<uint32_t>(v);
          return true;
        }
        return SkipJsonValue(input, pos);
      });
  return parsed && has_ok;
}

inline bool ParsePrivacyOverlaySimpleReplyJson(std::string_view json,
                                               PrivacyOverlaySimpleReply& out) {
  using namespace privacy_json_detail;
  out = {};
  bool has_ok = false;
  const bool parsed = ParseFlatJsonObject(
      json, [&](const std::string& key, std::string_view input, size_t& pos) {
        if (key == "ok") {
          has_ok = true;
          return ParseJsonBool(input, pos, out.ok);
        }
        if (key == "error") return ParseJsonString(input, pos, out.error);
        if (key == "code") {
          uint64_t v = 0;
          if (!ParseJsonUint64(input, pos, v) || v > 0xFFFFFFFFu) return false;
          out.code = static_cast<uint32_t>(v);
          return true;
        }
        return SkipJsonValue(input, pos);
      });
  return parsed && has_ok;
}

}  // namespace crossdesk

#endif  // _PRIVACY_UIACCESS_PROTOCOL_H_
