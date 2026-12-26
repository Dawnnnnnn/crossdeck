/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _SHELL_PROTOCOL_H_
#define _SHELL_PROTOCOL_H_

#include <bounded_json.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk::shell_protocol {

inline constexpr uint8_t kProtocolVersion = 1;
inline constexpr std::array<uint8_t, 2> kFrameMagic = {0x53, 0x48};  // "SH"
inline constexpr std::size_t kFrameHeaderSize = 12;
inline constexpr std::size_t kMaxPayloadBytes = 16 * 1024;
inline constexpr std::size_t kMaxSessionsPerPeer = 4;

inline constexpr uint16_t kDefaultCols = 80;
inline constexpr uint16_t kDefaultRows = 24;
inline constexpr uint16_t kMinCols = 1;
inline constexpr uint16_t kMinRows = 1;
inline constexpr uint16_t kMaxCols = 1000;
inline constexpr uint16_t kMaxRows = 500;

inline constexpr uint32_t kDefaultIdleTimeoutSec = 1800;
inline constexpr uint32_t kMaxExecTimeoutSec = 3600;
inline constexpr uint32_t kDefaultWindowBytes = 256 * 1024;

inline constexpr std::size_t kMaxShellNameBytes = 64;
inline constexpr std::size_t kMaxCwdBytes = 1024;
inline constexpr std::size_t kMaxTermBytes = 64;
inline constexpr std::size_t kMaxCommandBytes = 8192;
inline constexpr std::size_t kMaxExecArgs = 64;
inline constexpr std::size_t kMaxMessageBytes = 512;

inline constexpr uint16_t kFlagNone = 0x0000;
inline constexpr uint16_t kFlagEof = 0x0001;

// Canonical error codes returned in ErrorEvent::code.
inline constexpr const char* kErrorDisabled = "disabled";
inline constexpr const char* kErrorDenied = "denied";
inline constexpr const char* kErrorPromptRequired = "prompt_required";
inline constexpr const char* kErrorUnauthorized = "unauthorized";
inline constexpr const char* kErrorLocalSystemForbidden =
    "local_system_forbidden";
inline constexpr const char* kErrorLimitExceeded = "limit_exceeded";
inline constexpr const char* kErrorInvalidRequest = "invalid_request";
inline constexpr const char* kErrorSessionNotFound = "session_not_found";
inline constexpr const char* kErrorSpawnFailed = "spawn_failed";
inline constexpr const char* kErrorUnsupportedPlatform = "unsupported_platform";
inline constexpr const char* kErrorIdleTimeout = "idle_timeout";
inline constexpr const char* kErrorInternal = "internal_error";

enum class RemoteShellMode : uint8_t {
  Disabled = 0,
  Prompt = 1,
  Enabled = 2,
};

inline constexpr bool IsValidRemoteShellMode(int value) noexcept {
  return value >= static_cast<int>(RemoteShellMode::Disabled) &&
         value <= static_cast<int>(RemoteShellMode::Enabled);
}

inline const char* RemoteShellModeName(RemoteShellMode mode) noexcept {
  switch (mode) {
    case RemoteShellMode::Disabled:
      return "disabled";
    case RemoteShellMode::Prompt:
      return "prompt";
    case RemoteShellMode::Enabled:
      return "enabled";
  }
  return "disabled";
}

inline std::optional<RemoteShellMode> ParseRemoteShellMode(
    std::string_view text) {
  std::string lower;
  lower.reserve(text.size());
  for (unsigned char ch : text) {
    if (std::isspace(ch)) continue;
    lower.push_back(static_cast<char>(std::tolower(ch)));
  }
  if (lower == "disabled" || lower == "off" || lower == "0" ||
      lower == "false") {
    return RemoteShellMode::Disabled;
  }
  if (lower == "prompt" || lower == "ask" || lower == "1") {
    return RemoteShellMode::Prompt;
  }
  if (lower == "enabled" || lower == "on" || lower == "2" || lower == "true") {
    return RemoteShellMode::Enabled;
  }
  return std::nullopt;
}

enum class FrameType : uint8_t {
  Open = 0x01,
  Opened = 0x02,
  Exec = 0x03,
  Stdin = 0x04,
  Stdout = 0x05,
  Stderr = 0x06,
  Resize = 0x07,
  Signal = 0x08,
  Exit = 0x09,
  Close = 0x0A,
  Error = 0x0B,
  WindowUpdate = 0x0C,
};

