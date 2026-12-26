/*
 * Copyright (c) 2026 by CrossDesk contributors, All Rights Reserved.
 */

#ifndef _CROSSDESK_CLI_TUNNEL_COMMAND_H_
#define _CROSSDESK_CLI_TUNNEL_COMMAND_H_

#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <port_forward_engine.h>
#include <port_forward_protocol.h>
#include "secure_wipe.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/select.h>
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
#include <cstdio>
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

#ifndef CROSSDESK_CLI_TUNNEL_CORE_ONLY
#include "terminal_io.h"
#include <controller_session.h>
#endif

namespace crossdesk::cli::tunnel {

inline constexpr const char *kTunnelHelp = R"(crossdeck-cli tunnel [options] -L <[bind_host:]local_port:remote_host:remote_port> [-L ...] <9-digit-device-id>
crossdeck-cli tunnel [options] --stdio <remote_host:remote_port> <9-digit-device-id>
crossdeck-cli tunnel [options] <9-digit-device-id> --stdio <remote_host:remote_port>

Headless TCP port forwarding and OpenSSH ProxyCommand tunnel (no video/audio stream).

Modes (mutually exclusive):
  -L <[bind_host:]local_port:remote_host:remote_port>
      Forward a local loopback TCP port to a remote target (repeatable).
      bind_host defaults to 127.0.0.1; only loopback addresses (127.0.0.1 or [::1]) are allowed.
      local_port=0 allocates an ephemeral port reported to stderr (or stdout with --json).
      Bracket IPv6 literals, e.g. -L 127.0.0.1:2222:[::1]:22 or -L [::1]:0:[::1]:22.
  --stdio <remote_host:remote_port>
      Relay raw TCP bytes between stdin/stdout and the remote target for OpenSSH ProxyCommand.
      Example (~/.ssh/config):
        Host remote-box
          ProxyCommand crossdeck-cli tunnel --stdio 127.0.0.1:%p 123456789

Options:
  --password <secret>    (Deprecated: exposes secret in process lists; prefer --password-fd or interactive TTY)
  --password-fd <fd>     Read remote password from dedicated file descriptor (3..1024)
  --server <host>        Signaling server host (default: api.crossdesk.cn)
  --port <1..65535>      Signaling server port (default: 9099)
  --force-relay          Force TURN relay transport
  --proxy <url>          HTTP/SOCKS5 proxy URL (or set CROSSDECK_NETWORK_PROXY / CROSSDESK_NETWORK_PROXY)
  --timeout <1..300>     Connection and handshake timeout in seconds (default: 30)
  --log-dir <dir>        Directory for transport diagnostic logs
  --json                 Emit structured NDJSON status lines (for -L mode)
  -h, --help             Show this help message
)";

struct ParsedEndpoint {
  std::string host;
  uint16_t port = 0;
};

struct ParsedForwardRule {
  std::string bind_host = "127.0.0.1";
  uint16_t local_port = 0;
  std::string remote_host;
  uint16_t remote_port = 0;
};

struct TunnelCliOptions {
  bool show_help = false;
  std::string peer;
  std::vector<ParsedForwardRule> local_forwards;
  std::optional<ParsedEndpoint> stdio_target;
  bool json_output = false;
  bool force_relay = false;
  std::optional<std::string> server;
  std::optional<int> port;
  std::optional<std::string> proxy;
  std::optional<std::string> log_dir;
  std::optional<int> timeout_seconds;
  std::optional<std::string> password;
  std::optional<int> password_fd;

  TunnelCliOptions() = default;
  TunnelCliOptions(const TunnelCliOptions &) = default;
  TunnelCliOptions &operator=(const TunnelCliOptions &) = default;
  TunnelCliOptions(TunnelCliOptions &&) noexcept = default;
  TunnelCliOptions &operator=(TunnelCliOptions &&) noexcept = default;
  ~TunnelCliOptions() {
    if (password.has_value()) {
      crossdesk::cli::SecureWipe(*password);
    }
  }
};

inline bool ScrubTunnelPasswordInArgv(int argc, char **argv,
                                      int start_index = 1) noexcept {
  bool scrubbed = false;
  if (!argv || argc <= start_index) return false;
  for (int i = start_index; i < argc; ++i) {
    if (!argv[i]) continue;
    const std::string_view arg(argv[i]);
    if (arg == "--") break;
    if (arg == "--password") {
      if (i + 1 < argc && argv[i + 1]) {
        crossdesk::cli::ScrubArgvBuffer(argv[i + 1], 0);
        scrubbed = true;
      }
      ++i;
    } else if (arg.rfind("--password=", 0) == 0) {
      crossdesk::cli::ScrubArgvBuffer(argv[i], 11);
      scrubbed = true;
    }
  }
  return scrubbed;
}

inline void ScrubTunnelPasswordArgs(std::vector<std::string> &args) noexcept {
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--") break;
    if (args[i] == "--password") {
      if (i + 1 < args.size()) {
        crossdesk::cli::SecureWipe(args[i + 1]);
      }
      ++i;
    } else if (args[i].rfind("--password=", 0) == 0) {
      if (args[i].size() > 11) {
        crossdesk::cli::SecureZeroMemoryBuffer(args[i].data() + 11,
                                               args[i].size() - 11);
      }
      args[i].resize(11);
    }
  }
}

inline std::string FormatEndpoint(std::string_view host, uint16_t port) {
  if (host.find(':') != std::string_view::npos) {
    return "[" + std::string(host) + "]:" + std::to_string(port);
  }
  return std::string(host) + ":" + std::to_string(port);
}

inline bool ParseStrictPort(std::string_view text, bool allow_zero,
                            uint16_t *out) {
  if (!out || text.empty() || text.size() > 5) return false;
  if (text.size() > 1 && text[0] == '0') return false;
  uint32_t value = 0;
  for (char ch : text) {
    if (ch < '0' || ch > '9') return false;
    value = value * 10u + static_cast<uint32_t>(ch - '0');
  }
  if (value > 65535u) return false;
  if (!allow_zero && value == 0u) return false;
  *out = static_cast<uint16_t>(value);
  return true;
}

