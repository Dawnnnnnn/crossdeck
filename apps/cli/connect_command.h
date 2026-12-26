/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#ifndef _CROSSDECK_CLI_CONNECT_COMMAND_H_
#define _CROSSDECK_CLI_CONNECT_COMMAND_H_

#include "secure_wipe.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef CROSSDESK_CLI_CONNECT_CORE_ONLY
#include "terminal_io.h"
#endif

namespace crossdesk::cli::connect {

inline constexpr const char *kConnectHelp = R"(crossdeck-cli connect <id|ip> [options]

Connect to a remote CrossDeck device:
  Default (headless): opens a native SSH-like remote login shell (zero video traffic).
  With --gui:         launches or activates the CrossDeck desktop GUI window.

GUI mode options (--gui):
  --gui                      Open graphical desktop session via CrossDeck desktop app
  --view-only                Open GUI session in read-only / view-only mode
  --file-transfer            Open GUI file transfer window
  --port-forward             Open GUI port forwarding window
  --remote-app [<name>]      Open GUI RemoteApp mode (optional app name hint)
  --desktop-bin <path>       Explicit path to CrossDeck desktop binary

Headless shell mode options (default or --headless):
  --headless                 Explicitly select headless native shell mode (default)
  --shell <name>             Shell preference: bash|zsh|pwsh|powershell|cmd
  --cwd <dir>                Initial working directory on remote host
  --term <term>              TERM value (default: xterm-256color)
  --no-login                 Do not invoke login shell flags
  --escape-char <c|none>     Local escape character after newline (default: ~)
  --server <host>            Signaling server host (default: api.crossdesk.cn)
  --port <1..65535>          Signaling server port (default: 9099)
  --force-relay              Force TURN relay transport
  --proxy <url>              HTTP/SOCKS5 proxy URL
  --timeout <1..300>         Connection timeout in seconds (default: 30)
  --log-dir <dir>            Directory for transport diagnostic logs

Shared credential options (plaintext --password on argv is forbidden):
  --password-fd <fd|->       Read password from dedicated fd (or '-' for stdin)
  CROSSDECK_PASSWORD         Environment variable (legacy CROSSDESK_PASSWORD also accepted)
  -h, --help                 Show this help message
)";

struct ConnectCliOptions {
  bool show_help = false;
  bool gui_mode = false;
  bool headless_explicit = false;
  std::string target;
  // GUI mode options (matching desktop contract #887)
  bool view_only = false;
  bool file_transfer = false;
  bool port_forward = false;
  bool remote_app = false;
  std::string remote_app_name;
  std::optional<std::string> desktop_bin;
  // Credential options
  std::optional<int> password_fd;
  bool password_stdin = false;
  // Forwarded args for headless shell mode
  std::vector<std::string> shell_passthrough_args;
};

inline bool IsValidConnectTarget(std::string_view target) {
  if (target.empty() || target.size() > 256)
    return false;
  if (target.front() == '-')
    return false;
  bool has_non_space = false;
  for (unsigned char c : target) {
    if (c < 0x20 || c == 0x7f)
      return false;
    if (!std::isspace(c))
      has_non_space = true;
  }
  return has_non_space;
}

inline int ParseConnectFd(std::string_view text) {
  if (text.empty() || text.size() > 6)
    throw std::invalid_argument("--password-fd out of range");
  int val = 0;
  for (char c : text) {
    if (c < '0' || c > '9')
      throw std::invalid_argument("--password-fd must be a non-negative integer or '-'");
    val = val * 10 + (c - '0');
    if (val > 1024)
      throw std::invalid_argument("--password-fd out of range");
  }
  return val;
}