inline constexpr bool IsValidFrameType(uint8_t raw) noexcept {
  return raw >= static_cast<uint8_t>(FrameType::Open) &&
         raw <= static_cast<uint8_t>(FrameType::WindowUpdate);
}

inline const char* FrameTypeName(FrameType type) noexcept {
  switch (type) {
    case FrameType::Open:
      return "open";
    case FrameType::Opened:
      return "opened";
    case FrameType::Exec:
      return "exec";
    case FrameType::Stdin:
      return "stdin";
    case FrameType::Stdout:
      return "stdout";
    case FrameType::Stderr:
      return "stderr";
    case FrameType::Resize:
      return "resize";
    case FrameType::Signal:
      return "signal";
    case FrameType::Exit:
      return "exit";
    case FrameType::Close:
      return "close";
    case FrameType::Error:
      return "error";
    case FrameType::WindowUpdate:
      return "window_update";
  }
  return "unknown";
}

struct FrameHeader {
  uint8_t version = kProtocolVersion;
  FrameType type = FrameType::Error;
  uint32_t session_id = 0;
  uint16_t flags = kFlagNone;
  uint16_t payload_len = 0;
};

struct FrameView {
  FrameHeader header{};
  const char* payload = nullptr;
  std::size_t payload_size = 0;
};

struct OpenRequest {
  std::string shell;
  std::string cwd;
  std::string term = "xterm-256color";
  uint16_t cols = kDefaultCols;
  uint16_t rows = kDefaultRows;
  bool login = true;
};

struct OpenedResponse {
  std::string shell;
  std::string shell_path;
  uint32_t pid = 0;
  std::string platform;
  bool pty = true;
  uint16_t cols = kDefaultCols;
  uint16_t rows = kDefaultRows;
};

struct ExecRequest {
  std::string command;
  std::vector<std::string> args;
  std::string shell;
  std::string cwd;
  uint32_t timeout_sec = 0;
};

struct ResizeRequest {
  uint16_t cols = kDefaultCols;
  uint16_t rows = kDefaultRows;
};

struct SignalRequest {
  std::string signal;
};

struct ExitEvent {
  int exit_code = 0;
  std::string signal;
  bool timed_out = false;
};

struct CloseRequest {
  std::string reason;
};

struct ErrorEvent {
  std::string code;
  std::string message;
};

struct WindowUpdateEvent {
  uint32_t bytes = 0;
};

inline constexpr uint16_t ClampCols(int cols) noexcept {
  if (cols < static_cast<int>(kMinCols)) return kMinCols;
  if (cols > static_cast<int>(kMaxCols)) return kMaxCols;
  return static_cast<uint16_t>(cols);
}

inline constexpr uint16_t ClampRows(int rows) noexcept {
  if (rows < static_cast<int>(kMinRows)) return kMinRows;
  if (rows > static_cast<int>(kMaxRows)) return kMaxRows;
  return static_cast<uint16_t>(rows);
}

inline bool IsValidSignalName(std::string_view signal) noexcept {
  return signal == "SIGINT" || signal == "SIGTERM" || signal == "SIGHUP" ||
         signal == "SIGKILL" || signal == "SIGQUIT" || signal == "EOF";
}

inline bool IsValidTermValue(std::string_view term) noexcept {
  if (term.empty() || term.size() > kMaxTermBytes) return false;
  for (unsigned char ch : term) {
    if (!std::isalnum(ch) && ch != '-' && ch != '_' && ch != '.' && ch != '+') {
      return false;
    }
  }
  return true;
}

