/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _WINDOWS_WINDOW_PICKER_H_
#define _WINDOWS_WINDOW_PICKER_H_

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <remote_app_protocol.h>

namespace crossdesk {

// Pure, OS-independent policy layer for Windows RemoteApp window-family
// membership, menu-mode focus preservation, and popup hit-test bypass.
// Tested directly on Linux/macOS/Windows via
// CROSSDESK_WINDOWS_WINDOW_PICKER_POLICY_ONLY.
struct WindowsPopupCandidateInfo {
  uint64_t hwnd = 0;
  uint64_t direct_owner_hwnd = 0;
  uint32_t pid = 0;
  uint32_t tid = 0;
  bool visible = false;
  bool iconic = false;
  bool is_child = false;
  bool is_popup = false;
  bool is_app_window = false;
  bool is_transparent_ex = false;
  bool cloaked = false;
  bool fully_transparent_layered = false;
  bool excluded_from_capture_crossdeck = false;
  bool owner_hits_main = false;
  std::string_view class_name;
  RemoteAppRect bounds{};
};

struct WindowsMainWindowContext {
  uint64_t main_hwnd = 0;
  uint32_t main_pid = 0;
  uint32_t main_tid = 0;
  bool main_enabled = true;
  bool in_menu_mode = false;
  bool foreground_in_family = false;
  uint64_t foreground_hwnd = 0;
  RemoteAppRect main_bounds{};
  // Optional active owned popup anchor (e.g. GetLastActivePopup(main_hwnd),
  // including cross-process file dialogs such as PickerHost.exe).
  uint64_t secondary_anchor_hwnd = 0;
  uint32_t secondary_anchor_pid = 0;
  uint32_t secondary_anchor_tid = 0;
  RemoteAppRect secondary_anchor_bounds{};
};

enum class WindowsActivationAction {
  SkipAlreadyInFamily = 0,
  ActivateLastActivePopup,
  ActivateMainWindow,
};

inline bool IsExcludedWindowsPopupClassName(std::string_view class_name) {
  if (class_name.empty()) return true;
  if (class_name.size() >= 10 &&
      class_name.substr(0, 10) == "CrossDeck.") {
    return true;
  }
  return class_name == "Progman" || class_name == "WorkerW" ||
         class_name == "Shell_TrayWnd" ||
         class_name == "Shell_SecondaryTrayWnd" ||
         class_name == "ApplicationManager_ImmersiveShellWindow" ||
         class_name == "ForegroundStaging" ||
         class_name == "MultitaskingViewFrame" ||
         class_name == "Shell_InputSwitchTopLevelWindow" ||
         class_name == "Windows.UI.Core.CoreWindow" ||
         class_name == "SysShadow" ||
         class_name == "ApplicationFrameInputSinkWindow" ||
         class_name == "Windows.UI.Input.InputSite.WindowClass" ||
         class_name == "TaskListThumbnailWnd" ||
         class_name == "NotifyIconOverflowWindow" ||
         class_name == "EdgeUiInputTopWndClass" ||
         class_name == "ImmersiveLauncher" || class_name == "Shell_Dim";
}

inline bool IsClassicWindowsMenuClassName(std::string_view class_name) {
  return class_name == "#32768" || class_name == "ComboLBox";
}

inline bool IsModernWindowsPopupClassName(std::string_view class_name) {
  return class_name == "Xaml_WindowedPopupClass" || class_name == "PopupHost";
}

inline bool IsValidWindowsPopupBounds(const RemoteAppRect& rect) {
  return rect.width >= 2 && rect.height >= 2 && rect.left > -30000 &&
         rect.top > -30000;
}

inline bool WindowsRectsIntersectInflated(const RemoteAppRect& a,
                                          const RemoteAppRect& b, int margin) {
  if (!a.valid() || !b.valid()) return false;
  const int64_t a_left = static_cast<int64_t>(a.left);
  const int64_t a_top = static_cast<int64_t>(a.top);
  const int64_t a_right = static_cast<int64_t>(a.left) + a.width;
  const int64_t a_bottom = static_cast<int64_t>(a.top) + a.height;
  const int64_t b_left = static_cast<int64_t>(b.left) - margin;
  const int64_t b_top = static_cast<int64_t>(b.top) - margin;
  const int64_t b_right = static_cast<int64_t>(b.left) + b.width + margin;
  const int64_t b_bottom = static_cast<int64_t>(b.top) + b.height + margin;
  return a_left < b_right && a_right > b_left && a_top < b_bottom &&
         a_bottom > b_top;
}

inline bool WindowsRectContainsPoint(const RemoteAppRect& rect, int x, int y) {
  if (!rect.valid()) return false;
  return x >= rect.left && x < rect.right() && y >= rect.top &&
         y < rect.bottom();
}

inline bool MatchesWindowsAnchorPopup(const WindowsPopupCandidateInfo& cand,
                                      uint32_t anchor_pid, uint32_t anchor_tid,
                                      const RemoteAppRect& anchor_bounds,
                                      bool in_menu_mode,
                                      bool foreground_in_family,
                                      uint64_t foreground_hwnd = 0) {
  const bool has_owner = (cand.direct_owner_hwnd != 0);
  const bool same_pid = (anchor_pid != 0 && cand.pid == anchor_pid);
  const bool same_tid = (anchor_tid != 0 && cand.tid == anchor_tid);
  const bool is_foreground =
      (foreground_hwnd != 0 && foreground_hwnd == cand.hwnd);
  const bool bounds_comparable =
      anchor_bounds.valid() && IsValidWindowsPopupBounds(cand.bounds);

  // Rule 2: Classic Win32 menus (#32768 / ComboLBox).
  if (IsClassicWindowsMenuClassName(cand.class_name)) {
    if (same_tid) return true;
    if (same_pid &&
        (in_menu_mode || !bounds_comparable ||
         WindowsRectsIntersectInflated(cand.bounds, anchor_bounds, 32))) {
      return true;
    }
    return false;
  }

  // Rule 3: Win11 WinUI3 / XAML Islands menus and flyouts.
  // Align with wgc_window_family.h: accept an unowned same-PID XAML popup on a
  // different thread when it is itself the foreground window.
  if (IsModernWindowsPopupClassName(cand.class_name)) {
    if (!same_pid || has_owner) return false;
    if (!same_tid && !foreground_in_family && !is_foreground &&
        !in_menu_mode) {
      return false;
    }
    if (bounds_comparable &&
        !WindowsRectsIntersectInflated(cand.bounds, anchor_bounds, 64)) {
      return false;
    }
    return true;
  }

  // Rule 4: Generic same-PID transient WS_POPUP without WS_EX_APPWINDOW.
  if (same_pid && cand.is_popup && !cand.is_app_window && !has_owner) {
    if (!same_tid && !foreground_in_family && !is_foreground &&
        !in_menu_mode) {
      return false;
    }
    if (bounds_comparable &&
        !WindowsRectsIntersectInflated(cand.bounds, anchor_bounds, 32)) {
      return false;
    }
    return true;
  }

  return false;
}

inline bool EvaluateWindowsTargetFamilyMember(
    const WindowsPopupCandidateInfo& cand,
    const WindowsMainWindowContext& main_ctx, bool allow_same_as_main = true,
    bool require_valid_bounds = false) {
  if (cand.hwnd == 0 || main_ctx.main_hwnd == 0) return false;
  if (cand.hwnd == main_ctx.main_hwnd) return allow_same_as_main;

  if (!cand.visible || cand.iconic || cand.is_child || cand.cloaked ||
      cand.fully_transparent_layered || cand.excluded_from_capture_crossdeck) {
    return false;
  }
  if (IsExcludedWindowsPopupClassName(cand.class_name)) return false;
  if (require_valid_bounds && !IsValidWindowsPopupBounds(cand.bounds)) {
    return false;
  }

  // Rule 1: Owner chain (<=8 hops) reaches main_hwnd (covers modal save
  // prompts, #32770 file open/save dialogs, cross-process PickerHost.exe, and
  // modeless owned tool windows). Exclude independent secondary app windows
  // when main_hwnd is enabled.
  if (cand.owner_hits_main) {
    if (cand.class_name != "#32770" && !cand.is_popup && cand.is_app_window &&
        main_ctx.main_enabled) {
      return false;
    }
    return true;
  }

  if (MatchesWindowsAnchorPopup(cand, main_ctx.main_pid, main_ctx.main_tid,
                                main_ctx.main_bounds, main_ctx.in_menu_mode,
                                main_ctx.foreground_in_family,
                                main_ctx.foreground_hwnd)) {
    return true;
  }

  if (main_ctx.secondary_anchor_hwnd != 0 &&
      main_ctx.secondary_anchor_hwnd != main_ctx.main_hwnd) {
    if (cand.direct_owner_hwnd == main_ctx.secondary_anchor_hwnd) {
      if (cand.class_name != "#32770" && !cand.is_popup && cand.is_app_window &&
          main_ctx.main_enabled) {
        return false;
      }
      return true;
    }
    if (MatchesWindowsAnchorPopup(
            cand, main_ctx.secondary_anchor_pid, main_ctx.secondary_anchor_tid,
            main_ctx.secondary_anchor_bounds, main_ctx.in_menu_mode, true,
            main_ctx.foreground_hwnd)) {
      return true;
    }
  }

  return false;
}

inline WindowsActivationAction DecideWindowsHostActivation(
    bool main_is_iconic, bool foreground_in_family, bool target_in_menu_mode,
    bool has_visible_last_active_popup) {
  if (!main_is_iconic && (foreground_in_family || target_in_menu_mode)) {
    return WindowsActivationAction::SkipAlreadyInFamily;
  }
  if (has_visible_last_active_popup) {
    return WindowsActivationAction::ActivateLastActivePopup;
  }
  return WindowsActivationAction::ActivateMainWindow;
}

inline bool ShouldBypassWindowsCaptionHitTest(bool has_popup_state,
                                              bool point_inside_family_popup,
                                              bool main_window_enabled,
                                              bool target_in_menu_mode) {
  (void)has_popup_state;
  return point_inside_family_popup || !main_window_enabled ||
         target_in_menu_mode;
}

// Evaluates a top-to-bottom Z-ordered snapshot of top-level windows to collect
// interactive family popup rectangles (excluding click-through tooltips).
// When |only_above_main| is true, scanning stops as soon as main_hwnd is
// reached so windows below main_hwnd never intercept hits on main_hwnd.
inline std::vector<RemoteAppRect> CollectInteractiveFamilyPopupRects(
    const std::vector<WindowsPopupCandidateInfo>& z_ordered_top_to_bottom,
    const WindowsMainWindowContext& main_ctx, bool only_above_main) {
  std::vector<const WindowsPopupCandidateInfo*> scan_pool;
  scan_pool.reserve(z_ordered_top_to_bottom.size());
  for (const auto& cand : z_ordered_top_to_bottom) {
    if (cand.hwnd == main_ctx.main_hwnd) {
      if (only_above_main) break;
      continue;
    }
    if (cand.is_transparent_ex || cand.class_name == "tooltips_class32") {
      continue;
    }
    scan_pool.push_back(&cand);
  }

  std::vector<const WindowsPopupCandidateInfo*> matched;
  std::vector<bool> is_matched(scan_pool.size(), false);
  for (std::size_t i = 0; i < scan_pool.size(); ++i) {
    if (EvaluateWindowsTargetFamilyMember(*scan_pool[i], main_ctx,
                                          /*allow_same_as_main=*/false,
                                          /*require_valid_bounds=*/true)) {
      is_matched[i] = true;
      matched.push_back(scan_pool[i]);
    }
  }

  // One-round transitive closure to capture secondary menus/comboboxes (e.g.
  // #32768 / ComboLBox / XAML popup) hanging off an already-matched owned
  // dialog (such as #32770 or cross-process PickerHost.exe).
  if (!matched.empty()) {
    const std::size_t initial_count = matched.size();
    for (std::size_t i = 0; i < scan_pool.size(); ++i) {
      if (is_matched[i]) continue;
      const auto& cand = *scan_pool[i];
      if (!cand.visible || cand.iconic || cand.is_child || cand.cloaked ||
          cand.fully_transparent_layered ||
          cand.excluded_from_capture_crossdeck ||
          IsExcludedWindowsPopupClassName(cand.class_name) ||
          !IsValidWindowsPopupBounds(cand.bounds)) {
        continue;
      }
      for (std::size_t j = 0; j < initial_count; ++j) {
        const auto& parent = *matched[j];
        const bool direct_owned =
            (cand.direct_owner_hwnd != 0 &&
             cand.direct_owner_hwnd == parent.hwnd);
        if (direct_owned ||
            MatchesWindowsAnchorPopup(cand, parent.pid, parent.tid,
                                      parent.bounds, main_ctx.in_menu_mode,
                                      true)) {
          is_matched[i] = true;
          matched.push_back(&cand);
          break;
        }
      }
    }
  }

  std::vector<RemoteAppRect> rects;
  rects.reserve(matched.size());
  for (const auto* item : matched) {
    rects.push_back(item->bounds);
  }
  return rects;
}

inline bool ResolveWindowsPopupHitForPoint(
    const std::vector<WindowsPopupCandidateInfo>& z_ordered_top_to_bottom,
    const WindowsMainWindowContext& main_ctx, int physical_x, int physical_y) {
  const auto rects = CollectInteractiveFamilyPopupRects(
      z_ordered_top_to_bottom, main_ctx, /*only_above_main=*/true);
  for (const auto& rect : rects) {
    if (WindowsRectContainsPoint(rect, physical_x, physical_y)) return true;
  }
  return false;
}

}  // namespace crossdesk