inline bool SplitColonTokens(std::string_view spec,
                             std::vector<std::string_view> *tokens) {
  if (!tokens || spec.empty()) return false;
  tokens->clear();
  bool in_brackets = false;
  std::size_t token_start = 0;
  for (std::size_t i = 0; i < spec.size(); ++i) {
    const char ch = spec[i];
    if (ch == '[') {
      if (in_brackets || i != token_start) return false;
      in_brackets = true;
    } else if (ch == ']') {
      if (!in_brackets) return false;
      in_brackets = false;
      if (i + 1 < spec.size() && spec[i + 1] != ':') return false;
    } else if (ch == ':' && !in_brackets) {
      tokens->push_back(spec.substr(token_start, i - token_start));
      token_start = i + 1;
    }
  }
  if (in_brackets) return false;
  tokens->push_back(spec.substr(token_start));
  return true;
}

inline bool ParseRemoteHostToken(std::string_view token,
                                 std::string *out_host) {
  if (!out_host || token.empty()) return false;
  if (token.front() == '[') {
    if (token.size() < 4 || token.back() != ']') return false;
    const std::string_view inner = token.substr(1, token.size() - 2);
    if (inner.find(':') == std::string_view::npos) return false;
    crossdesk::port_forward::ParsedIp parsed{};
    if (!crossdesk::port_forward::ParseNumericIp(inner, &parsed)) return false;
    if (!crossdesk::port_forward::IsValidTargetHostSyntax(inner)) return false;
    *out_host = std::string(inner);
    return true;
  }
  if (token.find('[') != std::string_view::npos ||
      token.find(']') != std::string_view::npos ||
      token.find(':') != std::string_view::npos) {
    return false;
  }
  if (!crossdesk::port_forward::IsValidTargetHostSyntax(token)) return false;
  *out_host = std::string(token);
  return true;
}

inline bool ParseHostPort(std::string_view spec, ParsedEndpoint *out,
                          std::string *error = nullptr) {
  if (!out) return false;
  std::vector<std::string_view> tokens;
  if (!SplitColonTokens(spec, &tokens) || tokens.size() != 2) {
    if (error) {
      *error = "expected <remote_host:remote_port> (bracket IPv6 like [::1]:22)";
    }
    return false;
  }
  ParsedEndpoint parsed{};
  if (!ParseRemoteHostToken(tokens[0], &parsed.host)) {
    if (error) *error = "invalid remote host: " + std::string(tokens[0]);
    return false;
  }
  if (!ParseStrictPort(tokens[1], false, &parsed.port)) {
    if (error) *error = "invalid remote port (must be 1..65535): " + std::string(tokens[1]);
    return false;
  }
  *out = std::move(parsed);
  return true;
}

inline bool ParseForwardRuleSpec(std::string_view spec, ParsedForwardRule *out,
                                 std::string *error = nullptr) {
  if (!out) return false;
  std::vector<std::string_view> tokens;
  if (!SplitColonTokens(spec, &tokens) ||
      (tokens.size() != 3 && tokens.size() != 4)) {
    if (error) {
      *error = "expected <[bind_host:]local_port:remote_host:remote_port>";
    }
    return false;
  }

  ParsedForwardRule rule{};
  std::size_t idx = 0;
  if (tokens.size() == 4) {
    const std::string_view bind_tok = tokens[0];
    if (bind_tok.empty()) {
      if (error) {
        *error = "local bind host must not be empty; only loopback addresses "
                 "(127.0.0.1 or ::1) are allowed";
      }
      return false;
    }
    std::string canonical_bind;
    if (!crossdesk::port_forward::IsAllowedLocalBindHost(bind_tok,
                                                         &canonical_bind)) {
      if (error) {
        *error = "local bind host must be a loopback address (127.0.0.1 or ::1); "
                 "rejected: " +
                 std::string(bind_tok);
      }
      return false;
    }
    rule.bind_host = std::move(canonical_bind);
    idx = 1;
  } else {
    rule.bind_host = "127.0.0.1";
  }

  if (!ParseStrictPort(tokens[idx], true, &rule.local_port)) {
    if (error) {
      *error = "invalid local port (must be 0..65535): " +
               std::string(tokens[idx]);
    }
    return false;
  }
  if (!ParseRemoteHostToken(tokens[idx + 1], &rule.remote_host)) {
    if (error) {
      *error = "invalid remote host: " + std::string(tokens[idx + 1]);
    }
    return false;
  }
  if (!ParseStrictPort(tokens[idx + 2], false, &rule.remote_port)) {
    if (error) {
      *error = "invalid remote port (must be 1..65535): " +
               std::string(tokens[idx + 2]);
    }
    return false;
  }
  *out = std::move(rule);
  return true;
}

inline int ParseIntInRange(std::string_view text, int lo, int hi,
                           const char *name) {
  if (text.empty() || text.size() > 10) {
    throw std::invalid_argument(std::string(name) + " out of range");
  }
  std::size_t start = 0;
  bool negative = false;
  if (text[0] == '-') {
    negative = true;
    start = 1;
  }
  if (start >= text.size()) {
    throw std::invalid_argument(std::string(name) + " must be an integer");
  }
  int64_t value = 0;
  for (std::size_t i = start; i < text.size(); ++i) {
    if (text[i] < '0' || text[i] > '9') {
      throw std::invalid_argument(std::string(name) + " must be an integer");
    }
    value = value * 10 + (text[i] - '0');
    if (value > 2000000000LL) {
      throw std::invalid_argument(std::string(name) + " out of range");
    }
  }
  if (negative) value = -value;
  if (value < lo || value > hi) {
    throw std::invalid_argument(std::string(name) + " out of range");
  }
  return static_cast<int>(value);
}

inline bool IsValidPeerId(std::string_view peer) {
  return peer.size() == 9 &&
         peer.find_first_not_of("0123456789") == std::string_view::npos;
}

