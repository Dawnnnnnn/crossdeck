/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _WINDOWS_PTY_HOST_H_
#define _WINDOWS_PTY_HOST_H_

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace crossdesk::pty_host {

#ifndef _CROSSDESK_PTY_HOST_COMMON_TYPES_
#define _CROSSDESK_PTY_HOST_COMMON_TYPES_

struct PtyOpenOptions {
  std::string shell;
  std::string cwd;
  std::string term = "xterm-256color";
  uint16_t cols = 80;
  uint16_t rows = 24;
  bool login = true;
};

struct ExecOptions {
  std::string command;
  std::vector<std::string> args;
  std::string shell;
  std::string cwd;
  uint32_t timeout_sec = 0;
};

struct ResolvedShell {
  std::string name;
  std::string path;
};

struct ExitResult {
  int exit_code = 0;
  std::string signal;
  bool timed_out = false;
};

struct Callbacks {
  std::function<void(const char* data, std::size_t size, bool eof)> on_stdout;
  std::function<void(const char* data, std::size_t size, bool eof)> on_stderr;
  std::function<void(const ExitResult& result)> on_exit;
};

#endif  // _CROSSDESK_PTY_HOST_COMMON_TYPES_

namespace detail {

using CrossDeckHpcon = void*;
using CreatePseudoConsoleFn = HRESULT(WINAPI*)(COORD, HANDLE, HANDLE, DWORD,
                                               CrossDeckHpcon*);
using ResizePseudoConsoleFn = HRESULT(WINAPI*)(CrossDeckHpcon, COORD);
using ClosePseudoConsoleFn = void(WINAPI*)(CrossDeckHpcon);

// Value of PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE in Windows 10 1809+ SDK.
inline constexpr DWORD_PTR kProcThreadAttributePseudoConsole = 0x00020016;

struct ConPtyApi {
  HMODULE kernel32 = nullptr;
  CreatePseudoConsoleFn create = nullptr;
  ResizePseudoConsoleFn resize = nullptr;
  ClosePseudoConsoleFn close = nullptr;

  bool Available() const noexcept {
    return create != nullptr && resize != nullptr && close != nullptr;
  }
};

inline const ConPtyApi& LoadConPtyApi() {
  static const ConPtyApi api = []() {
    ConPtyApi loaded{};
    loaded.kernel32 = ::LoadLibraryExW(L"kernel32.dll", nullptr,
                                       LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (loaded.kernel32) {
      loaded.create = reinterpret_cast<CreatePseudoConsoleFn>(
          ::GetProcAddress(loaded.kernel32, "CreatePseudoConsole"));
      loaded.resize = reinterpret_cast<ResizePseudoConsoleFn>(
          ::GetProcAddress(loaded.kernel32, "ResizePseudoConsole"));
      loaded.close = reinterpret_cast<ClosePseudoConsoleFn>(
          ::GetProcAddress(loaded.kernel32, "ClosePseudoConsole"));
    }
    return loaded;
  }();
  return api;
}

inline std::wstring Utf8ToWide(std::string_view utf8) {
  if (utf8.empty()) return {};
  const int needed = ::MultiByteToWideChar(
      CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring wide(static_cast<std::size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        wide.data(), needed);
  return wide;
}

inline std::string WideToUtf8(std::wstring_view wide) {
  if (wide.empty()) return {};
  const int needed = ::WideCharToMultiByte(
      CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
      nullptr, nullptr);
  if (needed <= 0) return {};
  std::string utf8(static_cast<std::size_t>(needed), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        utf8.data(), needed, nullptr, nullptr);
  return utf8;
}

inline std::string LowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char ch : text) {
    out.push_back(static_cast<char>(std::tolower(ch)));
  }
  return out;
}

inline std::wstring SearchExecutable(const wchar_t* exe_name) {
  wchar_t buf[MAX_PATH * 4]{};
  constexpr DWORD kBufCap = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
  const DWORD len = ::SearchPathW(nullptr, exe_name, nullptr, kBufCap, buf,
                                  nullptr);
  if (len > 0 && len < kBufCap) {
    return std::wstring(buf, len);
  }
  return {};
}

inline std::wstring System32Path(const wchar_t* rel_path) {
  wchar_t sys_dir[MAX_PATH]{};
  const UINT len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) return {};
  std::wstring full(sys_dir, len);
  if (!full.empty() && full.back() != L'\\') full.push_back(L'\\');
  full += rel_path;
  if (::GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES) {
    return full;
  }
  return {};
}

inline std::wstring QuoteWindowsArg(const std::wstring& arg) {
  if (arg.empty()) return L"\"\"";
  if (arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
  std::wstring out = L"\"";
  std::size_t backslashes = 0;
  for (wchar_t ch : arg) {
    if (ch == L'\\') {
      ++backslashes;
    } else if (ch == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
    } else {
      out.append(backslashes, L'\\');
      backslashes = 0;
      out.push_back(ch);
    }
  }
  out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
  return out;
}

inline std::wstring Base64EncodeUtf16Le(const std::wstring& wide) {
  static constexpr wchar_t kTable[] =
      L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::vector<uint8_t> bytes;
  bytes.reserve(wide.size() * 2);
  for (wchar_t ch : wide) {
    const uint16_t u = static_cast<uint16_t>(ch);
    bytes.push_back(static_cast<uint8_t>(u & 0xFFu));
    bytes.push_back(static_cast<uint8_t>((u >> 8) & 0xFFu));
  }
  std::wstring out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  for (std::size_t i = 0; i < bytes.size(); i += 3) {
    const uint32_t b0 = bytes[i];
    const uint32_t b1 = (i + 1 < bytes.size()) ? bytes[i + 1] : 0;
    const uint32_t b2 = (i + 2 < bytes.size()) ? bytes[i + 2] : 0;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kTable[(triple >> 18) & 0x3Fu]);
    out.push_back(kTable[(triple >> 12) & 0x3Fu]);
    out.push_back((i + 1 < bytes.size()) ? kTable[(triple >> 6) & 0x3Fu]
                                         : L'=');
    out.push_back((i + 2 < bytes.size()) ? kTable[triple & 0x3Fu] : L'=');
  }
  return out;
}

inline HANDLE CreateKillOnCloseJob() {
  HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
  if (!job) return nullptr;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
  info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info,
                                 sizeof(info))) {
    ::CloseHandle(job);
    return nullptr;
  }
  return job;
}

