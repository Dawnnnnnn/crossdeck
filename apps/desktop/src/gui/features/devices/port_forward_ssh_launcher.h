/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _PORT_FORWARD_SSH_LAUNCHER_H_
#define _PORT_FORWARD_SSH_LAUNCHER_H_

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "features/settings/port_forwarding_store.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <cerrno>
#include <crt_externs.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#elif defined(__linux__) && !defined(__OHOS__)
#include <cerrno>
#include <cstdlib>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace crossdesk::port_forward_ui {

inline constexpr std::array<std::string_view, 7> kLinuxTerminalCandidates = {
    "x-terminal-emulator", "gnome-terminal", "konsole", "xfce4-terminal",
    "alacritty",           "kitty",          "xterm",
};

inline bool IsValidPortNumber(int port) { return port >= 1 && port <= 65535; }

inline bool IsSshPortForwardRule(uint16_t remote_port,
                                 std::string_view ssh_user) {
  return remote_port == 22 || !ssh_user.empty();
}

// Strict secondary whitelist for the SSH target argument passed to terminal
// launchers: only [A-Za-z0-9._-@], never starting with '-', and restricted to
// loopback "127.0.0.1" or "<valid_ssh_user>@127.0.0.1".
inline bool IsValidSshTerminalTarget(std::string_view target) {
  if (target.empty() || target.size() > 80 || target.front() == '-') {
    return false;
  }
  const bool chars_ok = std::all_of(
      target.begin(), target.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
               ch == '-' || ch == '@';
      });
  if (!chars_ok) return false;
  if (target == "127.0.0.1") return true;
  constexpr std::string_view kSuffix = "@127.0.0.1";
  if (target.size() <= kSuffix.size() || !target.ends_with(kSuffix)) {
    return false;
  }
  const std::string_view user = target.substr(0, target.size() - kSuffix.size());
  return !user.empty() && IsValidPortForwardSshUser(user);
}

inline std::optional<std::string> BuildSshTargetSpec(
    std::string_view ssh_user) {
  if (!IsValidPortForwardSshUser(ssh_user)) return std::nullopt;
  std::string target = ssh_user.empty()
                           ? std::string("127.0.0.1")
                           : std::string(ssh_user) + "@127.0.0.1";
  if (!IsValidSshTerminalTarget(target)) return std::nullopt;
  return target;
}

inline std::optional<std::string> BuildPortForwardCopyText(
    int bound_port, bool is_ssh, std::string_view ssh_user) {
  if (!IsValidPortNumber(bound_port)) return std::nullopt;
  if (!is_ssh) {
    return "127.0.0.1:" + std::to_string(bound_port);
  }
  const auto target = BuildSshTargetSpec(ssh_user);
  if (!target) return std::nullopt;
  return "ssh -p " + std::to_string(bound_port) + " " + *target;
}

// Windows CreateProcessW command line builders (never uses cmd.exe /c).
inline std::optional<std::string> BuildWindowsWtCommandLine(
    int bound_port, std::string_view ssh_user) {
  if (!IsValidPortNumber(bound_port)) return std::nullopt;
  const auto target = BuildSshTargetSpec(ssh_user);
  if (!target) return std::nullopt;
  return "wt.exe new-tab -- ssh -p " + std::to_string(bound_port) + " " +
         *target;
}

inline std::optional<std::string> BuildWindowsSshCommandLine(
    int bound_port, std::string_view ssh_user) {
  if (!IsValidPortNumber(bound_port)) return std::nullopt;
  const auto target = BuildSshTargetSpec(ssh_user);
  if (!target) return std::nullopt;
  return "ssh.exe -p " + std::to_string(bound_port) + " " + *target;
}

// macOS posix_spawn argv builder for /usr/bin/osascript (never uses system/sh).
inline std::optional<std::vector<std::string>> BuildMacOsascriptArgv(
    int bound_port, std::string_view ssh_user) {
  if (!IsValidPortNumber(bound_port)) return std::nullopt;
  const auto target = BuildSshTargetSpec(ssh_user);
  if (!target) return std::nullopt;
  return std::vector<std::string>{
      "/usr/bin/osascript",
      "-e", "on run argv",
      "-e", "set p to item 1 of argv",
      "-e", "set t to item 2 of argv",
      "-e", "tell application \"Terminal\"",
      "-e", "activate",
      "-e", "do script \"ssh -p \" & p & \" \" & t",
      "-e", "end tell",
      "-e", "end run",
      "--",
      std::to_string(bound_port),
      *target,
  };
}

