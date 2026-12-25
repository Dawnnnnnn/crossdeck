/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _PRIVACY_UIACCESS_OVERLAY_H_
#define _PRIVACY_UIACCESS_OVERLAY_H_

#ifdef _WIN32

#include <Windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <array>
#include <cwchar>
#include <string>
#include <vector>

#include "../windows_thread_dpi.h"
#include "privacy_capture_exclusion.h"
#include "privacy_cover_renderer_inline.h"
#include "privacy_topology.h"
#include "privacy_uiaccess_policy.h"
#include "privacy_uiaccess_protocol.h"

#if defined(__has_include)
#if __has_include("rd_log.h")
#include "rd_log.h"
#endif
#endif

namespace crossdesk {

struct PrivacyUiAccessOverlayArgs {
  DWORD expected_session_id = 0xFFFFFFFFu;
  std::wstring shared_name;
  std::wstring stop_event_name;
  std::wstring ready_event_name;
  std::wstring update_event_name;
  // Optional anonymous handles inherited from CrossDeckService (preferred) or
  // already opened by session_helper_main.cpp (--stop-event).
  HANDLE external_shared_mapping = nullptr;
  HANDLE external_stop_event = nullptr;
  HANDLE external_ready_event = nullptr;
  HANDLE external_update_event = nullptr;
};

namespace privacy_uiaccess_overlay_detail {

#ifdef LOG_INFO
#define CROSSDECK_UIA_OVL_INFO(...) LOG_INFO(__VA_ARGS__)
#define CROSSDECK_UIA_OVL_WARN(...) LOG_WARN(__VA_ARGS__)
#define CROSSDECK_UIA_OVL_ERR(...) LOG_ERROR(__VA_ARGS__)
#else
inline void DiscardOverlayLog(...) {}
#define CROSSDECK_UIA_OVL_INFO(...) \
  ::crossdesk::privacy_uiaccess_overlay_detail::DiscardOverlayLog(__VA_ARGS__)
#define CROSSDECK_UIA_OVL_WARN(...) \
  ::crossdesk::privacy_uiaccess_overlay_detail::DiscardOverlayLog(__VA_ARGS__)
#define CROSSDECK_UIA_OVL_ERR(...) \
  ::crossdesk::privacy_uiaccess_overlay_detail::DiscardOverlayLog(__VA_ARGS__)
#endif

constexpr DWORD kUiAccessCoverExStyles = WS_EX_TOPMOST | WS_EX_NOACTIVATE |
                                         WS_EX_TOOLWINDOW | WS_EX_LAYERED |
                                         WS_EX_TRANSPARENT;
constexpr UINT_PTR kSuppressCoalesceTimerId = 0x5549;
constexpr ULONGLONG kSuppressSweepIntervalMs = 200;
constexpr ULONGLONG kReconcileIntervalMs = 250;
constexpr int kMaxZOrderWalkSteps = 512;

inline PrivacyRect ToPrivacyRect(const RECT& r) {
  return {static_cast<int32_t>(r.left), static_cast<int32_t>(r.top),
          static_cast<int32_t>(r.right), static_cast<int32_t>(r.bottom)};
}

struct ScopedHandle {
  explicit ScopedHandle(HANDLE h = nullptr) : value(h) {}
  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;
  ~ScopedHandle() {
    if (value != nullptr && value != INVALID_HANDLE_VALUE) {
      CloseHandle(value);
    }
  }
  HANDLE value = nullptr;
};

inline bool VerifyCurrentProcessTokenUiAccess(DWORD* ui_access_out,
                                              DWORD* error_out) {
  if (ui_access_out) *ui_access_out = 0;
  if (error_out) *error_out = ERROR_SUCCESS;
  ScopedHandle token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value)) {
    if (error_out) *error_out = GetLastError();
    return false;
  }
  DWORD ui_access = 0;
  DWORD returned = 0;
  if (!GetTokenInformation(token.value, TokenUIAccess, &ui_access,
                           sizeof(ui_access), &returned)) {
    if (error_out) *error_out = GetLastError();
    return false;
  }
  if (ui_access_out) *ui_access_out = ui_access;
  if (returned != sizeof(ui_access) || ui_access == 0) {
    if (error_out) *error_out = ERROR_ACCESS_DENIED;
    return false;
  }
  return true;
}