inline TunnelCliOptions ParseTunnelArgs(const std::vector<std::string> &args) {
  TunnelCliOptions opts{};
  bool positional_only = false;

  const auto next_value = [&](std::size_t &i, const char *flag) -> std::string {
    if (i + 1 >= args.size()) {
      throw std::invalid_argument(std::string("missing value for ") + flag);
    }
    return args[++i];
  };

  const auto add_forward_rule = [&](std::string_view spec) {
    if (opts.local_forwards.size() >= crossdesk::port_forward::kMaxStreamsPerSession) {
      throw std::invalid_argument("too many -L forwarding rules");
    }
    ParsedForwardRule rule{};
    std::string err;
    if (!ParseForwardRuleSpec(spec, &rule, &err)) {
      throw std::invalid_argument("invalid -L rule: " + err);
    }
    opts.local_forwards.push_back(std::move(rule));
  };

  const auto set_stdio_target = [&](std::string_view spec) {
    if (opts.stdio_target.has_value()) {
      throw std::invalid_argument("--stdio may only be specified once");
    }
    ParsedEndpoint endpoint{};
    std::string err;
    if (!ParseHostPort(spec, &endpoint, &err)) {
      throw std::invalid_argument("invalid --stdio target: " + err);
    }
    opts.stdio_target = std::move(endpoint);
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
      if (!opts.peer.empty()) {
        throw std::invalid_argument("unexpected extra positional argument: " + arg);
      }
      opts.peer = arg;
      continue;
    }

    if (arg == "-L" || arg == "--local-forward") {
      add_forward_rule(next_value(i, arg.c_str()));
    } else if (arg.size() > 2 && arg[0] == '-' && arg[1] == 'L') {
      add_forward_rule(std::string_view(arg).substr(2));
    } else if (arg.rfind("--local-forward=", 0) == 0) {
      add_forward_rule(std::string_view(arg).substr(16));
    } else if (arg == "--stdio") {
      set_stdio_target(next_value(i, "--stdio"));
    } else if (arg.rfind("--stdio=", 0) == 0) {
      set_stdio_target(std::string_view(arg).substr(8));
    } else if (arg == "--json") {
      opts.json_output = true;
    } else if (arg == "--force-relay") {
      opts.force_relay = true;
    } else if (arg == "--server") {
      opts.server = next_value(i, "--server");
    } else if (arg.rfind("--server=", 0) == 0) {
      opts.server = arg.substr(9);
    } else if (arg == "--port") {
      opts.port = ParseIntInRange(next_value(i, "--port"), 1, 65535, "--port");
    } else if (arg.rfind("--port=", 0) == 0) {
      opts.port = ParseIntInRange(std::string_view(arg).substr(7), 1, 65535, "--port");
    } else if (arg == "--proxy") {
      opts.proxy = next_value(i, "--proxy");
    } else if (arg.rfind("--proxy=", 0) == 0) {
      opts.proxy = arg.substr(8);
    } else if (arg == "--log-dir") {
      opts.log_dir = next_value(i, "--log-dir");
    } else if (arg.rfind("--log-dir=", 0) == 0) {
      opts.log_dir = arg.substr(10);
    } else if (arg == "--timeout") {
      opts.timeout_seconds =
          ParseIntInRange(next_value(i, "--timeout"), 1, 300, "--timeout");
    } else if (arg.rfind("--timeout=", 0) == 0) {
      opts.timeout_seconds = ParseIntInRange(std::string_view(arg).substr(10), 1,
                                             300, "--timeout");
    } else if (arg == "--password") {
      opts.password = next_value(i, "--password");
    } else if (arg.rfind("--password=", 0) == 0) {
      opts.password = arg.substr(11);
    } else if (arg == "--password-fd") {
      opts.password_fd = ParseIntInRange(next_value(i, "--password-fd"), 3,
                                         1024, "--password-fd");
    } else if (arg.rfind("--password-fd=", 0) == 0) {
      opts.password_fd = ParseIntInRange(std::string_view(arg).substr(14), 3,
                                         1024, "--password-fd");
    } else {
      throw std::invalid_argument("unsupported tunnel option: " + arg);
    }
  }

  if (opts.peer.empty()) {
    throw std::invalid_argument("device ID required (9 digits)");
  }
  if (!IsValidPeerId(opts.peer)) {
    throw std::invalid_argument("device ID must contain 9 digits");
  }
  if (opts.stdio_target.has_value() && !opts.local_forwards.empty()) {
    throw std::invalid_argument("--stdio and -L cannot be combined");
  }
  if (!opts.stdio_target.has_value() && opts.local_forwards.empty()) {
    throw std::invalid_argument(
        "tunnel requires either -L <[bind:]lport:rhost:rport> or --stdio <rhost:rport>");
  }
  if (opts.password.has_value() && opts.password_fd.has_value()) {
    throw std::invalid_argument("--password and --password-fd cannot be combined");
  }
  if (opts.password.has_value() &&
      (opts.password->size() > 256 ||
       opts.password->find('\0') != std::string::npos)) {
    throw std::invalid_argument("invalid password length or encoding");
  }
  return opts;
}

struct StdioBridgeResult {
  int exit_code = 0;
  crossdesk::port_forward::ErrorCode error =
      crossdesk::port_forward::ErrorCode::Ok;
  std::string message;
  uint64_t bytes_sent = 0;
  uint64_t bytes_received = 0;
};

namespace detail {

struct StdioBridgeState {
  std::mutex mutex;
  std::condition_variable open_cv;
  std::condition_variable tx_cv;
  std::condition_variable rx_cv;
  std::condition_variable main_cv;

  bool open_completed = false;
  crossdesk::port_forward::ErrorCode open_error =
      crossdesk::port_forward::ErrorCode::Ok;

  uint64_t writable_epoch = 0;

  std::deque<std::vector<char>> rx_queue;
  bool remote_eof = false;
  bool stream_closed = false;
  crossdesk::port_forward::ErrorCode close_error =
      crossdesk::port_forward::ErrorCode::Ok;

  bool local_eof = false;
  bool stdout_write_error = false;
  bool abort_io = false;
  bool session_lost = false;
  bool tx_thread_done = false;
  bool rx_thread_done = false;

