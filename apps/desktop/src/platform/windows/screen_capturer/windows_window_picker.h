/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _WINDOWS_WINDOW_PICKER_H_
#define _WINDOWS_WINDOW_PICKER_H_

#include <Windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include <remote_app_protocol.h>

#include "../windows_thread_dpi.h"

#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011u
#endif

namespace crossdesk {
namespace detail {

struct AdvapiTokenApi {
  using OpenProcessTokenFn = BOOL(WINAPI*)(HANDLE, DWORD, PHANDLE);
  using GetTokenInformationFn = BOOL(WINAPI*)(HANDLE, TOKEN_INFORMATION_CLASS,
                                              LPVOID, DWORD, PDWORD);
  using IsWellKnownSidFn = BOOL(WINAPI*)(PSID, WELL_KNOWN_SID_TYPE);

  HMODULE module = nullptr;
  OpenProcessTokenFn open_process_token = nullptr;
  GetTokenInformationFn get_token_information = nullptr;
  IsWellKnownSidFn is_well_known_sid = nullptr;

  AdvapiTokenApi() {
    module = GetModuleHandleW(L"advapi32.dll");
    if (!module) module = LoadLibraryW(L"advapi32.dll");
    if (!module) return;
    open_process_token = reinterpret_cast<OpenProcessTokenFn>(
        GetProcAddress(module, "OpenProcessToken"));
    get_token_information = reinterpret_cast<GetTokenInformationFn>(
        GetProcAddress(module, "GetTokenInformation"));
    is_well_known_sid = reinterpret_cast<IsWellKnownSidFn>(
        GetProcAddress(module, "IsWellKnownSid"));
  }

  bool ready() const {
    return open_process_token != nullptr && get_token_information != nullptr &&
           is_well_known_sid != nullptr;
  }
};

inline const AdvapiTokenApi& GetAdvapiTokenApi() {
  static const AdvapiTokenApi api;
  return api;
}

inline HRESULT DwmGetWindowAttributeDynamic(HWND hwnd, DWORD attribute,
                                            PVOID pv_attribute,
                                            DWORD cb_attribute) {
  using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
  static const auto fn = []() -> DwmGetWindowAttributeFn {
    HMODULE module = GetModuleHandleW(L"dwmapi.dll");
    if (!module) module = LoadLibraryW(L"dwmapi.dll");
    if (!module) return nullptr;
    return reinterpret_cast<DwmGetWindowAttributeFn>(
        GetProcAddress(module, "DwmGetWindowAttribute"));
  }();
  if (!fn) return E_NOTIMPL;
  return fn(hwnd, attribute, pv_attribute, cb_attribute);
}

inline std::string WindowsWideToUtf8(const wchar_t* text, int length = -1) {
  if (!text) return {};
  const int actual_len =
      length >= 0 ? length : static_cast<int>(std::wcslen(text));
  if (actual_len <= 0) return {};
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, actual_len, nullptr,
                                        0, nullptr, nullptr);
  if (bytes <= 0) return {};
  std::string out(static_cast<std::size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, actual_len, out.data(), bytes, nullptr,
                      nullptr);
  return out;
}

inline int ClampRemoteAppCoord(LONG value) {
  return static_cast<int>(std::clamp<int64_t>(
      static_cast<int64_t>(value), kMinRemoteAppCoord, kMaxRemoteAppCoord));
}

inline int ClampRemoteAppDimension(LONG value) {
  return static_cast<int>(std::clamp<int64_t>(
      static_cast<int64_t>(value), 0, kMaxRemoteAppDimension));
}

inline RemoteAppRect RectToRemoteAppRect(const RECT& rect) {
  RemoteAppRect out{};
  out.left = ClampRemoteAppCoord(rect.left);
  out.top = ClampRemoteAppCoord(rect.top);
  out.width = ClampRemoteAppDimension(rect.right - rect.left);
  out.height = ClampRemoteAppDimension(rect.bottom - rect.top);
  return out;
}

inline bool IsExcludedWindowsClassName(const wchar_t* class_name) {
  if (!class_name || class_name[0] == L'\0') return true;
  if (std::wcscmp(class_name, L"CrossDeck.PrivacyWindow") == 0 ||
      std::wcscmp(class_name, L"CrossDeck.HighBandPrivacy") == 0 ||
      std::wcscmp(class_name, L"Progman") == 0 ||
      std::wcscmp(class_name, L"WorkerW") == 0 ||
      std::wcscmp(class_name, L"Shell_TrayWnd") == 0 ||
      std::wcscmp(class_name, L"Shell_SecondaryTrayWnd") == 0 ||
      std::wcscmp(class_name, L"ApplicationManager_ImmersiveShellWindow") ==
          0 ||
      std::wcscmp(class_name, L"ForegroundStaging") == 0 ||
      std::wcscmp(class_name, L"MultitaskingViewFrame") == 0 ||
      std::wcscmp(class_name, L"Shell_InputSwitchTopLevelWindow") == 0 ||
      std::wcscmp(class_name, L"Windows.UI.Core.CoreWindow") == 0) {
    return true;
  }
  return false;
}

inline bool IsProcessElevatedToken(HANDLE process_handle) {
  const auto& api = GetAdvapiTokenApi();
  if (!api.ready() || !process_handle) return false;
  HANDLE token = nullptr;
  if (!api.open_process_token(process_handle, TOKEN_QUERY, &token) || !token) {
    return false;
  }
  TOKEN_ELEVATION elevation{};
  DWORD returned = 0;
  const BOOL ok = api.get_token_information(
      token, TokenElevation, &elevation, sizeof(elevation), &returned);
  CloseHandle(token);
  return ok != FALSE && elevation.TokenIsElevated != 0;
}

}  // namespace detail