inline void SafeCloseHandle(HANDLE& h) noexcept {
  if (h && h != INVALID_HANDLE_VALUE) {
    ::CloseHandle(h);
  }
  h = nullptr;
}

}  // namespace detail

// Fail-closed security guard: returns true if the current process runs as
// Windows NT AUTHORITY\SYSTEM (or if token identity cannot be verified).
inline bool IsRunningAsLocalSystem() noexcept {
  HANDLE token = nullptr;
  if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) ||
      !token) {
    return true;
  }
  DWORD needed = 0;
  ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
  if (needed == 0) {
    ::CloseHandle(token);
    return true;
  }
  std::vector<uint8_t> buf(needed);
  if (!::GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
    ::CloseHandle(token);
    return true;
  }
  ::CloseHandle(token);

  const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
  if (!user || !user->User.Sid) return true;

  BYTE system_sid[SECURITY_MAX_SID_SIZE]{};
  DWORD sid_size = sizeof(system_sid);
  if (!::CreateWellKnownSid(WinLocalSystemSid, nullptr, system_sid,
                            &sid_size)) {
    return true;
  }
  return ::EqualSid(user->User.Sid, system_sid) != FALSE;
}

inline const char* HostPlatformName() noexcept { return "windows"; }

inline ResolvedShell DetectDefaultShell() {
  if (auto pwsh = detail::SearchExecutable(L"pwsh.exe"); !pwsh.empty()) {
    return {"pwsh", detail::WideToUtf8(pwsh)};
  }
  if (auto ps = detail::System32Path(L"WindowsPowerShell\\v1.0\\powershell.exe");
      !ps.empty()) {
    return {"powershell", detail::WideToUtf8(ps)};
  }
  if (auto ps = detail::SearchExecutable(L"powershell.exe"); !ps.empty()) {
    return {"powershell", detail::WideToUtf8(ps)};
  }
  if (auto cmd = detail::System32Path(L"cmd.exe"); !cmd.empty()) {
    return {"cmd", detail::WideToUtf8(cmd)};
  }
  return {"cmd", "cmd.exe"};
}

