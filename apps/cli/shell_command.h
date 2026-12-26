/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#ifndef _CROSSDECK_CLI_SHELL_COMMAND_H_
#define _CROSSDECK_CLI_SHELL_COMMAND_H_

#include "secure_wipe.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#ifndef ENABLE_VIRTUAL_TERMINAL_INPUT
#define ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200
#endif
#else
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if __has_include(<shell_protocol.h>)
#include <shell_protocol.h>
#else
// Pre-merge wire-exact fallback matching libs/wire/include/shell_protocol.h
// contract (#888 / #890). Automatically bypassed once shell_protocol.h is present.
namespace crossdesk::shell_protocol {

inline constexpr uint8_t kMagic0 = 0x53; // 'S'
inline constexpr uint8_t kMagic1 = 0x48; // 'H'
inline constexpr uint8_t kProtocolVersion = 1;
inline constexpr std::size_t kFrameHeaderSize = 12;
inline constexpr std::size_t kMaxPayloadBytes = 16 * 1024;
inline constexpr std::size_t kMaxSessionsPerPeer = 4;
inline constexpr uint16_t kDefaultCols = 80;
inline constexpr uint16_t kDefaultRows = 24;
inline constexpr uint16_t kMaxCols = 1000;
inline constexpr uint16_t kMaxRows = 500;
inline constexpr uint32_t kDefaultIdleTimeoutSec = 1800;
inline constexpr uint32_t kMaxExecTimeoutSec = 3600;
inline constexpr uint32_t kDefaultWindowBytes = 256 * 1024;

inline constexpr uint16_t kFlagNone = 0x0000;
inline constexpr uint16_t kFlagEof = 0x0001;

enum class RemoteShellMode : int { Disabled = 0, Prompt = 1, Enabled = 2 };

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

inline constexpr const char *kErrorDisabled = "disabled";
inline constexpr const char *kErrorDenied = "denied";
inline constexpr const char *kErrorPromptRequired = "prompt_required";
inline constexpr const char *kErrorUnauthorized = "unauthorized";
inline constexpr const char *kErrorLocalSystemForbidden = "local_system_forbidden";
inline constexpr const char *kErrorLimitExceeded = "limit_exceeded";
inline constexpr const char *kErrorInvalidRequest = "invalid_request";
inline constexpr const char *kErrorSessionNotFound = "session_not_found";
inline constexpr const char *kErrorSpawnFailed = "spawn_failed";
inline constexpr const char *kErrorUnsupportedPlatform = "unsupported_platform";
inline constexpr const char *kErrorIdleTimeout = "idle_timeout";
inline constexpr const char *kErrorInternal = "internal_error";

struct FrameHeader {
  uint8_t version = kProtocolVersion;
  FrameType type = FrameType::Error;
  uint32_t session_id = 0;
  uint16_t flags = kFlagNone;
  uint16_t payload_len = 0;
};

struct FrameView {
  FrameHeader header{};
  const char *payload = nullptr;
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

inline bool IsValidFrameType(uint8_t value) noexcept {
  return value >= static_cast<uint8_t>(FrameType::Open) &&
         value <= static_cast<uint8_t>(FrameType::WindowUpdate);
}

inline const char *FrameTypeName(FrameType type) noexcept {
  switch (type) {
  case FrameType::Open: return "open";
  case FrameType::Opened: return "opened";
  case FrameType::Exec: return "exec";
  case FrameType::Stdin: return "stdin";
  case FrameType::Stdout: return "stdout";
  case FrameType::Stderr: return "stderr";
  case FrameType::Resize: return "resize";
  case FrameType::Signal: return "signal";
  case FrameType::Exit: return "exit";
  case FrameType::Close: return "close";
  case FrameType::Error: return "error";
  case FrameType::WindowUpdate: return "window_update";
  default: return "unknown";
  }
}

inline uint16_t ClampCols(int cols) noexcept {
  if (cols <= 0) return kDefaultCols;
  return static_cast<uint16_t>(std::min<int>(cols, kMaxCols));
}

inline uint16_t ClampRows(int rows) noexcept {
  if (rows <= 0) return kDefaultRows;
  return static_cast<uint16_t>(std::min<int>(rows, kMaxRows));
}

inline bool IsValidSignalName(std::string_view sig) noexcept {
  return sig == "SIGINT" || sig == "SIGTERM" || sig == "SIGHUP" ||
         sig == "SIGKILL" || sig == "SIGQUIT" || sig == "EOF";
}

inline bool IsValidTermValue(std::string_view term) noexcept {
  if (term.empty() || term.size() > 64) return false;
  for (unsigned char c : term) {
    if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '+' || c == '/'))
      return false;
  }
  return true;
}

inline std::vector<char> EncodeFrame(FrameType type, uint32_t session_id,
                                     uint16_t flags,
                                     const char *payload = nullptr,
                                     std::size_t payload_size = 0) {
  if (payload_size > kMaxPayloadBytes) return {};
  if (payload_size > 0 && !payload) return {};
  std::vector<char> out(kFrameHeaderSize + payload_size);
  out[0] = static_cast<char>(kMagic0);
  out[1] = static_cast<char>(kMagic1);
  out[2] = static_cast<char>(kProtocolVersion);
  out[3] = static_cast<char>(static_cast<uint8_t>(type));
  out[4] = static_cast<char>((session_id >> 24) & 0xFF);
  out[5] = static_cast<char>((session_id >> 16) & 0xFF);
  out[6] = static_cast<char>((session_id >> 8) & 0xFF);
  out[7] = static_cast<char>(session_id & 0xFF);
  out[8] = static_cast<char>((flags >> 8) & 0xFF);
  out[9] = static_cast<char>(flags & 0xFF);
  const uint16_t len = static_cast<uint16_t>(payload_size);
  out[10] = static_cast<char>((len >> 8) & 0xFF);
  out[11] = static_cast<char>(len & 0xFF);
  if (payload_size > 0) {
    std::memcpy(out.data() + kFrameHeaderSize, payload, payload_size);
  }
  return out;
}

inline bool DecodeFrame(const char *data, std::size_t size, FrameView *output) {
  if (!data || !output || size < kFrameHeaderSize) return false;
  const auto *u = reinterpret_cast<const uint8_t *>(data);
  if (u[0] != kMagic0 || u[1] != kMagic1 || u[2] != kProtocolVersion) return false;
  if (!IsValidFrameType(u[3])) return false;
  const uint32_t sid = (uint32_t(u[4]) << 24) | (uint32_t(u[5]) << 16) |
                       (uint32_t(u[6]) << 8) | uint32_t(u[7]);
  const uint16_t flags = (uint16_t(u[8]) << 8) | uint16_t(u[9]);
  const uint16_t len = (uint16_t(u[10]) << 8) | uint16_t(u[11]);
  if (len > kMaxPayloadBytes || size != kFrameHeaderSize + len) return false;
  output->header.version = u[2];
  output->header.type = static_cast<FrameType>(u[3]);
  output->header.session_id = sid;
  output->header.flags = flags;
  output->header.payload_len = len;
  output->payload = len > 0 ? (data + kFrameHeaderSize) : nullptr;
  output->payload_size = len;
  return true;
}

namespace detail {
inline std::vector<char> EncodeJsonFrame(FrameType type, uint32_t session_id,
                                         const nlohmann::json &j) {
  const std::string body = j.dump();
  return EncodeFrame(type, session_id, kFlagNone, body.data(), body.size());
}
inline bool ParseJsonPayload(const FrameView &frame, FrameType expected,
                             nlohmann::json *out) {
  if (!out || frame.header.type != expected || !frame.payload ||
      frame.payload_size == 0)
    return false;
  auto parsed = nlohmann::json::parse(
      frame.payload, frame.payload + frame.payload_size, nullptr, false);
  if (!parsed.is_object()) return false;
  *out = std::move(parsed);
  return true;
}
} // namespace detail