inline ConnectCliOptions ParseConnectArgs(const std::vector<std::string> &args) {
  ConnectCliOptions opts{};
  bool positional_only = false;
  bool has_gui_only_flag = false;
  bool has_headless_only_flag = false;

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
      opts.shell_passthrough_args.push_back(arg);
      continue;
    }

    if (arg == "--password" || arg.rfind("--password=", 0) == 0) {
      throw std::invalid_argument(
          "plaintext --password is forbidden; use --password-fd or "
          "CROSSDECK_PASSWORD");
    } else if (arg == "--gui") {
      opts.gui_mode = true;
    } else if (arg == "--headless") {
      opts.headless_explicit = true;
    } else if (arg == "--view-only") {
      opts.view_only = true;
      has_gui_only_flag = true;
    } else if (arg == "--file-transfer") {
      opts.file_transfer = true;
      has_gui_only_flag = true;
    } else if (arg == "--port-forward") {
      opts.port_forward = true;
      has_gui_only_flag = true;
    } else if (arg == "--remote-app") {
      opts.remote_app = true;
      has_gui_only_flag = true;
      // Optional app name hint if next arg is not another flag AND target is
      // already known (or there is another positional target after it).
      if (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != '-') {
        if (!opts.target.empty()) {
          opts.remote_app_name = args[++i];
        } else if (i + 2 < args.size() && !args[i + 2].empty() &&
                   args[i + 2][0] != '-') {
          opts.remote_app_name = args[++i];
        }
      }
    } else if (arg.rfind("--remote-app=", 0) == 0) {
      opts.remote_app = true;
      opts.remote_app_name = arg.substr(13);
      has_gui_only_flag = true;
    } else if (arg == "--desktop-bin") {
      opts.desktop_bin = next_val(i, "--desktop-bin");
      has_gui_only_flag = true;
    } else if (arg.rfind("--desktop-bin=", 0) == 0) {
      opts.desktop_bin = arg.substr(14);
      has_gui_only_flag = true;
    } else if (arg == "--password-fd") {
      const std::string val = next_val(i, "--password-fd");
      opts.shell_passthrough_args.push_back("--password-fd");
      opts.shell_passthrough_args.push_back(val);
      if (val == "-") {
        opts.password_stdin = true;
        opts.password_fd.reset();
      } else {
        opts.password_fd = ParseConnectFd(val);
        opts.password_stdin = (*opts.password_fd == 0);
      }
    } else if (arg.rfind("--password-fd=", 0) == 0) {
      const std::string val = arg.substr(14);
      opts.shell_passthrough_args.push_back(arg);
      if (val == "-") {
        opts.password_stdin = true;
        opts.password_fd.reset();
      } else {
        opts.password_fd = ParseConnectFd(val);
        opts.password_stdin = (*opts.password_fd == 0);
      }
    } else if (arg == "--no-login" || arg == "--force-relay") {
      has_headless_only_flag = true;
      opts.shell_passthrough_args.push_back(arg);
    } else if (arg == "--shell" || arg == "--cwd" || arg == "--term" ||
               arg == "--escape-char" || arg == "--server" || arg == "--port" ||
               arg == "--proxy" || arg == "--timeout" || arg == "--log-dir") {
      has_headless_only_flag = true;
      opts.shell_passthrough_args.push_back(arg);
      opts.shell_passthrough_args.push_back(next_val(i, arg.c_str()));
    } else if (arg.rfind("--shell=", 0) == 0 || arg.rfind("--cwd=", 0) == 0 ||
               arg.rfind("--term=", 0) == 0 ||
               arg.rfind("--escape-char=", 0) == 0 ||
               arg.rfind("--server=", 0) == 0 || arg.rfind("--port=", 0) == 0 ||
               arg.rfind("--proxy=", 0) == 0 ||
               arg.rfind("--timeout=", 0) == 0 ||
               arg.rfind("--log-dir=", 0) == 0) {
      has_headless_only_flag = true;
      opts.shell_passthrough_args.push_back(arg);
    } else {
      throw std::invalid_argument("unknown connect option: " + arg);
    }
  }

  if (opts.gui_mode && opts.headless_explicit) {
    throw std::invalid_argument("--gui and --headless are mutually exclusive");
  }
  if (has_gui_only_flag && opts.headless_explicit) {
    throw std::invalid_argument("GUI options cannot be combined with --headless");
  }
  if (has_gui_only_flag && !opts.gui_mode) {
    throw std::invalid_argument(
        "--view-only/--file-transfer/--port-forward/--remote-app require --gui");
  }
  if (opts.gui_mode && has_headless_only_flag) {
    throw std::invalid_argument(
        "shell-specific options cannot be combined with --gui");
  }
  if (opts.target.empty()) {
    throw std::invalid_argument("connect target (<id|ip>) is required");
  }
  if (!IsValidConnectTarget(opts.target)) {
    throw std::invalid_argument("invalid connect target");
  }
  return opts;
}

