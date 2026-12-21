#include "rd_log.h"
#include "build_identity.h"
#include "filesystem_utf8.h"

#if __has_include("build_identity_generated.h")
#include "build_identity_generated.h"
#else
#define CROSSDESK_BUILD_REVISION "unknown"
#define CROSSDESK_BUILD_STATE "unknown"
#define MINIRTC_BUILD_REVISION "unknown"
#define MINIRTC_BUILD_STATE "unknown"
#endif

#include <filesystem>
#include <mutex>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#pragma warning(push)
#pragma warning(disable : 4091)
#include <dbghelp.h>
#pragma warning(pop)
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#endif

#include "spdlog/sinks/rotating_file_sink.h"
#if defined(_WIN32)
#include "spdlog/sinks/msvc_sink.h"
#elif defined(__OHOS__)
#include <hilog/log.h>
#include "spdlog/sinks/base_sink.h"
#else
#include "spdlog/sinks/stdout_color_sinks.h"
#endif

namespace crossdesk {

namespace {

#if defined(__OHOS__)
class HarmonyLogSink final : public spdlog::sinks::base_sink<std::mutex> {
  void sink_it_(const spdlog::details::log_msg& message) override {
    spdlog::memory_buf_t formatted;
    formatter_->format(message, formatted);
    const std::string text(formatted.data(), formatted.size());
    const auto level = message.level >= spdlog::level::err ? LOG_ERROR :
        message.level >= spdlog::level::warn ? LOG_WARN : LOG_INFO;
    OH_LOG_Print(LOG_APP, level, 0, "CrossDeskDesktop", "%{public}s", text.c_str());
  }
  void flush_() override {}
};
#endif

std::filesystem::path g_log_dir = "logs";
std::string g_logger_name = LOGGER_NAME;
std::once_flag g_logger_once_flag;
std::mutex g_logger_mutex;
std::shared_ptr<spdlog::logger> g_logger;

std::filesystem::path NormalizeLogDirectory(const std::filesystem::path& log_dir) {
  const std::filesystem::path path = log_dir.empty() ? "logs" : log_dir;
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  return (ec ? path : absolute).lexically_normal();
}

#ifdef _WIN32
wchar_t g_crash_log_path[MAX_PATH] = {};
wchar_t g_crash_dump_path[MAX_PATH] = {};
wchar_t g_main_log_path[MAX_PATH] = {};
std::atomic<bool> g_handling_crash{false};

void CopyWidePath(wchar_t (&dst)[MAX_PATH], const std::wstring& src) {
  const size_t n = src.size() < (MAX_PATH - 1) ? src.size() : (MAX_PATH - 1);
  if (n > 0) {
    std::memcpy(dst, src.data(), n * sizeof(wchar_t));
  }
  dst[n] = L'\0';
}

void AppendTextToFileW(const wchar_t* path, const char* text, size_t len) {
  if (!path || path[0] == L'\0' || !text || len == 0) return;
  HANDLE h = CreateFileW(path, FILE_APPEND_DATA,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(h, text, static_cast<DWORD>(len), &written, nullptr);
  FlushFileBuffers(h);
  CloseHandle(h);
}

void FormatModuleAndOffset(uintptr_t addr, char* out, size_t out_size) {
  if (!out || out_size == 0) return;
  HMODULE mod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(addr), &mod) &&
      mod) {
    wchar_t wpath[MAX_PATH] = {};
    const DWORD wlen = GetModuleFileNameW(mod, wpath, MAX_PATH);
    if (wlen > 0 && wlen < MAX_PATH) {
      const wchar_t* base = wpath;
      for (DWORD i = 0; i < wlen; ++i) {
        if (wpath[i] == L'\\' || wpath[i] == L'/') base = wpath + i + 1;
      }
      char name[260] = {};
      const int n = WideCharToMultiByte(CP_UTF8, 0, base, -1, name,
                                        static_cast<int>(sizeof(name)),
                                        nullptr, nullptr);
      if (n > 0) {
        const unsigned long long offset =
            static_cast<unsigned long long>(addr - reinterpret_cast<uintptr_t>(mod));
        std::snprintf(out, out_size, "%s+0x%llX", name, offset);
        return;
      }
    }
  }
  std::snprintf(out, out_size, "0x%llX", static_cast<unsigned long long>(addr));
}

void AppendFormatted(char* buf, size_t cap, size_t& pos, const char* fmt, ...) {
  if (!buf || cap == 0 || pos >= cap - 1) return;
  va_list ap;
  va_start(ap, fmt);
  const int n = std::vsnprintf(buf + pos, cap - pos, fmt, ap);
  va_end(ap);
  if (n > 0) {
    const size_t avail = cap - 1 - pos;
    pos += static_cast<size_t>(n) < avail ? static_cast<size_t>(n) : avail;
  }
}

void WriteCrashReport(EXCEPTION_POINTERS* ep, const char* kind) {
  if (g_handling_crash.exchange(true)) return;

  char buf[12288];
  size_t pos = 0;

  SYSTEMTIME st{};
  GetLocalTime(&st);
  const auto& id = GetBuildIdentity();
#if defined(_M_IX86)
  const char* arch = "x86";
#elif defined(_M_X64)
  const char* arch = "x64";
#elif defined(_M_ARM64)
  const char* arch = "arm64";
#else
  const char* arch = "unknown";
#endif

  AppendFormatted(
      buf, sizeof(buf), pos,
      "\r\n[%04u-%02u-%02u %02u:%02u:%02u.%03u] [crossdesk] [critical] "
      "=== FATAL CRASH (%s) arch=%s pid=%lu tid=%lu "
      "CrossDesk=%s (%s) MiniRTC=%s (%s) ===\r\n",
      static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
      static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
      static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
      static_cast<unsigned>(st.wMilliseconds), kind ? kind : "UNKNOWN", arch,
      static_cast<unsigned long>(GetCurrentProcessId()),
      static_cast<unsigned long>(GetCurrentThreadId()), id.crossdesk_revision,
      id.crossdesk_state, id.minirtc_revision, id.minirtc_state);

  if (ep && ep->ExceptionRecord) {
    const auto* er = ep->ExceptionRecord;
    const uintptr_t fault_addr =
        reinterpret_cast<uintptr_t>(er->ExceptionAddress);
    char mod_buf[320] = {};
    FormatModuleAndOffset(fault_addr, mod_buf, sizeof(mod_buf));
    AppendFormatted(
        buf, sizeof(buf), pos,
        "  ExceptionCode=0x%08lX ExceptionFlags=0x%08lX Address=0x%llX (%s)\r\n",
        static_cast<unsigned long>(er->ExceptionCode),
        static_cast<unsigned long>(er->ExceptionFlags),
        static_cast<unsigned long long>(fault_addr), mod_buf);
    if ((er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         er->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
        er->NumberParameters >= 2) {
      const char* op = er->ExceptionInformation[0] == 0   ? "read"
                       : er->ExceptionInformation[0] == 1 ? "write"
                       : er->ExceptionInformation[0] == 8 ? "execute"
                                                          : "access";
      AppendFormatted(
          buf, sizeof(buf), pos, "  AccessViolation: %s at 0x%llX\r\n", op,
          static_cast<unsigned long long>(er->ExceptionInformation[1]));
    }
  }

  if (ep && ep->ContextRecord) {
    const auto* c = ep->ContextRecord;
#if defined(_M_IX86)
    AppendFormatted(
        buf, sizeof(buf), pos,
        "  Registers: EIP=0x%08lX ESP=0x%08lX EBP=0x%08lX EAX=0x%08lX "
        "EBX=0x%08lX ECX=0x%08lX EDX=0x%08lX ESI=0x%08lX EDI=0x%08lX "
        "EFlags=0x%08lX\r\n",
        static_cast<unsigned long>(c->Eip), static_cast<unsigned long>(c->Esp),
        static_cast<unsigned long>(c->Ebp), static_cast<unsigned long>(c->Eax),
        static_cast<unsigned long>(c->Ebx), static_cast<unsigned long>(c->Ecx),
        static_cast<unsigned long>(c->Edx), static_cast<unsigned long>(c->Esi),
        static_cast<unsigned long>(c->Edi),
        static_cast<unsigned long>(c->EFlags));
#elif defined(_M_X64)
    AppendFormatted(
        buf, sizeof(buf), pos,
        "  Registers: RIP=0x%016llX RSP=0x%016llX RBP=0x%016llX "
        "RAX=0x%016llX RBX=0x%016llX RCX=0x%016llX RDX=0x%016llX "
        "RSI=0x%016llX RDI=0x%016llX EFlags=0x%08lX\r\n",
        static_cast<unsigned long long>(c->Rip),
        static_cast<unsigned long long>(c->Rsp),
        static_cast<unsigned long long>(c->Rbp),
        static_cast<unsigned long long>(c->Rax),
        static_cast<unsigned long long>(c->Rbx),
        static_cast<unsigned long long>(c->Rcx),
        static_cast<unsigned long long>(c->Rdx),
        static_cast<unsigned long long>(c->Rsi),
        static_cast<unsigned long long>(c->Rdi),
        static_cast<unsigned long>(c->EFlags));
#endif
  }

  HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
  using SymSetOptionsFn = decltype(&::SymSetOptions);
  using SymInitializeFn = decltype(&::SymInitialize);
  using SymCleanupFn = decltype(&::SymCleanup);
  using SymFromAddrFn = decltype(&::SymFromAddr);
  using SymGetLineFromAddr64Fn = decltype(&::SymGetLineFromAddr64);
  using StackWalk64Fn = decltype(&::StackWalk64);
  using SymFunctionTableAccess64Fn = decltype(&::SymFunctionTableAccess64);
  using SymGetModuleBase64Fn = decltype(&::SymGetModuleBase64);
  using MiniDumpWriteDumpFn = decltype(&::MiniDumpWriteDump);

  auto pSymSetOptions = dbghelp ? reinterpret_cast<SymSetOptionsFn>(
                                      GetProcAddress(dbghelp, "SymSetOptions"))
                                : nullptr;
  auto pSymInitialize = dbghelp ? reinterpret_cast<SymInitializeFn>(
                                      GetProcAddress(dbghelp, "SymInitialize"))
                                : nullptr;
  auto pSymCleanup = dbghelp ? reinterpret_cast<SymCleanupFn>(
                                   GetProcAddress(dbghelp, "SymCleanup"))
                             : nullptr;
  auto pSymFromAddr = dbghelp ? reinterpret_cast<SymFromAddrFn>(
                                    GetProcAddress(dbghelp, "SymFromAddr"))
                              : nullptr;
  auto pSymGetLine =
      dbghelp ? reinterpret_cast<SymGetLineFromAddr64Fn>(
                    GetProcAddress(dbghelp, "SymGetLineFromAddr64"))
              : nullptr;
  auto pStackWalk64 = dbghelp ? reinterpret_cast<StackWalk64Fn>(
                                    GetProcAddress(dbghelp, "StackWalk64"))
                              : nullptr;
  auto pSymFunctionTableAccess64 =
      dbghelp ? reinterpret_cast<SymFunctionTableAccess64Fn>(
                    GetProcAddress(dbghelp, "SymFunctionTableAccess64"))
              : nullptr;
  auto pSymGetModuleBase64 =
      dbghelp ? reinterpret_cast<SymGetModuleBase64Fn>(
                    GetProcAddress(dbghelp, "SymGetModuleBase64"))
              : nullptr;
  auto pMiniDumpWriteDump =
      dbghelp ? reinterpret_cast<MiniDumpWriteDumpFn>(
                    GetProcAddress(dbghelp, "MiniDumpWriteDump"))
              : nullptr;

  HANDLE proc = GetCurrentProcess();
  bool sym_ready = false;
  if (pSymSetOptions && pSymInitialize) {
    pSymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    sym_ready = (pSymInitialize(proc, nullptr, TRUE) == TRUE);
  }

  DWORD64 frames[48] = {};
  size_t frame_count = 0;

  if (ep && ep->ContextRecord && pStackWalk64 && pSymFunctionTableAccess64 &&
      pSymGetModuleBase64) {
    CONTEXT ctx = *ep->ContextRecord;
    STACKFRAME64 sf{};
    DWORD machine = 0;
#if defined(_M_IX86)
    machine = IMAGE_FILE_MACHINE_I386;
    sf.AddrPC.Offset = ctx.Eip;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Ebp;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Esp;
    sf.AddrStack.Mode = AddrModeFlat;
#elif defined(_M_X64)
    machine = IMAGE_FILE_MACHINE_AMD64;
    sf.AddrPC.Offset = ctx.Rip;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Rbp;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Rsp;
    sf.AddrStack.Mode = AddrModeFlat;
#elif defined(_M_ARM64)
    machine = IMAGE_FILE_MACHINE_ARM64;
    sf.AddrPC.Offset = ctx.Pc;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Fp;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Sp;
    sf.AddrStack.Mode = AddrModeFlat;
#endif
    if (machine != 0) {
      HANDLE thread = GetCurrentThread();
      while (frame_count < 48 &&
             pStackWalk64(machine, proc, thread, &sf, &ctx, nullptr,
                          pSymFunctionTableAccess64, pSymGetModuleBase64,
                          nullptr)) {
        if (sf.AddrPC.Offset == 0) break;
        frames[frame_count++] = sf.AddrPC.Offset;
      }
    }
  }

  if (frame_count == 0) {
    void* raw_frames[48] = {};
    const USHORT captured = CaptureStackBackTrace(0, 48, raw_frames, nullptr);
    for (USHORT i = 0; i < captured; ++i) {
      frames[frame_count++] =
          static_cast<DWORD64>(reinterpret_cast<uintptr_t>(raw_frames[i]));
    }
  }

  AppendFormatted(buf, sizeof(buf), pos, "  StackTrace (%zu frames):\r\n",
                  frame_count);
  for (size_t i = 0; i < frame_count; ++i) {
    const DWORD64 pc = frames[i];
    char mod_buf[320] = {};
    FormatModuleAndOffset(static_cast<uintptr_t>(pc), mod_buf, sizeof(mod_buf));

    char sym_buf[512] = {};
    if (sym_ready && pSymFromAddr) {
      alignas(SYMBOL_INFO) unsigned char sym_storage[sizeof(SYMBOL_INFO) + 256] = {};
      auto* sym = reinterpret_cast<SYMBOL_INFO*>(sym_storage);
      sym->SizeOfStruct = sizeof(SYMBOL_INFO);
      sym->MaxNameLen = 255;
      DWORD64 disp = 0;
      if (pSymFromAddr(proc, pc, &disp, sym)) {
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD line_disp = 0;
        if (pSymGetLine && pSymGetLine(proc, pc, &line_disp, &line) &&
            line.FileName) {
          std::snprintf(sym_buf, sizeof(sym_buf), " %s+0x%llX (%s:%lu)",
                        sym->Name, static_cast<unsigned long long>(disp),
                        line.FileName, static_cast<unsigned long>(line.LineNumber));
        } else {
          std::snprintf(sym_buf, sizeof(sym_buf), " %s+0x%llX", sym->Name,
                        static_cast<unsigned long long>(disp));
        }
      }
    }
    AppendFormatted(buf, sizeof(buf), pos, "    #%02zu 0x%llX %s%s\r\n", i,
                    static_cast<unsigned long long>(pc), mod_buf, sym_buf);
  }

  bool dump_ok = false;
  if (ep && pMiniDumpWriteDump && g_crash_dump_path[0] != L'\0') {
    HANDLE dump_file =
        CreateFileW(g_crash_dump_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dump_file != INVALID_HANDLE_VALUE) {
      MINIDUMP_EXCEPTION_INFORMATION mei{};
      mei.ThreadId = GetCurrentThreadId();
      mei.ExceptionPointers = ep;
      mei.ClientPointers = FALSE;
      const auto dump_type =
          static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo);
      dump_ok = (pMiniDumpWriteDump(proc, GetCurrentProcessId(), dump_file,
                                    dump_type, &mei, nullptr, nullptr) == TRUE);
      FlushFileBuffers(dump_file);
      CloseHandle(dump_file);
    }
  }
  AppendFormatted(buf, sizeof(buf), pos, "  MiniDump: %s\r\n",
                  dump_ok ? "written (crash.dmp)" : "unavailable");

  if (sym_ready && pSymCleanup) {
    pSymCleanup(proc);
  }
  if (dbghelp) {
    FreeLibrary(dbghelp);
  }

  AppendTextToFileW(g_crash_log_path, buf, pos);
  AppendTextToFileW(g_main_log_path, buf, pos);
  HANDLE stderr_handle = GetStdHandle(STD_ERROR_HANDLE);
  if (stderr_handle && stderr_handle != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(stderr_handle, buf, static_cast<DWORD>(pos), &written, nullptr);
  }
}

LONG WINAPI WindowsUnhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
  WriteCrashReport(ep, "UNHANDLED_EXCEPTION");
  return EXCEPTION_CONTINUE_SEARCH;
}

