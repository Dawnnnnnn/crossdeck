/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_COMMON_CRASH_DIAGNOSTICS_H_
#define CROSSDESK_COMMON_CRASH_DIAGNOSTICS_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if __has_include(<dbghelp.h>)
#include <dbghelp.h>
#define CROSSDESK_HAS_DBGHELP_HEADER 1
#else
#define CROSSDESK_HAS_DBGHELP_HEADER 0
#endif
#elif defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#if defined(__GLIBC__) || defined(__APPLE__)
#include <execinfo.h>
#define CROSSDESK_HAS_EXECINFO 1
#else
#define CROSSDESK_HAS_EXECINFO 0
#endif
#endif

namespace crossdesk::crash_diagnostics {

inline constexpr size_t kDefaultMaxRetainedDumps = 5;
inline constexpr char kCrashSubdirectory[] = "crashes";
inline constexpr char kCrashFilePrefix[] = "crash-";

inline const char* SignalNameAsyncSafe(int sig) noexcept {
#if !defined(_WIN32)
  switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGABRT: return "SIGABRT";
    case SIGBUS:  return "SIGBUS";
    case SIGFPE:  return "SIGFPE";
    case SIGILL:  return "SIGILL";
    default:      return "UNKNOWN_SIGNAL";
  }
#else
  (void)sig;
  return "EXCEPTION";
#endif
}

namespace detail {

inline size_t AppendBytes(char* buf, size_t cap, size_t pos,
                          const char* data, size_t len) noexcept {
  if (!buf || cap == 0 || pos >= cap - 1) return pos;
  const size_t avail = (cap - 1) - pos;
  const size_t count = len < avail ? len : avail;
  for (size_t i = 0; i < count; ++i) buf[pos + i] = data[i];
  buf[pos + count] = '\0';
  return pos + count;
}

inline size_t AppendLiteral(char* buf, size_t cap, size_t pos,
                            const char* text) noexcept {
  if (!text) return pos;
  size_t len = 0;
  while (text[len] != '\0') ++len;
  return AppendBytes(buf, cap, pos, text, len);
}

inline size_t AppendUInt64Dec(char* buf, size_t cap, size_t pos,
                              uint64_t value) noexcept {
  char digits[24];
  size_t count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10u));
    value /= 10u;
  } while (value != 0 && count < sizeof(digits));
  for (size_t i = 0; i < count / 2; ++i) {
    const char tmp = digits[i];
    digits[i] = digits[count - 1 - i];
    digits[count - 1 - i] = tmp;
  }
  return AppendBytes(buf, cap, pos, digits, count);
}

inline size_t AppendInt64Dec(char* buf, size_t cap, size_t pos,
                             int64_t value) noexcept {
  if (value < 0) {
    pos = AppendLiteral(buf, cap, pos, "-");
    const uint64_t mag = static_cast<uint64_t>(-(value + 1)) + 1u;
    return AppendUInt64Dec(buf, cap, pos, mag);
  }
  return AppendUInt64Dec(buf, cap, pos, static_cast<uint64_t>(value));
}

inline size_t AppendUInt64Hex(char* buf, size_t cap, size_t pos,
                              uint64_t value, size_t min_digits = 0) noexcept {
  static constexpr char kHex[] = "0123456789abcdef";
  char digits[16];
  size_t count = 0;
  do {
    digits[count++] = kHex[value & 0xfu];
    value >>= 4u;
  } while ((value != 0 || count < min_digits) && count < sizeof(digits));
  for (size_t i = 0; i < count / 2; ++i) {
    const char tmp = digits[i];
    digits[i] = digits[count - 1 - i];
    digits[count - 1 - i] = tmp;
  }
  pos = AppendLiteral(buf, cap, pos, "0x");
  return AppendBytes(buf, cap, pos, digits, count);
}