#if defined(_WIN32) && !defined(CROSSDESK_WINDOWS_WINDOW_PICKER_POLICY_ONLY)

#include <Windows.h>
#include <dwmapi.h>

#include <cstring>
#include <cwchar>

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

inline bool OwnerChainHitsWindowsWindow(HWND candidate, HWND main_hwnd,
                                        int max_depth = 8) {
  if (!candidate || !main_hwnd || candidate == main_hwnd) return false;
  HWND cur = candidate;
  for (int depth = 0; depth < max_depth; ++depth) {
    HWND owner = GetWindow(cur, GW_OWNER);
    if (!owner || owner == cur) return false;
    if (owner == main_hwnd) return true;
    cur = owner;
  }
  return false;
}

inline bool QueryWindowsThreadInMenuMode(DWORD tid) {
  if (tid == 0) return false;
  GUITHREADINFO gti{};
  gti.cbSize = sizeof(gti);
  if (GetGUIThreadInfo(tid, &gti) == FALSE) return false;
  return (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_INMOVESIZE)) !=
         0;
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

inline bool IsWindowsTargetWindowInMenuMode(HWND main_hwnd) {
  if (IsCurrentProcessLocalSystem() || !main_hwnd || !IsWindow(main_hwnd)) {
    return false;
  }
  const DWORD main_tid = GetWindowThreadProcessId(main_hwnd, nullptr);
  if (detail::QueryWindowsThreadInMenuMode(main_tid)) return true;

  const HWND last_popup = GetLastActivePopup(main_hwnd);
  if (last_popup && last_popup != main_hwnd && IsWindow(last_popup)) {
    const DWORD popup_tid = GetWindowThreadProcessId(last_popup, nullptr);
    if (popup_tid != 0 && popup_tid != main_tid &&
        detail::QueryWindowsThreadInMenuMode(popup_tid)) {
      return true;
    }
  }
  return false;
}