// True when running under NT AUTHORITY\SYSTEM (Windows service context).
// RemoteApp window enumeration and activation must be disabled in LocalSystem.
inline bool IsCurrentProcessLocalSystem() {
  static const bool is_local_system = [] {
    const auto& api = detail::GetAdvapiTokenApi();
    if (!api.ready()) return false;
    HANDLE token = nullptr;
    if (!api.open_process_token(GetCurrentProcess(), TOKEN_QUERY, &token) ||
        !token) {
      return false;
    }
    DWORD size = 0;
    api.get_token_information(token, TokenUser, nullptr, 0, &size);
    bool is_system = false;
    if (size > 0) {
      std::vector<BYTE> buffer(size);
      if (api.get_token_information(token, TokenUser, buffer.data(), size,
                                    &size)) {
        const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
        is_system =
            user->User.Sid != nullptr &&
            api.is_well_known_sid(user->User.Sid, WinLocalSystemSid) != FALSE;
      }
    }
    CloseHandle(token);
    return is_system;
  }();
  return is_local_system;
}

inline bool QueryWindowsWindowBounds(HWND hwnd,
                                     RemoteAppRect* out_extended_bounds,
                                     RemoteAppRect* out_window_rect = nullptr) {
  if (!hwnd || !IsWindow(hwnd) || !out_extended_bounds) return false;
  ScopedWindowsPhysicalCoordinates physical_coords;

  RECT raw_rect{};
  const bool has_raw = GetWindowRect(hwnd, &raw_rect) != FALSE;
  RECT ext_rect{};
  const bool has_ext =
      SUCCEEDED(detail::DwmGetWindowAttributeDynamic(
          hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rect, sizeof(ext_rect)));
  if (!has_ext && !has_raw) return false;

  const RECT& chosen_ext = has_ext ? ext_rect : raw_rect;
  const RECT& chosen_raw = has_raw ? raw_rect : ext_rect;
  *out_extended_bounds = detail::RectToRemoteAppRect(chosen_ext);
  if (out_window_rect) {
    *out_window_rect = detail::RectToRemoteAppRect(chosen_raw);
  }
  return true;
}