class UiAccessOverlayController {
 public:
  UiAccessOverlayController(PrivacyUiAccessShared* shared, HINSTANCE module)
      : shared_(shared),
        module_(module),
        current_pid_(GetCurrentProcessId()) {
    tls_current_ = this;
  }

  ~UiAccessOverlayController() {
    UninstallHooks();
    if (timer_host_ != nullptr) {
      KillTimer(timer_host_, kSuppressCoalesceTimerId);
      DestroyWindow(timer_host_);
      timer_host_ = nullptr;
    }
    for (const auto& w : windows_) {
      DestroyWindow(PrivacyU64ToHwnd(w.hwnd));
    }
    windows_.clear();
    if (atom_ != 0) {
      UnregisterClassW(kPrivacyUiAccessWindowClass, module_);
      atom_ = 0;
    }
    if (tls_current_ == this) {
      tls_current_ = nullptr;
    }
  }

  UiAccessOverlayController(const UiAccessOverlayController&) = delete;
  UiAccessOverlayController& operator=(const UiAccessOverlayController&) =
      delete;

  bool Fail(const wchar_t* operation, DWORD code = GetLastError()) {
    wcsncpy_s(shared_->operation, operation, _TRUNCATE);
    InterlockedExchange(&shared_->error,
                        static_cast<LONG>(code ? code : ERROR_GEN_FAILURE));
    return false;
  }

  bool Initialize() {
    const HMODULE user = GetModuleHandleW(L"user32.dll");
    get_band_ = reinterpret_cast<GetPrivacyWindowBand>(
        GetProcAddress(user, "GetWindowBand"));
    create_in_band_ = reinterpret_cast<CreatePrivacyWindowInBand>(
        GetProcAddress(user, "CreateWindowInBand"));
    if (!get_band_) {
      return Fail(L"Resolve GetWindowBand for UIAccess overlay",
                  ERROR_PROC_NOT_FOUND);
    }

    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.hInstance = module_;
    cls.lpfnWndProc = WindowProc;
    cls.lpszClassName = kPrivacyUiAccessWindowClass;
    cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    atom_ = RegisterClassExW(&cls);
    if (atom_ == 0) {
      return Fail(L"Register UIAccess privacy window class");
    }

    // Dedicated message-only host for the coalescing Z-order suppression timer
    // so monitor hotplug never drops a scheduled timer.
    timer_host_ = CreateWindowExW(0, kPrivacyUiAccessWindowClass, L"", 0, 0, 0,
                                  0, 0, HWND_MESSAGE, nullptr, module_, this);
    if (timer_host_ == nullptr) {
      return Fail(L"Create UIAccess timer host window");
    }

    bool reconciled = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
      if (!Reconcile()) return false;
      if (InterlockedCompareExchange(&shared_->topology_pending, 0, 0) == 0) {
        reconciled = true;
        break;
      }
      topology_changed = false;
    }
    if (!reconciled) {
      return Fail(L"Settle initial UIAccess cover topology", ERROR_RETRY);
    }