inline std::vector<char> EncodeOpen(uint32_t session_id, const OpenRequest &r) {
  return detail::EncodeJsonFrame(
      FrameType::Open, session_id,
      {{"shell", r.shell},
       {"cwd", r.cwd},
       {"term", r.term},
       {"cols", r.cols},
       {"rows", r.rows},
       {"login", r.login}});
}
inline bool DecodeOpen(const FrameView &frame, OpenRequest *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::Open, &j)) return false;
  out->shell = j.value("shell", std::string{});
  out->cwd = j.value("cwd", std::string{});
  out->term = j.value("term", std::string("xterm-256color"));
  out->cols = ClampCols(j.value("cols", int(kDefaultCols)));
  out->rows = ClampRows(j.value("rows", int(kDefaultRows)));
  out->login = j.value("login", true);
  return true;
}
inline std::vector<char> EncodeOpened(uint32_t session_id, const OpenedResponse &r) {
  return detail::EncodeJsonFrame(
      FrameType::Opened, session_id,
      {{"shell", r.shell},
       {"shell_path", r.shell_path},
       {"pid", r.pid},
       {"platform", r.platform},
       {"pty", r.pty},
       {"cols", r.cols},
       {"rows", r.rows}});
}
inline bool DecodeOpened(const FrameView &frame, OpenedResponse *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::Opened, &j)) return false;
  out->shell = j.value("shell", std::string{});
  out->shell_path = j.value("shell_path", std::string{});
  out->pid = j.value("pid", uint32_t{0});
  out->platform = j.value("platform", std::string{});
  out->pty = j.value("pty", true);
  out->cols = ClampCols(j.value("cols", int(kDefaultCols)));
  out->rows = ClampRows(j.value("rows", int(kDefaultRows)));
  return true;
}
inline std::vector<char> EncodeExec(uint32_t session_id, const ExecRequest &r) {
  return detail::EncodeJsonFrame(
      FrameType::Exec, session_id,
      {{"command", r.command},
       {"args", r.args},
       {"shell", r.shell},
       {"cwd", r.cwd},
       {"timeout_sec", r.timeout_sec}});
}
inline bool DecodeExec(const FrameView &frame, ExecRequest *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::Exec, &j)) return false;
  out->command = j.value("command", std::string{});
  out->args.clear();
  if (j.contains("args") && j["args"].is_array()) {
    for (const auto &item : j["args"]) {
      if (!item.is_string()) return false;
      out->args.push_back(item.get<std::string>());
    }
  }
  out->shell = j.value("shell", std::string{});
  out->cwd = j.value("cwd", std::string{});
  out->timeout_sec = j.value("timeout_sec", uint32_t{0});
  return !out->command.empty();
}
inline std::vector<char> EncodeStdin(uint32_t session_id, const char *data,
                                     std::size_t size, bool eof = false) {
  return EncodeFrame(FrameType::Stdin, session_id, eof ? kFlagEof : kFlagNone,
                     data, size);
}
inline std::vector<char> EncodeStdout(uint32_t session_id, const char *data,
                                      std::size_t size, bool eof = false) {
  return EncodeFrame(FrameType::Stdout, session_id, eof ? kFlagEof : kFlagNone,
                     data, size);
}
inline std::vector<char> EncodeStderr(uint32_t session_id, const char *data,
                                      std::size_t size, bool eof = false) {
  return EncodeFrame(FrameType::Stderr, session_id, eof ? kFlagEof : kFlagNone,
                     data, size);
}
inline std::vector<char> EncodeResize(uint32_t session_id, uint16_t cols,
                                      uint16_t rows) {
  return detail::EncodeJsonFrame(FrameType::Resize, session_id,
                                 {{"cols", cols}, {"rows", rows}});
}
inline bool DecodeResize(const FrameView &frame, ResizeRequest *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::Resize, &j)) return false;
  out->cols = ClampCols(j.value("cols", int(kDefaultCols)));
  out->rows = ClampRows(j.value("rows", int(kDefaultRows)));
  return true;
}
inline std::vector<char> EncodeSignal(uint32_t session_id,
                                      std::string_view signal_name) {
  return detail::EncodeJsonFrame(FrameType::Signal, session_id,
                                 {{"signal", std::string(signal_name)}});
}
inline bool DecodeSignal(const FrameView &frame, SignalRequest *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::Signal, &j)) return false;
  out->signal = j.value("signal", std::string{});
  return IsValidSignalName(out->signal);
}
inline std::vector<char> EncodeExit(uint32_t session_id, const ExitEvent &ev) {
  return detail::EncodeJsonFrame(
      FrameType::Exit, session_id,
      {{"exit_code", ev.exit_code},
       {"signal", ev.signal},
       {"timed_out", ev.timed_out}});
}
inline bool DecodeExit(const FrameView &frame, ExitEvent *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::Exit, &j)) return false;
  out->exit_code = j.value("exit_code", 0);
  out->signal = j.value("signal", std::string{});
  out->timed_out = j.value("timed_out", false);
  return true;
}
inline std::vector<char> EncodeClose(uint32_t session_id,
                                     std::string_view reason = {}) {
  return detail::EncodeJsonFrame(FrameType::Close, session_id,
                                 {{"reason", std::string(reason)}});
}
inline bool DecodeClose(const FrameView &frame, CloseRequest *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::Close, &j)) return false;
  out->reason = j.value("reason", std::string{});
  return true;
}
inline std::vector<char> EncodeError(uint32_t session_id, std::string_view code,
                                     std::string_view message = {}) {
  return detail::EncodeJsonFrame(
      FrameType::Error, session_id,
      {{"code", std::string(code)}, {"message", std::string(message)}});
}
inline bool DecodeError(const FrameView &frame, ErrorEvent *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::Error, &j)) return false;
  out->code = j.value("code", std::string{});
  out->message = j.value("message", std::string{});
  return !out->code.empty();
}
inline std::vector<char> EncodeWindowUpdate(uint32_t session_id, uint32_t bytes) {
  return detail::EncodeJsonFrame(FrameType::WindowUpdate, session_id,
                                 {{"bytes", bytes}});
}
inline bool DecodeWindowUpdate(const FrameView &frame, WindowUpdateEvent *out) {
  nlohmann::json j;
  if (!out || !detail::ParseJsonPayload(frame, FrameType::WindowUpdate, &j))
    return false;
  out->bytes = j.value("bytes", uint32_t{0});
  return true;
}

} // namespace crossdesk::shell_protocol
#endif

#ifndef CROSSDESK_CLI_SHELL_CORE_ONLY
#include "terminal_io.h"
#include <controller_session.h>
#endif

namespace crossdesk::cli::shell {

inline constexpr int kSendWouldBlock = -3; // Matches MiniRtcSendWouldBlock
inline constexpr std::size_t kMaxTxQueueBytes = 2 * 1024 * 1024;
inline constexpr std::size_t kMaxCapturedOutputBytes = 16 * 1024 * 1024;
inline constexpr uint32_t kWindowUpdateThreshold =
    crossdesk::shell_protocol::kDefaultWindowBytes / 4; // 64 KiB

inline constexpr const char *kShellHelp = R"(crossdeck-cli shell <id|ip> [options]
crossdeck-cli connect <id|ip> [options]

Open an interactive native SSH-like remote login shell over encrypted P2P/Relay
(zero video capture/encoding overhead).

Options:
  --shell <name>           Preferred remote shell: bash|zsh|pwsh|powershell|cmd
  --cwd <dir>              Initial remote working directory
  --term <term>            TERM environment value (default: xterm-256color)
  --no-login               Do not start shell as a login shell
  --escape-char <c|none>   Local escape char after newline (default: ~; '~.' disconnects)
  --headless               Explicitly select headless native shell mode (for 'connect')
  --server <host>          Signaling server host (default: api.crossdesk.cn)
  --port <1..65535>        Signaling server port (default: 9099)
  --force-relay            Force TURN relay transport
  --proxy <url>            HTTP/SOCKS5 proxy URL
  --timeout <1..300>       Connection handshake timeout in seconds (default: 30)
  --log-dir <dir>          Directory for transport diagnostic logs
  --password-fd <fd|->     Read remote password from dedicated fd (3..1024) or stdin (-)
  -h, --help               Show this help message

Escape sequences (after Enter / newline):
  ~.   Disconnect immediately
  ~~   Send a literal '~'
Ctrl+C (0x03) is forwarded natively to the remote PTY.
)";

inline constexpr const char *kExecHelp = R"(crossdeck-cli exec <id|ip> [options] -- <cmd...>

Execute a single non-interactive command on a remote CrossDeck device without video.
Stdout is written to local stdout, stderr to local stderr, and remote exit_code is
returned verbatim.

Options:
  --shell <name>           Preferred remote shell: bash|zsh|pwsh|powershell|cmd
  --cwd <dir>              Remote working directory
  --timeout <1..3600>      Command execution timeout in seconds (0 = host default)
  --connect-timeout <sec>  Connection handshake timeout in seconds (default: 30, 1..300)
  --json                   Emit single JSON object: {stdout, stderr, exit_code, timed_out, elapsed_ms}
  --server <host>          Signaling server host (default: api.crossdesk.cn)
  --port <1..65535>        Signaling server port (default: 9099)
  --force-relay            Force TURN relay transport
  --proxy <url>            HTTP/SOCKS5 proxy URL
  --log-dir <dir>          Directory for transport diagnostic logs
  --password-fd <fd|->     Read remote password from dedicated fd (3..1024) or stdin (-)
  -h, --help               Show this help message
)";