namespace detail {

inline bool QueryWindowsPopupCandidateInfo(HWND hwnd, HWND main_hwnd,
                                           std::string* class_storage,
                                           WindowsPopupCandidateInfo* out) {
  if (!hwnd || !IsWindow(hwnd) || !class_storage || !out) return false;
  WindowsPopupCandidateInfo info{};
  info.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
  DWORD pid = 0;
  const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
  info.pid = static_cast<uint32_t>(pid);
  info.tid = static_cast<uint32_t>(tid);
  info.visible = (IsWindowVisible(hwnd) != FALSE);
  info.iconic = (IsIconic(hwnd) != FALSE);

  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  info.is_child = (style & WS_CHILD) != 0;
  info.is_popup = (style & WS_POPUP) != 0;
  info.is_app_window = (ex_style & WS_EX_APPWINDOW) != 0;
  info.is_transparent_ex = (ex_style & WS_EX_TRANSPARENT) != 0;

  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttributeDynamic(hwnd, DWMWA_CLOAKED, &cloaked,
                                             sizeof(cloaked))) &&
      cloaked != 0) {
    info.cloaked = true;
  }

  if ((ex_style & WS_EX_LAYERED) != 0) {
    BYTE alpha = 255;
    DWORD flags = 0;
    if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) != FALSE &&
        (flags & LWA_ALPHA) != 0 && alpha == 0) {
      info.fully_transparent_layered = true;
    }
  }

  wchar_t class_buf[128]{};
  const int class_len = GetClassNameW(
      hwnd, class_buf, static_cast<int>(sizeof(class_buf) / sizeof(wchar_t)));
  *class_storage =
      (class_len > 0) ? WindowsWideToUtf8(class_buf, class_len) : std::string{};
  info.class_name = *class_storage;

  DWORD affinity = 0;
  if (GetWindowDisplayAffinity(hwnd, &affinity) != FALSE &&
      affinity == WDA_EXCLUDEFROMCAPTURE &&
      class_storage->rfind("CrossDeck.", 0) == 0) {
    info.excluded_from_capture_crossdeck = true;
  }

  HWND direct_owner = GetWindow(hwnd, GW_OWNER);
  info.direct_owner_hwnd =
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(direct_owner));
  info.owner_hits_main = OwnerChainHitsWindowsWindow(hwnd, main_hwnd, 8);

  if (!info.iconic) {
    RECT raw_rect{};
    const bool has_raw = GetWindowRect(hwnd, &raw_rect) != FALSE;
    RECT ext_rect{};
    const bool has_ext =
        SUCCEEDED(DwmGetWindowAttributeDynamic(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                               &ext_rect, sizeof(ext_rect)));
    if (has_ext || has_raw) {
      info.bounds = RectToRemoteAppRect(has_ext ? ext_rect : raw_rect);
    }
  }

  *out = info;
  return true;
}

