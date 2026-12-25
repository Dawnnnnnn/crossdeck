/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "privacy_band_guard.h"

#include <dwmapi.h>

#include <algorithm>
#include <string>
#include <vector>

#include "../windows_thread_dpi.h"
#include "privacy_backend.h"
#include "privacy_capture_exclusion.h"
#include "privacy_cover_renderer_inline.h"
#include "privacy_topology.h"
#include "privacy_uiaccess_protocol.h"
#include "rd_log.h"

namespace crossdesk {
namespace {

constexpr wchar_t kLocalCoverWindowClass[] =
    L"CrossDeck.LocalTopmostPrivacyCover";
constexpr DWORD kLocalCoverExStyles = WS_EX_TOPMOST | WS_EX_NOACTIVATE |
                                      WS_EX_TOOLWINDOW | WS_EX_LAYERED |
                                      WS_EX_TRANSPARENT;

PrivacyCoverStyle ResolveCoverStyle(const PrivacyScreenText& text) {
  if (text.black_screen) return PrivacyCoverStyle::black;
  return text.allow_local_unlock ? PrivacyCoverStyle::unlock_hint
                                 : PrivacyCoverStyle::branded;
}

std::wstring Utf8ToWide(const std::string& utf8) {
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

bool Failed(const char* operation, std::string& error,
            DWORD code = GetLastError()) {
  error =
      std::string(operation) + " (Windows error " + std::to_string(code) + ")";
  LOG_ERROR("Privacy local cover: {}", error);
  return false;
}

BOOL CALLBACK CollectLocalCoverMonitorRect(HMONITOR, HDC, LPRECT rect,
                                           LPARAM data) {
  auto& result = *reinterpret_cast<std::vector<RECT>*>(data);
  if (result.size() >= kPrivacyMaxMonitors) return FALSE;
  result.push_back(*rect);
  return TRUE;
}

}  // namespace

PrivacyBandGuard::~PrivacyBandGuard() {
  std::string ignored;
  Stop(ignored);
}

bool PrivacyBandGuard::Available(std::string& error) {
  BOOL composed = FALSE;
  if (FAILED(DwmIsCompositionEnabled(&composed)) || !composed) {
    error = "Desktop composition is unavailable for local privacy cover";
    return false;
  }
  error.clear();
  return true;
}

bool PrivacyBandGuard::Start(const PrivacyScreenText& text,
                             std::string& error) {
  if (active_) {
    return Failed("Local privacy cover is already active", error, ERROR_BUSY);
  }
  if (!Available(error)) return false;

  instance_ = GetModuleHandleW(nullptr);
  cover_style_ = ResolveCoverStyle(text);
  unlock_hint_ = Utf8ToWide(text.unlock_hint);
  locked_hint_ = Utf8ToWide(text.locked_hint);
  paint_failed_ = false;
  paint_error_.clear();

  WNDCLASSEXW cls{};
  cls.cbSize = sizeof(cls);
  cls.hInstance = instance_;
  cls.lpfnWndProc = WindowProc;
  cls.lpszClassName = kLocalCoverWindowClass;
  cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
  class_atom_ = RegisterClassExW(&cls);
  if (class_atom_ == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    return Failed("Register local privacy cover window class", error);
  }

  active_ = true;
  if (!Reconcile(error)) {
    std::string ignored;
    Stop(ignored);
    return false;
  }

  LOG_INFO(
      "Privacy local topmost cover ready: tier=local_topmost, pid={}, "
      "monitors={} (injection-free)",
      GetCurrentProcessId(), windows_.size());
  return true;
}

void PrivacyBandGuard::UpdateCoverStyle(const PrivacyScreenText& text) {
  if (!active_) return;
  const PrivacyCoverStyle next_style = ResolveCoverStyle(text);
  const std::wstring next_unlock = Utf8ToWide(text.unlock_hint);
  const std::wstring next_locked = Utf8ToWide(text.locked_hint);
  if (next_style == cover_style_ && next_unlock == unlock_hint_ &&
      next_locked == locked_hint_) {
    return;
  }
  cover_style_ = next_style;
  unlock_hint_ = next_unlock;
  locked_hint_ = next_locked;
  for (const auto& w : windows_) {
    const HWND hwnd = PrivacyU64ToHwnd(w.hwnd);
    if (hwnd != nullptr && IsWindow(hwnd)) {
      InvalidateRect(hwnd, nullptr, TRUE);
    }
  }
}

bool PrivacyBandGuard::Healthy(std::string& error) {
  if (!active_) {
    return Failed("Local privacy cover is not active", error,
                  ERROR_INVALID_HANDLE);
  }
  if (paint_failed_) {
    error = paint_error_.empty() ? "Local privacy cover paint failed"
                                 : paint_error_;
    return false;
  }
  for (const auto& w : windows_) {
    const HWND hwnd = PrivacyU64ToHwnd(w.hwnd);
    if (!hwnd || !IsWindow(hwnd)) {
      return Failed("Local privacy cover window was destroyed", error,
                    ERROR_INVALID_WINDOW_HANDLE);
    }
  }
  return true;
}

bool PrivacyBandGuard::Windows(std::vector<PrivacyBandWindow>& windows,
                               std::string& error) {
  if (!Healthy(error)) return false;
  if (!Reconcile(error)) return false;
  windows = windows_;
  return true;
}

bool PrivacyBandGuard::Stop(std::string& error) {
  (void)error;
  DestroyAllWindows();
  if (class_atom_ != 0 && instance_ != nullptr) {
    UnregisterClassW(kLocalCoverWindowClass, instance_);
  }
  class_atom_ = 0;
  instance_ = nullptr;
  active_ = false;
  paint_failed_ = false;
  paint_error_.clear();
  return true;
}

void PrivacyBandGuard::DestroyAllWindows() {
  for (const auto& w : windows_) {
    const HWND hwnd = PrivacyU64ToHwnd(w.hwnd);
    if (hwnd != nullptr && IsWindow(hwnd)) {
      DestroyWindow(hwnd);
    }
  }
  windows_.clear();
}

HWND PrivacyBandGuard::CreateCoverWindow(const RECT& rect, std::string& error) {
  HWND hwnd = CreateWindowExW(
      kLocalCoverExStyles, kLocalCoverWindowClass, L"CrossDeck Privacy",
      WS_POPUP, rect.left, rect.top, rect.right - rect.left,
      rect.bottom - rect.top, nullptr, nullptr, instance_, this);
  if (!hwnd) {
    Failed("Create local topmost privacy cover window", error);
    return nullptr;
  }
  if (!SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA)) {
    const DWORD err = GetLastError();
    DestroyWindow(hwnd);
    Failed("Set local privacy cover opacity", error, err);
    return nullptr;
  }
  if (!ExcludePrivacyWindowFromCapture(hwnd)) {
    const DWORD err = GetLastError();
    DestroyWindow(hwnd);
    Failed("Exclude local privacy cover from capture", error, err);
    return nullptr;
  }
  const BOOL yes = TRUE;
  const HRESULT peek =
      DwmSetWindowAttribute(hwnd, DWMWA_EXCLUDED_FROM_PEEK, &yes, sizeof(yes));
  if (FAILED(peek)) {
    DestroyWindow(hwnd);
    Failed("Exclude local privacy cover from Peek", error,
           static_cast<DWORD>(peek));
    return nullptr;
  }
  if (!SetWindowPos(hwnd, HWND_TOPMOST, rect.left, rect.top,
                    rect.right - rect.left, rect.bottom - rect.top,
                    SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER) ||
      !RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW)) {
    const DWORD err = GetLastError();
    DestroyWindow(hwnd);
    Failed("Present local privacy cover window", error, err);
    return nullptr;
  }
  return hwnd;
}