struct ShellCliOptions {
  bool show_help = false;
  std::string target;
  std::string normalized_device_id;
  bool target_is_device_id = false;
  std::string shell;
  std::string cwd;
  std::string term = "xterm-256color";
  bool login = true;
  bool escape_enabled = true;
  char escape_char = '~';
  std::optional<std::string> server;
  std::optional<int> port;
  bool force_relay = false;
  std::optional<std::string> proxy;
  std::optional<int> timeout_sec;
  std::optional<std::string> log_dir;
  std::optional<int> password_fd;
  bool password_stdin = false;
};

struct ExecCliOptions {
  bool show_help = false;
  std::string target;
  std::string normalized_device_id;
  bool target_is_device_id = false;
  std::string shell;
  std::string cwd;
  uint32_t exec_timeout_sec = 0;
  std::optional<int> connect_timeout_sec;
  bool json_output = false;
  std::string command;
  std::vector<std::string> command_args;
  std::optional<std::string> server;
  std::optional<int> port;
  bool force_relay = false;
  std::optional<std::string> proxy;
  std::optional<std::string> log_dir;
  std::optional<int> password_fd;
  bool password_stdin = false;
};

inline bool TryNormalizeDeviceId(std::string_view input,
                                 std::string *normalized) {
  if (input.empty()) return false;
  std::string digits;
  digits.reserve(9);
  for (char c : input) {
    if (c >= '0' && c <= '9') {
      digits.push_back(c);
    } else if (c == ' ' || c == '-') {
      continue;
    } else {
      return false;
    }
  }
  if (digits.size() != 9) return false;
  if (normalized) *normalized = std::move(digits);
  return true;
}

inline int ParseIntRange(std::string_view text, int lo, int hi,
                         const char *name) {
  if (text.empty() || text.size() > 10)
    throw std::invalid_argument(std::string(name) + " out of range");
  int64_t val = 0;
  for (char c : text) {
    if (c < '0' || c > '9')
      throw std::invalid_argument(std::string(name) + " must be a non-negative integer");
    val = val * 10 + (c - '0');
    if (val > 2000000000LL)
      throw std::invalid_argument(std::string(name) + " out of range");
  }
  if (val < lo || val > hi)
    throw std::invalid_argument(std::string(name) + " out of range");
  return static_cast<int>(val);
}

inline std::string ValidateShellChoice(std::string_view raw) {
  std::string lower;
  lower.reserve(raw.size());
  for (unsigned char c : raw)
    lower.push_back(static_cast<char>(std::tolower(c)));
  if (lower == "bash" || lower == "zsh" || lower == "sh" || lower == "fish" ||
      lower == "pwsh" || lower == "powershell" || lower == "cmd") {
    return lower;
  }
  throw std::invalid_argument(
      "--shell must be one of bash, zsh, sh, pwsh, powershell, cmd");
}

inline ShellCliOptions ParseShellArgs(const std::vector<std::string> &args) {
  ShellCliOptions opts{};
  bool positional_only = false;

  const auto next_val = [&](std::size_t &i, const char *flag) -> std::string {
    if (i + 1 >= args.size())
      throw std::invalid_argument(std::string("missing value for ") + flag);
    return args[++i];
  };

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string &arg = args[i];
    if (!positional_only && (arg == "-h" || arg == "--help")) {
      opts.show_help = true;
      return opts;
    }
    if (!positional_only && arg == "--") {
      positional_only = true;
      continue;
    }
    if (positional_only || arg.empty() || arg[0] != '-') {
      if (!opts.target.empty())
        throw std::invalid_argument("unexpected extra positional argument: " + arg);
      opts.target = arg;
      continue;
    }

    auto parse_flag = [&](const char *name, std::string &out) -> bool {
      const std::string_view sv(name);
      if (arg == sv) {
        out = next_val(i, name);
        return true;
      }
      if (arg.size() > sv.size() + 1 && arg.compare(0, sv.size(), name) == 0 &&
          arg[sv.size()] == '=') {
        out = arg.substr(sv.size() + 1);
        return true;
      }
      return false;
    };

    std::string val;
    if (arg == "--password" || arg.rfind("--password=", 0) == 0) {
      throw std::invalid_argument(
          "plaintext --password is forbidden; use --password-fd or "
          "CROSSDECK_PASSWORD");
    } else if (arg == "--headless") {
      // Explicit headless no-op
    } else if (arg == "--no-login") {
      opts.login = false;
    } else if (arg == "--force-relay") {
      opts.force_relay = true;
    } else if (parse_flag("--shell", val)) {
      opts.shell = ValidateShellChoice(val);
    } else if (parse_flag("--cwd", val)) {
      if (val.size() > 1024 || val.find('\0') != std::string::npos)
        throw std::invalid_argument("--cwd is invalid");
      opts.cwd = std::move(val);
    } else if (parse_flag("--term", val)) {
      if (!crossdesk::shell_protocol::IsValidTermValue(val))
        throw std::invalid_argument("--term contains invalid characters");
      opts.term = std::move(val);
    } else if (parse_flag("--escape-char", val)) {
      if (val == "none") {
        opts.escape_enabled = false;
      } else if (val.size() == 1 && static_cast<unsigned char>(val[0]) >= 32 &&
                 static_cast<unsigned char>(val[0]) < 127) {
        opts.escape_enabled = true;
        opts.escape_char = val[0];
      } else {
        throw std::invalid_argument(
            "--escape-char must be a single printable ASCII character or 'none'");
      }
    } else if (parse_flag("--server", val)) {
      opts.server = std::move(val);
    } else if (parse_flag("--port", val)) {
      opts.port = ParseIntRange(val, 1, 65535, "--port");
    } else if (parse_flag("--proxy", val)) {
      opts.proxy = std::move(val);
    } else if (parse_flag("--timeout", val)) {
      opts.timeout_sec = ParseIntRange(val, 1, 300, "--timeout");
    } else if (parse_flag("--log-dir", val)) {
      opts.log_dir = std::move(val);
    } else if (parse_flag("--password-fd", val)) {
      if (val == "-") {
        opts.password_stdin = true;
        opts.password_fd.reset();
      } else {
        opts.password_fd = ParseIntRange(val, 0, 1024, "--password-fd");
        opts.password_stdin = (*opts.password_fd == 0);
      }
    } else {
      throw std::invalid_argument("unknown shell option: " + arg);
    }
  }

  if (opts.target.empty())
    throw std::invalid_argument("shell target (<id|ip>) is required");
  std::string norm;
  if (TryNormalizeDeviceId(opts.target, &norm)) {
    opts.target_is_device_id = true;
    opts.normalized_device_id = std::move(norm);
  }
  return opts;
}