// Builds exact argv for CrossDeck desktop GUI (--connect contract #887).
// SECURITY: Never places plaintext passwords anywhere in argv.
inline std::vector<std::string> BuildDesktopConnectArgs(
    const std::string &desktop_binary, const ConnectCliOptions &opts,
    std::optional<std::string> password_fd_arg = std::nullopt) {
  std::vector<std::string> argv;
  argv.push_back(desktop_binary);
  argv.push_back("--connect");
  argv.push_back(opts.target);
  if (opts.view_only)
    argv.push_back("--view-only");
  if (opts.file_transfer)
    argv.push_back("--file-transfer");
  if (opts.port_forward)
    argv.push_back("--port-forward");
  if (opts.remote_app) {
    argv.push_back("--remote-app");
    if (!opts.remote_app_name.empty())
      argv.push_back(opts.remote_app_name);
  }
  if (password_fd_arg.has_value() && !password_fd_arg->empty()) {
    argv.push_back("--password-fd");
    argv.push_back(*password_fd_arg);
  }
  return argv;
}

inline std::vector<std::string> BuildDesktopBinaryCandidates(
    const std::string &platform, const std::string &cli_exe_dir,
    const std::string &path_env, const std::string &home_dir,
    const std::string &override_bin = {},
    const std::string &local_appdata = {},
    const std::string &program_files = {}) {
  std::vector<std::string> out;
  auto push_unique = [&](const std::string &p) {
    if (p.empty())
      return;
    if (std::find(out.begin(), out.end(), p) == out.end())
      out.push_back(p);
  };

  if (!override_bin.empty())
    push_unique(override_bin);

  const char sep = (platform == "windows") ? '\\' : '/';
  const char path_delim = (platform == "windows") ? ';' : ':';
  auto join = [&](const std::string &dir, const std::string &rel) -> std::string {
    if (dir.empty())
      return {};
    if (dir.back() == '/' || dir.back() == '\\')
      return dir + rel;
    return dir + sep + rel;
  };

  std::vector<std::string> names;
  if (platform == "windows") {
    names = {"CrossDeck.exe", "crossdeck.exe", "CrossDesk.exe", "crossdesk.exe"};
  } else if (platform == "macos") {
    names = {"CrossDeck", "crossdeck", "CrossDesk", "crossdesk"};
  } else {
    names = {"crossdeck", "CrossDeck", "crossdesk", "CrossDesk"};
  }

  // 1. Same directory as crossdeck-cli executable
  if (!cli_exe_dir.empty()) {
    for (const auto &n : names)
      push_unique(join(cli_exe_dir, n));
    if (platform == "macos") {
      push_unique(join(cli_exe_dir, "CrossDeck.app/Contents/MacOS/CrossDeck"));
    }
  }

  // 2. PATH directories
  if (!path_env.empty()) {
    std::size_t start = 0;
    while (start <= path_env.size()) {
      const std::size_t pos = path_env.find(path_delim, start);
      const std::string dir =
          (pos == std::string::npos)
              ? path_env.substr(start)
              : path_env.substr(start, pos - start);
      if (!dir.empty()) {
        for (const auto &n : names)
          push_unique(join(dir, n));
      }
      if (pos == std::string::npos)
        break;
      start = pos + 1;
    }
  }

  // 3. Standard OS installation locations
  if (platform == "macos") {
    push_unique("/Applications/CrossDeck.app/Contents/MacOS/CrossDeck");
    if (!home_dir.empty()) {
      push_unique(join(home_dir, "Applications/CrossDeck.app/Contents/MacOS/CrossDeck"));
    }
    push_unique("/Applications/CrossDesk.app/Contents/MacOS/CrossDesk");
  } else if (platform == "windows") {
    if (!local_appdata.empty()) {
      push_unique(join(local_appdata, "Programs\\CrossDeck\\CrossDeck.exe"));
      push_unique(join(local_appdata, "CrossDeck\\CrossDeck.exe"));
    }
    if (!program_files.empty()) {
      push_unique(join(program_files, "CrossDeck\\CrossDeck.exe"));
      push_unique(join(program_files, "CrossDesk\\CrossDesk.exe"));
    }
  } else {
    push_unique("/usr/local/bin/crossdeck");
    push_unique("/usr/bin/crossdeck");
    push_unique("/opt/CrossDeck/crossdeck");
    push_unique("/opt/crossdeck/crossdeck");
    if (!home_dir.empty()) {
      push_unique(join(home_dir, ".local/bin/crossdeck"));
    }
  }
  return out;
}