  std::atomic<uint64_t> bytes_sent{0};
  std::atomic<uint64_t> bytes_received{0};

#ifndef _WIN32
  int wake_pipe[2] = {-1, -1};
#endif

  StdioBridgeState() {
#ifndef _WIN32
    if (::pipe(wake_pipe) == 0) {
      for (int fd : wake_pipe) {
        const int fl = ::fcntl(fd, F_GETFL);
        if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
      }
    } else {
      wake_pipe[0] = wake_pipe[1] = -1;
    }
#endif
  }

  ~StdioBridgeState() {
#ifndef _WIN32
    if (wake_pipe[0] >= 0) ::close(wake_pipe[0]);
    if (wake_pipe[1] >= 0) ::close(wake_pipe[1]);
#endif
  }

  void WakeStdin() {
#ifndef _WIN32
    if (wake_pipe[1] >= 0) {
      const char byte = 1;
      const ssize_t ignored = ::write(wake_pipe[1], &byte, 1);
      (void)ignored;
    }
#endif
  }
};

inline void EnsureBinaryStdioFd(int input_fd, int output_fd) {
#ifdef _WIN32
  if (input_fd == 0) {
    _setmode(_fileno(stdin), _O_BINARY);
  }
  if (input_fd >= 0) {
    _setmode(input_fd, _O_BINARY);
  }
  if (output_fd == 1) {
    _setmode(_fileno(stdout), _O_BINARY);
  }
  if (output_fd >= 0) {
    _setmode(output_fd, _O_BINARY);
  }
#else
  (void)input_fd;
  (void)output_fd;
#endif
}

inline bool WriteAllToFd(int output_fd, const char *data, std::size_t size,
                         const std::atomic<int> &cancel_flag) {
  if (output_fd < 0) return false;
#ifdef _WIN32
  (void)cancel_flag;
  HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(output_fd));
  if (h == INVALID_HANDLE_VALUE) return false;
  std::size_t offset = 0;
  while (offset < size) {
    const DWORD chunk = static_cast<DWORD>(
        std::min<std::size_t>(size - offset, static_cast<std::size_t>(65536)));
    DWORD written = 0;
    if (!WriteFile(h, data + offset, chunk, &written, nullptr)) {
      return false;
    }
    if (written == 0) return false;
    offset += static_cast<std::size_t>(written);
  }
  return true;
#else
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t written = ::write(output_fd, data + offset, size - offset);
    if (written > 0) {
      offset += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0) {
      if (errno == EINTR) {
        if (cancel_flag.load(std::memory_order_relaxed) != 0) return false;
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        if (cancel_flag.load(std::memory_order_relaxed) != 0) return false;
        pollfd p{output_fd, POLLOUT, 0};
        const int pr = ::poll(&p, 1, 50);
        if (pr < 0 && errno != EINTR) return false;
        if (pr > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
        continue;
      }
      return false;
    }
    return false;
  }
  return true;
#endif
}

inline std::ptrdiff_t ReadSomeFromFd(int input_fd, char *buf, std::size_t size,
                                     StdioBridgeState *state,
                                     const std::atomic<int> &cancel_flag) {
  if (input_fd < 0 || !buf || size == 0) {
    errno = EINVAL;
    return -1;
  }
#ifdef _WIN32
  HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(input_fd));
  if (h == INVALID_HANDLE_VALUE) {
    errno = EBADF;
    return -1;
  }
  const DWORD type = GetFileType(h);
  if (type == FILE_TYPE_PIPE) {
    while (true) {
      if (cancel_flag.load(std::memory_order_relaxed) != 0) {
        errno = EINTR;
        return -1;
      }
      {
        std::lock_guard lock(state->mutex);
        if (state->stream_closed || state->abort_io) {
          errno = EINTR;
          return -1;
        }
      }
      DWORD available = 0;
      if (!PeekNamedPipe(h, nullptr, 0, nullptr, &available, nullptr)) {
        const DWORD err = GetLastError();
        if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
          return 0;
        }
        errno = EIO;
        return -1;
      }
      if (available > 0) {
        const DWORD to_read = static_cast<DWORD>(std::min<std::size_t>(
            size, static_cast<std::size_t>(available)));
        DWORD got = 0;
        if (!ReadFile(h, buf, to_read, &got, nullptr)) {
          if (GetLastError() == ERROR_BROKEN_PIPE) return 0;
          errno = EIO;
          return -1;
        }
        return static_cast<std::ptrdiff_t>(got);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  if (type == FILE_TYPE_CHAR) {
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
      while (true) {
        if (cancel_flag.load(std::memory_order_relaxed) != 0) {
          errno = EINTR;
          return -1;
        }
        {
          std::lock_guard lock(state->mutex);
          if (state->stream_closed || state->abort_io) {
            errno = EINTR;
            return -1;
          }
        }
        const DWORD wr = WaitForSingleObject(h, 10);
        if (wr == WAIT_OBJECT_0) break;
        if (wr == WAIT_TIMEOUT) continue;
        errno = EIO;
        return -1;
      }
    }
  }
  DWORD got = 0;
  const DWORD to_read = static_cast<DWORD>(
      std::min<std::size_t>(size, static_cast<std::size_t>(65536)));
  if (!ReadFile(h, buf, to_read, &got, nullptr)) {
    const DWORD err = GetLastError();
    if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) return 0;
    errno = EIO;
    return -1;
  }
  return static_cast<std::ptrdiff_t>(got);