bool PrivacyBandGuard::Reconcile(std::string& error) {
  std::vector<RECT> monitors;
  if (!EnumDisplayMonitors(nullptr, nullptr, CollectLocalCoverMonitorRect,
                           reinterpret_cast<LPARAM>(&monitors))) {
    return Failed("Enumerate displays for local privacy cover", error);
  }
  if (monitors.empty()) {
    return Failed("No active displays for local privacy cover", error,
                  ERROR_DEVICE_NOT_AVAILABLE);
  }

  const bool changed =
      monitors.size() != windows_.size() ||
      std::any_of(monitors.begin(), monitors.end(), [&](const RECT& rect) {
        return std::none_of(
            windows_.begin(), windows_.end(),
            [&](const auto& w) { return SameRect(rect, w.rect); });
      });

  for (const auto& rect : monitors) {
    const auto found = std::find_if(
        windows_.begin(), windows_.end(),
        [&](const auto& w) { return SameRect(w.rect, rect); });
    if (found != windows_.end()) {
      const HWND hwnd = PrivacyU64ToHwnd(found->hwnd);
      RECT actual{};
      const bool drifted = !GetWindowRect(hwnd, &actual) ||
                           !SameRect(actual, rect) || !IsWindowVisible(hwnd);
      // Keep topmost Z-order reinforced cleanly without disrupting focus.
      // Skip our own cover windows across multi-monitor setups so sibling cover
      // windows do not ping-pong SetWindowPos(HWND_TOPMOST) at 10 Hz.
      bool foreign_window_above = false;
      for (HWND prev = GetWindow(hwnd, GW_HWNDPREV); prev != nullptr;
           prev = GetWindow(prev, GW_HWNDPREV)) {
        if (!IsWindowVisible(prev)) continue;
        const bool is_own_cover = std::any_of(
            windows_.begin(), windows_.end(), [&](const auto& w) {
              return PrivacyU64ToHwnd(w.hwnd) == prev;
            });
        if (!is_own_cover) {
          foreign_window_above = true;
          break;
        }
      }
      if (drifted || foreign_window_above) {
        if (!SetWindowPos(hwnd, HWND_TOPMOST, rect.left, rect.top,
                          rect.right - rect.left, rect.bottom - rect.top,
                          SWP_NOACTIVATE | SWP_SHOWWINDOW |
                              SWP_NOOWNERZORDER)) {
          return Failed("Reposition local privacy cover window", error);
        }
      }
      continue;
    }

    HWND hwnd = CreateCoverWindow(rect, error);
    if (!hwnd) return false;
    windows_.push_back({PrivacyHwndToU64(hwnd), rect});
  }

  if (changed) {
    const HRESULT flush = DwmFlush();
    if (FAILED(flush)) {
      return Failed("Flush local privacy cover presentation", error,
                    static_cast<DWORD>(flush));
    }
    for (auto it = windows_.begin(); it != windows_.end();) {
      if (std::none_of(monitors.begin(), monitors.end(), [&](const RECT& rect) {
            return SameRect(rect, it->rect);
          })) {
        const HWND hwnd = PrivacyU64ToHwnd(it->hwnd);
        if (hwnd != nullptr && IsWindow(hwnd) && !DestroyWindow(hwnd)) {
          return Failed("Destroy obsolete local privacy cover window", error);
        }
        it = windows_.erase(it);
      } else {
        ++it;
      }
    }
  }

  return !paint_failed_;
}

