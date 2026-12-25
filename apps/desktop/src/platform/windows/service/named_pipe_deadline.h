/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-07
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NAMED_PIPE_DEADLINE_H_
#define _NAMED_PIPE_DEADLINE_H_

#include <Windows.h>
#include <aclapi.h>
#include <winsvc.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk {

inline constexpr size_t kDefaultNamedPipeMaxResponseBytes = 1024u * 1024u;

namespace pipe_deadline_detail {
struct Handle {
  explicit Handle(HANDLE handle = INVALID_HANDLE_VALUE) : value(handle) {}
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  HANDLE value = INVALID_HANDLE_VALUE;
  ~Handle() {
    if (value != INVALID_HANDLE_VALUE && value != nullptr) CloseHandle(value);
  }
};

inline std::wstring QueryProcessImagePathForPipeAuth(HANDLE process) {
  std::wstring path(32768, L'\0');
  DWORD size = static_cast<DWORD>(path.size());
  if (!QueryFullProcessImageNameW(process, 0, path.data(), &size) ||
      size == 0) {
    return {};
  }
  path.resize(size);
  return path;
}

inline bool IsTokenLocalSystemForPipeAuth(HANDLE token) {
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  if (size == 0) return false;
  std::vector<BYTE> buffer(size);
  if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
    return false;
  }
  const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
  return user->User.Sid != nullptr &&
         IsWellKnownSid(user->User.Sid, WinLocalSystemSid) != FALSE;
}

inline bool IsTokenElevatedAdminForPipeAuth(HANDLE token) {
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
  if (groups_size == 0) return false;
  std::vector<BYTE> groups_buffer(groups_size);
  if (!GetTokenInformation(token, TokenGroups, groups_buffer.data(),
                           groups_size, &groups_size)) {
    return false;
  }
  const auto* groups =
      reinterpret_cast<const TOKEN_GROUPS*>(groups_buffer.data());
  for (DWORD i = 0; i < groups->GroupCount; ++i) {
    if ((groups->Groups[i].Attributes & SE_GROUP_ENABLED) != 0 &&
        (groups->Groups[i].Attributes & SE_GROUP_USE_FOR_DENY_ONLY) == 0 &&
        groups->Groups[i].Sid != nullptr &&
        EqualSid(groups->Groups[i].Sid, admin_sid) != FALSE) {
      return true;
    }
  }
  return false;
}

inline bool IsCurrentProcessLocalSystemForPipeAuth() {
  Handle token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value) ||
      token.value == nullptr) {
    return false;
  }
  return IsTokenLocalSystemForPipeAuth(token.value);
}

inline bool IsProcessOwnedByLocalSystemForPipeAuth(HANDLE process) {
  if (process == nullptr || process == INVALID_HANDLE_VALUE) return false;
  PSID owner_sid = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  const DWORD rc = GetSecurityInfo(process, SE_KERNEL_OBJECT,
                                   OWNER_SECURITY_INFORMATION, &owner_sid,
                                   nullptr, nullptr, nullptr, &sd);
  if (rc != ERROR_SUCCESS) return false;
  const bool is_system =
      owner_sid != nullptr &&
      IsWellKnownSid(owner_sid, WinLocalSystemSid) != FALSE;
  if (sd != nullptr) LocalFree(sd);
  return is_system;
}

inline bool VerifyPidMatchesRunningService(const wchar_t* service_name,
                                           ULONG pid) {
  if (service_name == nullptr || pid == 0) return false;
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (scm == nullptr) return false;
  SC_HANDLE svc = OpenServiceW(scm, service_name, SERVICE_QUERY_STATUS);
  bool matched = false;
  if (svc != nullptr) {
    SERVICE_STATUS_PROCESS ssp{};
    DWORD bytes_needed = 0;
    if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
                             reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp),
                             &bytes_needed) &&
        ssp.dwCurrentState == SERVICE_RUNNING && ssp.dwProcessId == pid) {
      matched = true;
    }
    CloseServiceHandle(svc);
  }
  CloseServiceHandle(scm);
  return matched;
}