inline ExecCliOptions ParseExecArgs(const std::vector<std::string> &args) {
  ExecCliOptions opts{};
  bool in_command = false;

  const auto next_val = [&](std::size_t &i, const char *flag) -> std::string {
    if (i + 1 >= args.size())
      throw std::invalid_argument(std::string("missing value for ") + flag);
    return args[++i];
  };

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string &arg = args[i];
    if (in_command) {
      if (opts.command.empty())
        opts.command = arg;
      else
        opts.command_args.push_back(arg);
      continue;
    }
    if (arg == "-h" || arg == "--help") {
      opts.show_help = true;
      return opts;
    }
    if (arg == "--") {
      in_command = true;
      continue;
    }
    if (arg.empty() || arg[0] != '-') {
      if (opts.target.empty()) {
        opts.target = arg;
      } else {
        // First non-option after target begins the remote command (SSH-style)
        opts.command = arg;
        in_command = true;
      }
      continue;
    }

    auto parse_flag = [&](const char *name, std::string &out) -> bool {
      const std::string_view sv(name);
      if (arg == sv) {
        out = next_val(i, name);
        return true;
      }
      if (arg.size() > sv.size() + 1 && arg.compare(0, sv.size(), name) == 0 &&
          arg[sv.size()] == '=') {
        out = arg.substr(sv.size() + 1);
        return true;
      }
      return false;
    };

    std::string val;
    if (arg == "--password" || arg.rfind("--password=", 0) == 0) {
      throw std::invalid_argument(
          "plaintext --password is forbidden; use --password-fd or "
          "CROSSDECK_PASSWORD");
    } else if (arg == "--json") {
      opts.json_output = true;
    } else if (arg == "--force-relay") {
      opts.force_relay = true;
    } else if (parse_flag("--shell", val)) {
      opts.shell = ValidateShellChoice(val);
    } else if (parse_flag("--cwd", val)) {
      if (val.size() > 1024 || val.find('\0') != std::string::npos)
        throw std::invalid_argument("--cwd is invalid");
      opts.cwd = std::move(val);
    } else if (parse_flag("--timeout", val)) {
      opts.exec_timeout_sec = static_cast<uint32_t>(ParseIntRange(
          val, 1, int(crossdesk::shell_protocol::kMaxExecTimeoutSec),
          "--timeout"));
    } else if (parse_flag("--connect-timeout", val)) {
      opts.connect_timeout_sec =
          ParseIntRange(val, 1, 300, "--connect-timeout");
    } else if (parse_flag("--server", val)) {
      opts.server = std::move(val);
    } else if (parse_flag("--port", val)) {
      opts.port = ParseIntRange(val, 1, 65535, "--port");
    } else if (parse_flag("--proxy", val)) {
      opts.proxy = std::move(val);
    } else if (parse_flag("--log-dir", val)) {
      opts.log_dir = std::move(val);
    } else if (parse_flag("--password-fd", val)) {
      if (val == "-") {
        opts.password_stdin = true;
        opts.password_fd.reset();
      } else {
        opts.password_fd = ParseIntRange(val, 0, 1024, "--password-fd");
        opts.password_stdin = (*opts.password_fd == 0);
      }
    } else {
      throw std::invalid_argument("unknown exec option: " + arg);
    }
  }

  if (opts.target.empty())
    throw std::invalid_argument("exec target (<id|ip>) is required");
  if (opts.command.empty())
    throw std::invalid_argument("exec requires a command (use '-- <cmd...>')");
  std::string norm;
  if (TryNormalizeDeviceId(opts.target, &norm)) {
    opts.target_is_device_id = true;
    opts.normalized_device_id = std::move(norm);
  }
  return opts;
}

// OpenSSH-style local escape filter (default '~' after CR/LF).
// Ctrl+C (0x03) always passes straight through untouched.
class EscapeFilter {
public:
  EscapeFilter(bool enabled, char escape_char)
      : enabled_(enabled), escape_char_(escape_char) {}

  struct Output {
    std::string forward;
    bool disconnect = false;
  };

  Output Process(std::string_view input) {
    Output out{};
    if (!enabled_) {
      out.forward.assign(input.data(), input.size());
      return out;
    }
    out.forward.reserve(input.size());
    for (char c : input) {
      if (pending_escape_) {
        pending_escape_ = false;
        if (c == '.') {
          out.disconnect = true;
          return out;
        }
        if (c == escape_char_) {
          out.forward.push_back(escape_char_);
          at_bol_ = false;
          continue;
        }
        out.forward.push_back(escape_char_);
        out.forward.push_back(c);
        at_bol_ = (c == '\r' || c == '\n');
        continue;
      }
      if (at_bol_ && c == escape_char_) {
        pending_escape_ = true;
        continue;
      }
      out.forward.push_back(c);
      at_bol_ = (c == '\r' || c == '\n');
    }
    return out;
  }

  std::string FlushPending() {
    if (!pending_escape_) return {};
    pending_escape_ = false;
    return std::string(1, escape_char_);
  }

private:
  bool enabled_ = true;
  char escape_char_ = '~';
  bool at_bol_ = true;
  bool pending_escape_ = false;
};

inline std::string FormatShellError(const std::string &code,
                                    const std::string &message) {
  using namespace crossdesk::shell_protocol;
  if (code == kErrorDisabled) {
    return "remote shell is disabled on host (enable in CrossDeck Settings or "
           "run 'crossdeck --device-set-remote-shell enabled')";
  }
  if (code == kErrorLocalSystemForbidden) {
    return "remote host refused shell: running as Windows LocalSystem is forbidden";
  }
  if (code == kErrorDenied || code == kErrorPromptRequired) {
    return message.empty() ? "remote shell access was denied by remote host"
                           : ("remote shell denied: " + message);
  }
  if (code == kErrorLimitExceeded) {
    return "remote host reached maximum concurrent shell sessions";
  }
  if (!message.empty())
    return code + ": " + message;
  return code.empty() ? "remote shell error" : code;
}

// Client-side shell framing, backpressure retry, and window-update engine.
// Decoupled from ControllerSession for deterministic unit testing.
class ShellClientEngine {
public:
  using SendFn = std::function<int(const uint8_t *, std::size_t)>;
  using OutputFn = std::function<void(const char *, std::size_t)>;

  explicit ShellClientEngine(uint32_t session_id, SendFn send_fn)
      : session_id_(session_id), send_fn_(std::move(send_fn)) {}

  void SetStdoutCallback(OutputFn cb) {
    std::lock_guard lock(state_mutex_);
    stdout_cb_ = std::move(cb);
  }

  void SetStderrCallback(OutputFn cb) {
    std::lock_guard lock(state_mutex_);
    stderr_cb_ = std::move(cb);
  }

  bool SendOpen(const crossdesk::shell_protocol::OpenRequest &req) {
    return EnqueueFrame(crossdesk::shell_protocol::EncodeOpen(session_id_, req));
  }

  bool SendExec(const crossdesk::shell_protocol::ExecRequest &req) {
    return EnqueueFrame(crossdesk::shell_protocol::EncodeExec(session_id_, req));
  }

  bool SendStdin(const char *data, std::size_t size, bool eof = false) {
    using namespace crossdesk::shell_protocol;
    if (size == 0) {
      if (eof)
        return EnqueueFrame(EncodeStdin(session_id_, nullptr, 0, true));
      return true;
    }
    std::size_t offset = 0;
    while (offset < size) {
      const std::size_t chunk = std::min(size - offset, kMaxPayloadBytes);
      const bool last = (offset + chunk == size);
      if (!EnqueueFrame(EncodeStdin(session_id_, data + offset, chunk,
                                    eof && last))) {
        return false;
      }
      offset += chunk;
    }
    return true;
  }

  bool SendResize(uint16_t cols, uint16_t rows) {
    using namespace crossdesk::shell_protocol;
    return EnqueueFrame(
        EncodeResize(session_id_, ClampCols(cols), ClampRows(rows)));
  }

  bool SendSignal(std::string_view sig) {
    return EnqueueFrame(
        crossdesk::shell_protocol::EncodeSignal(session_id_, sig));
  }

  bool SendClose(std::string_view reason = {}) {
    return EnqueueFrame(
        crossdesk::shell_protocol::EncodeClose(session_id_, reason));
  }

  // Drains queued frames; stops cleanly on MiniRtcSendWouldBlock (-3) without
  // losing bytes. Returns true if queue is empty, false if still pending.
  bool FlushTx() {
    std::lock_guard lock(tx_mutex_);
    while (!tx_queue_.empty()) {
      const auto &front = tx_queue_.front();
      const int rc = send_fn_
                         ? send_fn_(reinterpret_cast<const uint8_t *>(front.data()),
                                    front.size())
                         : -1;
      if (rc == 0) {
        tx_queued_bytes_ -= front.size();
        tx_queue_.pop_front();
        ++frames_sent_;
      } else if (rc == kSendWouldBlock) {
        ++would_block_count_;
        return false;
      } else {
        tx_failed_ = true;
        return false;
      }
    }
    return true;
  }

  bool HasPendingTx() const {
    std::lock_guard lock(tx_mutex_);
    return !tx_queue_.empty();
  }

  uint64_t WouldBlockCount() const {
    std::lock_guard lock(tx_mutex_);
    return would_block_count_;
  }

  uint64_t FramesSent() const {
    std::lock_guard lock(tx_mutex_);
    return frames_sent_;
  }

  void AcknowledgeConsumed(std::size_t bytes) {
    if (bytes == 0) return;
    uint32_t to_ack = 0;
    {
      std::lock_guard lock(state_mutex_);
      rx_unacked_bytes_ += static_cast<uint64_t>(bytes);
      if (rx_unacked_bytes_ >= kWindowUpdateThreshold) {
        to_ack = static_cast<uint32_t>(
            std::min<uint64_t>(rx_unacked_bytes_, UINT32_MAX));
        rx_unacked_bytes_ -= to_ack;
      }
    }
    if (to_ack > 0) {
      EnqueueFrame(
          crossdesk::shell_protocol::EncodeWindowUpdate(session_id_, to_ack));
    }
  }

