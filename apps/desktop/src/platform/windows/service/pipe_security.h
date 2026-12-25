/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _WINDOWS_PIPE_SECURITY_H_
#define _WINDOWS_PIPE_SECURITY_H_

#include <cstddef>
#include <string_view>

#ifdef _WIN32
#include <Windows.h>
#include <sddl.h>

#include <cwchar>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>
#endif

namespace crossdesk {

// Protected DACL restricting internal service/helper named pipes and shared
// secure-desktop kernel objects exclusively to LocalSystem (SY) and elevated
// Builtin Administrators (BA), with zero Authenticated Users (AU) access.
inline constexpr wchar_t kCrossDeskPrivilegedPipeSddl[] =
    L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";

// Main CrossDeckService pipe allows AU read/write solely for read-only status
// queries (ping/status/host-presence/runtime-builds) from non-elevated portable
// or CLI callers. Every privileged command MUST pass VerifyPrivilegedPipeClient.
inline constexpr wchar_t kCrossDeskServicePipeSddl[] =
    L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)";

// Stop event for the user-session helper: the helper opens it with SYNCHRONIZE
// only (0x00100000). AU must NEVER receive EVENT_MODIFY_STATE, WRITE_DAC, or GA.
inline constexpr wchar_t kCrossDeskSessionHelperStopEventSddl[] =
    L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x00100000;;;AU)";

inline constexpr size_t kMaxLocalHostJsonDepth = 32;

inline bool IsReadOnlyServiceIpcCommand(std::string_view normalized_command) {
  return normalized_command == "ping" ||
         normalized_command == "host-presence" ||
         normalized_command == "runtime-builds" ||
         normalized_command == "status";
}

// Linear, non-recursive nesting depth guard executed prior to
// nlohmann::json::parse so deeply nested untrusted frames cannot overflow the
// stack in privileged host processes.
inline bool IsJsonNestingWithinLimit(
    std::string_view input, size_t max_depth = kMaxLocalHostJsonDepth) {
  bool in_string = false;
  bool escaped = false;
  size_t depth = 0;
  for (const char ch : input) {
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        in_string = false;
      }
      continue;
    }
    if (ch == '"') {
      in_string = true;
    } else if (ch == '{' || ch == '[') {
      if (++depth > max_depth) {
        return false;
      }
    } else if (ch == '}' || ch == ']') {
      if (depth == 0) {
        return false;
      }
      --depth;
    }
  }
  return !in_string && depth == 0;
}

#ifdef _WIN32

namespace pipe_security_detail {

struct ScopedHandle {
  explicit ScopedHandle(HANDLE handle = nullptr) : value(handle) {}
  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;
  ~ScopedHandle() {
    if (value != nullptr && value != INVALID_HANDLE_VALUE) {
      CloseHandle(value);
    }
  }
  HANDLE value = nullptr;
};

inline std::wstring QueryProcessImagePath(HANDLE process) {
  std::wstring path(32768, L'\0');
  DWORD size = static_cast<DWORD>(path.size());
  if (!QueryFullProcessImageNameW(process, 0, path.data(), &size) ||
      size == 0) {
    return {};
  }
  path.resize(size);
  return path;
}

inline bool IsTokenLocalSystem(HANDLE token) {
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  if (size == 0) {
    return false;
  }
  std::vector<BYTE> buffer(size);
  if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
    return false;
  }
  const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
  return user->User.Sid != nullptr &&
         IsWellKnownSid(user->User.Sid, WinLocalSystemSid) != FALSE;
}