#else
  if (state->wake_pipe[0] >= 0) {
    pollfd fds[2] = {{input_fd, POLLIN, 0}, {state->wake_pipe[0], POLLIN, 0}};
    const int pr = ::poll(fds, 2, 50);
    if (pr == 0) {
      errno = EAGAIN;
      return -1;
    }
    if (pr < 0) {
      return -1;
    }
    if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
      char drain[64];
      while (::read(state->wake_pipe[0], drain, sizeof(drain)) > 0) {
      }
      errno = EINTR;
      return -1;
    }
    if (fds[0].revents & POLLNVAL) {
      if (input_fd >= 0 && input_fd < FD_SETSIZE &&
          state->wake_pipe[0] < FD_SETSIZE && ::fcntl(input_fd, F_GETFL) >= 0) {
        fd_set readers;
        FD_ZERO(&readers);
        FD_SET(input_fd, &readers);
        FD_SET(state->wake_pipe[0], &readers);
        timeval tv{0, 50000};
        const int max_fd = std::max(input_fd, state->wake_pipe[0]);
        const int sr = ::select(max_fd + 1, &readers, nullptr, nullptr, &tv);
        if (sr <= 0) {
          errno = (sr == 0) ? EAGAIN : errno;
          return -1;
        }
        if (FD_ISSET(state->wake_pipe[0], &readers)) {
          char drain[64];
          while (::read(state->wake_pipe[0], drain, sizeof(drain)) > 0) {
          }
          errno = EINTR;
          return -1;
        }
        if (FD_ISSET(input_fd, &readers)) {
          return static_cast<std::ptrdiff_t>(::read(input_fd, buf, size));
        }
      }
      errno = EBADF;
      return -1;
    }
    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      return static_cast<std::ptrdiff_t>(::read(input_fd, buf, size));
    }
    errno = EAGAIN;
    return -1;
  }
  (void)cancel_flag;
  return static_cast<std::ptrdiff_t>(::read(input_fd, buf, size));
#endif
}

}  // namespace detail