inline bool IsCrashArtifactName(std::string_view name) noexcept {
  if (name.size() <= 10) return false;
  if (name.compare(0, 6, kCrashFilePrefix) != 0) return false;
  const bool is_log = name.size() > 4 &&
                      name.compare(name.size() - 4, 4, ".log") == 0;
  const bool is_dmp = name.size() > 4 &&
                      name.compare(name.size() - 4, 4, ".dmp") == 0;
  if (!is_log && !is_dmp) return false;
  for (char ch : name) {
    if (ch == '/' || ch == '\\' || ch == '\0') return false;
  }
  return true;
}

inline std::string CrashStem(std::string_view filename) {
  if (filename.size() <= 4) return std::string(filename);
  return std::string(filename.substr(0, filename.size() - 4));
}

struct RuntimeState {
  static constexpr size_t kPathCap = 1024;
  static constexpr size_t kVersionCap = 64;

  char dump_dir[kPathCap]{};
  char app_version[kVersionCap]{};
  size_t dump_dir_len = 0;
  size_t app_version_len = 0;
  std::atomic<bool> installed{false};
  std::atomic_flag handling = ATOMIC_FLAG_INIT;

#if defined(_WIN32)
  wchar_t dump_dir_wide[kPathCap]{};
  size_t dump_dir_wide_len = 0;
  LPTOP_LEVEL_EXCEPTION_FILTER previous_filter = nullptr;
#elif defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  static constexpr int kSignals[5] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL};
  struct sigaction previous_actions[5]{};
  bool previous_valid[5]{};
  alignas(16) unsigned char alt_stack_mem[64 * 1024]{};
  bool alt_stack_installed = false;
#endif
};

inline RuntimeState& State() noexcept {
  static RuntimeState state;
  return state;
}

#if defined(_WIN32)
#if !CROSSDESK_HAS_DBGHELP_HEADER
#pragma pack(push, 4)
struct MiniDumpExceptionInfoCompat {
  DWORD ThreadId;
  PEXCEPTION_POINTERS ExceptionPointers;
  BOOL ClientPointers;
};
#pragma pack(pop)
using MiniDumpExceptionInfoType = MiniDumpExceptionInfoCompat;
constexpr DWORD kMiniDumpTypeFlags = 0x00000000u | 0x00001000u | 0x00000020u;
#else
using MiniDumpExceptionInfoType = MINIDUMP_EXCEPTION_INFORMATION;
constexpr DWORD kMiniDumpTypeFlags =
    MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules;
#endif

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(
    HANDLE, DWORD, HANDLE, DWORD, MiniDumpExceptionInfoType*, void*, void*);

inline void AppendWideAscii(wchar_t* dst, size_t cap, size_t& pos,
                            const char* src) noexcept {
  if (!dst || !src || cap == 0) return;
  for (size_t i = 0; src[i] != '\0' && pos + 1 < cap; ++i) {
    dst[pos++] = static_cast<wchar_t>(static_cast<unsigned char>(src[i]));
  }
  dst[pos] = L'\0';
}

inline void AppendWideUInt64(wchar_t* dst, size_t cap, size_t& pos,
                             uint64_t value, size_t min_digits = 0) noexcept {
  char digits[24];
  size_t count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10u));
    value /= 10u;
  } while ((value != 0 || count < min_digits) && count < sizeof(digits));
  for (size_t i = count; i > 0 && pos + 1 < cap; --i) {
    dst[pos++] = static_cast<wchar_t>(digits[i - 1]);
  }
  if (pos < cap) dst[pos] = L'\0';
}

inline void WriteAllHandle(HANDLE file, const char* data, size_t len) noexcept {
  if (file == INVALID_HANDLE_VALUE || !data || len == 0) return;
  size_t offset = 0;
  while (offset < len) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(
        (len - offset) > 65536u ? 65536u : (len - offset));
    if (!WriteFile(file, data + offset, chunk, &written, nullptr) || written == 0)
      break;
    offset += written;
  }
}