namespace detail {

inline bool HasForbiddenControlChar(std::string_view text) noexcept {
  for (unsigned char ch : text) {
    if (ch == 0 || ch == '\r' || ch == '\n') return true;
  }
  return false;
}

inline void WriteBe16(char* dst, uint16_t value) noexcept {
  dst[0] = static_cast<char>((value >> 8) & 0xFFu);
  dst[1] = static_cast<char>(value & 0xFFu);
}

inline void WriteBe32(char* dst, uint32_t value) noexcept {
  dst[0] = static_cast<char>((value >> 24) & 0xFFu);
  dst[1] = static_cast<char>((value >> 16) & 0xFFu);
  dst[2] = static_cast<char>((value >> 8) & 0xFFu);
  dst[3] = static_cast<char>(value & 0xFFu);
}

inline uint16_t ReadBe16(const char* src) noexcept {
  return static_cast<uint16_t>(
      (static_cast<uint16_t>(static_cast<unsigned char>(src[0])) << 8) |
      static_cast<uint16_t>(static_cast<unsigned char>(src[1])));
}

inline uint32_t ReadBe32(const char* src) noexcept {
  return (static_cast<uint32_t>(static_cast<unsigned char>(src[0])) << 24) |
         (static_cast<uint32_t>(static_cast<unsigned char>(src[1])) << 16) |
         (static_cast<uint32_t>(static_cast<unsigned char>(src[2])) << 8) |
         static_cast<uint32_t>(static_cast<unsigned char>(src[3]));
}

inline std::vector<char> EncodeJsonFrame(FrameType type, uint32_t session_id,
                                         const nlohmann::json& payload,
                                         uint16_t flags = kFlagNone) {
  const std::string dumped =
      payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  if (dumped.size() > kMaxPayloadBytes) return {};
  std::vector<char> out(kFrameHeaderSize + dumped.size());
  out[0] = static_cast<char>(kFrameMagic[0]);
  out[1] = static_cast<char>(kFrameMagic[1]);
  out[2] = static_cast<char>(kProtocolVersion);
  out[3] = static_cast<char>(static_cast<uint8_t>(type));
  WriteBe32(out.data() + 4, session_id);
  WriteBe16(out.data() + 8, flags);
  WriteBe16(out.data() + 10, static_cast<uint16_t>(dumped.size()));
  if (!dumped.empty()) {
    std::memcpy(out.data() + kFrameHeaderSize, dumped.data(), dumped.size());
  }
  return out;
}

inline bool ParseJsonPayload(const FrameView& frame, nlohmann::json* out,
                             bool allow_empty_object = false) {
  if (!out) return false;
  if (frame.payload_size == 0) {
    if (!allow_empty_object) return false;
    *out = nlohmann::json::object();
    return true;
  }
  if (!frame.payload || frame.payload_size > kMaxPayloadBytes) return false;
  auto parsed = ParseBoundedJson(frame.payload, frame.payload_size,
                                 kMaxPayloadBytes, kMaxJsonNestingDepth);
  if (!parsed.is_object()) return false;
  *out = std::move(parsed);
  return true;
}

inline bool ReadBoundedInt(const nlohmann::json& obj, const char* key,
                           int64_t min_val, int64_t max_val,
                           int64_t* out) noexcept {
  const auto it = obj.find(key);
  if (it == obj.end()) return false;
  if (!it->is_number_integer()) return false;
  if (it->is_number_unsigned()) {
    const uint64_t u = it->get<uint64_t>();
    if (max_val < 0 || u > static_cast<uint64_t>(max_val)) return false;
    const int64_t v = static_cast<int64_t>(u);
    if (v < min_val) return false;
    *out = v;
    return true;
  }
  const int64_t v = it->get<int64_t>();
  if (v < min_val || v > max_val) return false;
  *out = v;
  return true;
}

}  // namespace detail

inline std::vector<char> EncodeFrame(FrameType type, uint32_t session_id,
                                     uint16_t flags,
                                     const char* payload = nullptr,
                                     std::size_t payload_size = 0) {
  if (!IsValidFrameType(static_cast<uint8_t>(type))) return {};
  if ((flags & ~kFlagEof) != 0) return {};
  if (payload_size > kMaxPayloadBytes) return {};
  if (payload_size > 0 && !payload) return {};

  std::vector<char> out(kFrameHeaderSize + payload_size);
  out[0] = static_cast<char>(kFrameMagic[0]);
  out[1] = static_cast<char>(kFrameMagic[1]);
  out[2] = static_cast<char>(kProtocolVersion);
  out[3] = static_cast<char>(static_cast<uint8_t>(type));
  detail::WriteBe32(out.data() + 4, session_id);
  detail::WriteBe16(out.data() + 8, flags);
  detail::WriteBe16(out.data() + 10, static_cast<uint16_t>(payload_size));
  if (payload_size > 0) {
    std::memcpy(out.data() + kFrameHeaderSize, payload, payload_size);
  }
  return out;
}