inline StdioBridgeResult RunStdioBridge(
    crossdesk::port_forward::PortForwardEngine &engine,
    const std::string &remote_host, uint16_t remote_port, int input_fd,
    int output_fd, const std::atomic<int> &cancel_flag,
    std::function<bool()> pump_session = nullptr,
    std::function<std::string()> session_error = nullptr,
    std::function<void()> on_remote_eof_close_output = nullptr,
    std::chrono::milliseconds open_timeout =
        std::chrono::milliseconds(crossdesk::port_forward::kDefaultConnectTimeoutMs + 5000)) {
  using namespace crossdesk::port_forward;

  detail::EnsureBinaryStdioFd(input_fd, output_fd);

  StdioBridgeResult result{};
  auto state = std::make_shared<detail::StdioBridgeState>();

  DirectStreamCallbacks callbacks{};
  callbacks.on_open = [state](ErrorCode err) {
    {
      std::lock_guard lock(state->mutex);
      state->open_completed = true;
      state->open_error = err;
      if (err != ErrorCode::Ok) {
        state->stream_closed = true;
        state->close_error = err;
      }
    }
    state->open_cv.notify_all();
    state->main_cv.notify_all();
    if (err != ErrorCode::Ok) {
      state->WakeStdin();
    }
  };
  callbacks.on_data = [state](const char *data, std::size_t size) {
    if (!data || size == 0) return;
    std::vector<char> chunk(data, data + size);
    {
      std::lock_guard lock(state->mutex);
      state->rx_queue.push_back(std::move(chunk));
    }
    state->rx_cv.notify_one();
  };
  callbacks.on_writable = [state]() {
    {
      std::lock_guard lock(state->mutex);
      ++state->writable_epoch;
    }
    state->tx_cv.notify_all();
  };
  callbacks.on_remote_eof = [state]() {
    {
      std::lock_guard lock(state->mutex);
      state->remote_eof = true;
    }
    state->rx_cv.notify_all();
    state->main_cv.notify_all();
  };
  callbacks.on_close = [state](ErrorCode err) {
    {
      std::lock_guard lock(state->mutex);
      if (!state->open_completed) {
        state->open_completed = true;
        state->open_error =
            (err == ErrorCode::Ok) ? ErrorCode::ConnectRefused : err;
      }
      state->stream_closed = true;
      state->close_error = err;
    }
    state->open_cv.notify_all();
    state->tx_cv.notify_all();
    state->rx_cv.notify_all();
    state->main_cv.notify_all();
    state->WakeStdin();
  };

  const uint32_t stream_id =
      engine.OpenDirectStream(remote_host, remote_port, std::move(callbacks));
  if (stream_id == 0) {
    result.exit_code = 1;
    result.error = ErrorCode::TargetForbidden;
    result.message = "failed to initiate direct tunnel stream";
    return result;
  }

  const auto open_deadline = std::chrono::steady_clock::now() + open_timeout;
  while (true) {
    if (pump_session && !pump_session()) {
      engine.CloseDirectStream(stream_id, ErrorCode::Ok);
      result.exit_code = 1;
      result.message = "connection lost while opening tunnel: " +
                       (session_error ? session_error() : "disconnected");
      return result;
    }
    if (cancel_flag.load(std::memory_order_relaxed) != 0) {
      engine.CloseDirectStream(stream_id, ErrorCode::Ok);
      result.exit_code = 130;
      result.message = "interrupted";
      return result;
    }
    {
      std::unique_lock lock(state->mutex);
      if (state->open_completed) {
        if (state->open_error != ErrorCode::Ok) {
          result.exit_code = 1;
          result.error = state->open_error;
          result.message = "remote rejected tunnel target " +
                           FormatEndpoint(remote_host, remote_port) + ": " +
                           ErrorCodeName(state->open_error);
          return result;
        }
        break;
      }
      if (std::chrono::steady_clock::now() >= open_deadline) {
        lock.unlock();
        engine.CloseDirectStream(stream_id, ErrorCode::ConnectTimeout);
        result.exit_code = 1;
        result.error = ErrorCode::ConnectTimeout;
        result.message = "timed out waiting for tunnel open acknowledgment";
        return result;
      }
      state->open_cv.wait_for(lock, std::chrono::milliseconds(10),
                              [&] { return state->open_completed; });
    }
  }

  std::thread rx_thread([&]() {
    while (true) {
      std::vector<char> chunk;
      {
        std::unique_lock lock(state->mutex);
        state->rx_cv.wait(lock, [&] {
          return !state->rx_queue.empty() || state->remote_eof ||
                 state->stream_closed || state->abort_io;
        });
        if (!state->rx_queue.empty() && !state->stdout_write_error &&
            cancel_flag.load(std::memory_order_relaxed) == 0) {
          chunk = std::move(state->rx_queue.front());
          state->rx_queue.pop_front();
        } else if (state->abort_io || state->remote_eof ||
                   state->stream_closed ||
                   cancel_flag.load(std::memory_order_relaxed) != 0) {
          break;
        }
      }
      if (!chunk.empty()) {
        if (!detail::WriteAllToFd(output_fd, chunk.data(), chunk.size(),
                                  cancel_flag)) {
          {
            std::lock_guard lock(state->mutex);
            state->stdout_write_error = true;
            state->abort_io = true;
          }
          state->WakeStdin();
          state->tx_cv.notify_all();
          state->main_cv.notify_all();
          engine.CloseDirectStream(stream_id, ErrorCode::Ok);
          break;
        }
        state->bytes_received.fetch_add(chunk.size(),
                                        std::memory_order_relaxed);
        engine.AcknowledgeDirectConsumed(stream_id, chunk.size());
      }
    }

    if (on_remote_eof_close_output) {
      bool should_close = false;
      {
        std::lock_guard lock(state->mutex);
        should_close = (state->remote_eof || state->stream_closed) &&
                       state->rx_queue.empty() && !state->stdout_write_error;
      }
      if (should_close) {
        on_remote_eof_close_output();
      }
    }

    {
      std::lock_guard lock(state->mutex);
      state->rx_thread_done = true;
    }
    state->main_cv.notify_all();
  });

  std::thread tx_thread([&]() {
    std::array<char, kMaxPayloadBytes> buf{};
    while (true) {
      {
        std::lock_guard lock(state->mutex);
        if (state->stream_closed || state->abort_io) break;
      }
      if (cancel_flag.load(std::memory_order_relaxed) != 0) break;

      const std::ptrdiff_t n = detail::ReadSomeFromFd(
          input_fd, buf.data(), buf.size(), state.get(), cancel_flag);
      if (n == 0) {
        {
          std::lock_guard lock(state->mutex);
          state->local_eof = true;
        }
        engine.HalfCloseDirectStream(stream_id);
        state->main_cv.notify_all();
        break;
      }
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        {
          std::lock_guard lock(state->mutex);
          state->local_eof = true;
        }
        engine.HalfCloseDirectStream(stream_id);
        state->main_cv.notify_all();
        break;
      }

      std::size_t offset = 0;
      const std::size_t total = static_cast<std::size_t>(n);
      while (offset < total) {
        uint64_t observed_epoch = 0;
        {
          std::lock_guard lock(state->mutex);
          if (state->stream_closed || state->abort_io) {
            offset = total;
            break;
          }
          observed_epoch = state->writable_epoch;
        }
        if (cancel_flag.load(std::memory_order_relaxed) != 0) {
          offset = total;
          break;
        }

        const DirectSendResult sent = engine.SendDirectData(
            stream_id, buf.data() + offset, total - offset);
        if (sent.accepted_bytes > 0) {
          offset += sent.accepted_bytes;
          state->bytes_sent.fetch_add(sent.accepted_bytes,
                                      std::memory_order_relaxed);
        }
        if (sent.closed) {
          offset = total;
          break;
        }
        if (offset < total && sent.would_block) {
          std::unique_lock lock(state->mutex);
          state->tx_cv.wait_for(lock, std::chrono::milliseconds(50), [&] {
            return state->writable_epoch != observed_epoch ||
                   state->stream_closed || state->abort_io ||
                   cancel_flag.load(std::memory_order_relaxed) != 0;
          });
        } else if (offset < total && sent.accepted_bytes == 0) {
          std::unique_lock lock(state->mutex);
          state->tx_cv.wait_for(lock, std::chrono::milliseconds(10), [&] {
            return state->writable_epoch != observed_epoch ||
                   state->stream_closed || state->abort_io ||
                   cancel_flag.load(std::memory_order_relaxed) != 0;
          });
        }
      }
    }

    {
      std::lock_guard lock(state->mutex);
      state->tx_thread_done = true;
    }
    state->main_cv.notify_all();
  });

  bool interrupted_run = false;
  bool session_lost = false;
  std::string session_err;
  while (true) {
    if (pump_session && !pump_session()) {
      bool already_closed = false;
      {
        std::lock_guard lock(state->mutex);
        already_closed = state->stream_closed;
        if (!already_closed) {
          state->session_lost = true;
          state->abort_io = true;
        }
      }
      if (already_closed) break;
      session_lost = true;
      session_err = session_error ? session_error() : "connection_lost";
      state->WakeStdin();
      state->tx_cv.notify_all();
      state->rx_cv.notify_all();
      engine.CloseDirectStream(stream_id, ErrorCode::Ok);
      break;
    }
    if (cancel_flag.load(std::memory_order_relaxed) != 0) {
      interrupted_run = true;
      {
        std::lock_guard lock(state->mutex);
        state->abort_io = true;
      }
      state->WakeStdin();
      state->tx_cv.notify_all();
      state->rx_cv.notify_all();
      engine.CloseDirectStream(stream_id, ErrorCode::Ok);
      break;
    }
    {
      std::unique_lock lock(state->mutex);
      if (state->stream_closed || state->stdout_write_error ||
          (state->local_eof && state->remote_eof && state->rx_thread_done &&
           state->tx_thread_done)) {
        break;
      }
      state->main_cv.wait_for(lock, std::chrono::milliseconds(10), [&] {
        return state->stream_closed || state->stdout_write_error ||
               (state->local_eof && state->remote_eof &&
                state->rx_thread_done && state->tx_thread_done);
      });
    }
  }

  state->WakeStdin();
  state->tx_cv.notify_all();
  state->rx_cv.notify_all();

  if (tx_thread.joinable()) tx_thread.join();
  if (rx_thread.joinable()) rx_thread.join();

  result.bytes_sent = state->bytes_sent.load(std::memory_order_relaxed);
  result.bytes_received = state->bytes_received.load(std::memory_order_relaxed);

  ErrorCode final_close_error = ErrorCode::Ok;
  bool stdout_failed = false;
  {
    std::lock_guard lock(state->mutex);
    final_close_error = state->close_error;
    stdout_failed = state->stdout_write_error;
  }

  if (session_lost) {
    result.exit_code = 1;
    result.message = "tunnel connection lost: " + session_err;
  } else if (interrupted_run) {
    result.exit_code = 130;
    result.message = "interrupted";
  } else if (final_close_error != ErrorCode::Ok) {
    result.exit_code = 1;
    result.error = final_close_error;
    result.message = std::string("tunnel stream closed with error: ") +
                     ErrorCodeName(final_close_error);
  } else if (stdout_failed) {
    result.exit_code = 1;
    result.message = "stdout write failed";
  } else {
    result.exit_code = 0;
  }
  return result;
}