// Authenticates the named-pipe server process BEFORE writing any request bytes
// (such as plaintext passwords, Windows Hello PINs, or privileged controls).
inline bool VerifyNamedPipeServerIdentity(HANDLE pipe,
                                          const std::wstring& pipe_name,
                                          DWORD expected_server_pid,
                                          bool require_local_system_server,
                                          DWORD* error_code) {
  ULONG server_pid = 0;
  if (!GetNamedPipeServerProcessId(pipe, &server_pid) || server_pid == 0) {
    if (error_code) *error_code = GetLastError();
    return false;
  }
  if (expected_server_pid != 0 && server_pid != expected_server_pid) {
    if (error_code) *error_code = ERROR_ACCESS_DENIED;
    return false;
  }

  constexpr std::wstring_view kServicePipe = L"\\\\.\\pipe\\CrossDeckService";
  constexpr std::wstring_view kSecureInputPrefix =
      L"\\\\.\\pipe\\CrossDeckSecureInputHelper-";
  constexpr std::wstring_view kSessionHelperPrefix =
      L"\\\\.\\pipe\\CrossDeckSessionHelper-";

  const bool is_service_pipe =
      _wcsicmp(pipe_name.c_str(), kServicePipe.data()) == 0;
  const bool is_secure_input_pipe =
      pipe_name.size() >= kSecureInputPrefix.size() &&
      _wcsnicmp(pipe_name.c_str(), kSecureInputPrefix.data(),
                kSecureInputPrefix.size()) == 0;
  const bool is_session_helper_pipe =
      pipe_name.size() >= kSessionHelperPrefix.size() &&
      _wcsnicmp(pipe_name.c_str(), kSessionHelperPrefix.data(),
                kSessionHelperPrefix.size()) == 0;

  bool has_read_control = false;
  Handle server_proc(OpenProcess(
      PROCESS_QUERY_LIMITED_INFORMATION | READ_CONTROL, FALSE, server_pid));
  if (server_proc.value != nullptr) {
    has_read_control = true;
  } else {
    server_proc.value =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, server_pid);
  }
  if (server_proc.value == nullptr) {
    const DWORD open_err = GetLastError();
    // Standard non-elevated GUI callers reading status from the SYSTEM service
    // receive ERROR_ACCESS_DENIED from OpenProcess; verify the server PID
    // directly against SCM's running CrossDeckService process.
    if (open_err == ERROR_ACCESS_DENIED && is_service_pipe &&
        !require_local_system_server &&
        VerifyPidMatchesRunningService(L"CrossDeckService", server_pid)) {
      return true;
    }
    if (error_code) *error_code = open_err ? open_err : ERROR_ACCESS_DENIED;
    return false;
  }

  const std::wstring own_path_str =
      QueryProcessImagePathForPipeAuth(GetCurrentProcess());
  const std::wstring server_path_str =
      QueryProcessImagePathForPipeAuth(server_proc.value);
  if (own_path_str.empty() || server_path_str.empty()) {
    if (error_code) *error_code = ERROR_ACCESS_DENIED;
    return false;
  }

  const std::filesystem::path server_path(server_path_str);
  const std::wstring server_filename = server_path.filename().wstring();
  bool allowed_binary = false;
  if (is_service_pipe) {
    allowed_binary =
        _wcsicmp(server_filename.c_str(), L"crossdeck_service.exe") == 0;
  } else if (is_secure_input_pipe || is_session_helper_pipe) {
    allowed_binary =
        _wcsicmp(server_filename.c_str(), L"crossdeck_session_helper.exe") == 0;
  } else {
    allowed_binary =
        _wcsicmp(server_filename.c_str(), L"crossdeck_service.exe") == 0 ||
        _wcsicmp(server_filename.c_str(), L"crossdeck_session_helper.exe") == 0 ||
        _wcsicmp(server_filename.c_str(), L"CrossDeck.exe") == 0;
  }
  if (!allowed_binary) {
    if (error_code) *error_code = ERROR_ACCESS_DENIED;
    return false;
  }

  std::error_code own_ec;
  const std::filesystem::path own_path(own_path_str);
  std::filesystem::path own_dir =
      std::filesystem::weakly_canonical(own_path.parent_path(), own_ec);
  if (own_ec || own_dir.empty()) {
    own_dir = own_path.parent_path().lexically_normal();
  }
  std::error_code server_ec;
  std::filesystem::path server_dir =
      std::filesystem::weakly_canonical(server_path.parent_path(), server_ec);
  if (server_ec || server_dir.empty()) {
    server_dir = server_path.parent_path().lexically_normal();
  }
  if (own_dir.empty() || server_dir.empty() ||
      _wcsicmp(own_dir.c_str(), server_dir.c_str()) != 0) {
    if (error_code) *error_code = ERROR_ACCESS_DENIED;
    return false;
  }

  // User-mode session helpers (e.g. CrossDeckSessionHelper-*) do not require
  // SYSTEM token ownership once expected PID, binary name, and same install
  // directory are verified; avoid failing on cross-account OpenProcessToken.
  if (!require_local_system_server && !is_service_pipe &&
      !is_secure_input_pipe) {
    return true;
  }

  Handle server_token;
  if (!OpenProcessToken(server_proc.value, TOKEN_QUERY, &server_token.value) ||
      server_token.value == nullptr) {
    const DWORD token_err = GetLastError();
    if (token_err == ERROR_ACCESS_DENIED && !require_local_system_server) {
      if (is_service_pipe &&
          VerifyPidMatchesRunningService(L"CrossDeckService", server_pid)) {
        return true;
      }
      // Elevated interactive hosts (Administrators without SeDebugPrivilege)
      // get ERROR_ACCESS_DENIED from OpenProcessToken on the SYSTEM-owned
      // CrossDeckSecureInputHelper process. After matching the SCM-reported
      // PID and same-directory crossdeck_session_helper.exe binary, verify the
      // kernel process object owner SID is NT AUTHORITY\SYSTEM via READ_CONTROL.
      if (is_secure_input_pipe && !IsCurrentProcessLocalSystemForPipeAuth() &&
          expected_server_pid != 0 && server_pid == expected_server_pid &&
          has_read_control &&
          IsProcessOwnedByLocalSystemForPipeAuth(server_proc.value)) {
        return true;
      }
    }
    if (error_code) *error_code = token_err ? token_err : ERROR_ACCESS_DENIED;
    return false;
  }

  const bool server_is_system =
      IsTokenLocalSystemForPipeAuth(server_token.value);
  if (require_local_system_server) {
    if (!server_is_system) {
      if (error_code) *error_code = ERROR_ACCESS_DENIED;
      return false;
    }
    return true;
  }

  if (is_service_pipe || is_secure_input_pipe) {
    // When the caller itself runs as SYSTEM (service host), the peer on a
    // privileged pipe MUST be SYSTEM. Otherwise accept SYSTEM or an elevated
    // Administrator (for console-mode debugging), never a standard user.
    const bool ok =
        IsCurrentProcessLocalSystemForPipeAuth()
            ? server_is_system
            : (server_is_system ||
               IsTokenElevatedAdminForPipeAuth(server_token.value));
    if (!ok) {
      if (error_code) *error_code = ERROR_ACCESS_DENIED;
      return false;
    }
  }
  return true;
}

