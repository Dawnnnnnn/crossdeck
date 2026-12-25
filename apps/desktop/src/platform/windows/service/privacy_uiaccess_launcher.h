/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _WINDOWS_PRIVACY_UIACCESS_LAUNCHER_H_
#define _WINDOWS_PRIVACY_UIACCESS_LAUNCHER_H_

#include <cstdint>
#include <string>
#include <string_view>

#include "../privacy/privacy_uiaccess_policy.h"
#include "../privacy/privacy_uiaccess_protocol.h"

#ifdef _WIN32
#include <Windows.h>
#include <Userenv.h>
#include <WtsApi32.h>
#include <objbase.h>
#include <sddl.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#if defined(__has_include)
#if __has_include("rd_log.h")
#include "rd_log.h"
#endif
#endif

namespace crossdesk {

namespace privacy_uiaccess_detail {

#ifdef LOG_INFO
#define CROSSDECK_PRIV_UIA_INFO(...) LOG_INFO(__VA_ARGS__)
#define CROSSDECK_PRIV_UIA_WARN(...) LOG_WARN(__VA_ARGS__)
#else
inline void DiscardPrivacyUiaLog(...) {}
#define CROSSDECK_PRIV_UIA_INFO(...) \
  ::crossdesk::privacy_uiaccess_detail::DiscardPrivacyUiaLog(__VA_ARGS__)
#define CROSSDECK_PRIV_UIA_WARN(...) \
  ::crossdesk::privacy_uiaccess_detail::DiscardPrivacyUiaLog(__VA_ARGS__)
#endif

struct ScopedWinHandle {
  explicit ScopedWinHandle(HANDLE h = nullptr) : value(h) {}
  ScopedWinHandle(const ScopedWinHandle&) = delete;
  ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
  ~ScopedWinHandle() { Reset(); }

  void Reset(HANDLE next = nullptr) {
    if (value != nullptr && value != INVALID_HANDLE_VALUE) {
      CloseHandle(value);
    }
    value = next;
  }

  HANDLE Release() {
    HANDLE out = value;
    value = nullptr;
    return out;
  }

  HANDLE value = nullptr;
};

struct ScopedSecurityAttributes {
  ScopedSecurityAttributes() = default;
  ScopedSecurityAttributes(const ScopedSecurityAttributes&) = delete;
  ScopedSecurityAttributes& operator=(const ScopedSecurityAttributes&) = delete;
  ~ScopedSecurityAttributes() {
    if (descriptor != nullptr) {
      LocalFree(descriptor);
    }
  }

  bool Initialize(const std::wstring& sddl, bool inherit = false) {
    if (descriptor != nullptr) {
      LocalFree(descriptor);
      descriptor = nullptr;
    }
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
      return false;
    }
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = inherit ? TRUE : FALSE;
    return true;
  }

  SECURITY_ATTRIBUTES* get() { return &attributes; }

  SECURITY_ATTRIBUTES attributes{};
  PSECURITY_DESCRIPTOR descriptor = nullptr;
};

struct ScopedEnvironment {
  ~ScopedEnvironment() {
    if (block != nullptr) {
      DestroyEnvironmentBlock(block);
    }
  }
  LPVOID block = nullptr;
};

inline bool EnsureMinimumUiAccessIntegrityLevel(HANDLE primary_token,
                                                DWORD* error_out) {
  if (error_out) *error_out = ERROR_SUCCESS;
  // Standard UIAccess processes run at Medium+0x10 (0x2010 = S-1-16-8208) or
  // higher. Elevate tokens currently below 0x2010 so mandatory integrity SACLs
  // block normal Medium IL (0x2000) same-user processes from tampering with
  // UIAccess shared state.
  constexpr DWORD kUiAccessMinRid = SECURITY_MANDATORY_MEDIUM_RID + 0x10u;
  DWORD needed = 0;
  GetTokenInformation(primary_token, TokenIntegrityLevel, nullptr, 0, &needed);
  if (needed > 0u) {
    std::vector<BYTE> buf(needed);
    if (GetTokenInformation(primary_token, TokenIntegrityLevel, buf.data(),
                            needed, &needed)) {
      const auto* label =
          reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
      if (label->Label.Sid != nullptr && IsValidSid(label->Label.Sid)) {
        const UCHAR count = *GetSidSubAuthorityCount(label->Label.Sid);
        if (count > 0u) {
          const DWORD current_rid =
              *GetSidSubAuthority(label->Label.Sid, count - 1u);
          if (current_rid >= kUiAccessMinRid) {
            return true;
          }
        }
      }
    }
  }

  SID_IDENTIFIER_AUTHORITY ml_auth = SECURITY_MANDATORY_LABEL_AUTHORITY;
  PSID uiaccess_sid = nullptr;
  if (!AllocateAndInitializeSid(&ml_auth, 1, kUiAccessMinRid, 0, 0, 0, 0, 0, 0,
                                0, &uiaccess_sid)) {
    if (error_out) *error_out = GetLastError();
    return false;
  }
  const DWORD sid_len = GetLengthSid(uiaccess_sid);
  const DWORD label_size =
      static_cast<DWORD>(sizeof(TOKEN_MANDATORY_LABEL) + sid_len);
  std::vector<BYTE> label_buf(label_size, 0);
  auto* new_label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label_buf.data());
  BYTE* sid_dst = label_buf.data() + sizeof(TOKEN_MANDATORY_LABEL);
  std::memcpy(sid_dst, uiaccess_sid, sid_len);
  new_label->Label.Attributes = SE_GROUP_INTEGRITY;
  new_label->Label.Sid = reinterpret_cast<PSID>(sid_dst);
  const BOOL ok = SetTokenInformation(primary_token, TokenIntegrityLevel,
                                      new_label, label_size);
  const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
  FreeSid(uiaccess_sid);
  if (!ok) {
    if (error_out) *error_out = err;
    return false;
  }
  return true;
}

inline std::wstring FormatInheritedHandleArg(HANDLE h) {
  return std::to_wstring(
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h)));
}

inline std::string FormatDuplicatedHandleToken(HANDLE h) {
  return "handle:" +
         std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h)));
}

