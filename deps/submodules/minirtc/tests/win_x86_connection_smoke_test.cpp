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
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <glib.h>
#include <nlohmann/json.hpp>

#include "clock/system_clock.h"
#include "connection_interface.h"
#include "ice_server_config.h"
#include "minirtc.h"
#include "minirtc_connection.h"
#include "nice/interfaces.h"
#include "signal_sender.h"

namespace {

using namespace minirtc;
using nlohmann::json;

#ifdef _WIN32
std::atomic<bool> g_crash_handled{false};

void AppendFmt(char* buf, size_t cap, size_t& pos, const char* fmt, ...) {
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

void FormatModOffset(uintptr_t addr, char* out, size_t out_size) {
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
      if (WideCharToMultiByte(CP_UTF8, 0, base, -1, name,
                              static_cast<int>(sizeof(name)), nullptr,
                              nullptr) > 0) {
        std::snprintf(
            out, out_size, "%s+0x%llX", name,
            static_cast<unsigned long long>(addr -
                                            reinterpret_cast<uintptr_t>(mod)));
        return;
      }
    }
  }
  std::snprintf(out, out_size, "0x%llX",
                static_cast<unsigned long long>(addr));
}

void ReportCrash(EXCEPTION_POINTERS* ep, const char* kind) {
  if (g_crash_handled.exchange(true)) return;
  char buf[16384];
  size_t pos = 0;
  AppendFmt(buf, sizeof(buf), pos,
            "\n=== SMOKE TEST CRASH (%s) pid=%lu tid=%lu ===\n",
            kind ? kind : "UNKNOWN",
            static_cast<unsigned long>(GetCurrentProcessId()),
            static_cast<unsigned long>(GetCurrentThreadId()));

  if (ep && ep->ExceptionRecord) {
    const auto* er = ep->ExceptionRecord;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(er->ExceptionAddress);
    char mod_buf[320] = {};
    FormatModOffset(addr, mod_buf, sizeof(mod_buf));
    AppendFmt(buf, sizeof(buf), pos,
              "ExceptionCode=0x%08lX ExceptionFlags=0x%08lX Address=0x%llX (%s)\n",
              static_cast<unsigned long>(er->ExceptionCode),
              static_cast<unsigned long>(er->ExceptionFlags),
              static_cast<unsigned long long>(addr), mod_buf);
    if ((er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         er->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
        er->NumberParameters >= 2) {
      const char* op = er->ExceptionInformation[0] == 0   ? "read"
                       : er->ExceptionInformation[0] == 1 ? "write"
                       : er->ExceptionInformation[0] == 8 ? "execute"
                                                          : "access";
      AppendFmt(buf, sizeof(buf), pos, "AccessViolation: %s at 0x%llX\n", op,
                static_cast<unsigned long long>(er->ExceptionInformation[1]));
    }
  }

  if (ep && ep->ContextRecord) {
    const auto* c = ep->ContextRecord;
#if defined(_M_IX86)
    AppendFmt(buf, sizeof(buf), pos,
              "Registers: EIP=0x%08lX ESP=0x%08lX EBP=0x%08lX EAX=0x%08lX "
              "EBX=0x%08lX ECX=0x%08lX EDX=0x%08lX ESI=0x%08lX EDI=0x%08lX "
              "EFlags=0x%08lX\n",
              static_cast<unsigned long>(c->Eip),
              static_cast<unsigned long>(c->Esp),
              static_cast<unsigned long>(c->Ebp),
              static_cast<unsigned long>(c->Eax),
              static_cast<unsigned long>(c->Ebx),
              static_cast<unsigned long>(c->Ecx),
              static_cast<unsigned long>(c->Edx),
              static_cast<unsigned long>(c->Esi),
              static_cast<unsigned long>(c->Edi),
              static_cast<unsigned long>(c->EFlags));
    unsigned char code_bytes[24] = {};
    SIZE_T got = 0;
    if (ReadProcessMemory(GetCurrentProcess(),
                          reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(c->Eip)),
                          code_bytes, sizeof(code_bytes), &got) &&
        got > 0) {
      AppendFmt(buf, sizeof(buf), pos, "CodeAtEIP:");
      for (SIZE_T i = 0; i < got; ++i) {
        AppendFmt(buf, sizeof(buf), pos, " %02X", code_bytes[i]);
      }
      AppendFmt(buf, sizeof(buf), pos, "\n");
    }
    DWORD stack_words[32] = {};
    if (ReadProcessMemory(GetCurrentProcess(),
                          reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(c->Esp)),
                          stack_words, sizeof(stack_words), &got) &&
        got >= 4) {
      AppendFmt(buf, sizeof(buf), pos, "RawStackScan:\n");
      for (SIZE_T i = 0; i < got / 4; ++i) {
        char m[320] = {};
        FormatModOffset(static_cast<uintptr_t>(stack_words[i]), m, sizeof(m));
        if (std::strstr(m, ".exe+") || std::strstr(m, ".dll+")) {
          AppendFmt(buf, sizeof(buf), pos, "  [ESP+0x%02X] 0x%08lX %s\n",
                    static_cast<unsigned>(i * 4),
                    static_cast<unsigned long>(stack_words[i]), m);
        }
      }
    }
#elif defined(_M_X64)
    AppendFmt(buf, sizeof(buf), pos,
              "Registers: RIP=0x%016llX RSP=0x%016llX RBP=0x%016llX "
              "RAX=0x%016llX RBX=0x%016llX RCX=0x%016llX RDX=0x%016llX "
              "RSI=0x%016llX RDI=0x%016llX EFlags=0x%08lX\n",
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
  auto pSymSetOptions =
      dbghelp ? reinterpret_cast<decltype(&::SymSetOptions)>(
                    GetProcAddress(dbghelp, "SymSetOptions"))
              : nullptr;
  auto pSymInitialize =
      dbghelp ? reinterpret_cast<decltype(&::SymInitialize)>(
                    GetProcAddress(dbghelp, "SymInitialize"))
              : nullptr;
  auto pSymCleanup =
      dbghelp ? reinterpret_cast<decltype(&::SymCleanup)>(
                    GetProcAddress(dbghelp, "SymCleanup"))
              : nullptr;
  auto pSymFromAddr =
      dbghelp ? reinterpret_cast<decltype(&::SymFromAddr)>(
                    GetProcAddress(dbghelp, "SymFromAddr"))
              : nullptr;
  auto pSymGetLine =
      dbghelp ? reinterpret_cast<decltype(&::SymGetLineFromAddr64)>(
                    GetProcAddress(dbghelp, "SymGetLineFromAddr64"))
              : nullptr;
  auto pStackWalk64 =
      dbghelp ? reinterpret_cast<decltype(&::StackWalk64)>(
                    GetProcAddress(dbghelp, "StackWalk64"))
              : nullptr;
  auto pSymFuncTable =
      dbghelp ? reinterpret_cast<decltype(&::SymFunctionTableAccess64)>(
                    GetProcAddress(dbghelp, "SymFunctionTableAccess64"))
              : nullptr;
  auto pSymModBase =
      dbghelp ? reinterpret_cast<decltype(&::SymGetModuleBase64)>(
                    GetProcAddress(dbghelp, "SymGetModuleBase64"))
              : nullptr;
  auto pMiniDumpWriteDump =
      dbghelp ? reinterpret_cast<decltype(&::MiniDumpWriteDump)>(
                    GetProcAddress(dbghelp, "MiniDumpWriteDump"))
              : nullptr;

  HANDLE proc = GetCurrentProcess();
  bool sym_ready = false;
  if (pSymSetOptions && pSymInitialize) {
    pSymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    sym_ready = (pSymInitialize(proc, nullptr, TRUE) == TRUE);
  }

  DWORD64 frames[64] = {};
  size_t frame_count = 0;
  if (ep && ep->ContextRecord && pStackWalk64 && pSymFuncTable && pSymModBase) {
    CONTEXT ctx = *ep->ContextRecord;
    STACKFRAME64 sf{};
#if defined(_M_IX86)
    const DWORD machine = IMAGE_FILE_MACHINE_I386;
    sf.AddrPC.Offset = ctx.Eip;
    sf.AddrFrame.Offset = ctx.Ebp;
    sf.AddrStack.Offset = ctx.Esp;
#elif defined(_M_X64)
    const DWORD machine = IMAGE_FILE_MACHINE_AMD64;
    sf.AddrPC.Offset = ctx.Rip;
    sf.AddrFrame.Offset = ctx.Rbp;
    sf.AddrStack.Offset = ctx.Rsp;
#else
    const DWORD machine = 0;
#endif
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Mode = AddrModeFlat;
    if (machine != 0) {
      HANDLE thr = GetCurrentThread();
      while (frame_count < 64 &&
             pStackWalk64(machine, proc, thr, &sf, &ctx, nullptr,
                          pSymFuncTable, pSymModBase, nullptr)) {
        if (sf.AddrPC.Offset == 0) break;
        frames[frame_count++] = sf.AddrPC.Offset;
      }
    }
  }
  if (frame_count == 0) {
    void* raw[64] = {};
    const USHORT n = CaptureStackBackTrace(0, 64, raw, nullptr);
    for (USHORT i = 0; i < n; ++i) {
      frames[frame_count++] =
          static_cast<DWORD64>(reinterpret_cast<uintptr_t>(raw[i]));
    }
  }

  AppendFmt(buf, sizeof(buf), pos, "StackTrace (%zu frames):\n", frame_count);
  for (size_t i = 0; i < frame_count; ++i) {
    const DWORD64 pc = frames[i];
    char mod_buf[320] = {};
    FormatModOffset(static_cast<uintptr_t>(pc), mod_buf, sizeof(mod_buf));
    char sym_buf[512] = {};
    if (sym_ready && pSymFromAddr) {
      alignas(SYMBOL_INFO) unsigned char storage[sizeof(SYMBOL_INFO) + 256] = {};
      auto* sym = reinterpret_cast<SYMBOL_INFO*>(storage);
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
                        line.FileName,
                        static_cast<unsigned long>(line.LineNumber));
        } else {
          std::snprintf(sym_buf, sizeof(sym_buf), " %s+0x%llX", sym->Name,
                        static_cast<unsigned long long>(disp));
        }
      }
    }
    AppendFmt(buf, sizeof(buf), pos, "  #%02zu 0x%llX %s%s\n", i,
              static_cast<unsigned long long>(pc), mod_buf, sym_buf);
  }

  if (ep && pMiniDumpWriteDump) {
    HANDLE dump = CreateFileW(L"win_x86_smoke_crash.dmp", GENERIC_WRITE,
                              FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dump != INVALID_HANDLE_VALUE) {
      MINIDUMP_EXCEPTION_INFORMATION mei{};
      mei.ThreadId = GetCurrentThreadId();
      mei.ExceptionPointers = ep;
      mei.ClientPointers = FALSE;
      const BOOL ok = pMiniDumpWriteDump(
          proc, GetCurrentProcessId(), dump,
          static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo),
          &mei, nullptr, nullptr);
      FlushFileBuffers(dump);
      CloseHandle(dump);
      AppendFmt(buf, sizeof(buf), pos, "MiniDump: %s\n",
                ok ? "win_x86_smoke_crash.dmp" : "failed");
    }
  }

  if (sym_ready && pSymCleanup) pSymCleanup(proc);
  if (dbghelp) FreeLibrary(dbghelp);

  HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
  if (err && err != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(err, buf, static_cast<DWORD>(pos), &written, nullptr);
  }
  HANDLE out = CreateFileW(L"win_x86_smoke_crash.txt", GENERIC_WRITE,
                           FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
  if (out != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(out, buf, static_cast<DWORD>(pos), &written, nullptr);
    FlushFileBuffers(out);
    CloseHandle(out);
  }
}