inline DWORD Remaining(ULONGLONG deadline) {
  const ULONGLONG now = GetTickCount64();
  return now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
}

inline bool Transfer(HANDLE pipe, HANDLE event, bool write, void* data,
                     DWORD size, ULONGLONG deadline, DWORD* transferred,
                     DWORD* error) {
  *transferred = 0;
  if (Remaining(deadline) == 0) {
    *error = ERROR_SEM_TIMEOUT;
    return false;
  }
  ResetEvent(event);
  OVERLAPPED operation{};
  operation.hEvent = event;
  const BOOL complete =
      write ? WriteFile(pipe, data, size, transferred, &operation)
            : ReadFile(pipe, data, size, transferred, &operation);
  *error = complete ? ERROR_SUCCESS : GetLastError();
  if (*error == ERROR_IO_PENDING) {
    const DWORD wait = WaitForSingleObject(event, Remaining(deadline));
    if (wait != WAIT_OBJECT_0) {
      *error = wait == WAIT_TIMEOUT ? ERROR_SEM_TIMEOUT : GetLastError();
      // Keep the OVERLAPPED and buffer alive until cancellation completes.
      CancelIoEx(pipe, &operation);
      DWORD ignored = 0;
      GetOverlappedResult(pipe, &operation, &ignored, TRUE);
      return false;
    }
  } else if (*error != ERROR_SUCCESS && *error != ERROR_MORE_DATA) {
    return false;
  }
  // Immediate MORE_DATA also needs GetOverlappedResult: ReadFile may leave
  // its byte-count output at zero even though part of the message was read.
  const BOOL result = GetOverlappedResult(pipe, &operation, transferred, FALSE);
  *error = result ? ERROR_SUCCESS : GetLastError();
  return result != FALSE;
}
}  // namespace pipe_deadline_detail

