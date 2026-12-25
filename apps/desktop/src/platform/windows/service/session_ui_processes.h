/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-28
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SESSION_UI_PROCESSES_H_
#define _SESSION_UI_PROCESSES_H_

#include <Windows.h>
#include <TlHelp32.h>

#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

namespace crossdesk {

struct SessionUiProcesses {
  bool logon = false;
  bool consent = false;
  bool lock_app = false;
  bool complete = false;
};

// Verifies that |pid| is a genuine Windows system UI binary rather than a
// same-named process launched by an unprivileged user:
// - LogonUI.exe / Consent.exe must reside in %SystemRoot%\System32\ and run
//   under WinLocalSystemSid.
// - LockApp.exe must reside under %SystemRoot%\SystemApps\.
inline bool IsVerifiedSystemUiProcess(DWORD pid, const wchar_t* expected_exe,
                                      bool require_system32_and_system_sid,
                                      bool* access_denied_out = nullptr) {
  if (access_denied_out != nullptr) *access_denied_out = false;
  if (pid == 0 || expected_exe == nullptr) return false;

  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) {
    if (access_denied_out != nullptr && GetLastError() == ERROR_ACCESS_DENIED) {
      *access_denied_out = true;
    }
    return false;
  }

  std::wstring image_path(32768, L'\0');
  DWORD path_len = static_cast<DWORD>(image_path.size());
  const BOOL got_path =
      QueryFullProcessImageNameW(process, 0, image_path.data(), &path_len);
  if (!got_path || path_len == 0) {
    CloseHandle(process);
    return false;
  }
  image_path.resize(path_len);

  bool path_ok = false;
  if (require_system32_and_system_sid) {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT sys_len = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (sys_len > 0 && sys_len < MAX_PATH) {
      std::wstring expected_path(sys_dir, sys_len);
      if (!expected_path.empty() && expected_path.back() != L'\\') {
        expected_path.push_back(L'\\');
      }
      expected_path += expected_exe;
      path_ok = _wcsicmp(image_path.c_str(), expected_path.c_str()) == 0;
    }
  } else {
    wchar_t win_dir[MAX_PATH]{};
    const UINT win_len = GetWindowsDirectoryW(win_dir, MAX_PATH);
    if (win_len > 0 && win_len < MAX_PATH) {
      std::wstring prefix(win_dir, win_len);
      if (!prefix.empty() && prefix.back() != L'\\') prefix.push_back(L'\\');
      prefix += L"SystemApps\\";
      const std::wstring filename =
          std::filesystem::path(image_path).filename().wstring();
      path_ok = image_path.size() > prefix.size() &&
                _wcsnicmp(image_path.c_str(), prefix.c_str(), prefix.size()) ==
                    0 &&
                _wcsicmp(filename.c_str(), expected_exe) == 0;
    }
  }

  if (!path_ok) {
    CloseHandle(process);
    return false;
  }

  if (!require_system32_and_system_sid) {
    CloseHandle(process);
    return true;
  }

  HANDLE token = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &token) || token == nullptr) {
    if (access_denied_out != nullptr && GetLastError() == ERROR_ACCESS_DENIED) {
      *access_denied_out = true;
    }
    CloseHandle(process);
    return false;
  }
  CloseHandle(process);

  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  bool is_system = false;
  if (size > 0) {
    std::vector<BYTE> buffer(size);
    if (GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
      const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
      is_system = user->User.Sid != nullptr &&
                  IsWellKnownSid(user->User.Sid, WinLocalSystemSid) != FALSE;
    }
  }
  CloseHandle(token);
  return is_system;
}

inline SessionUiProcesses QuerySessionUiProcesses(DWORD session_id) {
  SessionUiProcesses result;
  if (session_id == 0xFFFFFFFF) return result;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return result;

  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  result.complete = true;
  BOOL more = Process32FirstW(snapshot, &entry);
  for (; more; more = Process32NextW(snapshot, &entry)) {
    bool* found = nullptr;
    const wchar_t* expected_exe = nullptr;
    bool require_system32_system = false;
    if (_wcsicmp(entry.szExeFile, L"LogonUI.exe") == 0) {
      found = &result.logon;
      expected_exe = L"LogonUI.exe";
      require_system32_system = true;
    } else if (_wcsicmp(entry.szExeFile, L"Consent.exe") == 0) {
      found = &result.consent;
      expected_exe = L"Consent.exe";
      require_system32_system = true;
    } else if (_wcsicmp(entry.szExeFile, L"LockApp.exe") == 0) {
      found = &result.lock_app;
      expected_exe = L"LockApp.exe";
      require_system32_system = false;
    } else {
      continue;
    }
    DWORD session = 0;
    if (!ProcessIdToSessionId(entry.th32ProcessID, &session)) {
      // The user-session helper may not be able to inspect a SYSTEM process.
      result.complete = false;
    } else if (session == session_id) {
      bool access_denied = false;
      if (IsVerifiedSystemUiProcess(entry.th32ProcessID, expected_exe,
                                    require_system32_system, &access_denied)) {
        *found = true;
      } else if (access_denied) {
        result.complete = false;
      }
    }
    if (result.logon && result.consent && result.lock_app) break;
  }
  if (!more && GetLastError() != ERROR_NO_MORE_FILES) result.complete = false;
  CloseHandle(snapshot);
  return result;
}

}  // namespace crossdesk

#endif