  void OnReceiveFrame(const uint8_t *data, std::size_t size) {
    using namespace crossdesk::shell_protocol;
    FrameView fv{};
    if (!DecodeFrame(reinterpret_cast<const char *>(data), size, &fv))
      return;
    if (fv.header.session_id != session_id_)
      return;

    OutputFn out_cb;
    std::string chunk;
    bool need_ack = false;
    std::size_t ack_bytes = 0;

    {
      std::lock_guard lock(state_mutex_);
      ++frames_received_;
      switch (fv.header.type) {
      case FrameType::Opened: {
        OpenedResponse resp{};
        if (DecodeOpened(fv, &resp)) {
          opened_ = true;
          opened_info_ = std::move(resp);
        }
        break;
      }
      case FrameType::Stdout: {
        if (fv.payload && fv.payload_size > 0) {
          stdout_bytes_ += fv.payload_size;
          if (stdout_cb_) {
            out_cb = stdout_cb_;
            chunk.assign(fv.payload, fv.payload_size);
          } else if (captured_stdout_.size() < kMaxCapturedOutputBytes) {
            const std::size_t keep = std::min(
                fv.payload_size,
                kMaxCapturedOutputBytes - captured_stdout_.size());
            captured_stdout_.append(fv.payload, keep);
          }
          need_ack = true;
          ack_bytes = fv.payload_size;
        }
        if (fv.header.flags & kFlagEof)
          stdout_eof_ = true;
        break;
      }
      case FrameType::Stderr: {
        if (fv.payload && fv.payload_size > 0) {
          stderr_bytes_ += fv.payload_size;
          if (stderr_cb_) {
            out_cb = stderr_cb_;
            chunk.assign(fv.payload, fv.payload_size);
          } else if (captured_stderr_.size() < kMaxCapturedOutputBytes) {
            const std::size_t keep = std::min(
                fv.payload_size,
                kMaxCapturedOutputBytes - captured_stderr_.size());
            captured_stderr_.append(fv.payload, keep);
          }
          need_ack = true;
          ack_bytes = fv.payload_size;
        }
        if (fv.header.flags & kFlagEof)
          stderr_eof_ = true;
        break;
      }
      case FrameType::Exit: {
        ExitEvent ev{};
        if (DecodeExit(fv, &ev)) {
          exited_ = true;
          exit_event_ = std::move(ev);
        }
        break;
      }
      case FrameType::Close: {
        CloseRequest cr{};
        if (DecodeClose(fv, &cr)) {
          closed_ = true;
          close_reason_ = std::move(cr.reason);
        }
        break;
      }
      case FrameType::Error: {
        ErrorEvent ee{};
        if (DecodeError(fv, &ee)) {
          has_error_ = true;
          error_event_ = std::move(ee);
        }
        break;
      }
      case FrameType::WindowUpdate: {
        WindowUpdateEvent wu{};
        if (DecodeWindowUpdate(fv, &wu)) {
          peer_window_credits_ += wu.bytes;
        }
        break;
      }
      default:
        break;
      }
    }

    if (out_cb && !chunk.empty()) {
      out_cb(chunk.data(), chunk.size());
    }
    if (need_ack && ack_bytes > 0) {
      AcknowledgeConsumed(ack_bytes);
    }
    cv_.notify_all();
  }

  bool WaitForOpened(std::chrono::milliseconds timeout,
                     const std::atomic<int> *cancel_flag = nullptr,
                     std::function<bool()> pump = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      FlushTx();
      if (pump && !pump()) return false;
      if (cancel_flag && cancel_flag->load(std::memory_order_relaxed) != 0)
        return false;
      std::unique_lock lock(state_mutex_);
      if (opened_) return true;
      if (has_error_ || exited_ || closed_) return false;
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) return false;
      const auto rem =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      cv_.wait_for(lock, std::min(rem, std::chrono::milliseconds(10)), [&] {
        return opened_ || has_error_ || exited_ || closed_;
      });
    }
  }

  bool IsOpened() const {
    std::lock_guard lock(state_mutex_);
    return opened_;
  }
  bool HasExited() const {
    std::lock_guard lock(state_mutex_);
    return exited_;
  }
  bool HasError() const {
    std::lock_guard lock(state_mutex_);
    return has_error_;
  }
  bool IsClosed() const {
    std::lock_guard lock(state_mutex_);
    return closed_;
  }
  bool IsDone() const {
    std::lock_guard lock(state_mutex_);
    return exited_ || has_error_ || closed_;
  }
  crossdesk::shell_protocol::OpenedResponse OpenedInfo() const {
    std::lock_guard lock(state_mutex_);
    return opened_info_;
  }
  crossdesk::shell_protocol::ExitEvent ExitInfo() const {
    std::lock_guard lock(state_mutex_);
    return exit_event_;
  }
  crossdesk::shell_protocol::ErrorEvent ErrorInfo() const {
    std::lock_guard lock(state_mutex_);
    return error_event_;
  }
  std::string CapturedStdout() const {
    std::lock_guard lock(state_mutex_);
    return captured_stdout_;
  }
  std::string CapturedStderr() const {
    std::lock_guard lock(state_mutex_);
    return captured_stderr_;
  }
  uint64_t PeerWindowCredits() const {
    std::lock_guard lock(state_mutex_);
    return peer_window_credits_;
  }

  void WaitEvent(std::chrono::milliseconds timeout) {
    std::unique_lock lock(state_mutex_);
    cv_.wait_for(lock, timeout, [&] { return exited_ || has_error_ || closed_; });
  }

private:
  bool EnqueueFrame(std::vector<char> frame) {
    if (frame.empty()) return false;
    {
      std::lock_guard lock(tx_mutex_);
      if (tx_queued_bytes_ + frame.size() > kMaxTxQueueBytes)
        return false;
      tx_queued_bytes_ += frame.size();
      tx_queue_.push_back(std::move(frame));
    }
    FlushTx();
    return true;
  }

  uint32_t session_id_ = 1;
  SendFn send_fn_;

  mutable std::mutex tx_mutex_;
  std::deque<std::vector<char>> tx_queue_;
  std::size_t tx_queued_bytes_ = 0;
  uint64_t frames_sent_ = 0;
  uint64_t would_block_count_ = 0;
  bool tx_failed_ = false;

  mutable std::mutex state_mutex_;
  std::condition_variable cv_;
  OutputFn stdout_cb_;
  OutputFn stderr_cb_;
  bool opened_ = false;
  crossdesk::shell_protocol::OpenedResponse opened_info_{};
  bool exited_ = false;
  crossdesk::shell_protocol::ExitEvent exit_event_{};
  bool has_error_ = false;
  crossdesk::shell_protocol::ErrorEvent error_event_{};
  bool closed_ = false;
  std::string close_reason_;
  bool stdout_eof_ = false;
  bool stderr_eof_ = false;
  std::string captured_stdout_;
  std::string captured_stderr_;
  uint64_t stdout_bytes_ = 0;
  uint64_t stderr_bytes_ = 0;
  uint64_t frames_received_ = 0;
  uint64_t rx_unacked_bytes_ = 0;
  uint64_t peer_window_credits_ = 0;
};

// Cross-platform RAII native TTY guard for interactive SSH-like shell sessions.
// POSIX: tcgetattr/cfmakeraw/tcsetattr + SIGWINCH atomic flag + TIOCGWINSZ.
// Windows: SetConsoleMode (ENABLE_VIRTUAL_TERMINAL_INPUT/PROCESSING,
//          ENABLE_WINDOW_INPUT, disabling LINE/ECHO/PROCESSED input) +
//          WINDOW_BUFFER_SIZE_EVENT resize sync.
struct ShellWindowSize {
  uint16_t cols = crossdesk::shell_protocol::kDefaultCols;
  uint16_t rows = crossdesk::shell_protocol::kDefaultRows;
};

#ifndef _WIN32
namespace detail {
inline std::atomic<int> &SigwinchCounter() noexcept {
  static std::atomic<int> counter{0};
  return counter;
}
inline void ShellSigwinchHandler(int) noexcept {
  SigwinchCounter().fetch_add(1, std::memory_order_relaxed);
}
} // namespace detail
#endif

inline ShellWindowSize QueryShellWindowSize(int fd) noexcept {
  ShellWindowSize size{};
#ifdef _WIN32
  HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  CONSOLE_SCREEN_BUFFER_INFO info{};
  if (h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &info)) {
    const int cols = info.srWindow.Right - info.srWindow.Left + 1;
    const int rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    size.cols = crossdesk::shell_protocol::ClampCols(cols);
    size.rows = crossdesk::shell_protocol::ClampRows(rows);
  }