inline bool DecodeFrame(const char* data, std::size_t size, FrameView* output) {
  if (!data || !output || size < kFrameHeaderSize) return false;
  if (static_cast<unsigned char>(data[0]) != kFrameMagic[0] ||
      static_cast<unsigned char>(data[1]) != kFrameMagic[1]) {
    return false;
  }
  const uint8_t version = static_cast<unsigned char>(data[2]);
  if (version != kProtocolVersion) return false;
  const uint8_t raw_type = static_cast<unsigned char>(data[3]);
  if (!IsValidFrameType(raw_type)) return false;

  const uint32_t session_id = detail::ReadBe32(data + 4);
  const uint16_t flags = detail::ReadBe16(data + 8);
  const uint16_t payload_len = detail::ReadBe16(data + 10);
  if ((flags & ~kFlagEof) != 0) return false;
  if (payload_len > kMaxPayloadBytes) return false;
  if (size != kFrameHeaderSize + static_cast<std::size_t>(payload_len)) {
    return false;
  }

  output->header.version = version;
  output->header.type = static_cast<FrameType>(raw_type);
  output->header.session_id = session_id;
  output->header.flags = flags;
  output->header.payload_len = payload_len;
  output->payload = payload_len > 0 ? (data + kFrameHeaderSize) : nullptr;
  output->payload_size = payload_len;
  return true;
}

inline std::vector<char> EncodeOpen(uint32_t session_id,
                                    const OpenRequest& request) {
  if (session_id == 0) return {};
  if (request.shell.size() > kMaxShellNameBytes ||
      detail::HasForbiddenControlChar(request.shell)) {
    return {};
  }
  if (request.cwd.size() > kMaxCwdBytes ||
      detail::HasForbiddenControlChar(request.cwd)) {
    return {};
  }
  const std::string term =
      request.term.empty() ? std::string("xterm-256color") : request.term;
  if (!IsValidTermValue(term)) return {};

  nlohmann::json obj = {
      {"cols", ClampCols(request.cols)},
      {"rows", ClampRows(request.rows)},
      {"term", term},
      {"login", request.login},
  };
  if (!request.shell.empty()) obj["shell"] = request.shell;
  if (!request.cwd.empty()) obj["cwd"] = request.cwd;
  return detail::EncodeJsonFrame(FrameType::Open, session_id, obj);
}

inline bool DecodeOpen(const FrameView& frame, OpenRequest* output) {
  if (!output || frame.header.type != FrameType::Open ||
      frame.header.session_id == 0) {
    return false;
  }
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj, /*allow_empty_object=*/true)) {
    return false;
  }
  OpenRequest req{};
  if (const auto it = obj.find("shell"); it != obj.end()) {
    if (!it->is_string()) return false;
    req.shell = it->get<std::string>();
    if (req.shell.size() > kMaxShellNameBytes ||
        detail::HasForbiddenControlChar(req.shell)) {
      return false;
    }
  }
  if (const auto it = obj.find("cwd"); it != obj.end()) {
    if (!it->is_string()) return false;
    req.cwd = it->get<std::string>();
    if (req.cwd.size() > kMaxCwdBytes ||
        detail::HasForbiddenControlChar(req.cwd)) {
      return false;
    }
  }
  if (const auto it = obj.find("term"); it != obj.end()) {
    if (!it->is_string()) return false;
    const auto term = it->get<std::string>();
    if (!term.empty()) {
      if (!IsValidTermValue(term)) return false;
      req.term = term;
    }
  }
  if (obj.contains("cols")) {
    int64_t cols = 0;
    if (!detail::ReadBoundedInt(obj, "cols", 0, 65535, &cols)) return false;
    req.cols = cols == 0 ? kDefaultCols : ClampCols(static_cast<int>(cols));
  }
  if (obj.contains("rows")) {
    int64_t rows = 0;
    if (!detail::ReadBoundedInt(obj, "rows", 0, 65535, &rows)) return false;
    req.rows = rows == 0 ? kDefaultRows : ClampRows(static_cast<int>(rows));
  }
  if (const auto it = obj.find("login"); it != obj.end()) {
    if (!it->is_boolean()) return false;
    req.login = it->get<bool>();
  }
  *output = std::move(req);
  return true;
}