    InstallHooks();
    return true;
  }

  void InvalidateAllCovers() {
    for (const auto& w : windows_) {
      InvalidateRect(PrivacyU64ToHwnd(w.hwnd), nullptr, TRUE);
    }
  }

  void SuppressAllCovers() {
    if (windows_.empty()) return;
    for (size_t i = 0; i < windows_.size(); ++i) {
      SuppressCoverAt(i);
    }
  }

  bool Reconcile() {
    InterlockedExchange(&shared_->topology_pending, 1);
    std::vector<RECT> monitors;
    if (!EnumDisplayMonitors(
            nullptr, nullptr,
            [](HMONITOR, HDC, LPRECT rect, LPARAM data) -> BOOL {
              auto& result = *reinterpret_cast<std::vector<RECT>*>(data);
              if (result.size() >= kPrivacyMaxMonitors) return FALSE;
              result.push_back(*rect);
              return TRUE;
            },
            reinterpret_cast<LPARAM>(&monitors))) {
      return Fail(L"Enumerate UIAccess overlay displays");
    }

    const bool changed =
        monitors.size() != windows_.size() ||
        std::any_of(monitors.begin(), monitors.end(), [&](const RECT& rect) {
          return std::none_of(
              windows_.begin(), windows_.end(),
              [&](const auto& w) { return SameRect(rect, w.rect); });
        });

    struct PublishGuard {
      PrivacyUiAccessShared* shared;
      ~PublishGuard() { InterlockedIncrement(&shared->sequence); }
    } publishing{shared_};
    InterlockedIncrement(&shared_->sequence);

    for (const auto& rect : monitors) {
      const auto found =
          std::find_if(windows_.begin(), windows_.end(),
                       [&](const auto& w) { return SameRect(w.rect, rect); });
      if (found != windows_.end()) {
        const HWND hwnd = PrivacyU64ToHwnd(found->hwnd);
        RECT actual{};
        const bool geometry_drifted = !GetWindowRect(hwnd, &actual) ||
                                      !SameRect(actual, rect) ||
                                      !IsWindowVisible(hwnd);
        std::vector<HWND> offenders;
        const bool obscured =
            HasObscuringWindowInBand(hwnd, rect, &offenders);
        if ((geometry_drifted || obscured) &&
            !SetWindowPos(hwnd, HWND_TOPMOST, rect.left, rect.top,
                          rect.right - rect.left, rect.bottom - rect.top,
                          SWP_NOACTIVATE | SWP_SHOWWINDOW |
                              SWP_NOOWNERZORDER)) {
          return Fail(L"Reposition UIAccess privacy cover");
        }
        if (obscured) {
          DemoteRemainingOffenders(hwnd, rect);
        }
        continue;
      }

      HWND hwnd = CreateUiAccessCoverWindow(rect);
      if (!hwnd) return false;
      windows_.push_back({PrivacyHwndToU64(hwnd), rect});
    }

    if (changed) {
      const HRESULT flush = DwmFlush();
      if (FAILED(flush)) {
        return Fail(L"Flush UIAccess cover presentation",
                    static_cast<DWORD>(flush));
      }
      for (auto it = windows_.begin(); it != windows_.end();) {
        if (std::none_of(monitors.begin(), monitors.end(),
                         [&](const auto& rect) {
                           return SameRect(rect, it->rect);
                         })) {
          if (!DestroyWindow(PrivacyU64ToHwnd(it->hwnd))) {
            return Fail(L"Destroy obsolete UIAccess privacy cover");
          }
          it = windows_.erase(it);
        } else {
          ++it;
        }
      }
    }

    if (!Validate()) {
      const LONG latched = InterlockedCompareExchange(&shared_->error, 0, 0);
      return latched == ERROR_SUCCESS || latched == ERROR_IO_PENDING;
    }

    shared_->count = static_cast<uint32_t>(windows_.size());
    std::copy(windows_.begin(), windows_.end(), shared_->windows);
    InterlockedExchange(&shared_->window_band,
                        static_cast<LONG>(kPrivacyUiAccessBand));
    InterlockedExchange(&shared_->topology_pending, 0);
    return true;
  }

  bool Validate() {
    if (paint_failed_) return false;
    for (const auto& w : windows_) {
      const HWND hwnd = PrivacyU64ToHwnd(w.hwnd);
      DWORD band = 0;
      DWORD affinity = 0;
      DWORD flags = 0;
      DWORD cloaked = 0;
      BYTE alpha = 0;
      RECT rect{};
      if (!GetWindowRect(hwnd, &rect) || !SameRect(rect, w.rect)) {
        topology_changed = true;
        return false;
      }
      if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & kUiAccessCoverExStyles) !=
              kUiAccessCoverExStyles ||
          !get_band_(hwnd, &band) || band != kPrivacyUiAccessBand ||
          !GetWindowDisplayAffinity(hwnd, &affinity) ||
          affinity != kPrivacyWindowDisplayAffinity ||
          !GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) ||
          alpha != 255 || flags != LWA_ALPHA || !IsWindowVisible(hwnd) ||
          FAILED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                       sizeof(cloaked))) ||
          cloaked != 0) {
        return Fail(L"UIAccess cover lost style/band/affinity/visibility",
                    ERROR_INVALID_STATE);
      }
    }
    return true;
  }

  bool topology_changed = false;

 private:
  bool IsOwnCover(HWND hwnd) const {
    return std::any_of(windows_.begin(), windows_.end(),
                       [&](const PrivacyBandWindow& w) {
                         return PrivacyU64ToHwnd(w.hwnd) == hwnd;
                       });
  }

  HWND CreateUiAccessCoverWindow(const RECT& rect) {
    // With TokenUIAccess = 1, standard CreateWindowExW(WS_EX_TOPMOST) is
    // placed into ZBID_UIACCESS (2) directly by win32k without process injection.
    HWND hwnd = CreateWindowExW(
        kUiAccessCoverExStyles, kPrivacyUiAccessWindowClass,
        L"CrossDeck Privacy", WS_POPUP, rect.left, rect.top,
        rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
        module_, this);
    DWORD band = 0;
    if (hwnd != nullptr &&
        (!get_band_(hwnd, &band) || band != kPrivacyUiAccessBand)) {
      CROSSDECK_UIA_OVL_WARN(
          "UIAccess overlay CreateWindowExW yielded band={}, retrying "
          "CreateWindowInBand(ZBID_UIACCESS)",
          band);
      DestroyWindow(hwnd);
      hwnd = nullptr;
      if (create_in_band_ != nullptr) {
        hwnd = create_in_band_(kUiAccessCoverExStyles, atom_,
                               L"CrossDeck Privacy", WS_POPUP, rect.left,
                               rect.top, rect.right - rect.left,
                               rect.bottom - rect.top, nullptr, nullptr,
                               module_, this, kPrivacyUiAccessBand);
        if (hwnd != nullptr &&
            (!get_band_(hwnd, &band) || band != kPrivacyUiAccessBand)) {
          DestroyWindow(hwnd);
          hwnd = nullptr;
        }
      }
    }
    if (hwnd == nullptr) {
      Fail(L"Create ZBID_UIACCESS privacy cover", ERROR_INVALID_STATE);
      return nullptr;
    }

    if (!SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA)) {
      const DWORD err = GetLastError();
      DestroyWindow(hwnd);
      Fail(L"Make UIAccess privacy cover opaque", err);
      return nullptr;
    }
    if (!ExcludePrivacyWindowFromCapture(hwnd)) {
      const DWORD err = GetLastError();
      DestroyWindow(hwnd);
      Fail(L"Exclude UIAccess cover from capture", err);
      return nullptr;
    }
    const BOOL yes = TRUE;
    const HRESULT peek = DwmSetWindowAttribute(
        hwnd, DWMWA_EXCLUDED_FROM_PEEK, &yes, sizeof(yes));
    if (FAILED(peek)) {
      DestroyWindow(hwnd);
      Fail(L"Exclude UIAccess cover from Peek", static_cast<DWORD>(peek));
      return nullptr;
    }
    if (!SetWindowPos(hwnd, HWND_TOPMOST, rect.left, rect.top,
                      rect.right - rect.left, rect.bottom - rect.top,
                      SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER) ||
        !RedrawWindow(hwnd, nullptr, nullptr,
                      RDW_INVALIDATE | RDW_UPDATENOW)) {
      const DWORD err = GetLastError();
      DestroyWindow(hwnd);
      Fail(L"Present UIAccess privacy cover", err);
      return nullptr;
    }
    return hwnd;
  }

  WindowOverlayCandidate DescribeWindow(HWND hwnd) const {
    WindowOverlayCandidate candidate;
    if (hwnd == nullptr || hwnd == timer_host_ || IsOwnCover(hwnd)) {
      candidate.is_own_window = true;
      return candidate;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == current_pid_) {
      candidate.is_own_window = true;
      return candidate;
    }
    candidate.is_visible = IsWindowVisible(hwnd) != FALSE;
    if (!candidate.is_visible) return candidate;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                        sizeof(cloaked))) &&
        cloaked != 0) {
      candidate.is_cloaked = true;
      return candidate;
    }

    const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    candidate.is_topmost = (ex_style & WS_EX_TOPMOST) != 0;
    DWORD band = 0;
    candidate.window_band = (get_band_ && get_band_(hwnd, &band)) ? band : 0u;
    candidate.cover_band = kPrivacyUiAccessBand;
    RECT rect{};
    if (GetWindowRect(hwnd, &rect)) {
      candidate.window_rect = ToPrivacyRect(rect);
    }
    return candidate;
  }

  bool HasObscuringWindowInBand(HWND cover, const RECT& cover_rect,
                                std::vector<HWND>* offenders_out) const {
    if (offenders_out) offenders_out->clear();
    const std::vector<PrivacyRect> single_cover{ToPrivacyRect(cover_rect)};
    bool found = false;
    HWND cursor = GetWindow(cover, GW_HWNDPREV);
    for (int step = 0; cursor != nullptr && step < kMaxZOrderWalkSteps;
         ++step, cursor = GetWindow(cursor, GW_HWNDPREV)) {
      const WindowOverlayCandidate candidate = DescribeWindow(cursor);
      const OverlaySuppressionDecision decision =
          EvaluateOverlaySuppression(candidate, single_cover);
      if (decision.should_suppress) {
        found = true;
        if (offenders_out != nullptr && offenders_out->size() < 16) {
          offenders_out->push_back(cursor);
        } else if (offenders_out == nullptr) {
          return true;
        }
      }
    }
    return found;
  }

  void DemoteRemainingOffenders(HWND cover, const RECT& cover_rect) {
    std::vector<HWND> still_above;
    if (!HasObscuringWindowInBand(cover, cover_rect, &still_above)) return;
    for (HWND offender : still_above) {
      // Place overlapping same-band / topmost floating window behind our cover
      // asynchronously (SWP_ASYNCWINDOWPOS prevents cross-process hang).
      // Never hide foreign windows: remote capture behind WDA_EXCLUDEFROMCAPTURE
      // must keep seeing IME candidate popups intact.
      SetWindowPos(offender, cover, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                       SWP_ASYNCWINDOWPOS);
    }
  }

  void SuppressCoverAt(size_t index) {
    if (index >= windows_.size()) return;
    const HWND cover = PrivacyU64ToHwnd(windows_[index].hwnd);
    const RECT& rect = windows_[index].rect;
    std::vector<HWND> offenders;
    if (!HasObscuringWindowInBand(cover, rect, &offenders)) return;
    SetWindowPos(cover, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    DemoteRemainingOffenders(cover, rect);
  }

  void SuppressMask(uint64_t mask) {
    for (size_t i = 0; i < windows_.size(); ++i) {
      const bool hit = (i < 64) ? ((mask & (uint64_t{1} << i)) != 0) : true;
      if (hit) SuppressCoverAt(i);
    }
  }

  void ScheduleSuppression(uint64_t mask) {
    if (mask == 0 || windows_.empty()) return;
    const auto res = throttle_.OnSuppressionEvent(GetTickCount64(), mask);
    if (res.run_now) {
      SuppressMask(throttle_.ConsumePendingMask());
    } else if (res.arm_timer && timer_host_ != nullptr) {
      SetTimer(timer_host_, kSuppressCoalesceTimerId, res.timer_delay_ms,
               nullptr);
    }
  }

  void HandleWinEvent(DWORD event, HWND hwnd, LONG id_object, LONG id_child) {
    if (windows_.empty()) return;
    if (event == EVENT_OBJECT_HIDE) return;
    if (event == EVENT_SYSTEM_DESKTOPSWITCH) {
      topology_changed = true;
      return;
    }

    if (event == EVENT_OBJECT_REORDER &&
        (hwnd == nullptr || hwnd == GetDesktopWindow())) {
      const uint64_t all_mask =
          windows_.size() >= 64 ? ~uint64_t{0}
                                : ((uint64_t{1} << windows_.size()) - 1u);
      ScheduleSuppression(all_mask);
      return;
    }

    if (hwnd == nullptr || id_object != OBJID_WINDOW ||
        id_child != CHILDID_SELF) {
      return;
    }
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (root == nullptr) root = hwnd;

    const WindowOverlayCandidate candidate = DescribeWindow(root);
    std::vector<PrivacyRect> cover_rects;
    cover_rects.reserve(windows_.size());
    for (const auto& w : windows_) {
      cover_rects.push_back(ToPrivacyRect(w.rect));
    }
    const OverlaySuppressionDecision decision =
        EvaluateOverlaySuppression(candidate, cover_rects);
    if (!decision.should_suppress) return;

    uint64_t mask = 0;
    for (size_t idx : decision.affected_cover_indices) {
      mask |= (idx < 64) ? (uint64_t{1} << idx) : ~uint64_t{0};
    }
    ScheduleSuppression(mask);
  }

  void InstallHooks() {
    constexpr DWORD kHookFlags =
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    foreground_hook_ =
        SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                        nullptr, WinEventProc, 0, 0, kHookFlags);
    object_hook_ = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_LOCATIONCHANGE,
                                   nullptr, WinEventProc, 0, 0, kHookFlags);
    desktop_hook_ =
        SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH,
                        nullptr, WinEventProc, 0, 0, kHookFlags);
    if (!foreground_hook_ || !object_hook_) {
      CROSSDECK_UIA_OVL_WARN(
          "UIAccess overlay SetWinEventHook partial: fg={}, obj={}, err={}",
          foreground_hook_ != nullptr, object_hook_ != nullptr, GetLastError());
    }
  }

  void UninstallHooks() {
    if (foreground_hook_ != nullptr) {
      UnhookWinEvent(foreground_hook_);
      foreground_hook_ = nullptr;
    }
    if (object_hook_ != nullptr) {
      UnhookWinEvent(object_hook_);
      object_hook_ = nullptr;
    }
    if (desktop_hook_ != nullptr) {
      UnhookWinEvent(desktop_hook_);
      desktop_hook_ = nullptr;
    }
  }

  void ReadCoverTextSnapshot(PrivacyCoverStyle* style_out,
                             std::wstring* unlock_out,
                             std::wstring* locked_out) const {
    for (int attempt = 0; attempt < 8; ++attempt) {
      const LONG before =
          InterlockedCompareExchange(&shared_->text_generation, 0, 0);
      if (before & 1) continue;
      const auto style = static_cast<PrivacyCoverStyle>(
          InterlockedCompareExchange(&shared_->cover_style, 0, 0));
      wchar_t unlock_buf[128]{};
      wchar_t locked_buf[128]{};
      wcsncpy_s(unlock_buf, shared_->unlock_hint, _TRUNCATE);
      wcsncpy_s(locked_buf, shared_->locked_hint, _TRUNCATE);
      if (before ==
          InterlockedCompareExchange(&shared_->text_generation, 0, 0)) {
        *style_out = style;
        *unlock_out = unlock_buf;
        *locked_out = locked_buf;
        return;
      }
    }
    *style_out = static_cast<PrivacyCoverStyle>(
        InterlockedCompareExchange(&shared_->cover_style, 0, 0));
    unlock_out->clear();
    locked_out->clear();
  }

  static void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                    LONG id_object, LONG id_child, DWORD,
                                    DWORD) {
    if (tls_current_ != nullptr) {
      tls_current_->HandleWinEvent(event, hwnd, id_object, id_child);
    }
  }

  static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wp,
                                     LPARAM lp) {
    if (message == WM_NCCREATE) {
      auto* create = reinterpret_cast<CREATESTRUCTW*>(lp);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                        reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* self = reinterpret_cast<UiAccessOverlayController*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (message == WM_TIMER && wp == kSuppressCoalesceTimerId && self) {
      KillTimer(hwnd, kSuppressCoalesceTimerId);
      if (self->throttle_.OnTimerFired(GetTickCount64())) {
        self->SuppressMask(self->throttle_.ConsumePendingMask());
      }
      return 0;
    }
    if (self && hwnd == self->timer_host_) {
      return DefWindowProcW(hwnd, message, wp, lp);
    }

    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (message == WM_NCHITTEST) return HTTRANSPARENT;
    if (message == WM_SETCURSOR) {
      SetCursor(nullptr);
      return TRUE;
    }
    if (message == WM_CLOSE) return 0;
    if ((message == WM_DISPLAYCHANGE || message == WM_DPICHANGED) && self) {
      self->topology_changed = true;
      InvalidateRect(hwnd, nullptr, TRUE);
      return 0;
    }
    if (message == WM_PAINT) {
      PAINTSTRUCT paint{};
      HDC dc = BeginPaint(hwnd, &paint);
      RECT rect{};
      GetClientRect(hwnd, &rect);
      if (self) {
        PrivacyCoverStyle style = PrivacyCoverStyle::unlock_hint;
        std::wstring unlock_hint;
        std::wstring locked_hint;
        self->ReadCoverTextSnapshot(&style, &unlock_hint, &locked_hint);
        const wchar_t* hint = style == PrivacyCoverStyle::unlock_hint
                                  ? unlock_hint.c_str()
                                  : locked_hint.c_str();
        if (!DrawPrivacyCoverInline(dc, rect, PrivacyWindowDpi(hwnd),
                                    self->module_, hint, style)) {
          self->paint_failed_ = true;
          self->Fail(L"Paint UIAccess privacy cover");
        }
      }
      EndPaint(hwnd, &paint);
      return 0;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
  }

  PrivacyUiAccessShared* shared_ = nullptr;
  HINSTANCE module_ = nullptr;
  DWORD current_pid_ = 0;
  ATOM atom_ = 0;
  HWND timer_host_ = nullptr;
  bool paint_failed_ = false;
  std::vector<PrivacyBandWindow> windows_;
  GetPrivacyWindowBand get_band_ = nullptr;
  CreatePrivacyWindowInBand create_in_band_ = nullptr;
  HWINEVENTHOOK foreground_hook_ = nullptr;
  HWINEVENTHOOK object_hook_ = nullptr;
  HWINEVENTHOOK desktop_hook_ = nullptr;
  UiAccessZOrderThrottle throttle_{UiAccessZOrderThrottle::kDefaultMinIntervalMs};
  inline static thread_local UiAccessOverlayController* tls_current_ = nullptr;
};

}  // namespace privacy_uiaccess_overlay_detail