inline std::wstring QuoteArg(const std::wstring& value) {
  std::wstring out = L"\"";
  for (wchar_t ch : value) {
    if (ch == L'"') {
      out += L"\\\"";
      continue;
    }
    out.push_back(ch);
  }
  out.push_back(L'"');
  return out;
}

inline std::wstring WideFromUtf8(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int needed = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(),
      static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<size_t>(needed), L'\0');
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(),
                          static_cast<int>(utf8.size()), out.data(),
                          needed) != needed) {
    return {};
  }
  return out;
}

inline std::string Utf8FromWide(const std::wstring& wide) {
  if (wide.empty()) return {};
  const int needed = WideCharToMultiByte(
      CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0,
      nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<size_t>(needed), '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                          static_cast<int>(wide.size()), out.data(), needed,
                          nullptr, nullptr) != needed) {
    return {};
  }
  return out;
}

inline bool WriteWideFixedBuffer(const std::string& utf8, wchar_t* dest,
                                 size_t capacity) {
  if (dest == nullptr || capacity == 0) return false;
  dest[0] = L'\0';
  if (utf8.empty()) return true;
  const std::wstring wide = WideFromUtf8(utf8);
  if (wide.empty()) return false;
  const size_t copy_len = (std::min)(wide.size(), capacity - 1);
  if (copy_len > 0) {
    wmemcpy(dest, wide.data(), copy_len);
  }
  dest[copy_len] = L'\0';
  return true;
}

inline std::wstring QueryOwnExecutablePath() {
  std::wstring path(32768, L'\0');
  DWORD size = static_cast<DWORD>(path.size());
  if (!QueryFullProcessImageNameW(GetCurrentProcess(), 0, path.data(), &size) ||
      size == 0) {
    return {};
  }
  path.resize(size);
  return path;
}

inline bool IsCurrentProcessLocalSystem() {
  ScopedWinHandle token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value)) {
    return false;
  }
  DWORD size = 0;
  GetTokenInformation(token.value, TokenUser, nullptr, 0, &size);
  if (size == 0) return false;
  std::vector<BYTE> buffer(size);
  if (!GetTokenInformation(token.value, TokenUser, buffer.data(), size,
                           &size)) {
    return false;
  }
  const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
  return user->User.Sid != nullptr &&
         IsWellKnownSid(user->User.Sid, WinLocalSystemSid) != FALSE;
}

inline bool EnableProcessPrivilege(const wchar_t* privilege_name,
                                   DWORD* error_out) {
  ScopedWinHandle token;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token.value)) {
    if (error_out) *error_out = GetLastError();
    return false;
  }
  LUID luid{};
  if (!LookupPrivilegeValueW(nullptr, privilege_name, &luid)) {
    if (error_out) *error_out = GetLastError();
    return false;
  }
  TOKEN_PRIVILEGES tp{};
  tp.PrivilegeCount = 1;
  tp.Privileges[0].Luid = luid;
  tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  SetLastError(ERROR_SUCCESS);
  const BOOL ok = AdjustTokenPrivileges(token.value, FALSE, &tp, sizeof(tp),
                                        nullptr, nullptr);
  const DWORD err = GetLastError();
  if (!ok || err != ERROR_SUCCESS) {
    if (error_out) *error_out = err != ERROR_SUCCESS ? err : ERROR_ACCESS_DENIED;
    return false;
  }
  if (error_out) *error_out = ERROR_SUCCESS;
  return true;
}

inline bool QueryTokenUserSidString(HANDLE token, std::wstring* sid_out,
                                    DWORD* error_out) {
  if (sid_out == nullptr) return false;
  sid_out->clear();
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  if (size == 0) {
    if (error_out) *error_out = GetLastError();
    return false;
  }
  std::vector<BYTE> buffer(size);
  if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
    if (error_out) *error_out = GetLastError();
    return false;
  }
  const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
  if (user->User.Sid == nullptr) {
    if (error_out) *error_out = ERROR_INVALID_SID;
    return false;
  }
  LPWSTR sid_string = nullptr;
  if (!ConvertSidToStringSidW(user->User.Sid, &sid_string) ||
      sid_string == nullptr) {
    if (error_out) *error_out = GetLastError();
    return false;
  }
  *sid_out = sid_string;
  LocalFree(sid_string);
  return !sid_out->empty();
}

inline bool QueryConsoleSessionActiveState(DWORD session_id, bool* active_out,
                                           bool* locked_out) {
  if (active_out) *active_out = false;
  if (locked_out) *locked_out = false;
  PWTSINFOEXW info = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session_id,
                                   WTSSessionInfoEx,
                                   reinterpret_cast<LPWSTR*>(&info), &bytes)) {
    return false;
  }
  bool ok = false;
  if (info != nullptr && bytes >= sizeof(WTSINFOEXW) && info->Level == 1) {
    const auto& level1 = info->Data.WTSInfoExLevel1;
    if (active_out) *active_out = (level1.SessionState == WTSActive);
    if (locked_out) *locked_out = (level1.SessionFlags == WTS_SESSIONSTATE_LOCK);
    ok = true;
  }
  if (info != nullptr) {
    WTSFreeMemory(info);
  }
  return ok;
}

inline bool CreateGuidString(std::wstring* guid_out) {
  if (guid_out == nullptr) return false;
  GUID guid{};
  wchar_t text[40]{};
  if (FAILED(CoCreateGuid(&guid)) || StringFromGUID2(guid, text, 40) == 0) {
    return false;
  }
  *guid_out = text;
  return true;
}

inline std::wstring StripExtendedPathPrefix(std::wstring path) {
  if (path.rfind(L"\\\\?\\", 0) == 0 && path.size() > 4) {
    return path.substr(4);
  }
  return path;
}