#else
  struct winsize ws {};
  if (fd >= 0 && ::ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 &&
      ws.ws_row > 0) {
    size.cols = crossdesk::shell_protocol::ClampCols(ws.ws_col);
    size.rows = crossdesk::shell_protocol::ClampRows(ws.ws_row);
  }
#endif
  return size;
}

class ShellTtyGuard {
public:
  ShellTtyGuard(int input_fd, int output_fd)
      : input_fd_(input_fd), output_fd_(output_fd) {
#ifdef _WIN32
    in_handle_ = reinterpret_cast<HANDLE>(_get_osfhandle(input_fd));
    out_handle_ = reinterpret_cast<HANDLE>(_get_osfhandle(output_fd));
    if (in_handle_ != INVALID_HANDLE_VALUE &&
        out_handle_ != INVALID_HANDLE_VALUE &&
        GetConsoleMode(in_handle_, &saved_in_mode_) &&
        GetConsoleMode(out_handle_, &saved_out_mode_)) {
      saved_in_cp_ = GetConsoleCP();
      saved_out_cp_ = GetConsoleOutputCP();
      DWORD in_mode =
          (saved_in_mode_ &
           ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) |
          ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT;
      DWORD out_mode = saved_out_mode_ | ENABLE_PROCESSED_OUTPUT |
                       ENABLE_VIRTUAL_TERMINAL_PROCESSING;
      if (SetConsoleMode(in_handle_, in_mode) &&
          SetConsoleMode(out_handle_, out_mode)) {
        SetConsoleCP(CP_UTF8);
        SetConsoleOutputCP(CP_UTF8);
        active_ = true;
      } else {
        SetConsoleMode(in_handle_, saved_in_mode_);
        SetConsoleMode(out_handle_, saved_out_mode_);
      }
    }
#else
    if (input_fd_ >= 0 && ::isatty(input_fd_)) {
      saved_flags_ = ::fcntl(input_fd_, F_GETFL);
      if (saved_flags_ >= 0 && ::tcgetattr(input_fd_, &saved_termios_) == 0) {
        struct termios raw = saved_termios_;
        ::cfmakeraw(&raw);
        if (::tcsetattr(input_fd_, TCSAFLUSH, &raw) == 0) {
          if (::fcntl(input_fd_, F_SETFL, saved_flags_ | O_NONBLOCK) == 0) {
            active_ = true;
            struct sigaction sa {};
            sa.sa_handler = detail::ShellSigwinchHandler;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = 0;
            if (::sigaction(SIGWINCH, &sa, &prev_sigwinch_) == 0) {
              sigwinch_installed_ = true;
            }
          } else {
            ::tcsetattr(input_fd_, TCSANOW, &saved_termios_);
          }
        }
      }
    }
#endif
  }

  ~ShellTtyGuard() { Restore(); }

  ShellTtyGuard(const ShellTtyGuard &) = delete;
  ShellTtyGuard &operator=(const ShellTtyGuard &) = delete;

  bool Active() const noexcept { return active_; }

  void Restore() noexcept {
    if (!active_) return;
    active_ = false;
#ifdef _WIN32
    SetConsoleMode(in_handle_, saved_in_mode_);
    SetConsoleMode(out_handle_, saved_out_mode_);
    SetConsoleCP(saved_in_cp_);
    SetConsoleOutputCP(saved_out_cp_);
#else
    if (sigwinch_installed_) {
      ::sigaction(SIGWINCH, &prev_sigwinch_, nullptr);
      sigwinch_installed_ = false;
    }
    ::tcsetattr(input_fd_, TCSANOW, &saved_termios_);
    if (saved_flags_ >= 0) {
      ::fcntl(input_fd_, F_SETFL, saved_flags_);
    }
#endif
  }

  bool ConsumeResize(ShellWindowSize *out_size) noexcept {
#ifdef _WIN32
    if (!pending_resize_) return false;
    pending_resize_ = false;
    if (out_size) *out_size = QueryShellWindowSize(output_fd_);
    return true;
#else
    if (detail::SigwinchCounter().exchange(0, std::memory_order_relaxed) <= 0)
      return false;
    if (out_size) *out_size = QueryShellWindowSize(output_fd_);
    return true;
#endif
  }

  // Reads available bytes from local TTY (or stdin pipe if non-TTY).
  // Returns: >0 bytes read, 0 on EOF, -1 on no data yet (EAGAIN/timeout).
  std::ptrdiff_t ReadInput(char *buf, std::size_t cap, int timeout_ms) {
#ifdef _WIN32
    if (active_) {
      if (win_buf_.empty()) {
        if (WaitForSingleObject(in_handle_, static_cast<DWORD>(timeout_ms)) ==
            WAIT_OBJECT_0) {
          INPUT_RECORD recs[64];
          DWORD nread = 0;
          if (ReadConsoleInputW(in_handle_, recs, 64, &nread)) {
            for (DWORD i = 0; i < nread; ++i) {
              if (recs[i].EventType == WINDOW_BUFFER_SIZE_EVENT) {
                pending_resize_ = true;
              } else if (recs[i].EventType == KEY_EVENT &&
                         recs[i].Event.KeyEvent.bKeyDown) {
                const wchar_t wc = recs[i].Event.KeyEvent.uChar.UnicodeChar;
                const WORD repeat = std::max<WORD>(1, std::min<WORD>(
                    recs[i].Event.KeyEvent.wRepeatCount, 64));
                for (WORD r = 0; r < repeat; ++r) {
                  AppendWideChar(wc);
                }
              }
            }
          }
        }
      }
      if (win_buf_.empty()) return -1;
      const std::size_t n = std::min(cap, win_buf_.size());
      std::memcpy(buf, win_buf_.data(), n);
      win_buf_.erase(0, n);
      return static_cast<std::ptrdiff_t>(n);
    }
    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(input_fd_));
    if (GetFileType(h) == FILE_TYPE_PIPE) {
      DWORD avail = 0;
      if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
        return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -1;
      }
      if (avail == 0) {
        Sleep(static_cast<DWORD>(std::max(1, timeout_ms)));
        return -1;
      }
      cap = std::min<std::size_t>(cap, avail);
    }
    DWORD got = 0;
    if (!ReadFile(h, buf, static_cast<DWORD>(std::min<std::size_t>(cap, 16384)),
                  &got, nullptr)) {
      return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -1;
    }
    return static_cast<std::ptrdiff_t>(got);
#else
    pollfd p{input_fd_, POLLIN, 0};
    const int pr = ::poll(&p, 1, timeout_ms);
    if (pr <= 0) return -1;
    if (p.revents & (POLLIN | POLLHUP | POLLERR)) {
      const auto n = ::read(input_fd_, buf, cap);
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return -1;
      return n;
    }
    return -1;
#endif
  }

private:
#ifdef _WIN32
  void AppendWideChar(wchar_t wc) {
    if (wc >= 0xD800 && wc <= 0xDBFF) {
      high_surrogate_ = wc;
      return;
    }
    std::wstring ws;
    if (wc >= 0xDC00 && wc <= 0xDFFF) {
      if (high_surrogate_) ws = {high_surrogate_, wc};
    } else if (wc != 0) {
      ws.push_back(wc);
    }
    high_surrogate_ = 0;
    if (ws.empty()) return;
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), int(ws.size()),
                                  nullptr, 0, nullptr, nullptr);
    if (len > 0) {
      const std::size_t prev = win_buf_.size();
      win_buf_.resize(prev + static_cast<std::size_t>(len));
      WideCharToMultiByte(CP_UTF8, 0, ws.data(), int(ws.size()),
                          win_buf_.data() + prev, len, nullptr, nullptr);
    }
  }
  HANDLE in_handle_ = INVALID_HANDLE_VALUE;
  HANDLE out_handle_ = INVALID_HANDLE_VALUE;
  DWORD saved_in_mode_ = 0;
  DWORD saved_out_mode_ = 0;
  UINT saved_in_cp_ = 0;
  UINT saved_out_cp_ = 0;
  bool pending_resize_ = false;
  wchar_t high_surrogate_ = 0;
  std::string win_buf_;
#else
  struct termios saved_termios_ {};
  int saved_flags_ = -1;
  struct sigaction prev_sigwinch_ {};
  bool sigwinch_installed_ = false;
#endif
  int input_fd_ = 0;
  int output_fd_ = 1;
  bool active_ = false;
};