inline WindowsMainWindowContext BuildWindowsMainWindowContext(
    HWND main_hwnd, bool include_foreground_family_flag) {
  WindowsMainWindowContext ctx{};
  ctx.main_hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(main_hwnd));
  DWORD main_pid = 0;
  const DWORD main_tid = GetWindowThreadProcessId(main_hwnd, &main_pid);
  ctx.main_pid = static_cast<uint32_t>(main_pid);
  ctx.main_tid = static_cast<uint32_t>(main_tid);
  ctx.main_enabled = (IsWindowEnabled(main_hwnd) != FALSE);
  ctx.in_menu_mode = IsWindowsTargetWindowInMenuMode(main_hwnd);

  RECT raw_rect{};
  const bool has_raw = GetWindowRect(main_hwnd, &raw_rect) != FALSE;
  RECT ext_rect{};
  const bool has_ext = SUCCEEDED(DwmGetWindowAttributeDynamic(
      main_hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rect, sizeof(ext_rect)));
  if (has_ext || has_raw) {
    ctx.main_bounds = RectToRemoteAppRect(has_ext ? ext_rect : raw_rect);
  }

  const HWND last_popup = GetLastActivePopup(main_hwnd);
  if (last_popup && last_popup != main_hwnd && IsWindow(last_popup) &&
      IsWindowVisible(last_popup) != FALSE && IsIconic(last_popup) == FALSE) {
    ctx.secondary_anchor_hwnd =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(last_popup));
    DWORD popup_pid = 0;
    const DWORD popup_tid = GetWindowThreadProcessId(last_popup, &popup_pid);
    ctx.secondary_anchor_pid = static_cast<uint32_t>(popup_pid);
    ctx.secondary_anchor_tid = static_cast<uint32_t>(popup_tid);
    RECT p_raw{};
    const bool p_has_raw = GetWindowRect(last_popup, &p_raw) != FALSE;
    RECT p_ext{};
    const bool p_has_ext = SUCCEEDED(DwmGetWindowAttributeDynamic(
        last_popup, DWMWA_EXTENDED_FRAME_BOUNDS, &p_ext, sizeof(p_ext)));
    if (p_has_ext || p_has_raw) {
      ctx.secondary_anchor_bounds =
          RectToRemoteAppRect(p_has_ext ? p_ext : p_raw);
    }
  }

  const HWND fg = GetForegroundWindow();
  ctx.foreground_hwnd =
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fg));
  if (include_foreground_family_flag) {
    if (fg == main_hwnd ||
        (last_popup && last_popup != main_hwnd && fg == last_popup)) {
      ctx.foreground_in_family = true;
    } else if (fg && IsWindow(fg)) {
      std::string fg_class;
      WindowsPopupCandidateInfo fg_info{};
      if (QueryWindowsPopupCandidateInfo(fg, main_hwnd, &fg_class, &fg_info)) {
        ctx.foreground_in_family = EvaluateWindowsTargetFamilyMember(
            fg_info, ctx, /*allow_same_as_main=*/true,
            /*require_valid_bounds=*/false);
      }
    }
  }
  return ctx;
}