inline LONG WINAPI UnhandledExceptionHandler(EXCEPTION_POINTERS* info) {
  auto& st = State();
  if (st.handling.test_and_set(std::memory_order_acq_rel)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }

  SYSTEMTIME utc{};
  GetSystemTime(&utc);
  const DWORD pid = GetCurrentProcessId();
  const DWORD tid = GetCurrentThreadId();

  // Build stem: <dump_dir>\crash-YYYYMMDD-HHMMSS-<pid>
  wchar_t base_path[RuntimeState::kPathCap + 64]{};
  size_t base_pos = 0;
  for (size_t i = 0; i < st.dump_dir_wide_len && base_pos + 1 < RuntimeState::kPathCap; ++i) {
    base_path[base_pos++] = st.dump_dir_wide[i];
  }
  if (base_pos > 0 && base_path[base_pos - 1] != L'\\' && base_path[base_pos - 1] != L'/') {
    base_path[base_pos++] = L'\\';
  }
  AppendWideAscii(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, kCrashFilePrefix);
  AppendWideUInt64(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, utc.wYear, 4);
  AppendWideUInt64(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, utc.wMonth, 2);
  AppendWideUInt64(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, utc.wDay, 2);
  AppendWideAscii(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, "-");
  AppendWideUInt64(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, utc.wHour, 2);
  AppendWideUInt64(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, utc.wMinute, 2);
  AppendWideUInt64(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, utc.wSecond, 2);
  AppendWideAscii(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, "-");
  AppendWideUInt64(base_path, sizeof(base_path) / sizeof(wchar_t), base_pos, pid);

  // 1. Write lightweight minidump via System32 dbghelp.dll only (no DLL hijacking).
  bool dmp_written = false;
  HMODULE dbghelp = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (dbghelp) {
    auto write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
        GetProcAddress(dbghelp, "MiniDumpWriteDump"));
    if (write_dump) {
      wchar_t dmp_path[RuntimeState::kPathCap + 80]{};
      size_t dmp_pos = 0;
      for (size_t i = 0; i < base_pos; ++i) dmp_path[dmp_pos++] = base_path[i];
      AppendWideAscii(dmp_path, sizeof(dmp_path) / sizeof(wchar_t), dmp_pos, ".dmp");
      HANDLE dmp_file = CreateFileW(dmp_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
      if (dmp_file != INVALID_HANDLE_VALUE) {
        MiniDumpExceptionInfoType mei{};
        mei.ThreadId = tid;
        mei.ExceptionPointers = info;
        mei.ClientPointers = FALSE;
        dmp_written = write_dump(GetCurrentProcess(), pid, dmp_file,
                                 kMiniDumpTypeFlags, info ? &mei : nullptr,
                                 nullptr, nullptr) != FALSE;
        if (!dmp_written) {
          // Retry with minimal flags if extended flags are unsupported on older dbghelp.
          SetFilePointer(dmp_file, 0, nullptr, FILE_BEGIN);
          SetEndOfFile(dmp_file);
          dmp_written = write_dump(GetCurrentProcess(), pid, dmp_file,
                                   0u /* MiniDumpNormal */, info ? &mei : nullptr,
                                   nullptr, nullptr) != FALSE;
        }
        FlushFileBuffers(dmp_file);
        CloseHandle(dmp_file);
        if (!dmp_written) DeleteFileW(dmp_path);
      }
    }
    FreeLibrary(dbghelp);
  }

  // 2. Write concise text summary (no heap allocations, module basename only).
  wchar_t log_path[RuntimeState::kPathCap + 80]{};
  size_t log_pos = 0;
  for (size_t i = 0; i < base_pos; ++i) log_path[log_pos++] = base_path[i];
  AppendWideAscii(log_path, sizeof(log_path) / sizeof(wchar_t), log_pos, ".log");
  HANDLE log_file = CreateFileW(log_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
  if (log_file != INVALID_HANDLE_VALUE) {
    char summary[2048]{};
    size_t pos = 0;
    pos = AppendLiteral(summary, sizeof(summary), pos, "CrossDeck native crash summary\n");
    pos = AppendLiteral(summary, sizeof(summary), pos, "Platform: Windows\nVersion: ");
    pos = AppendBytes(summary, sizeof(summary), pos, st.app_version, st.app_version_len);
    pos = AppendLiteral(summary, sizeof(summary), pos, "\nProcessBits: ");
    pos = AppendUInt64Dec(summary, sizeof(summary), pos, sizeof(void*) * 8);
    pos = AppendLiteral(summary, sizeof(summary), pos, "\nPID: ");
    pos = AppendUInt64Dec(summary, sizeof(summary), pos, pid);
    pos = AppendLiteral(summary, sizeof(summary), pos, " TID: ");
    pos = AppendUInt64Dec(summary, sizeof(summary), pos, tid);
    pos = AppendLiteral(summary, sizeof(summary), pos, "\nMinidumpWritten: ");
    pos = AppendLiteral(summary, sizeof(summary), pos, dmp_written ? "yes" : "no");
    if (info && info->ExceptionRecord) {
      const auto* rec = info->ExceptionRecord;
      const uintptr_t addr = reinterpret_cast<uintptr_t>(rec->ExceptionAddress);
      pos = AppendLiteral(summary, sizeof(summary), pos, "\nExceptionCode: ");
      pos = AppendUInt64Hex(summary, sizeof(summary), pos, rec->ExceptionCode, 8);
      pos = AppendLiteral(summary, sizeof(summary), pos, "\nExceptionAddress: ");
      pos = AppendUInt64Hex(summary, sizeof(summary), pos, addr, sizeof(void*) * 2);
      HMODULE mod = nullptr;
      if (GetModuleHandleExW(
              GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
              reinterpret_cast<LPCWSTR>(rec->ExceptionAddress), &mod) &&
          mod) {
        wchar_t mod_path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(mod, mod_path, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
          size_t base_idx = 0;
          for (DWORD i = 0; i < len; ++i) {
            if (mod_path[i] == L'\\' || mod_path[i] == L'/') base_idx = i + 1;
          }
          char mod_name[260]{};
          size_t out_len = 0;
          for (size_t i = base_idx; i < len && out_len + 1 < sizeof(mod_name); ++i) {
            const wchar_t wc = mod_path[i];
            mod_name[out_len++] = (wc >= 0x20 && wc < 0x7f) ? static_cast<char>(wc) : '?';
          }
          pos = AppendLiteral(summary, sizeof(summary), pos, "\nModule: ");
          pos = AppendBytes(summary, sizeof(summary), pos, mod_name, out_len);
          const uintptr_t mod_base = reinterpret_cast<uintptr_t>(mod);
          if (addr >= mod_base) {
            pos = AppendLiteral(summary, sizeof(summary), pos, "+");
            pos = AppendUInt64Hex(summary, sizeof(summary), pos, addr - mod_base);
          }
        }
      }
    }
    pos = AppendLiteral(summary, sizeof(summary), pos, "\n");
    WriteAllHandle(log_file, summary, pos);
    FlushFileBuffers(log_file);
    CloseHandle(log_file);
  }

  if (st.previous_filter && st.previous_filter != &UnhandledExceptionHandler) {
    return st.previous_filter(info);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}
#endif

}  // namespace detail

// Pure async-signal-safe crash header formatter (zero heap allocation, zero stdio).
inline size_t FormatSignalSummaryAsyncSafe(char* buf, size_t cap,
                                           int sig, int si_code,
                                           uintptr_t fault_addr,
                                           uint64_t unix_ts, uint64_t pid,
                                           const char* version) noexcept {
  size_t pos = 0;
  pos = detail::AppendLiteral(buf, cap, pos, "CrossDeck native crash summary\n");
#if defined(__APPLE__)
  pos = detail::AppendLiteral(buf, cap, pos, "Platform: macOS\n");
#elif defined(_WIN32)
  pos = detail::AppendLiteral(buf, cap, pos, "Platform: Windows\n");
#else
  pos = detail::AppendLiteral(buf, cap, pos, "Platform: Linux\n");
#endif
  pos = detail::AppendLiteral(buf, cap, pos, "Version: ");
  pos = detail::AppendLiteral(buf, cap, pos, (version && version[0]) ? version : "unknown");
  pos = detail::AppendLiteral(buf, cap, pos, "\nProcessBits: ");
  pos = detail::AppendUInt64Dec(buf, cap, pos, sizeof(void*) * 8);
  pos = detail::AppendLiteral(buf, cap, pos, "\nTimestampUTC: ");
  pos = detail::AppendUInt64Dec(buf, cap, pos, unix_ts);
  pos = detail::AppendLiteral(buf, cap, pos, "\nPID: ");
  pos = detail::AppendUInt64Dec(buf, cap, pos, pid);
  pos = detail::AppendLiteral(buf, cap, pos, "\nSignal: ");
  pos = detail::AppendLiteral(buf, cap, pos, SignalNameAsyncSafe(sig));
  pos = detail::AppendLiteral(buf, cap, pos, " (");
  pos = detail::AppendInt64Dec(buf, cap, pos, sig);
  pos = detail::AppendLiteral(buf, cap, pos, ")\nSignalCode: ");
  pos = detail::AppendInt64Dec(buf, cap, pos, si_code);
  pos = detail::AppendLiteral(buf, cap, pos, "\nFaultAddress: ");
  pos = detail::AppendUInt64Hex(buf, cap, pos, static_cast<uint64_t>(fault_addr),
                                sizeof(void*) * 2);
  pos = detail::AppendLiteral(buf, cap, pos, "\nBacktrace:\n");
  return pos;
}

#if defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
namespace detail {

inline void WriteAllFd(int fd, const char* data, size_t len) noexcept {
  if (fd < 0 || !data || len == 0) return;
  size_t offset = 0;
  while (offset < len) {
    const ssize_t n = ::write(fd, data + offset, len - offset);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    offset += static_cast<size_t>(n);
  }
}

inline void PosixCrashSignalHandler(int sig, siginfo_t* info, void*) noexcept {
  auto& st = State();
  if (!st.handling.test_and_set(std::memory_order_acq_rel)) {
    const uint64_t now_ts = static_cast<uint64_t>(::time(nullptr));
    const uint64_t pid = static_cast<uint64_t>(::getpid());
    const int si_code = info ? info->si_code : 0;
    const uintptr_t fault_addr =
        info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0u;

    char path[RuntimeState::kPathCap + 80]{};
    size_t pos = 0;
    pos = AppendBytes(path, sizeof(path), pos, st.dump_dir, st.dump_dir_len);
    if (pos > 0 && path[pos - 1] != '/') {
      pos = AppendLiteral(path, sizeof(path), pos, "/");
    }
    pos = AppendLiteral(path, sizeof(path), pos, kCrashFilePrefix);
    pos = AppendUInt64Dec(path, sizeof(path), pos, now_ts);
    pos = AppendLiteral(path, sizeof(path), pos, "-");
    pos = AppendUInt64Dec(path, sizeof(path), pos, pid);
    pos = AppendLiteral(path, sizeof(path), pos, ".log");

    const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
      char header[1024]{};
      const size_t header_len = FormatSignalSummaryAsyncSafe(
          header, sizeof(header), sig, si_code, fault_addr, now_ts, pid,
          st.app_version);
      WriteAllFd(fd, header, header_len);
#if CROSSDESK_HAS_EXECINFO
      void* frames[64]{};
      const int frame_count = ::backtrace(frames, 64);
      if (frame_count > 0) {
        ::backtrace_symbols_fd(frames, frame_count, fd);
      } else {
        const char unavailable[] = "(no stack frames captured)\n";
        WriteAllFd(fd, unavailable, sizeof(unavailable) - 1);
      }
#else
      const char unavailable[] = "(backtrace_symbols_fd unavailable on this libc)\n";
      WriteAllFd(fd, unavailable, sizeof(unavailable) - 1);
#endif
      ::fsync(fd);
      ::close(fd);
    }
  }

  struct sigaction dfl{};
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  ::sigaction(sig, &dfl, nullptr);
  ::raise(sig);
}

}  // namespace detail
#endif