inline std::optional<ResolvedShell> ResolveRequestedShell(
    std::string_view requested) {
  if (requested.empty()) {
    return DetectDefaultShell();
  }
  const std::string lower = detail::LowerAscii(requested);
  if (lower == "pwsh" || lower == "pwsh.exe") {
    if (auto p = detail::SearchExecutable(L"pwsh.exe"); !p.empty()) {
      return ResolvedShell{"pwsh", detail::WideToUtf8(p)};
    }
    return std::nullopt;
  }
  if (lower == "powershell" || lower == "powershell.exe") {
    if (auto p =
            detail::System32Path(L"WindowsPowerShell\\v1.0\\powershell.exe");
        !p.empty()) {
      return ResolvedShell{"powershell", detail::WideToUtf8(p)};
    }
    if (auto p = detail::SearchExecutable(L"powershell.exe"); !p.empty()) {
      return ResolvedShell{"powershell", detail::WideToUtf8(p)};
    }
    return std::nullopt;
  }
  if (lower == "cmd" || lower == "cmd.exe") {
    if (auto p = detail::System32Path(L"cmd.exe"); !p.empty()) {
      return ResolvedShell{"cmd", detail::WideToUtf8(p)};
    }
    if (auto p = detail::SearchExecutable(L"cmd.exe"); !p.empty()) {
      return ResolvedShell{"cmd", detail::WideToUtf8(p)};
    }
    return std::nullopt;
  }
  return std::nullopt;
}

class NativeShellProcess {
 public:
  NativeShellProcess() = default;
  ~NativeShellProcess() { Terminate("destroyed"); }

  NativeShellProcess(const NativeShellProcess&) = delete;
  NativeShellProcess& operator=(const NativeShellProcess&) = delete;

  bool StartPty(const PtyOpenOptions& options, Callbacks callbacks,
                ResolvedShell* resolved_out, uint32_t* pid_out,
                std::string* error_code_out, std::string* error_msg_out) {
    if (IsRunningAsLocalSystem()) {
      SetError(error_code_out, error_msg_out, "local_system_forbidden",
               "Remote shell is forbidden in Windows LocalSystem context");
      return false;
    }
    const auto& api = detail::LoadConPtyApi();
    if (!api.Available()) {
      SetError(error_code_out, error_msg_out, "unsupported_platform",
               "Windows ConPTY API is unavailable on this OS build");
      return false;
    }
    auto resolved = ResolveRequestedShell(options.shell);
    if (!resolved) {
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "Requested shell is not available on this host");
      return false;
    }

    std::wstring cwd_w;
    if (!options.cwd.empty()) {
      cwd_w = detail::Utf8ToWide(options.cwd);
      const DWORD attr = ::GetFileAttributesW(cwd_w.c_str());
      if (attr == INVALID_FILE_ATTRIBUTES ||
          (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        SetError(error_code_out, error_msg_out, "spawn_failed",
                 "Requested working directory does not exist");
        return false;
      }
    }

    HANDLE pty_in_read = nullptr;
    HANDLE pty_in_write = nullptr;
    HANDLE pty_out_read = nullptr;
    HANDLE pty_out_write = nullptr;
    if (!::CreatePipe(&pty_in_read, &pty_in_write, nullptr, 0) ||
        !::CreatePipe(&pty_out_read, &pty_out_write, nullptr, 0)) {
      detail::SafeCloseHandle(pty_in_read);
      detail::SafeCloseHandle(pty_in_write);
      detail::SafeCloseHandle(pty_out_read);
      detail::SafeCloseHandle(pty_out_write);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "CreatePipe failed");
      return false;
    }