LONG WINAPI SmokeVectoredExceptionHandler(EXCEPTION_POINTERS* ep) {
  if (ep && ep->ExceptionRecord) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION ||
        code == EXCEPTION_ILLEGAL_INSTRUCTION ||
        code == EXCEPTION_STACK_OVERFLOW ||
        code == EXCEPTION_INT_DIVIDE_BY_ZERO ||
        code == EXCEPTION_PRIV_INSTRUCTION ||
        code == EXCEPTION_IN_PAGE_ERROR ||
        code == 0xC0000409u || code == 0xC0000374u) {
      ReportCrash(ep, "VECTORED_EXCEPTION");
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI SmokeUnhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
  ReportCrash(ep, "UNHANDLED_EXCEPTION");
  return EXCEPTION_CONTINUE_SEARCH;
}

void SmokePureCallHandler() {
  ReportCrash(nullptr, "PURECALL");
  TerminateProcess(GetCurrentProcess(), 0xC0000409u);
}

void SmokeInvalidParamHandler(const wchar_t*, const wchar_t*, const wchar_t*,
                              unsigned int, uintptr_t) {
  ReportCrash(nullptr, "INVALID_PARAMETER");
  TerminateProcess(GetCurrentProcess(), 0xC0000409u);
}

void SmokeTerminateHandler() {
  ReportCrash(nullptr, "STD_TERMINATE");
  TerminateProcess(GetCurrentProcess(), 0xC0000409u);
}