// Keeps at most `max_retained` newest crash events (grouping paired .dmp/.log stems).
inline size_t PruneCrashDumps(const std::filesystem::path& dump_dir,
                              size_t max_retained = kDefaultMaxRetainedDumps) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (dump_dir.empty() || !fs::is_directory(fs::symlink_status(dump_dir, ec))) {
    return 0;
  }

  struct CrashEvent {
    std::string stem;
    fs::file_time_type newest_mtime{};
    std::vector<fs::path> files;
  };
  std::map<std::string, CrashEvent> events;

  for (const auto& entry : fs::directory_iterator(dump_dir, ec)) {
    if (ec) break;
    std::error_code item_ec;
    const auto st = fs::symlink_status(entry.path(), item_ec);
    if (item_ec || !fs::is_regular_file(st)) continue;
    const auto u8name = entry.path().filename().u8string();
    const std::string name(u8name.begin(), u8name.end());
    if (!detail::IsCrashArtifactName(name)) continue;
    const std::string stem = detail::CrashStem(name);
    const auto mtime = fs::last_write_time(entry.path(), item_ec);
    auto& ev = events[stem];
    if (ev.stem.empty()) {
      ev.stem = stem;
      ev.newest_mtime = mtime;
    } else if (!item_ec && mtime > ev.newest_mtime) {
      ev.newest_mtime = mtime;
    }
    ev.files.push_back(entry.path());
  }

  if (events.size() <= max_retained) return 0;

  std::vector<CrashEvent> sorted;
  sorted.reserve(events.size());
  for (auto& [_, ev] : events) sorted.push_back(std::move(ev));
  std::sort(sorted.begin(), sorted.end(),
            [](const CrashEvent& a, const CrashEvent& b) {
              if (a.newest_mtime != b.newest_mtime) {
                return a.newest_mtime > b.newest_mtime;
              }
              return a.stem > b.stem;
            });

  size_t removed_files = 0;
  for (size_t i = max_retained; i < sorted.size(); ++i) {
    for (const auto& file : sorted[i].files) {
      std::error_code rm_ec;
      if (fs::remove(file, rm_ec) && !rm_ec) ++removed_files;
    }
  }
  return removed_files;
}