inline std::string QuoteWindowsArg(std::string_view arg) {
  if (arg.empty())
    return "\"\"";
  const bool needs_quotes =
      arg.find_first_of(" \t\n\v\"") != std::string_view::npos;
  if (!needs_quotes)
    return std::string(arg);
  std::string out = "\"";
  std::size_t backslashes = 0;
  for (char c : arg) {
    if (c == '\\') {
      ++backslashes;
    } else if (c == '"') {
      out.append(backslashes * 2 + 1, '\\');
      out.push_back('"');
      backslashes = 0;
    } else {
      out.append(backslashes, '\\');
      backslashes = 0;
      out.push_back(c);
    }
  }
  out.append(backslashes * 2, '\\');
  out.push_back('"');
  return out;
}

inline std::string BuildWindowsCommandLine(const std::vector<std::string> &argv) {
  std::string cmd;
  for (std::size_t i = 0; i < argv.size(); ++i) {
    if (i > 0)
      cmd.push_back(' ');
    cmd += QuoteWindowsArg(argv[i]);
  }
  return cmd;
}

#ifndef CROSSDESK_CLI_CONNECT_CORE_ONLY

inline std::string CurrentExecutableDir(const char *argv0) {
  try {
#ifdef _WIN32
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    if (len > 0 && len < MAX_PATH * 2) {
      const auto p = std::filesystem::path(std::wstring(buf, len)).parent_path().u8string();
      return {p.begin(), p.end()};
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0 && size < 4096) {
      std::string buf(size, '\0');
      if (_NSGetExecutablePath(buf.data(), &size) == 0) {
        return std::filesystem::path(buf.c_str()).parent_path().string();
      }
    }
#else
    std::error_code ec;
    auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !exe.empty())
      return exe.parent_path().string();
#endif
    if (argv0 && *argv0) {
      std::error_code ec;
      auto p = std::filesystem::path(argv0);
      if (p.has_parent_path())
        return std::filesystem::absolute(p.parent_path(), ec).string();
    }
  } catch (...) {
  }
  return {};
}

inline bool IsExecutableFile(const std::string &path) {
  if (path.empty())
    return false;
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path.data(),
                                 static_cast<int>(path.size()), nullptr, 0);
  if (wlen <= 0)
    return false;
  std::wstring wpath(static_cast<std::size_t>(wlen), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()),
                      wpath.data(), wlen);
  const DWORD attrs = GetFileAttributesW(wpath.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0)
    return false;
  return S_ISREG(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
#endif
}