void WindowsPureCallHandler() {
  WriteCrashReport(nullptr, "PURECALL");
  TerminateProcess(GetCurrentProcess(), 0xC0000409u);
}

void WindowsInvalidParameterHandler(const wchar_t* expression,
                                    const wchar_t* function,
                                    const wchar_t* file, unsigned int line,
                                    uintptr_t reserved) {
  (void)expression;
  (void)function;
  (void)file;
  (void)line;
  (void)reserved;
  WriteCrashReport(nullptr, "INVALID_PARAMETER");
  TerminateProcess(GetCurrentProcess(), 0xC0000409u);
}

void WindowsTerminateHandler() {
  WriteCrashReport(nullptr, "STD_TERMINATE");
  TerminateProcess(GetCurrentProcess(), 0xC0000409u);
}

void InstallWindowsCrashHandler(const std::filesystem::path& log_dir,
                                const std::string& logger_name) {
  CopyWidePath(g_crash_log_path, (log_dir / "crash.log").wstring());
  CopyWidePath(g_crash_dump_path, (log_dir / "crash.dmp").wstring());
  CopyWidePath(g_main_log_path, (log_dir / (logger_name + ".log")).wstring());
  SetUnhandledExceptionFilter(WindowsUnhandledExceptionFilter);
  _set_purecall_handler(WindowsPureCallHandler);
  _set_invalid_parameter_handler(WindowsInvalidParameterHandler);
  std::set_terminate(WindowsTerminateHandler);
}
#endif

}  // namespace