// Returns up to `max_events` newest crash events' files (newest first).
inline std::vector<std::filesystem::path> FindRecentCrashDumps(
    const std::filesystem::path& dump_dir,
    size_t max_events = kDefaultMaxRetainedDumps) {
  namespace fs = std::filesystem;
  std::vector<fs::path> result;
  std::error_code ec;
  if (dump_dir.empty() || !fs::is_directory(fs::symlink_status(dump_dir, ec))) {
    return result;
  }

  struct CrashEvent {
    std::string stem;
    fs::file_time_type newest_mtime{};
    std::vector<fs::path> files;
  };
  std::map<std::string, CrashEvent> events;

  for (const auto& entry : fs::directory_iterator(dump_dir, ec)) {
    if (ec) break;
    std::error_code item_ec;
    const auto st = fs::symlink_status(entry.path(), item_ec);
    if (item_ec || !fs::is_regular_file(st)) continue;
    const auto u8name = entry.path().filename().u8string();
    const std::string name(u8name.begin(), u8name.end());
    if (!detail::IsCrashArtifactName(name)) continue;
    const std::string stem = detail::CrashStem(name);
    const auto mtime = fs::last_write_time(entry.path(), item_ec);
    auto& ev = events[stem];
    if (ev.stem.empty()) {
      ev.stem = stem;
      ev.newest_mtime = mtime;
    } else if (!item_ec && mtime > ev.newest_mtime) {
      ev.newest_mtime = mtime;
    }
    ev.files.push_back(entry.path());
  }

  std::vector<CrashEvent> sorted;
  sorted.reserve(events.size());
  for (auto& [_, ev] : events) {
    std::sort(ev.files.begin(), ev.files.end());
    sorted.push_back(std::move(ev));
  }
  std::sort(sorted.begin(), sorted.end(),
            [](const CrashEvent& a, const CrashEvent& b) {
              if (a.newest_mtime != b.newest_mtime) {
                return a.newest_mtime > b.newest_mtime;
              }
              return a.stem > b.stem;
            });

  const size_t limit = std::min(max_events, sorted.size());
  for (size_t i = 0; i < limit; ++i) {
    for (auto& p : sorted[i].files) result.push_back(std::move(p));
  }
  return result;
}