void InstallCrashHandler() {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  AddVectoredExceptionHandler(1, SmokeVectoredExceptionHandler);
  SetUnhandledExceptionFilter(SmokeUnhandledExceptionFilter);
  _set_purecall_handler(SmokePureCallHandler);
  _set_invalid_parameter_handler(SmokeInvalidParamHandler);
  std::set_terminate(SmokeTerminateHandler);
}
#else
void InstallCrashHandler() {}
#endif

std::mutex g_log_mutex;
void OnMiniRtcLog(const MiniRtcLogRecord* rec, void*) {
  if (!rec || !rec->message) return;
  std::lock_guard<std::mutex> lock(g_log_mutex);
  const char* lvl = rec->level >= MiniRtcLogError  ? "ERR"
                    : rec->level == MiniRtcLogWarn ? "WRN"
                                                   : "INF";
  std::fprintf(stdout, "[minirtc][%s] %.*s\n", lvl,
               static_cast<int>(rec->message_size), rec->message);
  std::fflush(stdout);
}

struct WorkerPeer {
  std::string name;
  std::shared_ptr<MiniRtcConnection> conn;
  std::mutex mtx;
  std::condition_variable cv;
  std::deque<IceWorkMsg> queue;
  bool stop = false;
  std::thread worker;

  std::atomic<bool> connected{false};
  std::atomic<bool> failed{false};
  std::atomic<int> data_received{0};
  std::atomic<int> audio_received{0};
  std::atomic<int> video_received{0};
  std::atomic<int> net_reports{0};