    COORD size{};
    size.X = static_cast<SHORT>(options.cols);
    size.Y = static_cast<SHORT>(options.rows);
    detail::CrossDeckHpcon hpcon = nullptr;
    const HRESULT hr =
        api.create(size, pty_in_read, pty_out_write, 0, &hpcon);
    detail::SafeCloseHandle(pty_in_read);
    detail::SafeCloseHandle(pty_out_write);
    if (FAILED(hr) || !hpcon) {
      detail::SafeCloseHandle(pty_in_write);
      detail::SafeCloseHandle(pty_out_read);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "CreatePseudoConsole failed");
      return false;
    }

    SIZE_T attr_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attr_list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!::InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size) ||
        !::UpdateProcThreadAttribute(
            attr_list, 0, detail::kProcThreadAttributePseudoConsole, hpcon,
            sizeof(hpcon), nullptr, nullptr)) {
      api.close(hpcon);
      detail::SafeCloseHandle(pty_in_write);
      detail::SafeCloseHandle(pty_out_read);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "InitializeProcThreadAttributeList failed");
      return false;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    si.lpAttributeList = attr_list;

    std::wstring cmdline = detail::QuoteWindowsArg(detail::Utf8ToWide(resolved->path));
    if (resolved->name == "pwsh" || resolved->name == "powershell") {
      cmdline += L" -NoLogo";
    }
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    PROCESS_INFORMATION pi{};
    const BOOL created = ::CreateProcessW(
        nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr,
        cwd_w.empty() ? nullptr : cwd_w.c_str(), &si.StartupInfo, &pi);
    ::DeleteProcThreadAttributeList(attr_list);
    if (!created) {
      api.close(hpcon);
      detail::SafeCloseHandle(pty_in_write);
      detail::SafeCloseHandle(pty_out_read);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "CreateProcessW for ConPTY failed");
      return false;
    }

    HANDLE job = detail::CreateKillOnCloseJob();
    if (job) {
      if (!::AssignProcessToJobObject(job, pi.hProcess)) {
        detail::SafeCloseHandle(job);
      }
    }
    ::ResumeThread(pi.hThread);
    detail::SafeCloseHandle(pi.hThread);

    {
      std::lock_guard lock(handle_mutex_);
      is_pty_ = true;
      hpcon_ = hpcon;
      job_handle_ = job;
      process_handle_ = pi.hProcess;
      process_id_ = pi.dwProcessId;
      stdin_write_ = pty_in_write;
      stdout_read_ = pty_out_read;
      running_.store(true, std::memory_order_release);
      terminated_.store(false, std::memory_order_release);
    }
    callbacks_ = std::move(callbacks);
    if (resolved_out) *resolved_out = *resolved;
    if (pid_out) *pid_out = static_cast<uint32_t>(pi.dwProcessId);

    stdout_thread_ = std::thread([this]() { ReadPipeLoop(false); });
    watcher_thread_ = std::thread([this]() { WatchPtyProcess(); });
    return true;
  }

  bool StartExec(const ExecOptions& options, Callbacks callbacks,
                 ResolvedShell* resolved_out, uint32_t* pid_out,
                 std::string* error_code_out, std::string* error_msg_out) {
    if (IsRunningAsLocalSystem()) {
      SetError(error_code_out, error_msg_out, "local_system_forbidden",
               "Remote shell is forbidden in Windows LocalSystem context");
      return false;
    }
    if (options.command.empty()) {
      SetError(error_code_out, error_msg_out, "invalid_request",
               "Command must not be empty");
      return false;
    }
    auto resolved = ResolveRequestedShell(options.shell);
    if (!resolved) {
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "Requested shell is not available on this host");
      return false;
    }

    std::wstring cwd_w;
    if (!options.cwd.empty()) {
      cwd_w = detail::Utf8ToWide(options.cwd);
      const DWORD attr = ::GetFileAttributesW(cwd_w.c_str());
      if (attr == INVALID_FILE_ATTRIBUTES ||
          (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        SetError(error_code_out, error_msg_out, "spawn_failed",
                 "Requested working directory does not exist");
        return false;
      }
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE in_read = nullptr, in_write = nullptr;
    HANDLE out_read = nullptr, out_write = nullptr;
    HANDLE err_read = nullptr, err_write = nullptr;
    if (!::CreatePipe(&in_read, &in_write, &sa, 0) ||
        !::CreatePipe(&out_read, &out_write, &sa, 0) ||
        !::CreatePipe(&err_read, &err_write, &sa, 0)) {
      detail::SafeCloseHandle(in_read);
      detail::SafeCloseHandle(in_write);
      detail::SafeCloseHandle(out_read);
      detail::SafeCloseHandle(out_write);
      detail::SafeCloseHandle(err_read);
      detail::SafeCloseHandle(err_write);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "CreatePipe failed");
      return false;
    }
    ::SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmdline;
    if (options.args.empty()) {
      const std::wstring shell_w = detail::Utf8ToWide(resolved->path);
      if (resolved->name == "cmd") {
        cmdline = detail::QuoteWindowsArg(shell_w) + L" /D /C " +
                  detail::Utf8ToWide(options.command);
      } else {
        const std::wstring encoded =
            detail::Base64EncodeUtf16Le(detail::Utf8ToWide(options.command));
        cmdline = detail::QuoteWindowsArg(shell_w) +
                  L" -NoLogo -NoProfile -NonInteractive -EncodedCommand " +
                  encoded;
      }
    } else {
      cmdline = detail::QuoteWindowsArg(detail::Utf8ToWide(options.command));
      for (const auto& arg : options.args) {
        cmdline.push_back(L' ');
        cmdline += detail::QuoteWindowsArg(detail::Utf8ToWide(arg));
      }
    }
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_read;
    si.hStdOutput = out_write;
    si.hStdError = err_write;

    PROCESS_INFORMATION pi{};
    const BOOL created = ::CreateProcessW(
        nullptr, cmd_buf.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
        cwd_w.empty() ? nullptr : cwd_w.c_str(), &si, &pi);
    detail::SafeCloseHandle(in_read);
    detail::SafeCloseHandle(out_write);
    detail::SafeCloseHandle(err_write);
    if (!created) {
      detail::SafeCloseHandle(in_write);
      detail::SafeCloseHandle(out_read);
      detail::SafeCloseHandle(err_read);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "CreateProcessW for exec failed");
      return false;
    }

    HANDLE job = detail::CreateKillOnCloseJob();
    if (job) {
      if (!::AssignProcessToJobObject(job, pi.hProcess)) {
        detail::SafeCloseHandle(job);
      }
    }
    ::ResumeThread(pi.hThread);
    detail::SafeCloseHandle(pi.hThread);

    {
      std::lock_guard lock(handle_mutex_);
      is_pty_ = false;
      job_handle_ = job;
      process_handle_ = pi.hProcess;
      process_id_ = pi.dwProcessId;
      stdin_write_ = in_write;
      stdout_read_ = out_read;
      stderr_read_ = err_read;
      exec_timeout_sec_ = options.timeout_sec;
      running_.store(true, std::memory_order_release);
      terminated_.store(false, std::memory_order_release);
    }
    callbacks_ = std::move(callbacks);
    if (resolved_out) *resolved_out = *resolved;
    if (pid_out) *pid_out = static_cast<uint32_t>(pi.dwProcessId);

    stdout_thread_ = std::thread([this]() { ReadPipeLoop(false); });
    stderr_thread_ = std::thread([this]() { ReadPipeLoop(true); });
    watcher_thread_ = std::thread([this]() { WatchExecProcess(); });
    return true;
  }

  bool WriteStdin(const char* data, std::size_t size, bool eof = false) {
    std::lock_guard lock(write_mutex_);
    HANDLE pipe = nullptr;
    bool is_pty = false;
    {
      std::lock_guard h_lock(handle_mutex_);
      if (!running_.load(std::memory_order_acquire)) return false;
      pipe = stdin_write_;
      is_pty = is_pty_;
    }
    if (!pipe) return false;
    bool ok = true;
    std::size_t written = 0;
    while (size > 0 && data && written < size) {
      DWORD chunk = 0;
      const DWORD to_write = static_cast<DWORD>(
          (std::min<std::size_t>)(size - written, 65536));
      if (!::WriteFile(pipe, data + written, to_write, &chunk, nullptr)) {
        ok = false;
        break;
      }
      written += chunk;
    }
    if (eof) {
      if (is_pty) {
        const char ctrl_d = 0x04;
        DWORD ignored = 0;
        (void)::WriteFile(pipe, &ctrl_d, 1, &ignored, nullptr);
      } else {
        std::lock_guard h_lock(handle_mutex_);
        detail::SafeCloseHandle(stdin_write_);
      }
    }
    return ok;
  }

  bool Resize(uint16_t cols, uint16_t rows) {
    std::lock_guard lock(handle_mutex_);
    if (!running_.load(std::memory_order_acquire) || !is_pty_ || !hpcon_) {
      return false;
    }
    const auto& api = detail::LoadConPtyApi();
    if (!api.Available()) return false;
    COORD size{};
    size.X = static_cast<SHORT>(cols);
    size.Y = static_cast<SHORT>(rows);
    return SUCCEEDED(api.resize(hpcon_, size));
  }

  bool SendSignal(std::string_view signal_name) {
    if (signal_name == "EOF") {
      return WriteStdin(nullptr, 0, /*eof=*/true);
    }
    bool is_pty = false;
    {
      std::lock_guard lock(handle_mutex_);
      is_pty = is_pty_;
    }
    if (signal_name == "SIGINT" && is_pty) {
      const char ctrl_c = 0x03;
      return WriteStdin(&ctrl_c, 1, false);
    }
    if (signal_name == "SIGINT" || signal_name == "SIGTERM" ||
        signal_name == "SIGHUP" || signal_name == "SIGKILL" ||
        signal_name == "SIGQUIT") {
      KillJobOrProcess(130);
      return true;
    }
    return false;
  }

  void Terminate(std::string_view /*reason*/ = {}) {
    terminated_.store(true, std::memory_order_release);
    KillJobOrProcess(1);
    ClosePseudoConsoleIfOpen();

    if (watcher_thread_.joinable()) {
      if (watcher_thread_.get_id() == std::this_thread::get_id()) {
        watcher_thread_.detach();
      } else {
        watcher_thread_.join();
      }
    } else {
      if (stdout_thread_.joinable() &&
          stdout_thread_.get_id() != std::this_thread::get_id()) {
        stdout_thread_.join();
      }
      if (stderr_thread_.joinable() &&
          stderr_thread_.get_id() != std::this_thread::get_id()) {
        stderr_thread_.join();
      }
    }
    running_.store(false, std::memory_order_release);
    CloseAllHandles();
  }

  bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }

  uint32_t Pid() const noexcept {
    std::lock_guard lock(handle_mutex_);
    return static_cast<uint32_t>(process_id_);
  }

 private:
  static void SetError(std::string* code_out, std::string* msg_out,
                       std::string_view code, std::string_view msg) {
    if (code_out) *code_out = std::string(code);
    if (msg_out) *msg_out = std::string(msg);
  }

  void KillJobOrProcess(UINT exit_code) {
    std::lock_guard lock(handle_mutex_);
    if (job_handle_) {
      ::TerminateJobObject(job_handle_, exit_code);
    }
    if (process_handle_) {
      ::TerminateProcess(process_handle_, exit_code);
    }
  }

  void ClosePseudoConsoleIfOpen() {
    detail::CrossDeckHpcon hpcon = nullptr;
    {
      std::lock_guard lock(handle_mutex_);
      hpcon = hpcon_;
      hpcon_ = nullptr;
    }
    if (hpcon) {
      const auto& api = detail::LoadConPtyApi();
      if (api.close) api.close(hpcon);
    }
  }

  void CloseAllHandles() {
    running_.store(false, std::memory_order_release);
    ClosePseudoConsoleIfOpen();
    std::lock_guard write_lock(write_mutex_);
    std::lock_guard lock(handle_mutex_);
    detail::SafeCloseHandle(stdin_write_);
    detail::SafeCloseHandle(stdout_read_);
    detail::SafeCloseHandle(stderr_read_);
    detail::SafeCloseHandle(process_handle_);
    detail::SafeCloseHandle(job_handle_);
    process_id_ = 0;
  }

  void ReadPipeLoop(bool is_err) {
    HANDLE pipe = nullptr;
    {
      std::lock_guard lock(handle_mutex_);
      pipe = is_err ? stderr_read_ : stdout_read_;
    }
    char buf[16 * 1024];
    while (pipe) {
      DWORD read_bytes = 0;
      const BOOL ok = ::ReadFile(pipe, buf, static_cast<DWORD>(sizeof(buf)),
                                 &read_bytes, nullptr);
      if (!ok || read_bytes == 0) break;
      if (is_err) {
        if (callbacks_.on_stderr) {
          callbacks_.on_stderr(buf, static_cast<std::size_t>(read_bytes), false);
        }
      } else {
        if (callbacks_.on_stdout) {
          callbacks_.on_stdout(buf, static_cast<std::size_t>(read_bytes), false);
        }
      }
    }
    if (is_err) {
      if (callbacks_.on_stderr) callbacks_.on_stderr(nullptr, 0, true);
    } else {
      if (callbacks_.on_stdout) callbacks_.on_stdout(nullptr, 0, true);
    }
  }

  void WatchPtyProcess() {
    HANDLE proc = nullptr;
    {
      std::lock_guard lock(handle_mutex_);
      proc = process_handle_;
    }
    if (proc) {
      ::WaitForSingleObject(proc, INFINITE);
    }
    DWORD raw_code = 0;
    if (proc) {
      ::GetExitCodeProcess(proc, &raw_code);
    }
    // Closing ConPTY flushes remaining output and signals EOF to stdout_thread_.
    ClosePseudoConsoleIfOpen();
    {
      std::lock_guard lock(handle_mutex_);
      detail::SafeCloseHandle(job_handle_);
    }
    if (stdout_thread_.joinable() &&
        stdout_thread_.get_id() != std::this_thread::get_id()) {
      stdout_thread_.join();
    }
    ExitResult res{};
    res.exit_code = static_cast<int>(raw_code);
    running_.store(false, std::memory_order_release);
    if (callbacks_.on_exit) {
      callbacks_.on_exit(res);
    }
  }

  void WatchExecProcess() {
    HANDLE proc = nullptr;
    uint32_t timeout_sec = 0;
    {
      std::lock_guard lock(handle_mutex_);
      proc = process_handle_;
      timeout_sec = exec_timeout_sec_;
    }
    bool timed_out = false;
    if (proc) {
      const DWORD wait_ms =
          timeout_sec > 0 ? static_cast<DWORD>(timeout_sec) * 1000u : INFINITE;
      const DWORD wait_res = ::WaitForSingleObject(proc, wait_ms);
      if (wait_res == WAIT_TIMEOUT) {
        timed_out = true;
        KillJobOrProcess(124);
        ::WaitForSingleObject(proc, 3000);
      }
    }
    DWORD raw_code = timed_out ? 124 : 0;
    if (proc && !timed_out) {
      ::GetExitCodeProcess(proc, &raw_code);
    }
    {
      std::lock_guard lock(handle_mutex_);
      detail::SafeCloseHandle(job_handle_);
    }
    if (stdout_thread_.joinable() &&
        stdout_thread_.get_id() != std::this_thread::get_id()) {
      stdout_thread_.join();
    }
    if (stderr_thread_.joinable() &&
        stderr_thread_.get_id() != std::this_thread::get_id()) {
      stderr_thread_.join();
    }
    ExitResult res{};
    res.exit_code = timed_out ? 124 : static_cast<int>(raw_code);
    res.timed_out = timed_out;
    running_.store(false, std::memory_order_release);
    if (callbacks_.on_exit) {
      callbacks_.on_exit(res);
    }
  }

  mutable std::mutex handle_mutex_;
  std::mutex write_mutex_;
  bool is_pty_ = false;
  detail::CrossDeckHpcon hpcon_ = nullptr;
  HANDLE job_handle_ = nullptr;
  HANDLE process_handle_ = nullptr;
  DWORD process_id_ = 0;
  HANDLE stdin_write_ = nullptr;
  HANDLE stdout_read_ = nullptr;
  HANDLE stderr_read_ = nullptr;
  uint32_t exec_timeout_sec_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> terminated_{false};
  Callbacks callbacks_{};
  std::thread stdout_thread_;
  std::thread stderr_thread_;
  std::thread watcher_thread_;
};

}  // namespace crossdesk::pty_host

#endif  // _WIN32

#endif  // _WINDOWS_PTY_HOST_H_