inline std::string LocateDesktopBinary(const ConnectCliOptions &opts,
                                       const char *argv0) {
  auto env_str = [](const char *k) -> std::string {
#ifdef _WIN32
    int wkey_len = MultiByteToWideChar(CP_UTF8, 0, k, -1, nullptr, 0);
    if (wkey_len <= 0)
      return {};
    std::wstring wkey(static_cast<std::size_t>(wkey_len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, k, -1, wkey.data(), wkey_len);
    const wchar_t *wv = _wgetenv(wkey.c_str());
    if (!wv || !*wv)
      return {};
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wv, -1, nullptr, 0, nullptr,
                                    nullptr);
    if (u8len <= 1)
      return {};
    std::string out(static_cast<std::size_t>(u8len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wv, -1, out.data(), u8len, nullptr,
                        nullptr);
    return out;
#else
    const char *v = std::getenv(k);
    return v ? v : "";
#endif
  };
  std::string override_bin =
      opts.desktop_bin.has_value() ? *opts.desktop_bin : env_str("CROSSDECK_DESKTOP_BIN");
  if (override_bin.empty())
    override_bin = env_str("CROSSDESK_DESKTOP_BIN");

  const std::string exe_dir = CurrentExecutableDir(argv0);
  const auto candidates = BuildDesktopBinaryCandidates(
      Platform(), exe_dir, env_str("PATH"), env_str("HOME"), override_bin,
      env_str("LOCALAPPDATA"), env_str("ProgramFiles"));
  for (const auto &cand : candidates) {
    if (IsExecutableFile(cand))
      return cand;
  }
  return {};
}

inline std::optional<std::string> ReadOptionalGuiPassword(
    const ConnectCliOptions &opts) {
  auto read_fd = [](int fd) -> std::string {
    std::string secret;
    ScopedStringWipe wipe(secret);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline && !interrupted) {
      if (!WaitReadable(fd, 20))
        continue;
      char c = 0;
      const auto n = Read(fd, &c, 1);
      if (n == 0) {
        wipe.Release();
        return secret;
      }
      if (n < 0) {
#ifdef EWOULDBLOCK
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
          continue;
#else
        if (errno == EINTR || errno == EAGAIN)
          continue;
#endif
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
      if (c == '\0' || secret.size() >= 4096)
        throw std::runtime_error("invalid credentials");
      secret += c;
    }
    throw std::runtime_error("credential channel timeout");
  };

  if (opts.password_stdin)
    return read_fd(0);
  if (opts.password_fd.has_value())
    return read_fd(*opts.password_fd);
  for (const char *var : {"CROSSDECK_PASSWORD", "CROSSDESK_PASSWORD"}) {
    if (const char *v = std::getenv(var); v && *v) {
      std::string pw(v);
      ScopedStringWipe wipe(pw);
      if (pw.size() > 4096 || pw.find('\0') != std::string::npos) {
        throw std::runtime_error(std::string(var) +
                                 " has invalid length or encoding");
      }
      wipe.Release();
      return pw;
    }
  }
  return std::nullopt;
}

inline int LaunchDesktopGuiConnect(const ConnectCliOptions &opts,
                                   const char *argv0) {
  const std::string desktop_bin = LocateDesktopBinary(opts, argv0);
  if (desktop_bin.empty()) {
    std::cerr << "crossdeck-cli: cannot locate CrossDeck desktop executable "
                 "(install CrossDeck desktop or pass --desktop-bin / "
                 "CROSSDECK_DESKTOP_BIN)\n";
    return 1;
  }

  std::optional<std::string> password = ReadOptionalGuiPassword(opts);
  struct OptPasswordWipe {
    std::optional<std::string> &pw;
    ~OptPasswordWipe() {
      if (pw.has_value())
        SecureWipe(*pw);
    }
  } pw_guard{password};

#ifdef _WIN32
  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  struct HandleCloser {
    HANDLE &h;
    ~HandleCloser() {
      if (h && h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    }
  };
  HandleCloser close_read{read_pipe};
  HandleCloser close_write{write_pipe};

  std::optional<std::string> fd_arg;
  BOOL inherit_handles = FALSE;
  if (password.has_value()) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
      std::cerr << "crossdeck-cli: failed to create password pipe\n";
      return 1;
    }
    if (!SetHandleInformation(write_pipe, HANDLE_FLAG_INHERIT, 0)) {
      std::cerr << "crossdeck-cli: failed to configure password pipe handle\n";
      return 1;
    }
    fd_arg = std::to_string(reinterpret_cast<uintptr_t>(read_pipe));
    inherit_handles = TRUE;
  }

  const auto argv_vec = BuildDesktopConnectArgs(desktop_bin, opts, fd_arg);
  const std::string cmd_utf8 = BuildWindowsCommandLine(argv_vec);
  int wlen = MultiByteToWideChar(CP_UTF8, 0, cmd_utf8.data(),
                                 static_cast<int>(cmd_utf8.size()), nullptr, 0);
  if (wlen <= 0) {
    std::cerr << "crossdeck-cli: failed to encode desktop command line\n";
    return 1;
  }
  std::wstring cmd_wide(static_cast<std::size_t>(wlen) + 1, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, cmd_utf8.data(),
                      static_cast<int>(cmd_utf8.size()), cmd_wide.data(), wlen);

  struct ScopedWindowsPasswordEnvScrub {
    struct SavedVar {
      const wchar_t *name = nullptr;
      bool had_value = false;
      std::wstring value;
    };
    SavedVar vars[2] = {{L"CROSSDECK_PASSWORD", false, {}},
                        {L"CROSSDESK_PASSWORD", false, {}}};
    bool active = false;

    explicit ScopedWindowsPasswordEnvScrub(bool enable) : active(enable) {
      if (!active) return;
      for (auto &v : vars) {
        const DWORD needed = GetEnvironmentVariableW(v.name, nullptr, 0);
        if (needed > 0) {
          v.value.resize(needed, L'\0');
          const DWORD got =
              GetEnvironmentVariableW(v.name, v.value.data(), needed);
          if (got > 0 && got < needed) {
            v.value.resize(got);
            v.had_value = true;
          } else {
            v.value.clear();
          }
        }
        SetEnvironmentVariableW(v.name, nullptr);
      }
    }
    ~ScopedWindowsPasswordEnvScrub() {
      if (!active) return;
      for (auto &v : vars) {
        if (v.had_value) {
          SetEnvironmentVariableW(v.name, v.value.c_str());
        }
        if (!v.value.empty()) {
          SecureZeroMemory(v.value.data(), v.value.size() * sizeof(wchar_t));
          v.value.clear();
        }
      }
    }
  };

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  BOOL launched = FALSE;
  {
    ScopedWindowsPasswordEnvScrub scrub(fd_arg.has_value());
    launched = CreateProcessW(nullptr, cmd_wide.data(), nullptr, nullptr,
                              inherit_handles, 0, nullptr, nullptr, &si, &pi);
  }
  if (!launched) {
    std::cerr << "crossdeck-cli: failed to launch CrossDeck desktop ("
              << GetLastError() << ")\n";
    return 1;
  }
  if (read_pipe) {
    CloseHandle(read_pipe);
    read_pipe = nullptr;
  }
  if (write_pipe && password.has_value()) {
    DWORD written = 0;
    if (!password->empty()) {
      WriteFile(write_pipe, password->data(),
                static_cast<DWORD>(password->size()), &written, nullptr);
    }
    CloseHandle(write_pipe);
    write_pipe = nullptr;
    SecureWipe(*password);
  }
  // Brief wait: existing-instance IPC handoff exits immediately with 0/1/2;
  // cold GUI launch stays running cleanly.
  DWORD exit_code = 0;
  if (WaitForSingleObject(pi.hProcess, 400) == WAIT_OBJECT_0) {
    GetExitCodeProcess(pi.hProcess, &exit_code);
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return static_cast<int>(exit_code);
#else
  int pipefd[2] = {-1, -1};
  std::optional<std::string> fd_arg;
  if (password.has_value()) {
    if (::pipe(pipefd) != 0) {
      std::cerr << "crossdeck-cli: failed to create password pipe\n";
      return 1;
    }
    // Ensure write end is CLOEXEC and read end is inherited by child.
    ::fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
    int rflags = ::fcntl(pipefd[0], F_GETFD);
    if (rflags >= 0)
      ::fcntl(pipefd[0], F_SETFD, rflags & ~FD_CLOEXEC);
    fd_arg = std::to_string(pipefd[0]);
  }

  const auto argv_vec = BuildDesktopConnectArgs(desktop_bin, opts, fd_arg);
  std::vector<char *> c_argv;
  c_argv.reserve(argv_vec.size() + 1);
  for (const auto &s : argv_vec)
    c_argv.push_back(const_cast<char *>(s.c_str()));
  c_argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    if (pipefd[0] >= 0) ::close(pipefd[0]);
    if (pipefd[1] >= 0) ::close(pipefd[1]);
    std::cerr << "crossdeck-cli: failed to fork CrossDeck desktop process\n";
    return 1;
  }
  if (pid == 0) {
    if (pipefd[1] >= 0)
      ::close(pipefd[1]);
    // Do not leak password via inherited env when passing over --password-fd.
    if (fd_arg.has_value()) {
      ::unsetenv("CROSSDECK_PASSWORD");
      ::unsetenv("CROSSDESK_PASSWORD");
    }
    ::execv(desktop_bin.c_str(), c_argv.data());
    ::_exit(127);
  }

  // Parent process: close read end, write secret once, close write end for EOF.
  if (pipefd[0] >= 0)
    ::close(pipefd[0]);
  if (pipefd[1] >= 0 && password.has_value()) {
    std::size_t off = 0;
    while (off < password->size()) {
      const auto n =
          ::write(pipefd[1], password->data() + off, password->size() - off);
      if (n > 0)
        off += static_cast<std::size_t>(n);
      else if (n < 0 && errno == EINTR)
        continue;
      else
        break;
    }
    ::close(pipefd[1]);
    SecureWipe(*password);
  }

  // Poll briefly so single-instance IPC handoff returns its exact exit code
  // (0 = activated, 1 = IPC error, 2 = invalid args) while a newly launched
  // desktop GUI stays running without blocking the CLI.
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
  while (std::chrono::steady_clock::now() < deadline) {
    int status = 0;
    const pid_t r = ::waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      if (WIFEXITED(status))
        return WEXITSTATUS(status);
      return 1;
    }
    if (r < 0)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return 0;
#endif
}

#endif // CROSSDESK_CLI_CONNECT_CORE_ONLY

} // namespace crossdesk::cli::connect

#endif // _CROSSDECK_CLI_CONNECT_COMMAND_H_