#ifndef CROSSDESK_CLI_TUNNEL_CORE_ONLY

inline std::string ReadTunnelSecretFd(int fd) {
  if (fd < 3 || fd > 1024) {
    throw std::runtime_error("password-fd must be a dedicated descriptor >= 3");
  }
  std::string secret;
  crossdesk::cli::ScopedStringWipe wipe(secret);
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
    if (c == '\0' || secret.size() >= 256) {
      throw std::runtime_error("invalid credentials");
    }
    secret += c;
  }
  throw std::runtime_error("credential channel timeout");
}

inline std::string ResolveTunnelPassword(const TunnelCliOptions &opts) {
  if (opts.password.has_value()) {
    return *opts.password;
  }
  if (opts.password_fd.has_value()) {
    return ReadTunnelSecretFd(*opts.password_fd);
  }
  for (const char *var : {"CROSSDECK_PASSWORD", "CROSSDESK_PASSWORD"}) {
    if (const char *env_pw = std::getenv(var); env_pw && *env_pw) {
      std::string value(env_pw);
      crossdesk::cli::ScopedStringWipe wipe(value);
      if (value.size() > 256 || value.find('\0') != std::string::npos) {
        throw std::runtime_error(std::string(var) +
                                 " has invalid length or encoding");
      }
      wipe.Release();
      return value;
    }
  }
  // Never touch stdin (fd 0): Password() reads strictly from /dev/tty on POSIX
  // and CONIN$/CONOUT$ on Windows, throwing if no controlling terminal exists.
  try {
    return Password();
  } catch (const std::exception &) {
    if (interrupted) {
      throw std::runtime_error("password entry interrupted");
    }
    throw std::runtime_error(
        "remote password required; provide --password-fd or run with an "
        "interactive terminal");
  }
}

inline bool WriteIsolatedLine(int output_fd, const std::string &line) {
  return detail::WriteAllToFd(output_fd, line.data(), line.size(), interrupted);
}