inline int RunPrivacyUiAccessOverlay(const PrivacyUiAccessOverlayArgs& args) {
  using namespace privacy_uiaccess_overlay_detail;

  const bool has_shared =
      args.external_shared_mapping != nullptr || !args.shared_name.empty();
  const bool has_stop =
      args.external_stop_event != nullptr || !args.stop_event_name.empty();
  const bool has_ready =
      args.external_ready_event != nullptr || !args.ready_event_name.empty();
  const bool has_update =
      args.external_update_event != nullptr || !args.update_event_name.empty();
  if (!has_shared || !has_stop || !has_ready || !has_update) {
    CROSSDECK_UIA_OVL_ERR("Privacy UIAccess overlay missing required arguments");
    return static_cast<int>(ERROR_INVALID_PARAMETER);
  }

  ScopedHandle owned_stop_event;
  HANDLE stop_event = args.external_stop_event;
  if (stop_event == nullptr) {
    owned_stop_event.value =
        OpenEventW(SYNCHRONIZE, FALSE, args.stop_event_name.c_str());
    stop_event = owned_stop_event.value;
  }
  ScopedHandle owned_ready_event;
  HANDLE ready_event_h = args.external_ready_event;
  if (ready_event_h == nullptr) {
    owned_ready_event.value =
        OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE,
                   args.ready_event_name.c_str());
    ready_event_h = owned_ready_event.value;
  }
  ScopedHandle owned_update_event;
  HANDLE update_event_h = args.external_update_event;
  if (update_event_h == nullptr) {
    owned_update_event.value =
        OpenEventW(SYNCHRONIZE, FALSE, args.update_event_name.c_str());
    update_event_h = owned_update_event.value;
  }
  ScopedHandle owned_mapping;
  HANDLE mapping_h = args.external_shared_mapping;
  if (mapping_h == nullptr) {
    owned_mapping.value = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                                           args.shared_name.c_str());
    mapping_h = owned_mapping.value;
  }
  if (stop_event == nullptr || ready_event_h == nullptr ||
      update_event_h == nullptr || mapping_h == nullptr) {
    const DWORD err = GetLastError();
    CROSSDECK_UIA_OVL_ERR(
        "Privacy UIAccess overlay failed to open IPC objects, error={}", err);
    return static_cast<int>(err ? err : ERROR_INVALID_HANDLE);
  }

  auto* shared = static_cast<PrivacyUiAccessShared*>(
      MapViewOfFile(mapping_h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                    sizeof(PrivacyUiAccessShared)));
  if (shared == nullptr) {
    const DWORD err = GetLastError();
    SetEvent(ready_event_h);
    return static_cast<int>(err ? err : ERROR_INVALID_HANDLE);
  }
  struct ViewGuard {
    PrivacyUiAccessShared* view = nullptr;
    ~ViewGuard() {
      if (view != nullptr) UnmapViewOfFile(view);
    }
  } view_guard{shared};

  DWORD current_session_id = 0xFFFFFFFFu;
  ProcessIdToSessionId(GetCurrentProcessId(), &current_session_id);
  const DWORD current_pid = GetCurrentProcessId();
  if (shared->magic != kPrivacyUiAccessMagic ||
      shared->version != kPrivacyUiAccessVersion ||
      shared->size != sizeof(PrivacyUiAccessShared) ||
      shared->session_id != current_session_id ||
      (args.expected_session_id != 0xFFFFFFFFu &&
       args.expected_session_id != current_session_id) ||
      (shared->overlay_pid != 0 && shared->overlay_pid != current_pid)) {
    wcsncpy_s(shared->operation, L"Validate UIAccess overlay shared header",
              _TRUNCATE);
    InterlockedExchange(&shared->error, ERROR_INVALID_DATA);
    SetEvent(ready_event_h);
    return static_cast<int>(ERROR_INVALID_DATA);
  }

  // Strict self-token TokenUIAccess == 1 verification: NEVER degrade silently.
  DWORD ui_access = 0;
  DWORD token_err = ERROR_SUCCESS;
  if (!VerifyCurrentProcessTokenUiAccess(&ui_access, &token_err)) {
    InterlockedExchange(&shared->uiaccess_verified, 0);
    wcsncpy_s(shared->operation, L"Verify process TokenUIAccess == 1",
              _TRUNCATE);
    InterlockedExchange(
        &shared->error,
        static_cast<LONG>(token_err ? token_err : ERROR_ACCESS_DENIED));
    SetEvent(ready_event_h);
    CROSSDECK_UIA_OVL_ERR(
        "Privacy UIAccess overlay refused to start without TokenUIAccess=1 "
        "(ui_access={}, error={})",
        ui_access, token_err);
    return static_cast<int>(token_err ? token_err : ERROR_ACCESS_DENIED);
  }
  InterlockedExchange(&shared->uiaccess_verified, 1);

  DWORD exit_code = ERROR_SUCCESS;
  {
    ScopedWindowsPhysicalCoordinates dpi;
    UiAccessOverlayController controller(shared, GetModuleHandleW(nullptr));
    try {
      bool healthy = dpi.active() && controller.Initialize();
      const bool initialized = healthy;
      if (!dpi.active()) {
        controller.Fail(L"Set UIAccess overlay thread DPI context");
      }
      InterlockedExchange64(&shared->heartbeat,
                            static_cast<LONG64>(GetTickCount64()));
      if (healthy) {
        InterlockedExchange(&shared->error, ERROR_SUCCESS);
        InterlockedExchange(&shared->active, 1);
      }
      SetEvent(ready_event_h);

      if (initialized) {
        CROSSDECK_UIA_OVL_INFO(
            "Privacy UIAccess overlay ready: tier=uiaccess_zbid2, pid={}, "
            "session_id={}, band={}, monitors={}",
            current_pid, current_session_id,
            InterlockedCompareExchange(&shared->window_band, 0, 0),
            shared->count);
      }

      ULONGLONG last_reconcile = GetTickCount64();
      ULONGLONG last_sweep = last_reconcile;
      HANDLE watched[] = {stop_event, update_event_h};
      while (initialized) {
        const DWORD wait = MsgWaitForMultipleObjectsEx(
            2, watched, 100, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_OBJECT_0) break;
        if (wait == WAIT_OBJECT_0 + 1) {
          controller.InvalidateAllCovers();
        } else if (wait == WAIT_FAILED) {
          controller.Fail(L"Wait for UIAccess overlay lifecycle");
          break;
        }

        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
          if (message.message == WM_QUIT) healthy = false;
          TranslateMessage(&message);
          DispatchMessageW(&message);
        }

        const ULONGLONG now = GetTickCount64();
        if (healthy &&
            (controller.topology_changed ||
             now - last_reconcile >= kReconcileIntervalMs)) {
          controller.topology_changed = false;
          last_reconcile = now;
          last_sweep = now;
          healthy = controller.Reconcile();
        } else if (healthy && now - last_sweep >= kSuppressSweepIntervalMs) {
          last_sweep = now;
          controller.SuppressAllCovers();
        }
        InterlockedExchange64(&shared->heartbeat, static_cast<LONG64>(now));
      }
    } catch (...) {
      controller.Fail(L"UIAccess privacy overlay exception",
                      ERROR_UNHANDLED_EXCEPTION);
      SetEvent(ready_event_h);
    }

    exit_code = static_cast<DWORD>(InterlockedCompareExchange(&shared->error, 0, 0));
    InterlockedExchange(&shared->active, 0);
  }

  CROSSDECK_UIA_OVL_INFO(
      "Privacy UIAccess overlay exiting: pid={}, session_id={}, exit_code={}",
      current_pid, current_session_id, exit_code);
  return static_cast<int>(exit_code);
}

#undef CROSSDECK_UIA_OVL_INFO
#undef CROSSDECK_UIA_OVL_WARN
#undef CROSSDECK_UIA_OVL_ERR

}  // namespace crossdesk

#endif  // _WIN32

#endif  // _PRIVACY_UIACCESS_OVERLAY_H_