// One deadline covers connection, write, and every response chunk. A connect
// timeout alone does not bound a synchronous ReadFile on an unresponsive peer.
inline bool QueryNamedPipeWithDeadline(
    const std::wstring& name, const std::string& command, DWORD timeout_ms,
    std::vector<uint8_t>* response, std::string* error, DWORD* error_code,
    size_t max_response_bytes = kDefaultNamedPipeMaxResponseBytes,
    DWORD expected_server_pid = 0, bool require_local_system_server = false) {
  using namespace pipe_deadline_detail;
  response->clear();
  error->clear();
  *error_code = ERROR_SUCCESS;
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  Handle pipe;
  while (true) {
    const DWORD remaining = Remaining(deadline);
    if (remaining == 0) break;
    if (WaitNamedPipeW(name.c_str(), remaining)) {
      pipe.value =
          CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                      OPEN_EXISTING,
                      FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT |
                          SECURITY_IDENTIFICATION,
                      nullptr);
      if (pipe.value != INVALID_HANDLE_VALUE) break;
    }
    *error_code = GetLastError();
    if (*error_code != ERROR_FILE_NOT_FOUND && *error_code != ERROR_PIPE_BUSY &&
        *error_code != ERROR_SEM_TIMEOUT)
      break;
    Sleep((std::min)(DWORD{10}, Remaining(deadline)));
  }
  if (pipe.value == INVALID_HANDLE_VALUE) {
    *error = "pipe_unavailable";
    if (*error_code == ERROR_SUCCESS) *error_code = ERROR_SEM_TIMEOUT;
    return false;
  }
  if (!VerifyNamedPipeServerIdentity(pipe.value, name, expected_server_pid,
                                     require_local_system_server, error_code)) {
    *error = "pipe_server_auth_failed";
    if (*error_code == ERROR_SUCCESS) *error_code = ERROR_ACCESS_DENIED;
    return false;
  }
  DWORD mode = PIPE_READMODE_MESSAGE;
  if (!SetNamedPipeHandleState(pipe.value, &mode, nullptr, nullptr)) {
    *error = "pipe_connect_failed";
    *error_code = GetLastError();
    return false;
  }
  Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  if (event.value == nullptr) {
    *error = "pipe_connect_failed";
    *error_code = GetLastError();
    return false;
  }
  DWORD transferred = 0;
  if (!Transfer(pipe.value, event.value, true,
                const_cast<char*>(command.data()),
                static_cast<DWORD>(command.size()), deadline, &transferred,
                error_code) ||
      transferred != command.size()) {
    *error = "pipe_write_failed";
    return false;
  }
  std::vector<uint8_t> chunk(64 * 1024);
  while (true) {
    const bool complete = Transfer(pipe.value, event.value, false, chunk.data(),
                                   static_cast<DWORD>(chunk.size()), deadline,
                                   &transferred, error_code);
    if (!complete && *error_code != ERROR_MORE_DATA) {
      response->clear();
      *error = "pipe_read_failed";
      return false;
    }
    if (max_response_bytes > 0 &&
        (static_cast<size_t>(transferred) > max_response_bytes ||
         response->size() >
             max_response_bytes - static_cast<size_t>(transferred))) {
      response->clear();
      *error = "pipe_response_too_large";
      *error_code = ERROR_INSUFFICIENT_BUFFER;
      return false;
    }
    response->insert(response->end(), chunk.begin(),
                     chunk.begin() + transferred);
    if (complete) return true;
  }
}

}  // namespace crossdesk

#endif