inline std::vector<RemoteAppRect> EnumerateVisibleWindowsFamilyPopupRects(
    HWND main_hwnd, bool only_above_main) {
  if (IsCurrentProcessLocalSystem() || !main_hwnd || !IsWindow(main_hwnd)) {
    return {};
  }
  ScopedWindowsPhysicalCoordinates physical_coords;
  const WindowsMainWindowContext main_ctx =
      BuildWindowsMainWindowContext(main_hwnd,
                                    /*include_foreground_family_flag=*/true);

  struct EnumPopupsContext {
    HWND main_hwnd = nullptr;
    bool only_above_main = true;
    std::vector<std::string> class_names;
    std::vector<WindowsPopupCandidateInfo> candidates;
  } ctx{};
  ctx.main_hwnd = main_hwnd;
  ctx.only_above_main = only_above_main;
  ctx.class_names.reserve(32);
  ctx.candidates.reserve(32);

  EnumWindows(
      [](HWND hwnd, LPARAM lparam) -> BOOL {
        auto* state = reinterpret_cast<EnumPopupsContext*>(lparam);
        if (!state) return FALSE;
        if (hwnd == state->main_hwnd) {
          return state->only_above_main ? FALSE : TRUE;
        }
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd) != FALSE) return TRUE;
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        if ((style & WS_CHILD) != 0) return TRUE;
        state->class_names.emplace_back();
        WindowsPopupCandidateInfo info{};
        if (QueryWindowsPopupCandidateInfo(hwnd, state->main_hwnd,
                                           &state->class_names.back(), &info)) {
          state->candidates.push_back(info);
        } else {
          state->class_names.pop_back();
        }
        return state->candidates.size() < 256 ? TRUE : FALSE;
      },
      reinterpret_cast<LPARAM>(&ctx));

  // Re-bind string_view pointers after vector growth completed.
  for (std::size_t i = 0; i < ctx.candidates.size(); ++i) {
    ctx.candidates[i].class_name = ctx.class_names[i];
  }
  return CollectInteractiveFamilyPopupRects(ctx.candidates, main_ctx,
                                            only_above_main);
}

}  // namespace detail