LRESULT CALLBACK PrivacyBandGuard::WindowProc(HWND hwnd, UINT message,
                                              WPARAM wp, LPARAM lp) {
  if (message == WM_NCCREATE) {
    auto* create = reinterpret_cast<CREATESTRUCTW*>(lp);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(create->lpCreateParams));
  }
  auto* self = reinterpret_cast<PrivacyBandGuard*>(
      GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
  if (message == WM_NCHITTEST) return HTTRANSPARENT;
  if (message == WM_SETCURSOR) {
    SetCursor(nullptr);
    return TRUE;
  }
  if (message == WM_CLOSE) return 0;
  if (message == WM_PAINT) {
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(hwnd, &paint);
    RECT rect{};
    GetClientRect(hwnd, &rect);
    if (self) {
      const wchar_t* hint =
          self->cover_style_ == PrivacyCoverStyle::unlock_hint
              ? self->unlock_hint_.c_str()
              : self->locked_hint_.c_str();
      if (!DrawPrivacyCoverInline(dc, rect, PrivacyWindowDpi(hwnd),
                                  self->instance_, hint, self->cover_style_)) {
        self->paint_failed_ = true;
        self->paint_error_ = "Paint local topmost privacy cover failed";
      }
    }
    EndPaint(hwnd, &paint);
    return 0;
  }
  return DefWindowProcW(hwnd, message, wp, lp);
}

}  // namespace crossdesk