inline std::vector<char> EncodeOpened(uint32_t session_id,
                                      const OpenedResponse& response) {
  if (session_id == 0) return {};
  nlohmann::json obj = {
      {"shell", response.shell},
      {"shell_path", response.shell_path},
      {"pid", response.pid},
      {"platform", response.platform},
      {"pty", response.pty},
      {"cols", response.pty ? ClampCols(response.cols) : 0},
      {"rows", response.pty ? ClampRows(response.rows) : 0},
  };
  return detail::EncodeJsonFrame(FrameType::Opened, session_id, obj);
}

inline bool DecodeOpened(const FrameView& frame, OpenedResponse* output) {
  if (!output || frame.header.type != FrameType::Opened ||
      frame.header.session_id == 0) {
    return false;
  }
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj)) return false;
  OpenedResponse resp{};
  if (const auto it = obj.find("shell"); it != obj.end()) {
    if (!it->is_string()) return false;
    resp.shell = it->get<std::string>();
  }
  if (const auto it = obj.find("shell_path"); it != obj.end()) {
    if (!it->is_string()) return false;
    resp.shell_path = it->get<std::string>();
  }
  if (obj.contains("pid")) {
    int64_t pid = 0;
    if (!detail::ReadBoundedInt(obj, "pid", 0, 0xFFFFFFFFLL, &pid)) {
      return false;
    }
    resp.pid = static_cast<uint32_t>(pid);
  }
  if (const auto it = obj.find("platform"); it != obj.end()) {
    if (!it->is_string()) return false;
    resp.platform = it->get<std::string>();
  }
  if (const auto it = obj.find("pty"); it != obj.end()) {
    if (!it->is_boolean()) return false;
    resp.pty = it->get<bool>();
  }
  if (obj.contains("cols")) {
    int64_t cols = 0;
    if (!detail::ReadBoundedInt(obj, "cols", 0, 65535, &cols)) return false;
    resp.cols = static_cast<uint16_t>(cols);
  }
  if (obj.contains("rows")) {
    int64_t rows = 0;
    if (!detail::ReadBoundedInt(obj, "rows", 0, 65535, &rows)) return false;
    resp.rows = static_cast<uint16_t>(rows);
  }
  *output = std::move(resp);
  return true;
}

inline std::vector<char> EncodeExec(uint32_t session_id,
                                    const ExecRequest& request) {
  if (session_id == 0) return {};
  if (request.command.empty() || request.command.size() > kMaxCommandBytes ||
      request.command.find('\0') != std::string::npos) {
    return {};
  }
  if (request.args.size() > kMaxExecArgs) return {};
  for (const auto& arg : request.args) {
    if (arg.size() > kMaxCommandBytes || arg.find('\0') != std::string::npos) {
      return {};
    }
  }
  if (request.shell.size() > kMaxShellNameBytes ||
      detail::HasForbiddenControlChar(request.shell)) {
    return {};
  }
  if (request.cwd.size() > kMaxCwdBytes ||
      detail::HasForbiddenControlChar(request.cwd)) {
    return {};
  }
  const uint32_t timeout =
      (std::min)(request.timeout_sec, kMaxExecTimeoutSec);
  nlohmann::json obj = {
      {"command", request.command},
      {"timeout_sec", timeout},
  };
  if (!request.args.empty()) obj["args"] = request.args;
  if (!request.shell.empty()) obj["shell"] = request.shell;
  if (!request.cwd.empty()) obj["cwd"] = request.cwd;
  return detail::EncodeJsonFrame(FrameType::Exec, session_id, obj);
}