inline bool IsTokenElevatedAdministrator(HANDLE token) {
  TOKEN_ELEVATION elevation{};
  DWORD elevation_size = static_cast<DWORD>(sizeof(elevation));
  if (!GetTokenInformation(token, TokenElevation, &elevation,
                           static_cast<DWORD>(sizeof(elevation)),
                           &elevation_size) ||
      elevation.TokenIsElevated == 0) {
    return false;
  }

  BYTE admin_sid[SECURITY_MAX_SID_SIZE]{};
  DWORD admin_sid_size = static_cast<DWORD>(sizeof(admin_sid));
  if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid,
                          &admin_sid_size)) {
    return false;
  }

  DWORD groups_size = 0;
  GetTokenInformation(token, TokenGroups, nullptr, 0, &groups_size);
  if (groups_size == 0) {
    return false;
  }
  std::vector<BYTE> groups_buffer(groups_size);
  if (!GetTokenInformation(token, TokenGroups, groups_buffer.data(),
                           groups_size, &groups_size)) {
    return false;
  }

  const auto* groups =
      reinterpret_cast<const TOKEN_GROUPS*>(groups_buffer.data());
  for (DWORD index = 0; index < groups->GroupCount; ++index) {
    if ((groups->Groups[index].Attributes & SE_GROUP_ENABLED) != 0 &&
        groups->Groups[index].Sid != nullptr &&
        EqualSid(groups->Groups[index].Sid, admin_sid) != FALSE) {
      return true;
    }
  }
  return false;
}

inline bool IsTokenSystemOrElevatedAdmin(HANDLE token) {
  return IsTokenLocalSystem(token) || IsTokenElevatedAdministrator(token);
}

inline bool QueryTokenUserSidBuffer(HANDLE token, std::vector<BYTE>* out) {
  if (out == nullptr) return false;
  out->clear();
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  if (size == 0) return false;
  out->resize(size);
  if (!GetTokenInformation(token, TokenUser, out->data(), size, &size)) {
    out->clear();
    return false;
  }
  const auto* user = reinterpret_cast<const TOKEN_USER*>(out->data());
  return user->User.Sid != nullptr && IsValidSid(user->User.Sid) != FALSE;
}

inline bool TokensHaveEqualUserSid(HANDLE token_a, HANDLE token_b) {
  std::vector<BYTE> buf_a;
  std::vector<BYTE> buf_b;
  if (!QueryTokenUserSidBuffer(token_a, &buf_a) ||
      !QueryTokenUserSidBuffer(token_b, &buf_b)) {
    return false;
  }
  const auto* user_a = reinterpret_cast<const TOKEN_USER*>(buf_a.data());
  const auto* user_b = reinterpret_cast<const TOKEN_USER*>(buf_b.data());
  return EqualSid(user_a->User.Sid, user_b->User.Sid) != FALSE;
}

inline bool IsSameInstallationExecutable(HANDLE client_process,
                                         bool allow_client_exe,
                                         bool allow_service_exe) {
  const std::wstring own_path_str = QueryProcessImagePath(GetCurrentProcess());
  const std::wstring client_path_str = QueryProcessImagePath(client_process);
  if (own_path_str.empty() || client_path_str.empty()) {
    return false;
  }

  const std::filesystem::path client_path(client_path_str);
  const std::wstring filename = client_path.filename().wstring();
  const bool allowed_name =
      (allow_client_exe && _wcsicmp(filename.c_str(), L"CrossDeck.exe") == 0) ||
      (allow_service_exe &&
       _wcsicmp(filename.c_str(), L"crossdeck_service.exe") == 0);
  if (!allowed_name) {
    return false;
  }

  std::error_code client_ec;
  std::filesystem::path client_dir =
      std::filesystem::weakly_canonical(client_path.parent_path(), client_ec);
  if (client_ec || client_dir.empty()) {
    client_dir = client_path.parent_path().lexically_normal();
  }

  std::error_code own_ec;
  const std::filesystem::path own_path(own_path_str);
  std::filesystem::path own_dir =
      std::filesystem::weakly_canonical(own_path.parent_path(), own_ec);
  if (own_ec || own_dir.empty()) {
    own_dir = own_path.parent_path().lexically_normal();
  }

  return !own_dir.empty() && !client_dir.empty() &&
         _wcsicmp(client_dir.c_str(), own_dir.c_str()) == 0;
}

}  // namespace pipe_security_detail