// Linux execvp argv builder (never uses system() or sh -c).
inline std::optional<std::vector<std::string>> BuildLinuxTerminalArgv(
    std::string_view terminal, int bound_port, std::string_view ssh_user) {
  if (!IsValidPortNumber(bound_port)) return std::nullopt;
  const auto target = BuildSshTargetSpec(ssh_user);
  if (!target) return std::nullopt;
  const std::string port = std::to_string(bound_port);

  if (terminal == "x-terminal-emulator" || terminal == "konsole" ||
      terminal == "alacritty" || terminal == "xterm") {
    return std::vector<std::string>{std::string(terminal), "-e", "ssh", "-p",
                                    port, *target};
  }
  if (terminal == "gnome-terminal") {
    return std::vector<std::string>{"gnome-terminal", "--", "ssh", "-p", port,
                                    *target};
  }
  if (terminal == "xfce4-terminal") {
    return std::vector<std::string>{"xfce4-terminal", "-x", "ssh", "-p", port,
                                    *target};
  }
  if (terminal == "kitty") {
    return std::vector<std::string>{"kitty", "ssh", "-p", port, *target};
  }
  return std::nullopt;
}

#if defined(_WIN32)
#include <cstdlib>
namespace detail {

inline std::wstring Utf8AsciiToWide(std::string_view text) {
  std::wstring out;
  out.reserve(text.size());
  for (char ch : text) {
    out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
  }
  return out;
}

inline bool IsRegularWindowsFile(const std::wstring& path) {
  if (path.empty()) return false;
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

inline bool IsAbsoluteWindowsDirectory(std::wstring_view dir) {
  if (dir.size() >= 3 &&
      ((dir[0] >= L'A' && dir[0] <= L'Z') ||
       (dir[0] >= L'a' && dir[0] <= L'z')) &&
      dir[1] == L':' && (dir[2] == L'\\' || dir[2] == L'/')) {
    return true;
  }
  return dir.size() >= 2 && dir[0] == L'\\' && dir[1] == L'\\';
}

// Prefer the system-installed OpenSSH client directly under
// %SystemRoot%\System32\OpenSSH\ssh.exe so current-working-directory or
// user-writable PATH entries cannot hijack ssh.exe.
inline std::wstring FindWindowsSystemOpenSshPath() {
  wchar_t sysdir[MAX_PATH]{};
  const UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return {};
  std::wstring candidate(sysdir, n);
  candidate += L"\\OpenSSH\\ssh.exe";
  return IsRegularWindowsFile(candidate) ? candidate : std::wstring{};
}

// Searches only explicit absolute directories from PATH (never CWD or empty
// PATH entries) to prevent current-working-directory binary hijacking.
inline std::wstring FindWindowsExecutable(const wchar_t* name) {
  if (!name || !*name) return {};
  wchar_t* raw_path = nullptr;
  size_t raw_len = 0;
  if (_wdupenv_s(&raw_path, &raw_len, L"PATH") != 0 || !raw_path) {
    return {};
  }
  std::wstring path_env(raw_path);
  std::free(raw_path);

  size_t pos = 0;
  while (pos < path_env.size()) {
    const size_t sep = path_env.find(L';', pos);
    std::wstring_view entry =
        sep == std::wstring::npos ? std::wstring_view(path_env).substr(pos)
                                  : std::wstring_view(path_env).substr(pos, sep - pos);
    while (!entry.empty() && (entry.front() == L' ' || entry.front() == L'"')) {
      entry.remove_prefix(1);
    }
    while (!entry.empty() && (entry.back() == L' ' || entry.back() == L'"')) {
      entry.remove_suffix(1);
    }
    if (IsAbsoluteWindowsDirectory(entry)) {
      std::wstring candidate(entry);
      if (candidate.back() != L'\\' && candidate.back() != L'/') {
        candidate.push_back(L'\\');
      }
      candidate += name;
      if (IsRegularWindowsFile(candidate)) {
        return candidate;
      }
    }
    if (sep == std::wstring::npos) break;
    pos = sep + 1;
  }
  return {};
}

inline bool LaunchWindowsProcess(const std::wstring& application_path,
                                 const std::wstring& command_line,
                                 DWORD creation_flags) {
  if (application_path.empty() || command_line.empty()) return false;
  std::wstring mutable_cmdline(command_line);
  mutable_cmdline.push_back(L'\0');
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(application_path.c_str(),
                                 mutable_cmdline.data(), nullptr, nullptr,
                                 FALSE, creation_flags, nullptr, nullptr, &si,
                                 &pi);
  if (!ok) return false;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

}  // namespace detail
#elif defined(__linux__) && !defined(__OHOS__)
namespace detail {

inline bool FindExecutableInPath(std::string_view binary_name) {
  if (binary_name.empty() || binary_name.find('/') != std::string_view::npos) {
    return false;
  }
  const char* path_env = std::getenv("PATH");
  if (!path_env || !*path_env) return false;
  std::string_view remaining(path_env);
  while (!remaining.empty()) {
    const auto colon = remaining.find(':');
    const std::string_view dir = colon == std::string_view::npos
                                     ? remaining
                                     : remaining.substr(0, colon);
    if (!dir.empty()) {
      std::string candidate(dir);
      if (candidate.back() != '/') candidate.push_back('/');
      candidate.append(binary_name);
      struct stat st{};
      if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
          access(candidate.c_str(), X_OK) == 0) {
        return true;
      }
    }
    if (colon == std::string_view::npos) break;
    remaining.remove_prefix(colon + 1);
  }
  return false;
}

}  // namespace detail
#endif

// Launches an interactive local SSH terminal pointing at 127.0.0.1:<bound_port>
// without invoking any shell command interpolation. Returns false when no
// supported terminal launcher is available so the caller can fall back to
// copying the SSH command to the clipboard.
inline bool LaunchSshTerminal(int bound_port, std::string_view ssh_user) {
  if (!IsValidPortNumber(bound_port) || !BuildSshTargetSpec(ssh_user)) {
    return false;
  }

#if defined(_WIN32)
  if (const auto wt_cmd = BuildWindowsWtCommandLine(bound_port, ssh_user)) {
    const std::wstring wt_path = detail::FindWindowsExecutable(L"wt.exe");
    if (!wt_path.empty() &&
        detail::LaunchWindowsProcess(wt_path, detail::Utf8AsciiToWide(*wt_cmd),
                                     0)) {
      return true;
    }
  }
  if (const auto ssh_cmd = BuildWindowsSshCommandLine(bound_port, ssh_user)) {
    std::wstring ssh_path = detail::FindWindowsSystemOpenSshPath();
    if (ssh_path.empty()) {
      ssh_path = detail::FindWindowsExecutable(L"ssh.exe");
    }
    if (!ssh_path.empty() &&
        detail::LaunchWindowsProcess(
            ssh_path, detail::Utf8AsciiToWide(*ssh_cmd), CREATE_NEW_CONSOLE)) {
      return true;
    }
  }
  return false;

#elif defined(__APPLE__)
  const auto argv_strings = BuildMacOsascriptArgv(bound_port, ssh_user);
  if (!argv_strings) return false;
  std::vector<char*> argv;
  argv.reserve(argv_strings->size() + 1);
  for (const auto& item : *argv_strings) {
    argv.push_back(const_cast<char*>(item.c_str()));
  }
  argv.push_back(nullptr);

  pid_t pid = 0;
  char** envp = *_NSGetEnviron();
  if (posix_spawn(&pid, "/usr/bin/osascript", nullptr, nullptr, argv.data(),
                  envp) != 0) {
    return false;
  }
  std::thread([pid] {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
  }).detach();
  return true;

#elif defined(__linux__) && !defined(__OHOS__)
  if (!detail::FindExecutableInPath("ssh")) return false;
  for (std::string_view terminal : kLinuxTerminalCandidates) {
    if (!detail::FindExecutableInPath(terminal)) continue;
    const auto argv_strings =
        BuildLinuxTerminalArgv(terminal, bound_port, ssh_user);
    if (!argv_strings) return false;
    // Prepare argv array prior to fork() so the child performs only
    // async-signal-safe operations before execvp().
    std::vector<char*> argv;
    argv.reserve(argv_strings->size() + 1);
    for (const auto& item : *argv_strings) {
      argv.push_back(const_cast<char*>(item.c_str()));
    }
    argv.push_back(nullptr);

    const pid_t first = fork();
    if (first < 0) return false;
    if (first == 0) {
      (void)setsid();
      const pid_t second = fork();
      if (second == 0) {
        execvp(argv[0], argv.data());
        _exit(127);
      }
      _exit(second < 0 ? 1 : 0);
    }
    int status = 0;
    while (waitpid(first, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
  }
  return false;

#else
  return false;
#endif
}

}  // namespace crossdesk::port_forward_ui

#endif  // _PORT_FORWARD_SSH_LAUNCHER_H_