inline bool ValidateAndLockHelperBinary(std::wstring* helper_path_out,
                                        HANDLE* lock_handle_out,
                                        std::string* error_out,
                                        DWORD* code_out) {
  const std::wstring own_exe = QueryOwnExecutablePath();
  const HelperPathValidationResult validated =
      ValidateSiblingHelperPath(std::filesystem::path(own_exe));
  if (!validated.ok) {
    if (error_out) *error_out = validated.error;
    if (code_out) *code_out = ERROR_FILE_NOT_FOUND;
    return false;
  }

  const DWORD attrs = GetFileAttributesW(validated.resolved_path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES ||
      (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    if (error_out) *error_out = "helper_binary_attributes_rejected";
    if (code_out) {
      *code_out = attrs == INVALID_FILE_ATTRIBUTES ? GetLastError()
                                                   : ERROR_ACCESS_DENIED;
    }
    return false;
  }

  ScopedWinHandle lock_handle(CreateFileW(
      validated.resolved_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (lock_handle.value == INVALID_HANDLE_VALUE) {
    if (error_out) *error_out = "helper_binary_lock_failed";
    if (code_out) *code_out = GetLastError();
    return false;
  }

  std::wstring final_path(32768, L'\0');
  const DWORD final_len = GetFinalPathNameByHandleW(
      lock_handle.value, final_path.data(),
      static_cast<DWORD>(final_path.size()), FILE_NAME_NORMALIZED);
  if (final_len == 0 || final_len >= final_path.size()) {
    if (error_out) *error_out = "helper_binary_final_path_failed";
    if (code_out) *code_out = GetLastError();
    return false;
  }
  final_path.resize(final_len);

  const std::filesystem::path normalized_final(
      StripExtendedPathPrefix(final_path));
  const std::filesystem::path normalized_expected(
      StripExtendedPathPrefix(validated.resolved_path));
  if (!privacy_path_detail::WidePathEquals(
          normalized_final.parent_path().wstring(),
          normalized_expected.parent_path().wstring()) ||
      !privacy_path_detail::WidePathEquals(
          normalized_final.filename().wstring(),
          L"crossdeck_session_helper.exe")) {
    if (error_out) *error_out = "helper_binary_final_path_mismatch";
    if (code_out) *code_out = ERROR_ACCESS_DENIED;
    return false;
  }

  if (helper_path_out) *helper_path_out = validated.resolved_path;
  if (lock_handle_out) *lock_handle_out = lock_handle.Release();
  return true;
}

}  // namespace privacy_uiaccess_detail

// SYSTEM-side secure launcher and supervisor for the injection-free
// TokenUIAccess=1 privacy overlay (crossdeck_session_helper.exe
// --privacy-uiaccess-overlay).
//
// Integration points for CrossDeskServiceHost (service_host.{h,cpp}):
//   1. Member: PrivacyUiAccessLauncher privacy_uiaccess_launcher_;
//   2. HandleIpcCommand(): check IsPrivacyOverlayIpcCommand(command) BEFORE
//      ToLower(Trim(command)), enforce authorize_privileged("privacy-overlay")
//      (VerifyPrivilegedPipeClient), then delegate to
//      privacy_uiaccess_launcher_.HandleIpcCommand(command, client_session_id,
//          client_pipe, lifetime_mutex_name_, console_mode_).
//   3. RecordSessionEvent(): call
//      privacy_uiaccess_launcher_.OnSessionEvent(event_type, session_id).
//   4. ShutdownRuntime(): call privacy_uiaccess_launcher_.Shutdown() before
//      releasing lifetime_mutex_.
class PrivacyUiAccessLauncher {
 public:
  PrivacyUiAccessLauncher() = default;
  PrivacyUiAccessLauncher(const PrivacyUiAccessLauncher&) = delete;
  PrivacyUiAccessLauncher& operator=(const PrivacyUiAccessLauncher&) = delete;
  ~PrivacyUiAccessLauncher() { Shutdown(); }

  std::string HandleIpcCommand(const std::string& command,
                               DWORD client_session_id, HANDLE client_pipe,
                               const std::wstring& lifetime_mutex_name,
                               bool console_mode = false) {
    if (command == kPrivacyOverlayStatusCommand) {
      return BuildPrivacyOverlayStatusReplyJson(
          QueryStatus(client_session_id, console_mode));
    }
    if (command == kPrivacyOverlayStopCommand) {
      std::string error;
      DWORD code = ERROR_SUCCESS;
      if (!Stop(client_session_id, client_pipe, /*force_any_session=*/false,
                &error, &code)) {
        return BuildPrivacyOverlayErrorJson(error, code);
      }
      return "{\"ok\":true,\"stopped\":true}";
    }
    if (command.rfind(kPrivacyOverlayStartCommandPrefix, 0) == 0) {
      PrivacyOverlayTextPayload payload;
      if (!ParsePrivacyOverlayStartCommand(command, payload)) {
        return BuildPrivacyOverlayErrorJson("invalid_privacy_overlay_start",
                                            ERROR_INVALID_PARAMETER);
      }
      PrivacyOverlayStartReply reply;
      Start(payload, client_session_id, client_pipe, lifetime_mutex_name,
            console_mode, &reply);
      return BuildPrivacyOverlayStartReplyJson(reply);
    }
    if (command.rfind(kPrivacyOverlayUpdateCommandPrefix, 0) == 0) {
      PrivacyOverlayTextPayload payload;
      if (!ParsePrivacyOverlayUpdateCommand(command, payload)) {
        return BuildPrivacyOverlayErrorJson("invalid_privacy_overlay_update",
                                            ERROR_INVALID_PARAMETER);
      }
      std::string error;
      DWORD code = ERROR_SUCCESS;
      if (!Update(payload, client_session_id, client_pipe, &error, &code)) {
        return BuildPrivacyOverlayErrorJson(error, code);
      }
      return "{\"ok\":true,\"updated\":true}";
    }
    return BuildPrivacyOverlayErrorJson("unknown_privacy_overlay_command",
                                        ERROR_INVALID_FUNCTION);
  }

  // Non-blocking: safe to invoke from ServiceControlHandler / SCM thread.
  void OnSessionEvent(DWORD event_type, DWORD session_id) {
    const DWORD current_console = WTSGetActiveConsoleSessionId();
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!active_.running) return;
    if (!ShouldTeardownOverlayOnSessionEvent(event_type, session_id,
                                             active_.session_id,
                                             current_console)) {
      return;
    }
    CROSSDECK_PRIV_UIA_INFO(
        "Privacy UIAccess launcher: session event {} on session {} triggering "
        "immediate overlay teardown (active_session={}, console_session={})",
        event_type, session_id, active_.session_id, current_console);
    if (active_.stop_event != nullptr) SetEvent(active_.stop_event);
    if (active_.session_kill_event != nullptr) {
      SetEvent(active_.session_kill_event);
    }
  }

  void Shutdown() {
    std::string ignored_error;
    DWORD ignored_code = ERROR_SUCCESS;
    Stop(0xFFFFFFFFu, nullptr, /*force_any_session=*/true, &ignored_error,
         &ignored_code);
  }

  PrivacyOverlayStatusReply QueryStatus(DWORD client_session_id,
                                        bool console_mode) {
    using namespace privacy_uiaccess_detail;
    PrivacyOverlayStatusReply reply;
    reply.ok = true;
    reply.tier = PrivacyOverlayTierName(PrivacyOverlayTier::uiaccess_zbid2);
    reply.band = kPrivacyUiAccessBand;

    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (active_.running && active_.process != nullptr &&
          WaitForSingleObject(active_.process, 0) == WAIT_TIMEOUT) {
        reply.active = true;
        reply.pid = active_.overlay_pid;
        reply.session_id = active_.session_id;
        reply.band =
            active_.shared != nullptr
                ? static_cast<uint32_t>(InterlockedCompareExchange(
                      &active_.shared->window_band, 0, 0))
                : kPrivacyUiAccessBand;
      }
    }

    if (console_mode || !IsCurrentProcessLocalSystem()) {
      reply.supported = false;
      reply.reason = "service_not_local_system";
      return reply;
    }

    const DWORD console_session = WTSGetActiveConsoleSessionId();
    bool session_active = false;
    bool session_locked = false;
    if (console_session != 0xFFFFFFFFu && console_session != 0u) {
      QueryConsoleSessionActiveState(console_session, &session_active,
                                     &session_locked);
    }
    std::string session_reason;
    if (!ValidateTargetConsoleSession(client_session_id, console_session,
                                      session_active, session_locked,
                                      &session_reason)) {
      reply.supported = false;
      reply.session_id = console_session;
      reply.reason = session_reason;
      return reply;
    }

    const HelperPathValidationResult path_check =
        ValidateSiblingHelperPath(std::filesystem::path(QueryOwnExecutablePath()));
    if (!path_check.ok) {
      reply.supported = false;
      reply.session_id = console_session;
      reply.reason = path_check.error;
      return reply;
    }

    DWORD priv_error = ERROR_SUCCESS;
    if (!EnableProcessPrivilege(SE_TCB_NAME, &priv_error) ||
        !EnableProcessPrivilege(SE_ASSIGNPRIMARYTOKEN_NAME, &priv_error) ||
        !EnableProcessPrivilege(SE_INCREASE_QUOTA_NAME, &priv_error)) {
      reply.supported = false;
      reply.session_id = console_session;
      reply.reason = "tcb_privilege_unavailable";
      return reply;
    }

    reply.supported = true;
    reply.session_id = console_session;
    reply.reason = "ok";
    return reply;
  }

  bool Start(const PrivacyOverlayTextPayload& request, DWORD client_session_id,
             HANDLE client_pipe, const std::wstring& lifetime_mutex_name,
             bool console_mode, PrivacyOverlayStartReply* reply_out) {
    using namespace privacy_uiaccess_detail;
    PrivacyOverlayStartReply reply;
    const auto finish_error = [&](const char* err, DWORD code) {
      reply.ok = false;
      reply.error = err;
      reply.code = code;
      if (reply_out != nullptr) *reply_out = reply;
      return false;
    };

    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);

    if (console_mode || !IsCurrentProcessLocalSystem()) {
      return finish_error("service_not_local_system", ERROR_ACCESS_DENIED);
    }

    const DWORD console_session = WTSGetActiveConsoleSessionId();
    bool session_active = false;
    bool session_locked = false;
    if (console_session != 0xFFFFFFFFu && console_session != 0u) {
      QueryConsoleSessionActiveState(console_session, &session_active,
                                     &session_locked);
    }
    std::string session_reason;
    if (!ValidateTargetConsoleSession(client_session_id, console_session,
                                      session_active, session_locked,
                                      &session_reason)) {
      return finish_error(session_reason.c_str(), ERROR_INVALID_STATE);
    }

    ULONG caller_pid = 0;
    if (client_pipe == nullptr || client_pipe == INVALID_HANDLE_VALUE ||
        !GetNamedPipeClientProcessId(client_pipe, &caller_pid) ||
        caller_pid == 0) {
      return finish_error("caller_pid_unavailable", GetLastError());
    }
    ScopedWinHandle owner_process(
        OpenProcess(SYNCHRONIZE | PROCESS_DUP_HANDLE, FALSE, caller_pid));
    if (owner_process.value == nullptr) {
      return finish_error("caller_process_open_failed", GetLastError());
    }

    // Stop any previous overlay instance cleanly before creating a new one.
    StopLocked();

    DWORD priv_error = ERROR_SUCCESS;
    if (!EnableProcessPrivilege(SE_TCB_NAME, &priv_error)) {
      return finish_error("enable_se_tcb_failed", priv_error);
    }
    if (!EnableProcessPrivilege(SE_ASSIGNPRIMARYTOKEN_NAME, &priv_error)) {
      return finish_error("enable_se_assign_primary_token_failed", priv_error);
    }
    if (!EnableProcessPrivilege(SE_INCREASE_QUOTA_NAME, &priv_error)) {
      return finish_error("enable_se_increase_quota_failed", priv_error);
    }

    std::wstring helper_path;
    ScopedWinHandle image_lock;
    std::string path_error;
    DWORD path_code = ERROR_SUCCESS;
    if (!ValidateAndLockHelperBinary(&helper_path, &image_lock.value,
                                     &path_error, &path_code)) {
      return finish_error(path_error.c_str(), path_code);
    }

    ScopedWinHandle user_token;
    if (!WTSQueryUserToken(console_session, &user_token.value)) {
      return finish_error("wts_query_user_token_failed", GetLastError());
    }

    std::wstring user_sid;
    DWORD sid_error = ERROR_SUCCESS;
    if (!QueryTokenUserSidString(user_token.value, &user_sid, &sid_error)) {
      return finish_error("query_user_sid_failed", sid_error);
    }

    ScopedWinHandle primary_token;
    if (!DuplicateTokenEx(
            user_token.value,
            TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
                TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
            nullptr, SecurityImpersonation, TokenPrimary,
            &primary_token.value)) {
      return finish_error("duplicate_token_failed", GetLastError());
    }
    user_token.Reset();

    DWORD target_session = console_session;
    if (!SetTokenInformation(primary_token.value, TokenSessionId,
                             &target_session, sizeof(target_session))) {
      return finish_error("set_token_session_failed", GetLastError());
    }

    DWORD ui_access = 1;
    if (!SetTokenInformation(primary_token.value, TokenUIAccess, &ui_access,
                             sizeof(ui_access))) {
      return finish_error("set_token_uiaccess_failed", GetLastError());
    }

    DWORD il_error = ERROR_SUCCESS;
    if (!EnsureMinimumUiAccessIntegrityLevel(primary_token.value, &il_error)) {
      return finish_error("set_token_integrity_failed", il_error);
    }

    DWORD verified_ui_access = 0;
    DWORD verified_size = sizeof(verified_ui_access);
    if (!GetTokenInformation(primary_token.value, TokenUIAccess,
                             &verified_ui_access, sizeof(verified_ui_access),
                             &verified_size) ||
        verified_ui_access == 0) {
      return finish_error("verify_token_uiaccess_failed", ERROR_ACCESS_DENIED);
    }

    // Anonymous kernel objects (zero \BaseNamedObjects exposure) protected by a
    // tight per-user DACL plus a Medium-Plus (0x2010 = S-1-16-8208) mandatory
    // integrity SACL so ordinary Medium IL (0x2000) same-user processes cannot
    // read or tamper with the UIAccess privacy overlay state.
    const std::wstring mapping_sddl =
        L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;" + user_sid +
        L")S:(ML;;NWNR;;;S-1-16-8208)";
    const std::wstring wait_only_event_sddl =
        L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x00100000;;;" + user_sid +
        L")S:(ML;;NWNR;;;S-1-16-8208)";
    const std::wstring signal_event_sddl =
        L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x00100002;;;" + user_sid +
        L")S:(ML;;NWNR;;;S-1-16-8208)";

    ScopedSecurityAttributes mapping_sa;
    ScopedSecurityAttributes wait_event_sa;
    ScopedSecurityAttributes ready_event_sa;
    if (!mapping_sa.Initialize(mapping_sddl, /*inherit=*/false) ||
        !wait_event_sa.Initialize(wait_only_event_sddl, /*inherit=*/false) ||
        !ready_event_sa.Initialize(signal_event_sddl, /*inherit=*/false)) {
      return finish_error("build_kernel_object_acl_failed", GetLastError());
    }

    ScopedWinHandle mapping(CreateFileMappingW(
        INVALID_HANDLE_VALUE, mapping_sa.get(), PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(PrivacyUiAccessShared)), nullptr));
    if (mapping.value == nullptr) {
      return finish_error("create_shared_mapping_failed", GetLastError());
    }

    auto* shared = static_cast<PrivacyUiAccessShared*>(
        MapViewOfFile(mapping.value, FILE_MAP_ALL_ACCESS, 0, 0,
                      sizeof(PrivacyUiAccessShared)));
    if (shared == nullptr) {
      return finish_error("map_shared_memory_failed", GetLastError());
    }
    struct ViewGuard {
      PrivacyUiAccessShared* view = nullptr;
      ~ViewGuard() {
        if (view != nullptr) UnmapViewOfFile(view);
      }
    } view_guard{shared};

    new (shared) PrivacyUiAccessShared{};
    shared->session_id = console_session;
    shared->owner_pid = caller_pid;
    shared->cover_style = static_cast<LONG>(request.style);
    if (!WriteWideFixedBuffer(request.unlock_hint, shared->unlock_hint,
                              std::size(shared->unlock_hint)) ||
        !WriteWideFixedBuffer(request.locked_hint, shared->locked_hint,
                              std::size(shared->locked_hint))) {
      return finish_error("encode_privacy_hint_failed", ERROR_INVALID_DATA);
    }

    ScopedWinHandle stop_event(
        CreateEventW(wait_event_sa.get(), TRUE, FALSE, nullptr));
    ScopedWinHandle ready_event(
        CreateEventW(ready_event_sa.get(), TRUE, FALSE, nullptr));
    ScopedWinHandle update_event(
        CreateEventW(wait_event_sa.get(), FALSE, FALSE, nullptr));
    ScopedWinHandle watch_cancel_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedWinHandle session_kill_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (stop_event.value == nullptr || ready_event.value == nullptr ||
        update_event.value == nullptr || watch_cancel_event.value == nullptr ||
        session_kill_event.value == nullptr) {
      return finish_error("create_overlay_events_failed", GetLastError());
    }

    ScopedWinHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job.value == nullptr ||
        !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits))) {
      return finish_error("create_overlay_job_failed", GetLastError());
    }

    // Create least-privilege inheritable duplicates strictly for the UIAccess
    // overlay child while keeping the service's primary handles non-inheritable.
    ScopedWinHandle child_mapping;
    ScopedWinHandle child_stop;
    ScopedWinHandle child_ready;
    ScopedWinHandle child_update;
    const HANDLE self_proc = GetCurrentProcess();
    if (!DuplicateHandle(self_proc, mapping.value, self_proc,
                         &child_mapping.value, FILE_MAP_READ | FILE_MAP_WRITE,
                         TRUE, 0) ||
        !DuplicateHandle(self_proc, stop_event.value, self_proc,
                         &child_stop.value, SYNCHRONIZE, TRUE, 0) ||
        !DuplicateHandle(self_proc, ready_event.value, self_proc,
                         &child_ready.value,
                         EVENT_MODIFY_STATE | SYNCHRONIZE, TRUE, 0) ||
        !DuplicateHandle(self_proc, update_event.value, self_proc,
                         &child_update.value, SYNCHRONIZE, TRUE, 0)) {
      return finish_error("duplicate_child_ipc_handles_failed", GetLastError());
    }

    std::wstring command_line =
        QuoteArg(helper_path) + L" --privacy-uiaccess-overlay --session-id " +
        std::to_wstring(console_session) + L" --shared-handle " +
        FormatInheritedHandleArg(child_mapping.value) + L" --stop-handle " +
        FormatInheritedHandleArg(child_stop.value) + L" --ready-handle " +
        FormatInheritedHandleArg(child_ready.value) + L" --update-handle " +
        FormatInheritedHandleArg(child_update.value);
    if (!lifetime_mutex_name.empty()) {
      command_line += L" --service-lifetime " + QuoteArg(lifetime_mutex_name);
    }

    ScopedEnvironment env;
    CreateEnvironmentBlock(&env.block, primary_token.value, FALSE);

    HANDLE inherited_handles[4] = {child_mapping.value, child_stop.value,
                                   child_ready.value, child_update.value};
    SIZE_T attr_bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_bytes);
    if (attr_bytes == 0) {
      return finish_error("init_proc_attr_list_size_failed", GetLastError());
    }
    std::vector<BYTE> attr_storage(attr_bytes);
    STARTUPINFOEXW startup_ex{};
    startup_ex.StartupInfo.cb = sizeof(startup_ex);
    wchar_t desktop[] = L"winsta0\\default";
    startup_ex.StartupInfo.lpDesktop = desktop;
    startup_ex.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
    if (!InitializeProcThreadAttributeList(startup_ex.lpAttributeList, 1, 0,
                                           &attr_bytes)) {
      return finish_error("init_proc_attr_list_failed", GetLastError());
    }
    struct AttrListGuard {
      LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
      ~AttrListGuard() {
        if (list != nullptr) DeleteProcThreadAttributeList(list);
      }
    } attr_guard{startup_ex.lpAttributeList};
    if (!UpdateProcThreadAttribute(
            startup_ex.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inherited_handles, sizeof(inherited_handles), nullptr, nullptr)) {
      return finish_error("update_proc_handle_list_failed", GetLastError());
    }

    PROCESS_INFORMATION proc{};
    const std::wstring work_dir =
        std::filesystem::path(helper_path).parent_path().wstring();
    const BOOL created = CreateProcessAsUserW(
        primary_token.value, helper_path.c_str(), command_line.data(), nullptr,
        nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED |
            CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
        env.block, work_dir.c_str(), &startup_ex.StartupInfo, &proc);
    const DWORD create_err = created ? ERROR_SUCCESS : GetLastError();
    primary_token.Reset();
    // Close our temporary inheritable duplicates immediately after launch.
    child_mapping.Reset();
    child_stop.Reset();
    child_ready.Reset();
    child_update.Reset();
    // Image section is now mapped by the kernel into the child process; drop
    // our pre-launch TOCTOU lock immediately so future updates are never held.
    image_lock.Reset();
    if (!created) {
      return finish_error("create_uiaccess_overlay_process_failed", create_err);
    }

    ScopedWinHandle child_process(proc.hProcess);
    ScopedWinHandle child_thread(proc.hThread);
    if (!AssignProcessToJobObject(job.value, child_process.value)) {
      const DWORD assign_err = GetLastError();
      TerminateProcess(child_process.value, assign_err);
      return finish_error("assign_overlay_job_failed", assign_err);
    }

    shared->overlay_pid = proc.dwProcessId;
    if (ResumeThread(child_thread.value) == static_cast<DWORD>(-1)) {
      const DWORD resume_err = GetLastError();
      TerminateJobObject(job.value, resume_err);
      return finish_error("resume_overlay_thread_failed", resume_err);
    }
    child_thread.Reset();

    // Brief non-stalling wait (~250ms) so fast launches return ready immediately
    // while keeping the single-threaded service IPC pipe responsive on slow hosts.
    HANDLE startup_waits[] = {ready_event.value, child_process.value};
    const DWORD wait_result =
        WaitForMultipleObjects(2, startup_waits, FALSE, 250);
    bool overlay_ready = false;
    if (wait_result == WAIT_OBJECT_0 || wait_result == WAIT_OBJECT_0 + 1) {
      const LONG startup_code =
          InterlockedCompareExchange(&shared->error, 0, 0);
      const LONG verified =
          InterlockedCompareExchange(&shared->uiaccess_verified, 0, 0);
      const LONG band =
          InterlockedCompareExchange(&shared->window_band, 0, 0);
      if (wait_result == WAIT_OBJECT_0 + 1 || startup_code != ERROR_SUCCESS ||
          verified == 0 || band != static_cast<LONG>(kPrivacyUiAccessBand)) {
        DWORD exit_code = static_cast<DWORD>(startup_code);
        if (exit_code == ERROR_SUCCESS || exit_code == ERROR_IO_PENDING) {
          GetExitCodeProcess(child_process.value, &exit_code);
          if (exit_code == STILL_ACTIVE || exit_code == ERROR_SUCCESS) {
            exit_code = ERROR_ACCESS_DENIED;
          }
        }
        SetEvent(stop_event.value);
        if (WaitForSingleObject(child_process.value, 500) != WAIT_OBJECT_0) {
          TerminateJobObject(job.value, exit_code);
        }
        const char* err_tag =
            verified == 0 ? "uiaccess_token_not_verified"
                          : (band != static_cast<LONG>(kPrivacyUiAccessBand)
                                 ? "uiaccess_band_verification_failed"
                                 : "uiaccess_overlay_startup_failed");
        return finish_error(err_tag, exit_code);
      }
      overlay_ready = true;
    }

    // Duplicate anonymous mapping and ready event directly into the verified
    // privileged caller process so neither object is exposed in \BaseNamedObjects.
    HANDLE client_mapping = nullptr;
    HANDLE client_ready = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), mapping.value,
                         owner_process.value, &client_mapping,
                         FILE_MAP_READ | FILE_MAP_WRITE, FALSE, 0) ||
        client_mapping == nullptr) {
      const DWORD dup_err = GetLastError();
      SetEvent(stop_event.value);
      if (WaitForSingleObject(child_process.value, 500) != WAIT_OBJECT_0) {
        TerminateJobObject(job.value, dup_err);
      }
      return finish_error("duplicate_shared_mapping_failed", dup_err);
    }
    if (!DuplicateHandle(GetCurrentProcess(), ready_event.value,
                         owner_process.value, &client_ready, SYNCHRONIZE, FALSE,
                         0) ||
        client_ready == nullptr) {
      const DWORD dup_err = GetLastError();
      DuplicateHandle(owner_process.value, client_mapping, nullptr, nullptr, 0,
                      FALSE, DUPLICATE_CLOSE_SOURCE);
      SetEvent(stop_event.value);
      if (WaitForSingleObject(child_process.value, 500) != WAIT_OBJECT_0) {
        TerminateJobObject(job.value, dup_err);
      }
      return finish_error("duplicate_ready_event_failed", dup_err);
    }

    // Publish active instance and start supervisor watchdog.
    uint64_t generation = 0;
    HANDLE watch_handles[4]{};
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      generation = ++generation_;
      active_.running = true;
      active_.generation = generation;
      active_.session_id = console_session;
      active_.owner_pid = caller_pid;
      active_.overlay_pid = proc.dwProcessId;
      active_.process = child_process.Release();
      active_.job = job.Release();
      active_.stop_event = stop_event.Release();
      active_.ready_event = ready_event.Release();
      active_.update_event = update_event.Release();
      active_.watch_cancel_event = watch_cancel_event.Release();
      active_.session_kill_event = session_kill_event.Release();
      active_.mapping = mapping.Release();
      active_.owner_process = owner_process.Release();
      active_.shared = view_guard.view;
      view_guard.view = nullptr;
      active_.shared_name.clear();
      active_.ready_event_name.clear();

      watch_handles[0] = active_.watch_cancel_event;
      watch_handles[1] = active_.session_kill_event;
      watch_handles[2] = active_.process;
      watch_handles[3] = active_.owner_process;
    }

    watchdog_thread_ = std::thread([this, generation,
                                    cancel_h = watch_handles[0],
                                    kill_h = watch_handles[1],
                                    proc_h = watch_handles[2],
                                    owner_h = watch_handles[3]]() {
      WatchdogLoop(generation, cancel_h, kill_h, proc_h, owner_h);
    });

    reply.ok = true;
    reply.ready = overlay_ready;
    reply.pending = !overlay_ready;
    reply.tier = PrivacyOverlayTierName(PrivacyOverlayTier::uiaccess_zbid2);
    reply.pid = proc.dwProcessId;
    reply.session_id = console_session;
    reply.band = kPrivacyUiAccessBand;
    reply.shared_name = FormatDuplicatedHandleToken(client_mapping);
    reply.ready_event_name = FormatDuplicatedHandleToken(client_ready);
    if (reply_out != nullptr) *reply_out = reply;

    CROSSDECK_PRIV_UIA_INFO(
        "Privacy UIAccess launcher started overlay: tier=uiaccess_zbid2, "
        "pid={}, session_id={}, owner_pid={}, ready={}",
        proc.dwProcessId, console_session, caller_pid, overlay_ready);
    return true;
  }

  bool Update(const PrivacyOverlayTextPayload& request, DWORD client_session_id,
              HANDLE client_pipe, std::string* error_out,
              DWORD* error_code_out) {
    using namespace privacy_uiaccess_detail;
    ULONG caller_pid = 0;
    if (client_pipe == nullptr || client_pipe == INVALID_HANDLE_VALUE ||
        !GetNamedPipeClientProcessId(client_pipe, &caller_pid) ||
        caller_pid == 0) {
      if (error_out) *error_out = "caller_pid_unavailable";
      if (error_code_out) *error_code_out = GetLastError();
      return false;
    }

    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!active_.running || active_.shared == nullptr) {
      if (error_out) *error_out = "overlay_not_running";
      if (error_code_out) *error_code_out = ERROR_NOT_FOUND;
      return false;
    }
    if (active_.session_id != client_session_id ||
        active_.owner_pid != caller_pid) {
      if (error_out) *error_out = "overlay_owner_mismatch";
      if (error_code_out) *error_code_out = ERROR_ACCESS_DENIED;
      return false;
    }

    InterlockedIncrement(&active_.shared->text_generation);
    InterlockedExchange(&active_.shared->cover_style,
                        static_cast<LONG>(request.style));
    const bool ok_unlock =
        WriteWideFixedBuffer(request.unlock_hint, active_.shared->unlock_hint,
                             std::size(active_.shared->unlock_hint));
    const bool ok_locked =
        WriteWideFixedBuffer(request.locked_hint, active_.shared->locked_hint,
                             std::size(active_.shared->locked_hint));
    InterlockedIncrement(&active_.shared->text_generation);
    if (!ok_unlock || !ok_locked) {
      if (error_out) *error_out = "encode_privacy_hint_failed";
      if (error_code_out) *error_code_out = ERROR_INVALID_DATA;
      return false;
    }
    if (active_.update_event != nullptr) {
      SetEvent(active_.update_event);
    }
    if (error_out) error_out->clear();
    if (error_code_out) *error_code_out = ERROR_SUCCESS;
    return true;
  }

  bool Stop(DWORD client_session_id, HANDLE client_pipe, bool force_any_session,
            std::string* error_out, DWORD* error_code_out) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!force_any_session) {
      ULONG caller_pid = 0;
      if (client_pipe == nullptr || client_pipe == INVALID_HANDLE_VALUE ||
          !GetNamedPipeClientProcessId(client_pipe, &caller_pid) ||
          caller_pid == 0) {
        if (error_out) *error_out = "caller_pid_unavailable";
        if (error_code_out) *error_code_out = GetLastError();
        return false;
      }
      std::lock_guard<std::mutex> state_lock(state_mutex_);
      if (active_.running && active_.session_id != client_session_id) {
        if (error_out) *error_out = "overlay_session_mismatch";
        if (error_code_out) *error_code_out = ERROR_ACCESS_DENIED;
        return false;
      }
      // Allow same-session privileged caller to stop if original owner exited.
      if (active_.running && active_.owner_pid != caller_pid &&
          active_.owner_process != nullptr &&
          WaitForSingleObject(active_.owner_process, 0) == WAIT_TIMEOUT) {
        if (error_out) *error_out = "overlay_owner_mismatch";
        if (error_code_out) *error_code_out = ERROR_ACCESS_DENIED;
        return false;
      }
    }
    StopLocked();
    if (error_out) error_out->clear();
    if (error_code_out) *error_code_out = ERROR_SUCCESS;
    return true;
  }

 private:
  struct ActiveOverlay {
    bool running = false;
    uint64_t generation = 0;
    DWORD session_id = 0xFFFFFFFFu;
    DWORD owner_pid = 0;
    DWORD overlay_pid = 0;
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    HANDLE stop_event = nullptr;
    HANDLE ready_event = nullptr;
    HANDLE update_event = nullptr;
    HANDLE watch_cancel_event = nullptr;
    HANDLE session_kill_event = nullptr;
    HANDLE mapping = nullptr;
    HANDLE owner_process = nullptr;
    PrivacyUiAccessShared* shared = nullptr;
    std::wstring shared_name;
    std::wstring ready_event_name;
  };

  void WatchdogLoop(uint64_t generation, HANDLE watch_cancel_event,
                    HANDLE session_kill_event, HANDLE overlay_process,
                    HANDLE owner_process) {
    HANDLE handles[] = {watch_cancel_event, session_kill_event, overlay_process,
                        owner_process};
    const DWORD result = WaitForMultipleObjects(4, handles, FALSE, INFINITE);
    if (result == WAIT_OBJECT_0) {
      return;  // Explicit StopLocked() is taking over teardown.
    }

    HANDLE job_to_terminate = nullptr;
    HANDLE stop_to_signal = nullptr;
    HANDLE ready_to_signal = nullptr;
    PrivacyUiAccessShared* shared = nullptr;
    DWORD overlay_pid = 0;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (!active_.running || active_.generation != generation) return;
      job_to_terminate = active_.job;
      stop_to_signal = active_.stop_event;
      ready_to_signal = active_.ready_event;
      shared = active_.shared;
      overlay_pid = active_.overlay_pid;
    }

    if (result == WAIT_OBJECT_0 + 2) {
      // Overlay process exited unexpectedly.
      DWORD exit_code = ERROR_PROCESS_ABORTED;
      GetExitCodeProcess(overlay_process, &exit_code);
      if (exit_code == STILL_ACTIVE || exit_code == ERROR_SUCCESS) {
        exit_code = ERROR_PROCESS_ABORTED;
      }
      if (shared != nullptr) {
        InterlockedCompareExchange(&shared->error, static_cast<LONG>(exit_code),
                                   ERROR_SUCCESS);
        InterlockedCompareExchange(&shared->error, static_cast<LONG>(exit_code),
                                   ERROR_IO_PENDING);
        InterlockedExchange(&shared->active, 0);
      }
      if (ready_to_signal != nullptr) SetEvent(ready_to_signal);
      CROSSDECK_PRIV_UIA_WARN(
          "Privacy UIAccess overlay process exited unexpectedly: pid={}, "
          "exit_code={}",
          overlay_pid, exit_code);
      return;
    }

    // Either owner process died (WAIT_OBJECT_0 + 3) or session locked/switched
    // (WAIT_OBJECT_0 + 1): tear down overlay immediately so 0 black screen stays.
    if (stop_to_signal != nullptr) SetEvent(stop_to_signal);
    if (WaitForSingleObject(overlay_process, 500) != WAIT_OBJECT_0 &&
        job_to_terminate != nullptr) {
      TerminateJobObject(job_to_terminate, ERROR_CANCELLED);
    }
    if (shared != nullptr) {
      InterlockedCompareExchange(&shared->error, ERROR_CANCELLED,
                                 ERROR_SUCCESS);
      InterlockedCompareExchange(&shared->error, ERROR_CANCELLED,
                                 ERROR_IO_PENDING);
      InterlockedExchange(&shared->active, 0);
    }
    if (ready_to_signal != nullptr) SetEvent(ready_to_signal);
    CROSSDECK_PRIV_UIA_INFO(
        "Privacy UIAccess watchdog terminated overlay: pid={}, trigger={}",
        overlay_pid,
        result == WAIT_OBJECT_0 + 3 ? "owner_exited" : "session_event");
  }

  // Must be called with lifecycle_mutex_ held.
  void StopLocked() {
    ActiveOverlay closing;
    std::thread watcher;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      ++generation_;
      closing = active_;
      active_ = {};
      watcher = std::move(watchdog_thread_);
      if (closing.stop_event != nullptr) SetEvent(closing.stop_event);
      if (closing.watch_cancel_event != nullptr) {
        SetEvent(closing.watch_cancel_event);
      }
    }

    if (watcher.joinable()) {
      watcher.join();
    }

    if (closing.process != nullptr) {
      if (WaitForSingleObject(closing.process, 1500) != WAIT_OBJECT_0) {
        if (closing.job != nullptr) {
          TerminateJobObject(closing.job, ERROR_CANCELLED);
        } else {
          TerminateProcess(closing.process, ERROR_CANCELLED);
        }
        WaitForSingleObject(closing.process, 1000);
      }
      CloseHandle(closing.process);
    }
    if (closing.job != nullptr) CloseHandle(closing.job);
    if (closing.shared != nullptr) UnmapViewOfFile(closing.shared);
    for (HANDLE h : {closing.mapping, closing.stop_event, closing.ready_event,
                     closing.update_event, closing.watch_cancel_event,
                     closing.session_kill_event, closing.owner_process}) {
      if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
      }
    }
  }

  std::mutex lifecycle_mutex_;
  std::mutex state_mutex_;
  uint64_t generation_ = 0;
  ActiveOverlay active_;
  std::thread watchdog_thread_;
};

#undef CROSSDECK_PRIV_UIA_INFO
#undef CROSSDECK_PRIV_UIA_WARN

}  // namespace crossdesk
#endif  // _WIN32

#endif  // _WINDOWS_PRIVACY_UIACCESS_LAUNCHER_H_