inline bool IsWindowsTargetWindowFamilyMember(HWND candidate, HWND main_hwnd) {
  if (IsCurrentProcessLocalSystem() || !candidate || !main_hwnd ||
      !IsWindow(candidate) || !IsWindow(main_hwnd)) {
    return false;
  }
  if (HWND root = GetAncestor(candidate, GA_ROOT)) {
    candidate = root;
  }
  if (candidate == main_hwnd) return true;

  ScopedWindowsPhysicalCoordinates physical_coords;
  const WindowsMainWindowContext main_ctx =
      detail::BuildWindowsMainWindowContext(
          main_hwnd, /*include_foreground_family_flag=*/false);
  std::string class_storage;
  WindowsPopupCandidateInfo cand_info{};
  if (!detail::QueryWindowsPopupCandidateInfo(candidate, main_hwnd,
                                              &class_storage, &cand_info)) {
    return false;
  }
  return EvaluateWindowsTargetFamilyMember(cand_info, main_ctx,
                                           /*allow_same_as_main=*/true,
                                           /*require_valid_bounds=*/false);
}

inline bool IsPointInsideWindowsFamilyPopup(HWND main_hwnd, int physical_x,
                                            int physical_y) {
  const auto rects = detail::EnumerateVisibleWindowsFamilyPopupRects(
      main_hwnd, /*only_above_main=*/true);
  for (const auto& rect : rects) {
    if (WindowsRectContainsPoint(rect, physical_x, physical_y)) return true;
  }
  return false;
}