inline std::filesystem::path CrashDirectoryForLogs(
    const std::filesystem::path& log_dir) {
  return log_dir.empty() ? std::filesystem::path{} : log_dir / kCrashSubdirectory;
}

inline bool Install(const std::filesystem::path& dump_dir,
                    std::string_view app_version,
                    size_t max_retained = kDefaultMaxRetainedDumps) {
  namespace fs = std::filesystem;
  if (dump_dir.empty()) return false;
  std::error_code ec;
  fs::create_directories(dump_dir, ec);
  if (ec) return false;

  PruneCrashDumps(dump_dir, max_retained);

  auto& st = detail::State();
  st.handling.clear(std::memory_order_release);

  const auto u8dir = dump_dir.u8string();
  const std::string dir_str(u8dir.begin(), u8dir.end());
  if (dir_str.size() + 1 >= detail::RuntimeState::kPathCap) return false;
  std::memcpy(st.dump_dir, dir_str.data(), dir_str.size());
  st.dump_dir[dir_str.size()] = '\0';
  st.dump_dir_len = dir_str.size();

  const size_t ver_len =
      std::min(app_version.size(), detail::RuntimeState::kVersionCap - 1);
  std::memcpy(st.app_version, app_version.data(), ver_len);
  st.app_version[ver_len] = '\0';
  st.app_version_len = ver_len;

#if defined(_WIN32)
  const std::wstring wdir = dump_dir.wstring();
  if (wdir.size() + 1 >= detail::RuntimeState::kPathCap) return false;
  std::memcpy(st.dump_dir_wide, wdir.data(), wdir.size() * sizeof(wchar_t));
  st.dump_dir_wide[wdir.size()] = L'\0';
  st.dump_dir_wide_len = wdir.size();
  if (!st.installed.exchange(true, std::memory_order_acq_rel)) {
    st.previous_filter = SetUnhandledExceptionFilter(&detail::UnhandledExceptionHandler);
  }
  return true;
#elif defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  if (!st.installed.exchange(true, std::memory_order_acq_rel)) {
#if CROSSDESK_HAS_EXECINFO
    // Warm up libgcc_s / unwind tables outside signal context so a later
    // ::backtrace() inside PosixCrashSignalHandler never invokes dlopen/malloc.
    void* warmup_frames[1]{};
    (void)::backtrace(warmup_frames, 1);
#endif
    stack_t ss{};
    ss.ss_sp = st.alt_stack_mem;
    ss.ss_size = sizeof(st.alt_stack_mem);
    ss.ss_flags = 0;
    st.alt_stack_installed = (::sigaltstack(&ss, nullptr) == 0);

    struct sigaction sa{};
    sa.sa_sigaction = &detail::PosixCrashSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND |
                  (st.alt_stack_installed ? SA_ONSTACK : 0);
    for (size_t i = 0; i < 5; ++i) {
      st.previous_valid[i] =
          (::sigaction(detail::RuntimeState::kSignals[i], &sa,
                       &st.previous_actions[i]) == 0);
    }
  }
  return true;
#else
  st.installed.store(true, std::memory_order_release);
  return true;
#endif
}

inline void Uninstall() noexcept {
  auto& st = detail::State();
  if (!st.installed.exchange(false, std::memory_order_acq_rel)) return;
#if defined(_WIN32)
  SetUnhandledExceptionFilter(st.previous_filter);
  st.previous_filter = nullptr;
#elif defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  for (size_t i = 0; i < 5; ++i) {
    if (st.previous_valid[i]) {
      ::sigaction(detail::RuntimeState::kSignals[i], &st.previous_actions[i], nullptr);
      st.previous_valid[i] = false;
    }
  }
#endif
  st.handling.clear(std::memory_order_release);
}

inline bool IsInstalled() noexcept {
  return detail::State().installed.load(std::memory_order_acquire);
}

}  // namespace crossdesk::crash_diagnostics

#endif  // CROSSDESK_COMMON_CRASH_DIAGNOSTICS_H_