  void Start() {
    worker = std::thread([this]() {
      while (true) {
        IceWorkMsg msg{};
        {
          std::unique_lock<std::mutex> lock(mtx);
          cv.wait(lock, [this]() { return stop || !queue.empty(); });
          if (stop && queue.empty()) break;
          msg = std::move(queue.front());
          queue.pop_front();
        }
        conn->ProcessIceWorkMsg(msg);
      }
    });
  }

  void Enqueue(IceWorkMsg msg) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      if (stop) return;
      queue.push_back(std::move(msg));
    }
    cv.notify_one();
  }

  void Shutdown() {
    {
      std::lock_guard<std::mutex> lock(mtx);
      stop = true;
    }
    cv.notify_all();
    if (worker.joinable()) worker.join();
    if (conn) conn->ReleaseAllIceTransmission();
  }
};

IceServerConfiguration BuildSmokeIceConfig() {
  IceServerConfiguration cfg;
  cfg.id = "smoke-ice-v1";
  cfg.expires_at = IceUnixTime() + 3600;
  cfg.servers.push_back({"stun.cloudflare.com", 3478, false, false, "", "", 0, false});
  cfg.servers.push_back({"stun.miwifi.com", 3478, false, false, "", "", 0, false});
  return cfg;
}

bool RunIdLoopbackSmokeTest() {
  std::printf("\n=== Phase 1: Full ID-Session Loopback (MiniRtcConnection + ICE + STUN/NAT probes + DTLS/SRTP + Audio/Video/Data) ===\n");
  std::fflush(stdout);

  auto clock = std::make_shared<SystemClock>();
  WorkerPeer host;
  host.name = "host";
  WorkerPeer ctrl;
  ctrl.name = "ctrl";

  auto make_sender = [](WorkerPeer* dst, const char* tag) {
    return std::make_shared<CallbackSignalSender>(
        [dst, tag](const std::string& raw) -> int {
          try {
            const auto j = json::parse(raw);
            const std::string type = j.value("type", "");
            IceWorkMsg msg{};
            msg.transmission_id = j.value("transmission_id", "tx-smoke-1");
            msg.remote_user_id = j.value("user_id", "");
            if (type == "offer") {
              msg.type = IceWorkMsg::Type::Offer;
              msg.remote_sdp = j.value("sdp", "");
              std::printf("[signal] %s -> %s: offer (%zu bytes)\n", tag,
                          dst->name.c_str(), msg.remote_sdp.size());
              std::fflush(stdout);
              dst->Enqueue(std::move(msg));
            } else if (type == "answer") {
              msg.type = IceWorkMsg::Type::Answer;
              msg.remote_sdp = j.value("sdp", "");
              std::printf("[signal] %s -> %s: answer (%zu bytes)\n", tag,
                          dst->name.c_str(), msg.remote_sdp.size());
              std::fflush(stdout);
              dst->Enqueue(std::move(msg));
            } else if (type == "new_candidate") {
              msg.type = IceWorkMsg::Type::NewCandidate;
              msg.new_candidate = j.value("sdp", "");
              msg.candidate_ufrag = j.value("ufrag", "");
              dst->Enqueue(std::move(msg));
            }
          } catch (const std::exception& e) {
            std::fprintf(stderr, "[signal] JSON parse error: %s\n", e.what());
            return -1;
          }
          return 0;
        });
  };

  auto make_info = [](const std::string& uid, const std::string& ruid) {
    ConnectionInfo info{};
    info.ice_config = BuildSmokeIceConfig();
    info.transmission_id = "tx-smoke-1";
    info.user_id = uid;
    info.remote_user_id = ruid;
    info.hardware_acceleration = true;
    info.native_video_output = false;
    info.trickle_ice = true;
    info.reliable_ice = false;
    info.turn_mode = MiniRtcTurnAutoUdpTcp;
    info.enable_srtp = true;
    info.video_content_type = MiniRtcVideoContentTypeScreenContent;
    info.video_codec = MiniRtcVideoCodecH264;
    info.video_quality = MiniRtcVideoQualityHigh;
    info.video_frame_rate = 60;
    info.video_degradation_preference =
        MiniRtcVideoDegradationPreferenceMaintainResolution;
    return info;
  };

  MediaStreamIds host_streams;
  host_streams.video = {"Display1"};
  host_streams.audio = {{"system_audio", MiniRtcAudioContentTypeSystemAudio}};
  host_streams.data = {{"data", false},
                       {"control_data", true},
                       {"mouse", true},
                       {"keyboard", true}};

  MediaStreamIds ctrl_streams;
  ctrl_streams.audio = {{"system_audio", MiniRtcAudioContentTypeSystemAudio},
                        {"microphone", MiniRtcAudioContentTypeSpeech}};
  ctrl_streams.data = {{"data", false},
                       {"control_data", true},
                       {"mouse", true},
                       {"keyboard", true}};

  auto make_callbacks = [](WorkerPeer* self) {
    ConnectionCallbacks cb{};
    cb.user_data = self;
    cb.on_connection_status = [self](MiniRtcConnectionStatus status, const char*,
                                     size_t, void*) {
      std::printf("[status] %s -> %d\n", self->name.c_str(),
                  static_cast<int>(status));
      std::fflush(stdout);
      if (status == MiniRtcConnectionConnected) self->connected.store(true);
      if (status == MiniRtcConnectionFailed) self->failed.store(true);
    };
    cb.on_receive_data_buffer = [](const char*, size_t, const char*, size_t,
                                   const char*, size_t, void* ud) {
      static_cast<WorkerPeer*>(ud)->data_received.fetch_add(1);
    };
    cb.on_receive_audio_buffer = [](const char*, size_t, const char*, size_t,
                                    const char*, size_t, void* ud) {
      static_cast<WorkerPeer*>(ud)->audio_received.fetch_add(1);
    };
    cb.on_receive_video_frame = [](const MiniRtcVideoFrame*, const char*, size_t,
                                   const char*, size_t, void* ud) {
      static_cast<WorkerPeer*>(ud)->video_received.fetch_add(1);
    };
    cb.on_net_status_report = [](const char*, size_t, MiniRtcTraversalMode mode,
                                 const MiniRtcNetTrafficStats* stats,
                                 const char*, size_t, void* ud) {
      auto* peer = static_cast<WorkerPeer*>(ud);
      const int n = peer->net_reports.fetch_add(1) + 1;
      if (n <= 3 && stats) {
        std::printf("[stats] %s report#%d mode=%d rtt=%.1fms srtp=%d enc=%s dec=%s\n",
                    peer->name.c_str(), n, static_cast<int>(mode), stats->rtt_ms,
                    stats->srtp_active ? 1 : 0, stats->video_encoder,
                    stats->video_decoder);
        std::fflush(stdout);
      }
    };
    return cb;
  };

  host.conn = std::make_shared<MiniRtcConnection>(
      clock, make_sender(&ctrl, "host"), make_info("H-smoke", "C-smoke"),
      host_streams, make_callbacks(&host));
  ctrl.conn = std::make_shared<MiniRtcConnection>(
      clock, make_sender(&host, "ctrl"), make_info("C-smoke", "H-smoke"),
      ctrl_streams, make_callbacks(&ctrl));

  if (host.conn->Init() != 0 || ctrl.conn->Init() != 0) {
    std::fprintf(stderr, "MiniRtcConnection::Init failed\n");
    return false;
  }

  host.Start();
  ctrl.Start();

  IceWorkMsg join{};
  join.type = IceWorkMsg::Type::UserJoinTransmission;
  join.transmission_id = "tx-smoke-1";
  join.remote_user_id = "C-smoke";
  host.Enqueue(std::move(join));

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (std::chrono::steady_clock::now() < deadline) {
    if (host.connected.load() && ctrl.connected.load()) break;
    if (host.failed.load() || ctrl.failed.load()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  if (!host.connected.load() || !ctrl.connected.load()) {
    std::fprintf(stderr,
                 "Phase 1 failed to connect: host=%d ctrl=%d host_fail=%d ctrl_fail=%d\n",
                 host.connected.load() ? 1 : 0, ctrl.connected.load() ? 1 : 0,
                 host.failed.load() ? 1 : 0, ctrl.failed.load() ? 1 : 0);
    host.Shutdown();
    ctrl.Shutdown();
    return false;
  }

  std::printf("[phase1] Both sides connected! Sending data, audio, and video frames...\n");
  std::fflush(stdout);

  const std::string ping = R"({"type":"smoke_ping","seq":1})";
  (void)ctrl.conn->SendReliableDataFrame(ping.data(), ping.size(), "control_data");
  (void)host.conn->SendReliableDataFrame(ping.data(), ping.size(), "control_data");
  (void)ctrl.conn->SendDataFrame(ping.data(), ping.size(), "data");

  std::vector<char> pcm(960, 0);
  for (int i = 0; i < 10; ++i) {
    MiniRtcAudioFrame af{};
    af.data = pcm.data();
    af.size = pcm.size();
    (void)host.conn->SendAudioFrame(&af, "system_audio");
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  constexpr uint32_t kW = 640;
  constexpr uint32_t kH = 360;
  std::vector<char> nv12(kW * kH * 3 / 2, static_cast<char>(128));
  for (int i = 0; i < 6; ++i) {
    std::memset(nv12.data(), static_cast<unsigned char>(32 + i * 20), kW * kH);
    MiniRtcVideoFrame vf{};
    vf.data = nv12.data();
    vf.size = nv12.size();
    vf.width = kW;
    vf.height = kH;
    (void)host.conn->SendVideoFrame(&vf, "Display1");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  // Keep session alive through the full aux-NAT probe / gathering / stats window (~4s).
  std::printf("[phase1] Holding session alive 4.0s for async NAT probes & stats...\n");
  std::fflush(stdout);
  std::this_thread::sleep_for(std::chrono::milliseconds(4000));

  std::printf("[phase1] Counters: host_data=%d ctrl_data=%d ctrl_audio=%d ctrl_video=%d host_stats=%d ctrl_stats=%d\n",
              host.data_received.load(), ctrl.data_received.load(),
              ctrl.audio_received.load(), ctrl.video_received.load(),
              host.net_reports.load(), ctrl.net_reports.load());
  std::fflush(stdout);

  const bool data_ok = host.data_received.load() > 0 && ctrl.data_received.load() > 0;
  host.Shutdown();
  ctrl.Shutdown();

  if (!data_ok) {
    std::fprintf(stderr, "Phase 1 did not exchange reliable data frames\n");
    return false;
  }
  std::printf("[phase1] PASS\n");
  std::fflush(stdout);
  return true;
}

struct DirectContext {
  std::string name;
  MiniRtcPeerPtr* peer = nullptr;
  MiniRtcPeerPtr* other = nullptr;
  std::atomic<bool> connected{false};
  std::atomic<int> data_received{0};
  std::atomic<int> errors{0};
  std::mutex sig_mtx;
  std::condition_variable sig_cv;
  std::deque<std::string> sig_queue;
  bool sig_stop = false;
  std::thread sig_thread;

  void StartSignalPump() {
    sig_thread = std::thread([this]() {
      while (true) {
        std::string msg;
        {
          std::unique_lock<std::mutex> lock(sig_mtx);
          sig_cv.wait(lock, [this]() { return sig_stop || !sig_queue.empty(); });
          if (sig_stop && sig_queue.empty()) break;
          msg = std::move(sig_queue.front());
          sig_queue.pop_front();
        }
        if (other) {
          const auto j = json::parse(msg, nullptr, false);
          if (j.is_object() && j.contains("type") && j["type"].is_string() &&
              j.contains("transmission_id")) {
            const auto type = j["type"].get<std::string>();
            json out;
            out["session_id"] = j["transmission_id"];
            if (type == "offer" || type == "answer") {
              out["type"] = type;
              out["sdp"] = j["sdp"];
            } else if (type == "new_candidate") {
              out["type"] = "candidate";
              out["ufrag"] = j["ufrag"];
              if (j["sdp"] == "a=end-of-candidates\r\n") {
                out["end_of_candidates"] = true;
              } else {
                out["candidate"] = j["sdp"];
              }
            }
            if (out.contains("type")) {
              const std::string wire = out.dump();
              (void)MiniRtcReceiveDirectSignal(other, wire.data(), wire.size());
            }
          }
        }
      }
    });
  }

  void EnqueueSignal(const char* data, size_t size) {
    {
      std::lock_guard<std::mutex> lock(sig_mtx);
      if (sig_stop) return;
      sig_queue.emplace_back(data, size);
    }
    sig_cv.notify_one();
  }

  void StopSignalPump() {
    {
      std::lock_guard<std::mutex> lock(sig_mtx);
      sig_stop = true;
    }
    sig_cv.notify_all();
    if (sig_thread.joinable()) sig_thread.join();
  }
};

bool RunDirectCApiSmokeTest() {
  std::printf("\n=== Phase 2: Public C API Direct Loopback (MiniRtcCreatePeer + MiniRtcInitDirectPeer) ===\n");
  std::fflush(stdout);

  DirectContext a;
  a.name = "direct-host";
  DirectContext b;
  b.name = "direct-ctrl";

  auto make_params = [](DirectContext* ctx, const char* uid) {
    MiniRtcParams p{};
    p.use_cfg_file = false;
    p.hardware_acceleration = true;
    p.native_video_output = false;
    p.turn_mode = MiniRtcTurnDisabled;
    p.enable_srtp = true;
    p.video_content_type = MiniRtcVideoContentTypeScreenContent;
    p.video_quality = MiniRtcVideoQualityMedium;
    p.video_frame_rate = 30;
    p.video_degradation_preference =
        MiniRtcVideoDegradationPreferenceMaintainResolution;
    p.user_id = uid;
    p.user_data = ctx;
    p.on_connection_status = [](MiniRtcConnectionStatus st, const char*, size_t,
                                void* ud) {
      auto* c = static_cast<DirectContext*>(ud);
      std::printf("[direct][%s] status=%d\n", c->name.c_str(),
                  static_cast<int>(st));
      std::fflush(stdout);
      if (st == MiniRtcConnectionConnected) c->connected.store(true);
    };
    p.on_receive_data_buffer = [](const char*, size_t, const char*, size_t,
                                  const char*, size_t, void* ud) {
      static_cast<DirectContext*>(ud)->data_received.fetch_add(1);
    };
    return p;
  };

  MiniRtcParams pa = make_params(&a, "direct-h");
  MiniRtcParams pb = make_params(&b, "direct-c");
  a.peer = MiniRtcCreatePeerWithVideoCodec(&pa, ".", MiniRtcVideoCodecH264);
  b.peer = MiniRtcCreatePeerWithVideoCodec(&pb, ".", MiniRtcVideoCodecH264);
  if (!a.peer || !b.peer) {
    std::fprintf(stderr, "MiniRtcCreatePeerWithVideoCodec failed\n");
    if (a.peer) MiniRtcDestroyPeer(&a.peer);
    if (b.peer) MiniRtcDestroyPeer(&b.peer);
    return false;
  }

  a.other = b.peer;
  b.other = a.peer;

  (void)MiniRtcAddVideoStream(a.peer, "Display1");
  (void)MiniRtcAddAudioStreamWithContentType(a.peer, "system_audio",
                                             MiniRtcAudioContentTypeSystemAudio);
  (void)MiniRtcAddDataStream(a.peer, "control_data", true);
  (void)MiniRtcAddAudioStreamWithContentType(b.peer, "system_audio",
                                             MiniRtcAudioContentTypeSystemAudio);
  (void)MiniRtcAddDataStream(b.peer, "control_data", true);

  std::string direct_ip;
  GList* ips = nice_interfaces_get_local_ips(FALSE);
  for (GList* it = ips; it; it = it->next) {
    const auto* raw = static_cast<const char*>(it->data);
    if (!raw || !*raw) continue;
    char norm[129] = {};
    if (MiniRtcNormalizeDirectAddress(raw, std::strlen(raw), norm,
                                      sizeof(norm)) == 0 &&
        MiniRtcIsDirectAddressPair(norm, std::strlen(norm), norm,
                                   std::strlen(norm)) == 1) {
      direct_ip = norm;
      // Prefer IPv4 when available for deterministic single-host loopback.
      if (direct_ip.find(':') == std::string::npos) break;
    }
  }
  g_list_free_full(ips, g_free);
  if (direct_ip.empty()) {
    std::fprintf(stderr, "No valid local unicast direct-peer IP found\n");
    return false;
  }
  std::printf("[phase2] Using local direct address: %s\n", direct_ip.c_str());
  std::fflush(stdout);

  auto make_opts = [&](DirectContext* ctx, const char* lid, const char* rid,
                       bool offerer) {
    MiniRtcDirectOptions o{};
    o.struct_size = sizeof(MiniRtcDirectOptions);
    o.version = 1;
    o.local_id = lid;
    o.remote_id = rid;
    o.session_id = "direct-smoke-1";
    o.local_address = direct_ip.c_str();
    o.remote_address = direct_ip.c_str();
    o.offerer = offerer;
    o.context = ctx;
    o.send_signal = [](const char* m, size_t n, void* ud) -> int {
      static_cast<DirectContext*>(ud)->EnqueueSignal(m, n);
      return 0;
    };
    o.on_error = [](MiniRtcDirectError err, void* ud) {
      auto* c = static_cast<DirectContext*>(ud);
      std::fprintf(stderr, "[direct][%s] error=%d\n", c->name.c_str(),
                   static_cast<int>(err));
      c->errors.fetch_add(1);
    };
    return o;
  };

  a.StartSignalPump();
  b.StartSignalPump();

  MiniRtcDirectOptions oa = make_opts(&a, "direct-h", "direct-c", true);
  MiniRtcDirectOptions ob = make_opts(&b, "direct-c", "direct-h", false);
  if (MiniRtcInitDirectPeer(a.peer, &oa) != 0 ||
      MiniRtcInitDirectPeer(b.peer, &ob) != 0) {
    std::fprintf(stderr, "MiniRtcInitDirectPeer failed\n");
    a.StopSignalPump();
    b.StopSignalPump();
    MiniRtcDestroyPeer(&a.peer);
    MiniRtcDestroyPeer(&b.peer);
    return false;
  }

  (void)MiniRtcStartDirectSession(b.peer, false);
  (void)MiniRtcStartDirectSession(a.peer, true);

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (a.connected.load() && b.connected.load()) break;
    if (a.errors.load() > 0 || b.errors.load() > 0) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  bool ok = a.connected.load() && b.connected.load();
  if (ok) {
    const char* msg = "direct-smoke-ok";
    (void)MiniRtcSendReliableDataFrame(a.peer, msg, std::strlen(msg),
                                       "control_data");
    (void)MiniRtcSendReliableDataFrame(b.peer, msg, std::strlen(msg),
                                       "control_data");
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    ok = a.data_received.load() > 0 && b.data_received.load() > 0;
    std::printf("[phase2] data_a=%d data_b=%d\n", a.data_received.load(),
                b.data_received.load());
  }

  a.StopSignalPump();
  b.StopSignalPump();
  (void)MiniRtcCloseDirectSession(a.peer);
  (void)MiniRtcCloseDirectSession(b.peer);
  MiniRtcDestroyPeer(&a.peer);
  MiniRtcDestroyPeer(&b.peer);

  std::printf("[phase2] %s\n", ok ? "PASS" : "FAIL");
  std::fflush(stdout);
  return ok;
}

}  // namespace

int main() {
  InstallCrashHandler();
  MiniRtcConfigureLogging(MiniRtcLogInfo, OnMiniRtcLog, nullptr);
  std::printf("MiniRTC Windows connection smoke test starting (sizeof(void*)=%zu)\n",
              sizeof(void*));
  std::fflush(stdout);

  const bool p1 = RunIdLoopbackSmokeTest();
  const bool p2 = RunDirectCApiSmokeTest();

  std::printf("\n=== Smoke Test Summary: phase1=%s phase2=%s ===\n",
              p1 ? "PASS" : "FAIL", p2 ? "PASS" : "FAIL");
  std::fflush(stdout);
  return (p1 && p2) ? 0 : 1;
}