inline bool HasVisibleWindowsFamilyPopup(HWND main_hwnd) {
  return !detail::EnumerateVisibleWindowsFamilyPopupRects(
              main_hwnd, /*only_above_main=*/false)
              .empty();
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
  const bool iconic = (IsIconic(hwnd) != FALSE);
  const HWND foreground = GetForegroundWindow();
  const bool fg_in_family =
      foreground != nullptr &&
      IsWindowsTargetWindowFamilyMember(foreground, hwnd);
  const bool in_menu_mode = IsWindowsTargetWindowInMenuMode(hwnd);

  const HWND last_popup = GetLastActivePopup(hwnd);
  const bool has_visible_popup =
      last_popup != nullptr && last_popup != hwnd && IsWindow(last_popup) &&
      IsWindowVisible(last_popup) != FALSE && IsIconic(last_popup) == FALSE;

  const auto action = DecideWindowsHostActivation(
      iconic, fg_in_family, in_menu_mode, has_visible_popup);
  if (action == WindowsActivationAction::SkipAlreadyInFamily) {
    return true;
  }

  if (iconic) {
    ShowWindowAsync(hwnd, SW_RESTORE);
  }

  const HWND target =
      (action == WindowsActivationAction::ActivateLastActivePopup) ? last_popup
                                                                   : hwnd;
  if (foreground == target) return true;
  if (SetForegroundWindow(target) != FALSE) return true;

  const DWORD current_tid = GetCurrentThreadId();
  const DWORD target_tid = GetWindowThreadProcessId(target, nullptr);
  const DWORD fg_tid =
      foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;

  const bool attached_fg =
      (fg_tid != 0 && fg_tid != current_tid &&
       AttachThreadInput(current_tid, fg_tid, TRUE) != FALSE);
  const bool attached_target =
      (target_tid != 0 && target_tid != current_tid && target_tid != fg_tid &&
       AttachThreadInput(current_tid, target_tid, TRUE) != FALSE);

  BringWindowToTop(target);
  const bool set_fg_ok = (SetForegroundWindow(target) != FALSE);
  const HWND after_fg = set_fg_ok ? target : GetForegroundWindow();
  const bool activated =
      set_fg_ok || (after_fg == target) ||
      (after_fg != nullptr &&
       IsWindowsTargetWindowFamilyMember(after_fg, hwnd));

  if (attached_target) AttachThreadInput(current_tid, target_tid, FALSE);
  if (attached_fg) AttachThreadInput(current_tid, fg_tid, FALSE);
  return activated;
}

inline bool CloseWindowsWindowSafe(HWND hwnd) {
  if (IsCurrentProcessLocalSystem() || !hwnd || !IsWindow(hwnd)) return false;
  return PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
}

}  // namespace crossdesk

#endif  // defined(_WIN32) && !defined(CROSSDESK_WINDOWS_WINDOW_PICKER_POLICY_ONLY)

#endif  // _WINDOWS_WINDOW_PICKER_H_