inline std::string QueryWindowsProcessName(DWORD pid,
                                           bool* out_elevated = nullptr) {
  if (out_elevated) *out_elevated = false;
  if (pid == 0) return {};

  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) {
    if (out_elevated && GetLastError() == ERROR_ACCESS_DENIED) {
      *out_elevated = true;
    }
    return {};
  }

  if (out_elevated) {
    *out_elevated = detail::IsProcessElevatedToken(process);
  }

  wchar_t buffer[1024]{};
  DWORD size = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
  std::string result;
  if (QueryFullProcessImageNameW(process, 0, buffer, &size) != FALSE &&
      size > 0) {
    const wchar_t* name = buffer;
    for (DWORD i = 0; i < size; ++i) {
      if (buffer[i] == L'\\' || buffer[i] == L'/') {
        name = buffer + i + 1;
      }
    }
    result = SanitizeRemoteAppText(
        detail::WindowsWideToUtf8(name, static_cast<int>(buffer + size - name)),
        kMaxRemoteAppNameBytes);
  }
  CloseHandle(process);
  return result;
}

inline bool QueryWindowsWindowInfo(HWND hwnd, RemoteAppWindowInfo* out_info) {
  if (IsCurrentProcessLocalSystem() || !out_info || !hwnd || !IsWindow(hwnd)) {
    return false;
  }
  ScopedWindowsPhysicalCoordinates physical_coords;

  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  const bool iconic = IsIconic(hwnd) != FALSE;
  const bool maximized = !iconic && (IsZoomed(hwnd) != FALSE);

  RemoteAppRect bounds{};
  if (iconic) {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (GetWindowPlacement(hwnd, &wp) != FALSE) {
      bounds = detail::RectToRemoteAppRect(wp.rcNormalPosition);
    }
  } else {
    QueryWindowsWindowBounds(hwnd, &bounds);
  }

  wchar_t title_buf[512]{};
  const int title_len = GetWindowTextW(
      hwnd, title_buf, static_cast<int>(sizeof(title_buf) / sizeof(wchar_t)));
  const std::string title = SanitizeRemoteAppText(
      detail::WindowsWideToUtf8(title_buf, title_len), kMaxRemoteAppTitleBytes);

  bool elevated = false;
  const std::string app_name = QueryWindowsProcessName(pid, &elevated);

  const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  RemoteAppWindowInfo info{};
  info.window_id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
  info.title = title;
  info.app_name = app_name;
  info.pid = static_cast<uint32_t>(pid);
  info.left = bounds.left;
  info.top = bounds.top;
  info.width = bounds.width;
  info.height = bounds.height;
  info.minimized = iconic;
  info.active = (GetForegroundWindow() == hwnd);
  info.topmost = (ex_style & WS_EX_TOPMOST) != 0;
  info.elevated = elevated;
  info.maximized = maximized;

  *out_info = std::move(info);
  return true;
}

inline bool IsCapturableWindowsTopLevelWindow(
    HWND hwnd, bool exclude_current_process = false) {
  if (IsCurrentProcessLocalSystem() || !hwnd || !IsWindow(hwnd)) return false;
  if (!IsWindowVisible(hwnd)) return false;

  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if ((style & WS_CHILD) != 0) return false;
  const bool is_app_window = (ex_style & WS_EX_APPWINDOW) != 0;
  if (!is_app_window) {
    if ((ex_style & WS_EX_TOOLWINDOW) != 0) return false;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return false;
  }

  // Exclude invisible/suspended UWP windows and windows on other virtual
  // desktops reported as DWM cloaked.
  DWORD cloaked = 0;
  if (SUCCEEDED(detail::DwmGetWindowAttributeDynamic(
          hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
      cloaked != 0) {
    return false;
  }

  wchar_t class_name[128]{};
  const int class_len = GetClassNameW(
      hwnd, class_name, static_cast<int>(sizeof(class_name) / sizeof(wchar_t)));
  if (class_len <= 0 || detail::IsExcludedWindowsClassName(class_name)) {
    return false;
  }

  DWORD affinity = 0;
  if (GetWindowDisplayAffinity(hwnd, &affinity) != FALSE &&
      affinity == WDA_EXCLUDEFROMCAPTURE &&
      std::wcsncmp(class_name, L"CrossDeck.", 10) == 0) {
    return false;
  }

  if (exclude_current_process) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) return false;
  }

  if (GetWindowTextLengthW(hwnd) <= 0) return false;

  if (!IsIconic(hwnd)) {
    RemoteAppRect bounds{};
    if (!QueryWindowsWindowBounds(hwnd, &bounds) || !bounds.valid()) {
      return false;
    }
  }
  return true;
}