// Verifies that the named pipe client's kernel-captured NPFS security context
// (via unconditional ImpersonateNamedPipeClient + OpenThreadToken + RevertToSelf)
// satisfies LocalSystem or elevated Administrator, eliminating PID-reuse bypass
// windows, AND that the live peer process matches the captured token SID and
// executes from a trusted sibling binary in this installation directory.
inline bool VerifyPrivilegedPipeClient(
    HANDLE pipe, bool allow_client_exe = true, bool allow_service_exe = true,
    bool allow_impersonation_fallback_for_user_server = false,
    std::string* reason_out = nullptr, DWORD* error_code_out = nullptr) {
  using pipe_security_detail::IsSameInstallationExecutable;
  using pipe_security_detail::IsTokenSystemOrElevatedAdmin;
  using pipe_security_detail::ScopedHandle;
  using pipe_security_detail::TokensHaveEqualUserSid;

  if (reason_out != nullptr) {
    reason_out->clear();
  }
  if (error_code_out != nullptr) {
    *error_code_out = ERROR_SUCCESS;
  }
  const auto fail = [&](const char* reason, DWORD code) {
    if (reason_out != nullptr) {
      *reason_out = reason;
    }
    if (error_code_out != nullptr) {
      *error_code_out = code;
    }
    return false;
  };

  if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) {
    return fail("invalid_pipe_handle", ERROR_INVALID_HANDLE);
  }

  // Always validate the kernel-captured pipe client token first so a stale PID
  // reused by a privileged process can never authorize an unprivileged handle.
  if (!ImpersonateNamedPipeClient(pipe)) {
    return fail("client_impersonation_failed", GetLastError());
  }
  ScopedHandle pipe_token;
  const BOOL opened_pipe_token = OpenThreadToken(
      GetCurrentThread(), TOKEN_QUERY, TRUE, &pipe_token.value);
  const DWORD pipe_token_error =
      opened_pipe_token ? ERROR_SUCCESS : GetLastError();
  if (!RevertToSelf()) {
    std::terminate();
  }
  if (!opened_pipe_token || pipe_token.value == nullptr) {
    return fail("client_thread_token_unavailable", pipe_token_error);
  }
  if (!IsTokenSystemOrElevatedAdmin(pipe_token.value)) {
    return fail("client_not_elevated", ERROR_ACCESS_DENIED);
  }

  ULONG client_pid = 0;
  if (!GetNamedPipeClientProcessId(pipe, &client_pid) || client_pid == 0) {
    return fail("client_pid_unavailable", GetLastError());
  }

  ScopedHandle process(
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, client_pid));
  if (process.value == nullptr) {
    const DWORD open_error = GetLastError();
    if (allow_impersonation_fallback_for_user_server &&
        open_error == ERROR_ACCESS_DENIED) {
      // Pipe token has already been verified as SY or elevated BA above.
      return true;
    }
    return fail("client_process_open_failed", open_error);
  }

  ScopedHandle token;
  if (!OpenProcessToken(process.value, TOKEN_QUERY, &token.value) ||
      token.value == nullptr) {
    return fail("client_token_unavailable", GetLastError());
  }

  if (!IsTokenSystemOrElevatedAdmin(token.value)) {
    return fail("client_not_elevated", ERROR_ACCESS_DENIED);
  }

  if (!TokensHaveEqualUserSid(pipe_token.value, token.value)) {
    return fail("client_token_sid_mismatch", ERROR_ACCESS_DENIED);
  }

  if (!IsSameInstallationExecutable(process.value, allow_client_exe,
                                    allow_service_exe)) {
    return fail("client_executable_not_allowed", ERROR_ACCESS_DENIED);
  }

  return true;
}

#endif  // _WIN32

}  // namespace crossdesk

#endif  // _WINDOWS_PIPE_SECURITY_H_