#ifndef CROSSDESK_CLI_SHELL_CORE_ONLY

inline bool WriteAllShellFd(int fd, const char *data, std::size_t size) {
  std::size_t off = 0;
  while (off < size) {
    const auto n = Write(fd, data + off, size - off);
    if (n > 0) {
      off += static_cast<std::size_t>(n);
    } else if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    } else {
      return false;
    }
  }
  return true;
}

inline std::string ReadShellPasswordFd(int fd) {
  if (fd < 0 || fd > 1024)
    throw std::runtime_error("password-fd out of range");
  std::string secret;
  ScopedStringWipe wipe(secret);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline && !interrupted) {
    if (!WaitReadable(fd, 20)) continue;
    char c = 0;
    const auto n = Read(fd, &c, 1);
    if (n == 0) {
      wipe.Release();
      return secret;
    }
    if (n < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error("credential read failed");
    }
    if (c == '\n') {
      if (!secret.empty() && secret.back() == '\r') {
        secret.back() = '\0';
        secret.pop_back();
      }
      wipe.Release();
      return secret;
    }
    if (c == '\0' || secret.size() >= 256)
      throw std::runtime_error("invalid credentials");
    secret += c;
  }
  throw std::runtime_error("credential channel timeout");
}

inline std::string ResolveShellPassword(const std::optional<int> &password_fd,
                                        bool password_stdin) {
  if (password_stdin) return ReadShellPasswordFd(0);
  if (password_fd.has_value()) return ReadShellPasswordFd(*password_fd);
  for (const char *var : {"CROSSDECK_PASSWORD", "CROSSDESK_PASSWORD"}) {
    if (const char *v = std::getenv(var); v && *v) {
      std::string pw(v);
      ScopedStringWipe wipe(pw);
      if (pw.size() > 256 || pw.find('\0') != std::string::npos) {
        throw std::runtime_error(std::string(var) +
                                 " has invalid length or encoding");
      }
      wipe.Release();
      return pw;
    }
  }
  try {
    return Password();
  } catch (const std::exception &) {
    if (interrupted) throw std::runtime_error("password entry interrupted");
    throw std::runtime_error(
        "remote password required; provide --password-fd, CROSSDECK_PASSWORD, "
        "or an interactive terminal");
  }
}

struct IsolatedStdio {
  int out_fd = -1;
  int err_fd = -1;
  int log_fd = -1;

  explicit IsolatedStdio(const std::string &log_dir) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
    out_fd = Duplicate(1);
    err_fd = Duplicate(2);
    if (out_fd < 0 || err_fd < 0)
      throw std::runtime_error("cannot preserve stdio descriptors");
    log_fd = OpenLog(log_dir + "/client.log");
    if (log_fd >= 0) {
      Redirect(log_fd, 1);
      Redirect(log_fd, 2);
    } else {
      Redirect(2, 1);
    }
  }
  ~IsolatedStdio() {
    if (out_fd >= 0) {
      Redirect(out_fd, 1);
      Close(out_fd);
    }
    if (err_fd >= 0) {
      Redirect(err_fd, 2);
      Close(err_fd);
    }
    if (log_fd >= 0) Close(log_fd);
  }
  void WriteErrLine(const std::string &msg) const {
    const std::string line = msg + "\n";
    WriteAllShellFd(err_fd, line.data(), line.size());
  }
};

inline void ApplyCommonShellSessionOptions(
    SessionOptions &options, const std::optional<std::string> &server,
    const std::optional<int> &port, bool force_relay,
    const std::optional<std::string> &proxy,
    const std::optional<int> &timeout_sec,
    const std::optional<std::string> &log_dir) {
  if (server.has_value()) options.host = *server;
  if (port.has_value()) options.port = *port;
  if (force_relay) options.force_relay = true;
  if (timeout_sec.has_value())
    options.timeout = std::chrono::seconds(*timeout_sec);
  if (log_dir.has_value()) options.log_directory = *log_dir;
  if (proxy.has_value()) {
    char normalized[MiniRtcSignalingProxyCapacity]{};
    if (MiniRtcNormalizeNetworkProxy(proxy->data(), proxy->size(), normalized,
                                     sizeof(normalized)) != 0 ||
        !*normalized) {
      throw std::invalid_argument("invalid network proxy address");
    }
    options.network_proxy = normalized;
  }
  if (options.log_directory.empty()) options.log_directory = Logs();
  options.shell_only = true;
  options.tunnel_only = false;
  options.probe_mode = false;
  options.fps = 0;
}

inline int RunShellCommand(const std::vector<std::string> &args,
                           SessionOptions options) {
  ShellCliOptions opts = ParseShellArgs(args);
  if (opts.show_help) {
    std::cout << kShellHelp;
    return 0;
  }
  if (!opts.target_is_device_id) {
    std::cerr << "crossdeck-cli: headless shell currently requires a 9-digit "
                 "device ID (use 'crossdeck-cli connect <ip> --gui' for direct "
                 "LAN IP)\n";
    return 1;
  }

  ApplyCommonShellSessionOptions(options, opts.server, opts.port,
                                 opts.force_relay, opts.proxy, opts.timeout_sec,
                                 opts.log_dir);

  std::string password =
      ResolveShellPassword(opts.password_fd, opts.password_stdin);
  ScopedStringWipe pw_wipe(password);
  if (interrupted) return 130;

  IsolatedStdio stdio(options.log_directory);

  ControllerSession session;
  session.Connect(options, opts.normalized_device_id, std::move(password));
  SecureWipe(password);

  const auto handshake_timeout =
      std::chrono::duration_cast<std::chrono::milliseconds>(options.timeout);
  const bool got_info =
      session.WaitForHostInfo(handshake_timeout, &interrupted);
  if (interrupted) {
    session.Disconnect();
    return 130;
  }
  if (session.Finished() || !got_info) {
    const std::string err =
        !got_info && !session.Finished()
            ? "connection_timeout"
            : (session.Error().empty() ? "connection_failed" : session.Error());
    stdio.WriteErrLine("crossdeck-cli: shell connection failed: " +
                       SafeText(err));
    session.Disconnect();
    return 1;
  }
  if (!session.SupportsRemoteShell()) {
    stdio.WriteErrLine(
        "crossdeck-cli: remote host does not support native remote shell");
    session.Disconnect();
    return 1;
  }
  if (!session.RemoteShellAllowed()) {
    stdio.WriteErrLine(
        "crossdeck-cli: remote shell is disabled on the remote host");
    session.Disconnect();
    return 1;
  }

  const uint32_t session_id = 1;
  ShellClientEngine engine(
      session_id, [&session](const uint8_t *data, std::size_t size) -> int {
        return session.SendShellFrame(data, size);
      });

  engine.SetStdoutCallback([&stdio](const char *data, std::size_t size) {
    WriteAllShellFd(stdio.out_fd, data, size);
  });
  engine.SetStderrCallback([&stdio](const char *data, std::size_t size) {
    WriteAllShellFd(stdio.err_fd, data, size);
  });

  struct TeardownGuard {
    ControllerSession &session;
    ~TeardownGuard() {
      session.SetShellFrameCallback(nullptr);
      session.Disconnect();
    }
  } teardown{session};

  session.SetShellFrameCallback(
      [&engine](const uint8_t *data, std::size_t size) {
        engine.OnReceiveFrame(data, size);
      });

  const ShellWindowSize init_size = QueryShellWindowSize(stdio.out_fd);
  crossdesk::shell_protocol::OpenRequest open_req{};
  open_req.shell = opts.shell;
  open_req.cwd = opts.cwd;
  open_req.term = opts.term;
  open_req.cols = init_size.cols;
  open_req.rows = init_size.rows;
  open_req.login = opts.login;

  if (!engine.SendOpen(open_req)) {
    stdio.WriteErrLine("crossdeck-cli: failed to send shell open request");
    return 1;
  }

  const bool opened = engine.WaitForOpened(
      handshake_timeout, &interrupted, [&session]() -> bool {
        session.Tick();
        return !session.Finished();
      });
  if (!opened) {
    if (interrupted) return 130;
    if (engine.HasError()) {
      const auto err = engine.ErrorInfo();
      stdio.WriteErrLine("crossdeck-cli: " +
                         SafeText(FormatShellError(err.code, err.message)));
    } else if (session.Finished()) {
      stdio.WriteErrLine("crossdeck-cli: connection lost: " +
                         SafeText(session.Error()));
    } else {
      stdio.WriteErrLine("crossdeck-cli: timed out waiting for remote shell");
    }
    return 1;
  }

  // Enter raw mode (POSIX tcsetattr/cfmakeraw + SIGWINCH, or Windows VT mode).
  // RAII guarantees 100% terminal restoration on normal exit, error, or signal.
  ShellTtyGuard tty(0, stdio.out_fd);
  EscapeFilter escape_filter(tty.Active() && opts.escape_enabled,
                             opts.escape_char);
  ShellWindowSize last_size = init_size;
  bool local_eof = false;
  bool local_disconnect = false;
  std::array<char, 8192> read_buf{};

  while (!interrupted && !engine.IsDone() && !session.Finished()) {
    session.Tick();
    engine.FlushTx();

    ShellWindowSize next_size{};
    if (tty.ConsumeResize(&next_size) &&
        (next_size.cols != last_size.cols || next_size.rows != last_size.rows)) {
      last_size = next_size;
      engine.SendResize(next_size.cols, next_size.rows);
    }

    if (!local_eof) {
      const auto n = tty.ReadInput(read_buf.data(), read_buf.size(), 10);
      if (n > 0) {
        const auto filtered = escape_filter.Process(
            std::string_view(read_buf.data(), static_cast<std::size_t>(n)));
        if (!filtered.forward.empty()) {
          engine.SendStdin(filtered.forward.data(), filtered.forward.size(),
                           false);
        }
        if (filtered.disconnect) {
          local_disconnect = true;
          engine.SendClose("client_escape_disconnect");
          engine.FlushTx();
          break;
        }
      } else if (n == 0) {
        local_eof = true;
        const auto tail = escape_filter.FlushPending();
        if (!tail.empty()) {
          engine.SendStdin(tail.data(), tail.size(), true);
        } else {
          engine.SendStdin(nullptr, 0, true);
        }
      }
    } else {
      session.WaitForEvents(std::chrono::milliseconds(10));
    }
  }

  tty.Restore();

  if (local_disconnect) {
    stdio.WriteErrLine("Connection to " + opts.normalized_device_id + " closed.");
    return 0;
  }
  if (interrupted) {
    engine.SendClose("client_interrupted");
    engine.FlushTx();
    return 130;
  }
  if (engine.HasError()) {
    const auto err = engine.ErrorInfo();
    stdio.WriteErrLine("crossdeck-cli: " +
                       SafeText(FormatShellError(err.code, err.message)));
    return 1;
  }
  if (engine.HasExited()) {
    const auto ev = engine.ExitInfo();
    return ev.exit_code;
  }
  if (session.Finished() && !session.Error().empty()) {
    stdio.WriteErrLine("crossdeck-cli: remote shell disconnected: " +
                       SafeText(session.Error()));
    return 255;
  }
  return 0;
}