const BuildIdentity& GetBuildIdentity() {
  static constexpr BuildIdentity identity{CROSSDESK_BUILD_REVISION,
                                           CROSSDESK_BUILD_STATE,
                                           MINIRTC_BUILD_REVISION,
                                           MINIRTC_BUILD_STATE};
  return identity;
}

void InitLogger(const std::filesystem::path& log_dir, const std::string& logger_name) {
  const auto directory = NormalizeLogDirectory(log_dir);
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  if (g_logger) {
    if (directory != g_log_dir || logger_name != g_logger_name) {
      g_logger->warn(
          "InitLogger called after logger initialized. Keeping existing "
          "logger");
      SPDLOG_LOGGER_DEBUG(g_logger, "Keeping logger {} in {}", g_logger_name,
                          PathToUtf8(g_log_dir));
    }
    return;
  }

  g_log_dir = directory;
  g_logger_name = logger_name;
}

std::shared_ptr<spdlog::logger> get_logger() {
  std::call_once(g_logger_once_flag, []() {
    std::lock_guard<std::mutex> lock(g_logger_mutex);
    g_log_dir = NormalizeLogDirectory(g_log_dir);

    std::error_code ec;
    std::filesystem::create_directories(g_log_dir, ec);

    std::vector<spdlog::sink_ptr> sinks;
#if defined(_WIN32)
    // A paused console can hold spdlog's shared console lock indefinitely.
    // GUI and connection callbacks log synchronously on their own threads.
    sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
#elif defined(__OHOS__)
    sinks.push_back(std::make_shared<HarmonyLogSink>());
#else
    sinks.push_back(std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
#endif
    auto logger = std::make_shared<spdlog::logger>(g_logger_name, sinks.begin(),
                                                   sinks.end());
    logger->set_level(SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
                          ? spdlog::level::debug
                          : spdlog::level::info);
    logger->flush_on(spdlog::level::info);
    // Reuse the same rotation set across restarts.
    const auto filename = PathToUtf8(g_log_dir / (g_logger_name + ".log"));
    try {
      logger->sinks().push_back(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
          filename, 5 * 1024 * 1024, 3));
      SPDLOG_LOGGER_DEBUG(logger, "Log file: {}", filename);
    } catch (const spdlog::spdlog_ex& error) {
#ifdef __APPLE__
      // Finder launches can fail to access both the profile and ~/Library/Logs.
      // Keep startup diagnostics available without requiring a writable file.
      logger->warn("Cannot open log file '{}': {}", filename, ec ? ec.message() : error.what());
#else
      throw;
#endif
    }
    spdlog::register_logger(logger);
    logger->info("Logger initialized");
    const auto& identity = GetBuildIdentity();
    logger->info("Build identity: CrossDesk={} ({}) MiniRTC={} ({})",
                 identity.crossdesk_revision, identity.crossdesk_state,
                 identity.minirtc_revision, identity.minirtc_state);
    g_logger = std::move(logger);
#ifdef _WIN32
    InstallWindowsCrashHandler(g_log_dir, g_logger_name);
#endif
  });

  return g_logger;
}
}  // namespace crossdesk