inline int RunTunnelCommand(const std::vector<std::string> &args,
                            SessionOptions options, int raw_argc = 0,
                            char **raw_argv = nullptr) {
  using namespace crossdesk::port_forward;
  using nlohmann::json;

  struct ArgvScrubGuard {
    int argc;
    char **argv;
    ~ArgvScrubGuard() { ScrubTunnelPasswordInArgv(argc, argv, 1); }
  } argv_guard{raw_argc, raw_argv};

  TunnelCliOptions opts = ParseTunnelArgs(args);
  ScrubTunnelPasswordInArgv(raw_argc, raw_argv, 1);
  if (opts.show_help) {
    std::cout << kTunnelHelp;
    return 0;
  }

  // Isolate original stdout BEFORE any logging, password prompt, or MiniRTC
  // startup so third-party writes to fd 1 can never corrupt --stdio or --json.
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  struct OutputFdGuard {
    std::mutex mutex;
    int fd = -1;
    explicit OutputFdGuard(int v) : fd(v) {}
    ~OutputFdGuard() { CloseOnce(); }
    void CloseOnce() {
      std::lock_guard lock(mutex);
      if (fd >= 0) {
        Close(fd);
        fd = -1;
      }
    }
  };

  OutputFdGuard isolated_output(Duplicate(1));
  if (isolated_output.fd < 0) {
    throw std::runtime_error("cannot preserve output channel");
  }
#ifdef _WIN32
  _setmode(isolated_output.fd, _O_BINARY);
#endif
  if (Redirect(2, 1) < 0) {
    throw std::runtime_error("cannot isolate stdout channel");
  }

  if (opts.server.has_value()) options.host = *opts.server;
  if (opts.port.has_value()) options.port = *opts.port;
  if (opts.force_relay) options.force_relay = true;
  if (opts.log_dir.has_value()) options.log_directory = *opts.log_dir;
  if (opts.timeout_seconds.has_value()) {
    options.timeout = std::chrono::seconds(*opts.timeout_seconds);
  }
  if (opts.proxy.has_value()) {
    char normalized[MiniRtcSignalingProxyCapacity]{};
    if (MiniRtcNormalizeNetworkProxy(opts.proxy->data(), opts.proxy->size(),
                                     normalized, sizeof(normalized)) != 0 ||
        !*normalized) {
      throw std::invalid_argument("invalid network proxy address");
    }
    if (!options.network_proxy.empty() &&
        (!options.proxy_username.empty() || !options.proxy_password.empty())) {
      char original[MiniRtcSignalingProxyCapacity]{};
      if (MiniRtcNormalizeNetworkProxy(
              options.network_proxy.data(), options.network_proxy.size(),
              original, sizeof(original)) != 0 ||
          std::string_view(original) != normalized) {
        throw std::invalid_argument(
            "proxy credentials are scoped to CROSSDESK_NETWORK_PROXY");
      }
    }
    options.network_proxy = normalized;
  }
  if (options.log_directory.empty()) {
    options.log_directory = Logs();
  }
  options.tunnel_only = true;
  options.fps = 0;

  if (opts.password.has_value()) {
    std::cerr << "crossdesk-cli: warning: --password is deprecated and may "
                 "expose credentials via process lists; use --password-fd or "
                 "an interactive TTY instead.\n";
  }

  std::string password = ResolveTunnelPassword(opts);
  crossdesk::cli::ScopedStringWipe password_wipe(password);
  if (opts.password.has_value()) {
    crossdesk::cli::SecureWipe(*opts.password);
    opts.password.reset();
  }
  if (interrupted) {
    return 130;
  }

  ControllerSession session;
  session.Connect(options, opts.peer, std::move(password));
  crossdesk::cli::SecureWipe(password);

  const auto handshake_timeout =
      std::chrono::duration_cast<std::chrono::milliseconds>(options.timeout);
  const bool got_host_info =
      session.WaitForHostInfo(handshake_timeout, &interrupted);

  if (interrupted) {
    session.Disconnect();
    return 130;
  }
  if (session.Finished()) {
    const std::string err =
        session.Error().empty() ? "connection_failed" : session.Error();
    std::cerr << "crossdesk-cli: tunnel connection failed: " << SafeText(err)
              << "\n";
    session.Disconnect();
    return 1;
  }
  if (!got_host_info) {
    std::cerr << "crossdesk-cli: timed out waiting for remote host capabilities\n";
    session.Disconnect();
    return 1;
  }
  if (!session.SupportsPortForward()) {
    std::cerr << "crossdesk-cli: remote host does not support port forwarding\n";
    session.Disconnect();
    return 1;
  }
  if (!session.PortForwardAllowed()) {
    std::cerr << "crossdesk-cli: remote host denied port forwarding\n";
    session.Disconnect();
    return 1;
  }

  // CLI acts strictly as a port-forward client; disable host-side incoming OPEN.
  EngineConfig engine_cfg{};
  engine_cfg.host_mode = PortForwardMode::Disabled;

  PortForwardEngine engine(
      [&session](const char *data, std::size_t size) -> int {
        return session.SendTunnelFrame(
            reinterpret_cast<const uint8_t *>(data), size);
      },
      engine_cfg);

  if (!engine.Start()) {
    std::cerr << "crossdesk-cli: failed to start port forwarding engine\n";
    session.Disconnect();
    return 1;
  }

  struct TeardownGuard {
    ControllerSession &session;
    PortForwardEngine &engine;
    ~TeardownGuard() {
      // Quiesce MiniRTC callbacks before stopping engine, then disconnect peer.
      session.SetTunnelFrameCallback(nullptr);
      engine.Stop();
      session.Disconnect();
    }
  } teardown{session, engine};

  session.SetTunnelFrameCallback(
      [&engine](const uint8_t *data, size_t size) {
        engine.OnReceiveFrame(reinterpret_cast<const char *>(data), size);
      });

  // Mode B: OpenSSH ProxyCommand --stdio relay
  if (opts.stdio_target.has_value()) {
    const int output_fd = isolated_output.fd;
    const auto bridge_result = RunStdioBridge(
        engine, opts.stdio_target->host, opts.stdio_target->port, 0, output_fd,
        interrupted,
        [&session]() -> bool {
          session.Tick();
          return !session.Finished();
        },
        [&session]() -> std::string {
          return session.Error().empty() ? "remote_disconnected"
                                         : session.Error();
        },
        [&isolated_output]() { isolated_output.CloseOnce(); },
        handshake_timeout);

    if (bridge_result.exit_code != 0 && !bridge_result.message.empty()) {
      std::cerr << "crossdesk-cli: " << SafeText(bridge_result.message) << "\n";
    }
    return bridge_result.exit_code;
  }

  // Mode A: Local TCP port forwarding (-L)
  for (std::size_t idx = 0; idx < opts.local_forwards.size(); ++idx) {
    const auto &spec = opts.local_forwards[idx];
    ForwardRule rule{};
    rule.id = "rule-" + std::to_string(idx + 1);
    rule.label = rule.id;
    rule.bind_host = spec.bind_host;
    rule.local_port = spec.local_port;
    rule.remote_host = spec.remote_host;
    rule.remote_port = spec.remote_port;

    RuleStatus status{};
    if (!engine.AddAndStartRule(rule, &status)) {
      std::cerr << "crossdesk-cli: failed to bind "
                << FormatEndpoint(spec.bind_host, spec.local_port) << " -> "
                << FormatEndpoint(spec.remote_host, spec.remote_port) << ": "
                << SafeText(status.error_message.empty()
                                ? ErrorCodeName(status.last_error)
                                : status.error_message)
                << "\n";
      return 1;
    }

    if (opts.json_output) {
      const json evt = {
          {"event", "listening"},
          {"rule_id", status.id},
          {"bind_host", status.bind_host},
          {"requested_local_port", status.requested_local_port},
          {"local_port", status.bound_local_port},
          {"remote_host", status.remote_host},
          {"remote_port", status.remote_port},
      };
      WriteIsolatedLine(isolated_output.fd, evt.dump() + "\n");
    } else {
      std::cerr << "Forwarding "
                << FormatEndpoint(status.bind_host, status.bound_local_port)
                << " -> "
                << FormatEndpoint(status.remote_host, status.remote_port)
                << "\n"
                << std::flush;
    }
  }

  while (!interrupted.load(std::memory_order_relaxed)) {
    session.Tick();
    if (session.Finished()) {
      const std::string err =
          session.Error().empty() ? "remote_disconnected" : session.Error();
      if (opts.json_output) {
        WriteIsolatedLine(
            isolated_output.fd,
            json{{"event", "disconnected"}, {"error", err}}.dump() + "\n");
      }
      std::cerr << "crossdesk-cli: tunnel connection closed: " << SafeText(err)
                << "\n";
      return 1;
    }
    session.WaitForEvents(std::chrono::milliseconds(20));
  }

  if (opts.json_output) {
    WriteIsolatedLine(
        isolated_output.fd,
        json{{"event", "stopped"}, {"reason", "signal"}}.dump() + "\n");
  } else {
    std::cerr << "crossdesk-cli: tunnel stopped\n";
  }
  return 0;
}

#endif  // CROSSDESK_CLI_TUNNEL_CORE_ONLY

}  // namespace crossdesk::cli::tunnel

#endif  // _CROSSDESK_CLI_TUNNEL_COMMAND_H_