inline int RunExecCommand(const std::vector<std::string> &args,
                          SessionOptions options) {
  using nlohmann::json;
  using Clock = std::chrono::steady_clock;

  ExecCliOptions opts = ParseExecArgs(args);
  if (opts.show_help) {
    std::cout << kExecHelp;
    return 0;
  }
  if (!opts.target_is_device_id) {
    std::cerr << "crossdeck-cli: exec currently requires a 9-digit device ID\n";
    return 1;
  }

  ApplyCommonShellSessionOptions(options, opts.server, opts.port,
                                 opts.force_relay, opts.proxy,
                                 opts.connect_timeout_sec, opts.log_dir);

  std::string password =
      ResolveShellPassword(opts.password_fd, opts.password_stdin);
  ScopedStringWipe pw_wipe(password);
  if (interrupted) return 130;

  IsolatedStdio stdio(options.log_directory);

  ControllerSession session;
  session.Connect(options, opts.normalized_device_id, std::move(password));
  SecureWipe(password);

  const auto handshake_timeout =
      std::chrono::duration_cast<std::chrono::milliseconds>(options.timeout);
  const bool got_info =
      session.WaitForHostInfo(handshake_timeout, &interrupted);
  if (interrupted) {
    session.Disconnect();
    return 130;
  }
  if (session.Finished() || !got_info) {
    const std::string err =
        !got_info && !session.Finished()
            ? "connection_timeout"
            : (session.Error().empty() ? "connection_failed" : session.Error());
    stdio.WriteErrLine("crossdeck-cli: exec connection failed: " +
                       SafeText(err));
    session.Disconnect();
    return 1;
  }
  if (!session.SupportsRemoteShell() || !session.RemoteShellAllowed()) {
    stdio.WriteErrLine(
        !session.SupportsRemoteShell()
            ? "crossdeck-cli: remote host does not support remote exec"
            : "crossdeck-cli: remote shell/exec is disabled on the remote host");
    session.Disconnect();
    return 1;
  }

  const uint32_t session_id = 1;
  ShellClientEngine engine(
      session_id, [&session](const uint8_t *data, std::size_t size) -> int {
        return session.SendShellFrame(data, size);
      });

  if (!opts.json_output) {
    engine.SetStdoutCallback([&stdio](const char *data, std::size_t size) {
      WriteAllShellFd(stdio.out_fd, data, size);
    });
    engine.SetStderrCallback([&stdio](const char *data, std::size_t size) {
      WriteAllShellFd(stdio.err_fd, data, size);
    });
  }

  struct TeardownGuard {
    ControllerSession &session;
    ~TeardownGuard() {
      session.SetShellFrameCallback(nullptr);
      session.Disconnect();
    }
  } teardown{session};

  session.SetShellFrameCallback(
      [&engine](const uint8_t *data, std::size_t size) {
        engine.OnReceiveFrame(data, size);
      });

  crossdesk::shell_protocol::ExecRequest req{};
  req.command = opts.command;
  req.args = opts.command_args;
  req.shell = opts.shell;
  req.cwd = opts.cwd;
  req.timeout_sec = opts.exec_timeout_sec;

  const auto exec_started = Clock::now();
  if (!engine.SendExec(req)) {
    stdio.WriteErrLine("crossdeck-cli: failed to send exec request");
    return 1;
  }

  const auto local_deadline =
      opts.exec_timeout_sec > 0
          ? std::optional<Clock::time_point>(
                exec_started +
                std::chrono::seconds(opts.exec_timeout_sec + 5))
          : std::nullopt;
  bool local_timed_out = false;

  while (!interrupted && !engine.IsDone() && !session.Finished()) {
    session.Tick();
    engine.FlushTx();
    if (local_deadline.has_value() && Clock::now() >= *local_deadline) {
      local_timed_out = true;
      engine.SendSignal("SIGKILL");
      engine.SendClose("client_timeout");
      engine.FlushTx();
      break;
    }
    session.WaitForEvents(std::chrono::milliseconds(10));
  }

  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(Clock::now() - exec_started)
          .count();

  if (interrupted) {
    engine.SendSignal("SIGINT");
    engine.SendClose("client_interrupted");
    engine.FlushTx();
    return 130;
  }
  if (engine.HasError()) {
    const auto err = engine.ErrorInfo();
    if (opts.json_output) {
      const json out = {
          {"stdout", engine.CapturedStdout()},
          {"stderr", FormatShellError(err.code, err.message)},
          {"exit_code", 1},
          {"timed_out", false},
          {"elapsed_ms", elapsed_ms},
          {"error", err.code},
      };
      const std::string line =
          out.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
      WriteAllShellFd(stdio.out_fd, line.data(), line.size());
    } else {
      stdio.WriteErrLine("crossdeck-cli: " +
                         SafeText(FormatShellError(err.code, err.message)));
    }
    return 1;
  }

  const auto ev = engine.ExitInfo();
  const bool timed_out = ev.timed_out || local_timed_out;
  const int exit_code =
      timed_out && ev.exit_code == 0 ? 124 : ev.exit_code;

  if (opts.json_output) {
    json out = {
        {"stdout", engine.CapturedStdout()},
        {"stderr", engine.CapturedStderr()},
        {"exit_code", exit_code},
        {"timed_out", timed_out},
        {"elapsed_ms", elapsed_ms},
    };
    if (!ev.signal.empty()) out["signal"] = ev.signal;
    const std::string line =
        out.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    WriteAllShellFd(stdio.out_fd, line.data(), line.size());
  } else if (session.Finished() && !engine.HasExited()) {
    stdio.WriteErrLine("crossdeck-cli: remote exec disconnected: " +
                       SafeText(session.Error()));
    return 255;
  }
  return exit_code;
}

#endif // CROSSDESK_CLI_SHELL_CORE_ONLY

} // namespace crossdesk::cli::shell

#endif // _CROSSDECK_CLI_SHELL_COMMAND_H_