inline bool DecodeExec(const FrameView& frame, ExecRequest* output) {
  if (!output || frame.header.type != FrameType::Exec ||
      frame.header.session_id == 0) {
    return false;
  }
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj)) return false;
  ExecRequest req{};
  const auto cmd_it = obj.find("command");
  if (cmd_it == obj.end() || !cmd_it->is_string()) return false;
  req.command = cmd_it->get<std::string>();
  if (req.command.empty() || req.command.size() > kMaxCommandBytes ||
      req.command.find('\0') != std::string::npos) {
    return false;
  }
  if (const auto it = obj.find("args"); it != obj.end()) {
    if (!it->is_array() || it->size() > kMaxExecArgs) return false;
    req.args.reserve(it->size());
    for (const auto& item : *it) {
      if (!item.is_string()) return false;
      const auto arg = item.get<std::string>();
      if (arg.size() > kMaxCommandBytes ||
          arg.find('\0') != std::string::npos) {
        return false;
      }
      req.args.push_back(arg);
    }
  }
  if (const auto it = obj.find("shell"); it != obj.end()) {
    if (!it->is_string()) return false;
    req.shell = it->get<std::string>();
    if (req.shell.size() > kMaxShellNameBytes ||
        detail::HasForbiddenControlChar(req.shell)) {
      return false;
    }
  }
  if (const auto it = obj.find("cwd"); it != obj.end()) {
    if (!it->is_string()) return false;
    req.cwd = it->get<std::string>();
    if (req.cwd.size() > kMaxCwdBytes ||
        detail::HasForbiddenControlChar(req.cwd)) {
      return false;
    }
  }
  if (obj.contains("timeout_sec")) {
    int64_t timeout = 0;
    if (!detail::ReadBoundedInt(obj, "timeout_sec", 0,
                                static_cast<int64_t>(kMaxExecTimeoutSec),
                                &timeout)) {
      return false;
    }
    req.timeout_sec = static_cast<uint32_t>(timeout);
  }
  *output = std::move(req);
  return true;
}

inline std::vector<char> EncodeStdin(uint32_t session_id, const char* data,
                                     std::size_t size, bool eof = false) {
  if (session_id == 0) return {};
  return EncodeFrame(FrameType::Stdin, session_id, eof ? kFlagEof : kFlagNone,
                     data, size);
}

inline std::vector<char> EncodeStdout(uint32_t session_id, const char* data,
                                      std::size_t size, bool eof = false) {
  if (session_id == 0) return {};
  return EncodeFrame(FrameType::Stdout, session_id, eof ? kFlagEof : kFlagNone,
                     data, size);
}

inline std::vector<char> EncodeStderr(uint32_t session_id, const char* data,
                                      std::size_t size, bool eof = false) {
  if (session_id == 0) return {};
  return EncodeFrame(FrameType::Stderr, session_id, eof ? kFlagEof : kFlagNone,
                     data, size);
}

inline std::vector<char> EncodeResize(uint32_t session_id, uint16_t cols,
                                      uint16_t rows) {
  if (session_id == 0) return {};
  const nlohmann::json obj = {
      {"cols", ClampCols(cols)},
      {"rows", ClampRows(rows)},
  };
  return detail::EncodeJsonFrame(FrameType::Resize, session_id, obj);
}

inline bool DecodeResize(const FrameView& frame, ResizeRequest* output) {
  if (!output || frame.header.type != FrameType::Resize ||
      frame.header.session_id == 0) {
    return false;
  }
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj)) return false;
  int64_t cols = 0;
  int64_t rows = 0;
  if (!detail::ReadBoundedInt(obj, "cols", kMinCols, 65535, &cols) ||
      !detail::ReadBoundedInt(obj, "rows", kMinRows, 65535, &rows)) {
    return false;
  }
  output->cols = ClampCols(static_cast<int>(cols));
  output->rows = ClampRows(static_cast<int>(rows));
  return true;
}

inline std::vector<char> EncodeSignal(uint32_t session_id,
                                      std::string_view signal_name) {
  if (session_id == 0 || !IsValidSignalName(signal_name)) return {};
  const nlohmann::json obj = {{"signal", std::string(signal_name)}};
  return detail::EncodeJsonFrame(FrameType::Signal, session_id, obj);
}

inline bool DecodeSignal(const FrameView& frame, SignalRequest* output) {
  if (!output || frame.header.type != FrameType::Signal ||
      frame.header.session_id == 0) {
    return false;
  }
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj)) return false;
  const auto it = obj.find("signal");
  if (it == obj.end() || !it->is_string()) return false;
  const auto sig = it->get<std::string>();
  if (!IsValidSignalName(sig)) return false;
  output->signal = sig;
  return true;
}