inline std::vector<RemoteAppWindowInfo> EnumerateWindowsRemoteAppWindows(
    bool exclude_current_process = false) {
  std::vector<RemoteAppWindowInfo> windows;
  if (IsCurrentProcessLocalSystem()) return windows;

  ScopedWindowsPhysicalCoordinates physical_coords;
  struct EnumContext {
    std::vector<RemoteAppWindowInfo>* list;
    bool exclude_self;
  } ctx{&windows, exclude_current_process};

  EnumWindows(
      [](HWND hwnd, LPARAM lparam) -> BOOL {
        auto* context = reinterpret_cast<EnumContext*>(lparam);
        if (!context || !context->list) return FALSE;
        if (context->list->size() >= kMaxRemoteAppWindows) return FALSE;
        if (!IsCapturableWindowsTopLevelWindow(hwnd, context->exclude_self)) {
          return TRUE;
        }
        RemoteAppWindowInfo info{};
        if (QueryWindowsWindowInfo(hwnd, &info) &&
            ValidateRemoteAppWindowInfo(info)) {
          context->list->push_back(std::move(info));
        }
        return context->list->size() < kMaxRemoteAppWindows ? TRUE : FALSE;
      },
      reinterpret_cast<LPARAM>(&ctx));

  return windows;
}

inline bool RestoreWindowsWindowSafe(HWND hwnd) {
  if (IsCurrentProcessLocalSystem() || !hwnd || !IsWindow(hwnd)) return false;
  if (IsIconic(hwnd) != FALSE || IsZoomed(hwnd) != FALSE) {
    return ShowWindowAsync(hwnd, SW_RESTORE) != FALSE;
  }
  return true;
}

inline bool MaximizeWindowsWindowSafe(HWND hwnd) {
  if (IsCurrentProcessLocalSystem() || !hwnd || !IsWindow(hwnd)) return false;
  if (IsZoomed(hwnd) == FALSE) {
    return ShowWindowAsync(hwnd, SW_MAXIMIZE) != FALSE;
  }
  return true;
}

inline bool BringWindowToForegroundSafe(HWND hwnd) {
  if (IsCurrentProcessLocalSystem() || !hwnd || !IsWindow(hwnd)) return false;
  if (IsIconic(hwnd) != FALSE) {
    ShowWindowAsync(hwnd, SW_RESTORE);
  }
  const HWND foreground = GetForegroundWindow();
  if (foreground == hwnd) return true;

  if (SetForegroundWindow(hwnd) != FALSE) return true;

  const DWORD current_tid = GetCurrentThreadId();
  const DWORD target_tid = GetWindowThreadProcessId(hwnd, nullptr);
  const DWORD fg_tid =
      foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;

  const bool attached_fg =
      (fg_tid != 0 && fg_tid != current_tid &&
       AttachThreadInput(current_tid, fg_tid, TRUE) != FALSE);
  const bool attached_target =
      (target_tid != 0 && target_tid != current_tid && target_tid != fg_tid &&
       AttachThreadInput(current_tid, target_tid, TRUE) != FALSE);

  BringWindowToTop(hwnd);
  const bool activated = (SetForegroundWindow(hwnd) != FALSE) ||
                         (GetForegroundWindow() == hwnd);

  if (attached_target) AttachThreadInput(current_tid, target_tid, FALSE);
  if (attached_fg) AttachThreadInput(current_tid, fg_tid, FALSE);
  return activated;
}

inline bool CloseWindowsWindowSafe(HWND hwnd) {
  if (IsCurrentProcessLocalSystem() || !hwnd || !IsWindow(hwnd)) return false;
  return PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
}

}  // namespace crossdesk

#endif  // _WINDOWS_WINDOW_PICKER_H_