inline std::vector<char> EncodeExit(uint32_t session_id,
                                    const ExitEvent& event) {
  if (session_id == 0) return {};
  nlohmann::json obj = {
      {"exit_code", event.exit_code},
      {"timed_out", event.timed_out},
  };
  if (!event.signal.empty()) obj["signal"] = event.signal;
  return detail::EncodeJsonFrame(FrameType::Exit, session_id, obj);
}

inline bool DecodeExit(const FrameView& frame, ExitEvent* output) {
  if (!output || frame.header.type != FrameType::Exit ||
      frame.header.session_id == 0) {
    return false;
  }
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj)) return false;
  int64_t exit_code = 0;
  if (!detail::ReadBoundedInt(obj, "exit_code", -2147483648LL, 2147483647LL,
                              &exit_code)) {
    return false;
  }
  ExitEvent evt{};
  evt.exit_code = static_cast<int>(exit_code);
  if (const auto it = obj.find("signal"); it != obj.end()) {
    if (!it->is_string()) return false;
    evt.signal = it->get<std::string>();
    if (evt.signal.size() > 32) return false;
  }
  if (const auto it = obj.find("timed_out"); it != obj.end()) {
    if (!it->is_boolean()) return false;
    evt.timed_out = it->get<bool>();
  }
  *output = std::move(evt);
  return true;
}

inline std::vector<char> EncodeClose(uint32_t session_id,
                                     std::string_view reason = {}) {
  nlohmann::json obj = nlohmann::json::object();
  if (!reason.empty()) {
    obj["reason"] = std::string(reason.substr(0, kMaxMessageBytes));
  }
  return detail::EncodeJsonFrame(FrameType::Close, session_id, obj);
}

inline bool DecodeClose(const FrameView& frame, CloseRequest* output) {
  if (!output || frame.header.type != FrameType::Close) return false;
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj, /*allow_empty_object=*/true)) {
    return false;
  }
  CloseRequest req{};
  if (const auto it = obj.find("reason"); it != obj.end()) {
    if (!it->is_string()) return false;
    req.reason = it->get<std::string>();
    if (req.reason.size() > kMaxMessageBytes) {
      req.reason.resize(kMaxMessageBytes);
    }
  }
  *output = std::move(req);
  return true;
}

inline std::vector<char> EncodeError(uint32_t session_id, std::string_view code,
                                     std::string_view message = {}) {
  if (code.empty() || code.size() > 64) return {};
  nlohmann::json obj = {
      {"code", std::string(code)},
      {"message", std::string(message.substr(0, kMaxMessageBytes))},
  };
  return detail::EncodeJsonFrame(FrameType::Error, session_id, obj);
}

inline bool DecodeError(const FrameView& frame, ErrorEvent* output) {
  if (!output || frame.header.type != FrameType::Error) return false;
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj)) return false;
  const auto code_it = obj.find("code");
  if (code_it == obj.end() || !code_it->is_string()) return false;
  ErrorEvent evt{};
  evt.code = code_it->get<std::string>();
  if (evt.code.empty() || evt.code.size() > 64) return false;
  if (const auto msg_it = obj.find("message"); msg_it != obj.end()) {
    if (!msg_it->is_string()) return false;
    evt.message = msg_it->get<std::string>();
    if (evt.message.size() > kMaxMessageBytes) {
      evt.message.resize(kMaxMessageBytes);
    }
  }
  *output = std::move(evt);
  return true;
}

inline std::vector<char> EncodeWindowUpdate(uint32_t session_id,
                                            uint32_t bytes) {
  if (session_id == 0 || bytes == 0) return {};
  const nlohmann::json obj = {{"bytes", bytes}};
  return detail::EncodeJsonFrame(FrameType::WindowUpdate, session_id, obj);
}

inline bool DecodeWindowUpdate(const FrameView& frame,
                               WindowUpdateEvent* output) {
  if (!output || frame.header.type != FrameType::WindowUpdate ||
      frame.header.session_id == 0) {
    return false;
  }
  nlohmann::json obj;
  if (!detail::ParseJsonPayload(frame, &obj)) return false;
  int64_t bytes = 0;
  if (!detail::ReadBoundedInt(obj, "bytes", 1, 16 * 1024 * 1024, &bytes)) {
    return false;
  }
  output->bytes = static_cast<uint32_t>(bytes);
  return true;
}

}  // namespace crossdesk::shell_protocol

#endif  // _SHELL_PROTOCOL_H_
