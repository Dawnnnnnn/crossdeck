/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include "runtime/remote_app_runtime.h"

#include <display_stream_id.h>
#include <remote_action.h>
#include <remote_app_protocol.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <shared_mutex>
#include <utility>

#include "common/screen_lock.h"
#include "platform.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"
#include "screen_capturer.h"

#if defined(_WIN32)
#include "platform/windows/privacy/privacy_display_off.h"
#include "platform/windows/screen_capturer/wgc_plugin_capturer.h"
#include "platform/windows/screen_capturer/windows_window_picker.h"
#include "platform/windows/virtual_display/usbmmidd_virtual_display.h"
#elif defined(__APPLE__)
#include <ApplicationServices/ApplicationServices.h>
#include <CoreGraphics/CoreGraphics.h>
#include "platform/macos/screen_capturer/screen_capturer_sck.h"
#elif defined(__linux__) && !defined(__OHOS__)
#include <dlfcn.h>
#include "platform/linux/screen_capturer/screen_capturer_x11.h"
#endif

namespace crossdesk {
namespace {

constexpr auto kHostStatePollInterval = std::chrono::milliseconds(150);
constexpr auto kClickActivateMinInterval = std::chrono::milliseconds(150);
#if defined(_WIN32)
constexpr auto kMoveFallbackProbeInterval = std::chrono::milliseconds(30);
#endif

bool ComputeVirtualDesktopBounds(const std::vector<DisplayInfo>& displays,
                                 RemoteAppRect* out_bounds) {
  if (!out_bounds || displays.empty()) return false;
  int min_left = (std::numeric_limits<int>::max)();
  int min_top = (std::numeric_limits<int>::max)();
  int max_right = (std::numeric_limits<int>::min)();
  int max_bottom = (std::numeric_limits<int>::min)();
  bool any = false;
  for (const auto& d : displays) {
    if (d.width <= 0 || d.height <= 0) continue;
    min_left = (std::min)(min_left, d.left);
    min_top = (std::min)(min_top, d.top);
    max_right = (std::max)(max_right, d.right);
    max_bottom = (std::max)(max_bottom, d.bottom);
    any = true;
  }
  if (!any || max_right <= min_left || max_bottom <= min_top) return false;
  out_bounds->left = min_left;
  out_bounds->top = min_top;
  out_bounds->width = max_right - min_left;
  out_bounds->height = max_bottom - min_top;
  return out_bounds->valid();
}

#if defined(_WIN32)
enum class WindowsHitTestKind {
  Other = 0,
  Caption,
  Client,
  ResizeBorder,
};

bool IsWindowsResizeHitCode(DWORD_PTR hit) {
  return hit >= HTLEFT && hit <= HTBOTTOMRIGHT;
}

WindowsHitTestKind ProbeWindowsPointerHitTest(HWND hwnd, int screen_x,
                                              int screen_y) {
  if (IsCurrentProcessLocalSystem() || !hwnd || !IsWindow(hwnd) ||
      IsIconic(hwnd) != FALSE) {
    return WindowsHitTestKind::Other;
  }
  ScopedWindowsPhysicalCoordinates physical_coords;
  const LPARAM lparam = MAKELPARAM(
      static_cast<short>((std::clamp)(screen_x, -32768, 32767)),
      static_cast<short>((std::clamp)(screen_y, -32768, 32767)));
  DWORD_PTR hit = HTNOWHERE;
  const bool top_ok =
      SendMessageTimeoutW(hwnd, WM_NCHITTEST, 0, lparam, SMTO_ABORTIFHUNG, 30,
                          &hit) != 0;
  if (top_ok) {
    if (hit == HTCAPTION) return WindowsHitTestKind::Caption;
    if (IsWindowsResizeHitCode(hit)) return WindowsHitTestKind::ResizeBorder;
    if (hit != HTCLIENT && hit != HTTRANSPARENT && hit != HTNOWHERE) {
      return WindowsHitTestKind::Other;
    }
  }

  POINT client_pt{screen_x, screen_y};
  if (ScreenToClient(hwnd, &client_pt) != FALSE) {
    HWND child = ChildWindowFromPointEx(
        hwnd, client_pt,
        CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
    if (child && child != hwnd && IsWindow(child)) {
      DWORD_PTR child_hit = HTNOWHERE;
      if (SendMessageTimeoutW(child, WM_NCHITTEST, 0, lparam, SMTO_ABORTIFHUNG,
                              30, &child_hit) != 0) {
        if (child_hit == HTCAPTION) return WindowsHitTestKind::Caption;
        if (IsWindowsResizeHitCode(child_hit)) {
          return WindowsHitTestKind::ResizeBorder;
        }
      }
    }
  }
  return (top_ok && hit == HTCLIENT) ? WindowsHitTestKind::Client
                                     : WindowsHitTestKind::Other;
}

bool DetectWindowsWindowMoveStarted(HWND hwnd,
                                    const RemoteAppRect& origin_bounds) {
  if (IsCurrentProcessLocalSystem() || !hwnd || !IsWindow(hwnd) ||
      IsIconic(hwnd) != FALSE || IsZoomed(hwnd) != FALSE) {
    return false;
  }
  ScopedWindowsPhysicalCoordinates physical_coords;
  RemoteAppRect current_ext{};
  if (QueryWindowsWindowBounds(hwnd, &current_ext) && current_ext.valid() &&
      origin_bounds.valid()) {
    // Size changes indicate border/corner resizing, not window translation.
    if (current_ext.width != origin_bounds.width ||
        current_ext.height != origin_bounds.height) {
      return false;
    }
    if (current_ext.left != origin_bounds.left ||
        current_ext.top != origin_bounds.top) {
      return true;
    }
  }
  const DWORD tid = GetWindowThreadProcessId(hwnd, nullptr);
  if (tid != 0) {
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (GetGUIThreadInfo(tid, &gti) != FALSE &&
        (gti.flags & GUI_INMOVESIZE) != 0 && gti.hwndMoveSize == hwnd) {
      return true;
    }
  }
  return false;
}

bool HasNvidiaDisplayAdapter() {
  DISPLAY_DEVICEW dd{};
  dd.cb = sizeof(dd);
  constexpr std::size_t kDevIdCap = sizeof(dd.DeviceID) / sizeof(dd.DeviceID[0]);
  for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0) != FALSE; ++i) {
    for (std::size_t idx = 0; idx + 8 <= kDevIdCap && dd.DeviceID[idx] != L'\0';
         ++idx) {
      const wchar_t* p = dd.DeviceID + idx;
      if ((p[0] == L'V' || p[0] == L'v') && (p[1] == L'E' || p[1] == L'e') &&
          (p[2] == L'N' || p[2] == L'n') && p[3] == L'_' && p[4] == L'1' &&
          p[5] == L'0' && (p[6] == L'D' || p[6] == L'd') &&
          (p[7] == L'E' || p[7] == L'e')) {
        return true;
      }
    }
    dd = {};
    dd.cb = sizeof(dd);
  }
  return false;
}

// Mirrors ScreenCapturerDxgi's NVIDIA + usbmmidd isolated privacy display
// workaround so RemoteApp WGC window capture uses WARP only in that fallback
// state and preserves hardware zero-copy on CrossDeckVda and physical displays.
bool ShouldUseSoftwareDeviceForRemoteAppWindow(
    HWND hwnd, const char* desktop_capture_method) {
  if (desktop_capture_method &&
      std::strstr(desktop_capture_method, "WARP") != nullptr) {
    return true;
  }
  if (GetWindowsPrivacyOutputState() != PrivacyOutputState::isolated) {
    return false;
  }
  if (!hwnd || !IsWindow(hwnd)) return false;
  HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  if (!monitor) return false;
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (GetMonitorInfoW(monitor, &mi) == FALSE) return false;
  return IsUsbmmiddDisplayDevice(mi.szDevice) && HasNvidiaDisplayAdapter();
}
#endif

bool IsHostLocalSystem() {
#if defined(_WIN32)
  return IsCurrentProcessLocalSystem();
#else
  return false;
#endif
}

bool IsHostScreenLocked() {
#if defined(_WIN32) || defined(__APPLE__) || \
    (defined(__linux__) && !defined(__OHOS__))
  return QueryScreenLock() == ScreenLockState::locked;
#else
  return false;
#endif
}

std::vector<RemoteAppWindowInfo> EnumeratePlatformWindows(
    bool exclude_current_process) {
#if defined(_WIN32)
  return EnumerateWindowsRemoteAppWindows(exclude_current_process);
#elif defined(__APPLE__)
  return EnumerateMacRemoteAppWindows(exclude_current_process);
#elif defined(__linux__) && !defined(__OHOS__)
  if (IsWaylandSession()) return {};
  return ScreenCapturerX11::EnumerateWindows(exclude_current_process);
#else
  (void)exclude_current_process;
  return {};
#endif
}

bool QueryPlatformWindowInfo(uint64_t window_id,
                             RemoteAppWindowInfo* out_info) {
  if (window_id == 0 || !out_info) return false;
#if defined(_WIN32)
  return QueryWindowsWindowInfo(
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id)), out_info);
#elif defined(__APPLE__)
  return QueryMacRemoteAppWindowInfo(window_id, out_info);
#elif defined(__linux__) && !defined(__OHOS__)
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::QueryWindowInfo(window_id, out_info);
#else
  (void)window_id;
  (void)out_info;
  return false;
#endif
}

bool ActivatePlatformWindow(uint64_t window_id, uint32_t pid_hint) {
  if (window_id == 0) return false;
#if defined(_WIN32)
  (void)pid_hint;
  const HWND hwnd =
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
  if (!hwnd || !IsWindow(hwnd)) return false;
  if (IsIconic(hwnd) == FALSE) {
    const HWND fg = GetForegroundWindow();
    if ((fg && IsWindowsTargetWindowFamilyMember(fg, hwnd)) ||
        IsWindowsTargetWindowInMenuMode(hwnd)) {
      return true;
    }
  }
  return BringWindowToForegroundSafe(hwnd);
#elif defined(__APPLE__)
  return ActivateMacRemoteAppWindow(window_id, pid_hint);
#elif defined(__linux__) && !defined(__OHOS__)
  (void)pid_hint;
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::ActivateWindow(window_id);
#else
  (void)window_id;
  (void)pid_hint;
  return false;
#endif
}

bool RestorePlatformWindow(uint64_t window_id, uint32_t pid_hint) {
  if (window_id == 0) return false;
#if defined(_WIN32)
  (void)pid_hint;
  return RestoreWindowsWindowSafe(
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id)));
#elif defined(__APPLE__)
  return RestoreMacRemoteAppWindow(window_id, pid_hint);
#elif defined(__linux__) && !defined(__OHOS__)
  (void)pid_hint;
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::RestoreWindow(window_id);
#else
  (void)window_id;
  (void)pid_hint;
  return false;
#endif
}

bool MaximizePlatformWindow(uint64_t window_id, uint32_t pid_hint) {
  if (window_id == 0) return false;
#if defined(_WIN32)
  (void)pid_hint;
  return MaximizeWindowsWindowSafe(
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id)));
#elif defined(__APPLE__)
  return MaximizeMacRemoteAppWindow(window_id, pid_hint);
#elif defined(__linux__) && !defined(__OHOS__)
  (void)pid_hint;
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::MaximizeWindow(window_id);
#else
  (void)window_id;
  (void)pid_hint;
  return false;
#endif
}

bool ClosePlatformWindow(uint64_t window_id, uint32_t pid_hint) {
  if (window_id == 0) return false;
#if defined(_WIN32)
  (void)pid_hint;
  return CloseWindowsWindowSafe(
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id)));
#elif defined(__APPLE__)
  return CloseMacRemoteAppWindow(window_id, pid_hint);
#elif defined(__linux__) && !defined(__OHOS__)
  (void)pid_hint;
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::CloseWindow(window_id);
#else
  (void)window_id;
  (void)pid_hint;
  return false;
#endif
}

#if defined(__APPLE__)
struct ScopedCfRef {
  CFTypeRef ref = nullptr;
  explicit ScopedCfRef(CFTypeRef r = nullptr) : ref(r) {}
  ~ScopedCfRef() {
    if (ref) CFRelease(ref);
  }
  ScopedCfRef(const ScopedCfRef&) = delete;
  ScopedCfRef& operator=(const ScopedCfRef&) = delete;
  explicit operator bool() const { return ref != nullptr; }
};
#endif

// Safely resizes a non-minimized, non-maximized target application window
// while respecting minimum bounds and the containing monitor's work area.
bool ResizePlatformWindow(uint64_t window_id, uint32_t pid_hint,
                          int requested_w, int requested_h,
                          RemoteAppRect* out_bounds,
                          RemoteAppRect* out_raw_bounds) {
  if (window_id == 0 || requested_w <= 0 || requested_h <= 0) return false;
#if defined(_WIN32)
  (void)pid_hint;
  if (IsCurrentProcessLocalSystem()) return false;
  const HWND hwnd =
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
  if (!hwnd || !IsWindow(hwnd)) return false;
  ScopedWindowsPhysicalCoordinates physical_coords;

  // Never forcibly resize minimized, maximized, or non-resizable dialogs.
  if (IsIconic(hwnd) != FALSE || IsZoomed(hwnd) != FALSE) return false;
  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  if ((style & WS_THICKFRAME) == 0) return false;

  // Abort if the target window thread is hung so we never stall the host UI.
  DWORD_PTR ping_result = 0;
  if (SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 50,
                          &ping_result) == 0) {
    return false;
  }

  int work_w = 0;
  int work_h = 0;
  if (HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(monitor, &mi) != FALSE) {
      work_w = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
      work_h = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
    }
  }
  int safe_w = 0;
  int safe_h = 0;
  if (!ClampRemoteAppResizeTarget(requested_w, requested_h, work_w, work_h,
                                  &safe_w, &safe_h)) {
    return false;
  }

  RemoteAppRect ext{};
  RemoteAppRect raw{};
  int pad_w = 0;
  int pad_h = 0;
  if (QueryWindowsWindowBounds(hwnd, &ext, &raw) && ext.valid() &&
      raw.valid()) {
    pad_w = (std::clamp)(raw.width - ext.width, 0, 64);
    pad_h = (std::clamp)(raw.height - ext.height, 0, 64);
  }

  const int outer_w = safe_w + pad_w;
  const int outer_h = safe_h + pad_h;
  if (SetWindowPos(hwnd, nullptr, 0, 0, outer_w, outer_h,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) == FALSE) {
    return false;
  }

  RemoteAppRect updated_ext{};
  RemoteAppRect updated_raw{};
  if (QueryWindowsWindowBounds(hwnd, &updated_ext, &updated_raw)) {
    if (out_bounds) *out_bounds = updated_ext;
    if (out_raw_bounds) *out_raw_bounds = updated_raw;
  }
  return true;
#elif defined(__APPLE__)
  if (!AXIsProcessTrusted()) return false;
  RemoteAppWindowInfo info{};
  if (!QueryMacRemoteAppWindowInfo(window_id, &info) || info.minimized) {
    return false;
  }
  const pid_t pid = info.pid != 0 ? static_cast<pid_t>(info.pid)
                                  : static_cast<pid_t>(pid_hint);
  if (pid <= 0) return false;

  int work_w = 0;
  int work_h = 0;
  double backing_scale = 1.0;
  const CGRect current_rect = CGRectMake(info.left, info.top, info.width,
                                         info.height);
  CGDirectDisplayID disp = 0;
  uint32_t disp_count = 0;
  if (CGGetDisplaysWithRect(current_rect, 1, &disp, &disp_count) ==
          kCGErrorSuccess &&
      disp_count > 0) {
    const CGRect disp_bounds = CGDisplayBounds(disp);
    work_w = static_cast<int>(std::lround(disp_bounds.size.width));
    work_h = static_cast<int>(std::lround(disp_bounds.size.height));
    if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(disp)) {
      const std::size_t pixel_w = CGDisplayModeGetPixelWidth(mode);
      if (pixel_w > 0 && disp_bounds.size.width > 0.0) {
        const double candidate =
            static_cast<double>(pixel_w) / disp_bounds.size.width;
        if (std::isfinite(candidate) && candidate >= 1.0 && candidate <= 4.0) {
          backing_scale = candidate;
        }
      }
      CGDisplayModeRelease(mode);
    }
  }
  // Convert requested physical pixels from the controller into macOS logical
  // points before clamping against CGDisplayBounds and applying via AX.
  const int logical_req_w = static_cast<int>(
      std::lround(static_cast<double>(requested_w) / backing_scale));
  const int logical_req_h = static_cast<int>(
      std::lround(static_cast<double>(requested_h) / backing_scale));
  int safe_w = 0;
  int safe_h = 0;
  if (!ClampRemoteAppResizeTarget(logical_req_w, logical_req_h, work_w, work_h,
                                  &safe_w, &safe_h)) {
    return false;
  }

  ScopedCfRef app_el(AXUIElementCreateApplication(pid));
  if (!app_el) return false;
  constexpr float kAxResizeTimeoutSeconds = 0.1f;
  AXUIElementSetMessagingTimeout(static_cast<AXUIElementRef>(app_el.ref),
                                 kAxResizeTimeoutSeconds);
  CFTypeRef windows_raw = nullptr;
  if (AXUIElementCopyAttributeValue(static_cast<AXUIElementRef>(app_el.ref),
                                    kAXWindowsAttribute,
                                    &windows_raw) != kAXErrorSuccess ||
      !windows_raw) {
    return false;
  }
  ScopedCfRef windows_arr(windows_raw);
  if (CFGetTypeID(windows_raw) != CFArrayGetTypeID()) return false;

  const CFIndex count = CFArrayGetCount(static_cast<CFArrayRef>(windows_raw));
  AXUIElementRef best_match = nullptr;
  double best_score = (std::numeric_limits<double>::max)();
  for (CFIndex i = 0; i < count; ++i) {
    auto item = static_cast<AXUIElementRef>(
        CFArrayGetValueAtIndex(static_cast<CFArrayRef>(windows_raw), i));
    if (!item || CFGetTypeID(item) != AXUIElementGetTypeID()) continue;
    AXUIElementSetMessagingTimeout(item, kAxResizeTimeoutSeconds);

    CFTypeRef pos_raw = nullptr;
    CFTypeRef size_raw = nullptr;
    CGPoint pt{};
    CGSize sz{};
    bool has_geom = false;
    if (AXUIElementCopyAttributeValue(item, kAXPositionAttribute, &pos_raw) ==
            kAXErrorSuccess &&
        pos_raw) {
      ScopedCfRef pos_ref(pos_raw);
      if (CFGetTypeID(pos_raw) == AXValueGetTypeID() &&
          AXValueGetValue(static_cast<AXValueRef>(pos_raw),
                          static_cast<AXValueType>(kAXValueCGPointType), &pt)) {
        if (AXUIElementCopyAttributeValue(item, kAXSizeAttribute, &size_raw) ==
                kAXErrorSuccess &&
            size_raw) {
          ScopedCfRef size_ref(size_raw);
          if (CFGetTypeID(size_raw) == AXValueGetTypeID() &&
              AXValueGetValue(static_cast<AXValueRef>(size_raw),
                              static_cast<AXValueType>(kAXValueCGSizeType),
                              &sz)) {
            has_geom = true;
          }
        }
      }
    }
    if (!has_geom) continue;
    const double score = std::abs(pt.x - info.left) +
                         std::abs(pt.y - info.top) +
                         std::abs(sz.width - info.width) +
                         std::abs(sz.height - info.height);
    if (score < best_score) {
      best_score = score;
      best_match = item;
    }
  }
  if (!best_match || best_score > 64.0) return false;

  // Reject minimized or native-fullscreen windows.
  CFTypeRef flag_raw = nullptr;
  if (AXUIElementCopyAttributeValue(best_match, kAXMinimizedAttribute,
                                    &flag_raw) == kAXErrorSuccess &&
      flag_raw) {
    ScopedCfRef owned(flag_raw);
    if (CFGetTypeID(flag_raw) == CFBooleanGetTypeID() &&
        CFBooleanGetValue(static_cast<CFBooleanRef>(flag_raw))) {
      return false;
    }
  }
  flag_raw = nullptr;
  if (AXUIElementCopyAttributeValue(best_match, CFSTR("AXFullScreen"),
                                    &flag_raw) == kAXErrorSuccess &&
      flag_raw) {
    ScopedCfRef owned(flag_raw);
    if (CFGetTypeID(flag_raw) == CFBooleanGetTypeID() &&
        CFBooleanGetValue(static_cast<CFBooleanRef>(flag_raw))) {
      return false;
    }
  }

  Boolean settable = false;
  if (AXUIElementIsAttributeSettable(best_match, kAXSizeAttribute, &settable) !=
          kAXErrorSuccess ||
      !settable) {
    return false;
  }

  CGSize target_size = CGSizeMake(safe_w, safe_h);
  ScopedCfRef ax_size(
      AXValueCreate(static_cast<AXValueType>(kAXValueCGSizeType), &target_size));
  if (!ax_size) return false;
  if (AXUIElementSetAttributeValue(best_match, kAXSizeAttribute,
                                   ax_size.ref) != kAXErrorSuccess) {
    return false;
  }

  RemoteAppWindowInfo updated{};
  if (QueryMacRemoteAppWindowInfo(window_id, &updated)) {
    const RemoteAppRect rect{updated.left, updated.top, updated.width,
                             updated.height};
    if (out_bounds) *out_bounds = rect;
    if (out_raw_bounds) *out_raw_bounds = rect;
  }
  return true;
#elif defined(__linux__) && !defined(__OHOS__)
  (void)pid_hint;
  if (IsWaylandSession()) return false;
  RemoteAppWindowInfo info{};
  if (!ScreenCapturerX11::QueryWindowInfo(window_id, &info) || info.minimized) {
    return false;
  }

  struct X11ResizeApi {
    using OpenDisplayFn = void* (*)(const char*);
    using DefaultScreenFn = int (*)(void*);
    using DisplayWidthFn = int (*)(void*, int);
    using DisplayHeightFn = int (*)(void*, int);
    using ResizeWindowFn = int (*)(void*, unsigned long, unsigned int,
                                   unsigned int);
    using FlushFn = int (*)(void*);
    using CloseDisplayFn = int (*)(void*);

    OpenDisplayFn open_display = nullptr;
    DefaultScreenFn default_screen = nullptr;
    DisplayWidthFn display_width = nullptr;
    DisplayHeightFn display_height = nullptr;
    ResizeWindowFn resize_window = nullptr;
    FlushFn flush = nullptr;
    CloseDisplayFn close_display = nullptr;

    X11ResizeApi() {
      void* handle = RTLD_DEFAULT;
      open_display =
          reinterpret_cast<OpenDisplayFn>(dlsym(handle, "XOpenDisplay"));
      if (!open_display) {
        handle = dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
        if (handle) {
          open_display =
              reinterpret_cast<OpenDisplayFn>(dlsym(handle, "XOpenDisplay"));
        }
      }
      if (!open_display) return;
      default_screen =
          reinterpret_cast<DefaultScreenFn>(dlsym(handle, "XDefaultScreen"));
      display_width =
          reinterpret_cast<DisplayWidthFn>(dlsym(handle, "XDisplayWidth"));
      display_height =
          reinterpret_cast<DisplayHeightFn>(dlsym(handle, "XDisplayHeight"));
      resize_window =
          reinterpret_cast<ResizeWindowFn>(dlsym(handle, "XResizeWindow"));
      flush = reinterpret_cast<FlushFn>(dlsym(handle, "XFlush"));
      close_display =
          reinterpret_cast<CloseDisplayFn>(dlsym(handle, "XCloseDisplay"));
    }

    bool ready() const {
      return open_display && default_screen && display_width &&
             display_height && resize_window && flush && close_display;
    }
  };

  static const X11ResizeApi api;
  if (!api.ready()) return false;
  void* dpy = api.open_display(nullptr);
  if (!dpy) return false;

  const int screen = api.default_screen(dpy);
  const int work_w = api.display_width(dpy, screen);
  const int work_h = api.display_height(dpy, screen);
  int safe_w = 0;
  int safe_h = 0;
  if (!ClampRemoteAppResizeTarget(requested_w, requested_h, work_w, work_h,
                                  &safe_w, &safe_h)) {
    api.close_display(dpy);
    return false;
  }

  api.resize_window(dpy, static_cast<unsigned long>(window_id),
                    static_cast<unsigned int>(safe_w),
                    static_cast<unsigned int>(safe_h));
  api.flush(dpy);
  api.close_display(dpy);

  RemoteAppWindowInfo updated{};
  if (ScreenCapturerX11::QueryWindowInfo(window_id, &updated)) {
    const RemoteAppRect rect{updated.left, updated.top, updated.width,
                             updated.height};
    if (out_bounds) *out_bounds = rect;
    if (out_raw_bounds) *out_raw_bounds = rect;
  } else {
    const RemoteAppRect rect{info.left, info.top, safe_w, safe_h};
    if (out_bounds) *out_bounds = rect;
    if (out_raw_bounds) *out_raw_bounds = rect;
  }
  return true;
#else
  (void)pid_hint;
  (void)out_bounds;
  (void)out_raw_bounds;
  return false;
#endif
}

RemoteAppFrameGeometry BuildInitialGeometry(const RemoteAppWindowInfo& info) {
  RemoteAppFrameGeometry geom{};
  geom.window_bounds = {info.left, info.top, info.width, info.height};
  geom.scale_factor = 1.0;
#if defined(_WIN32)
  RemoteAppRect ext{};
  RemoteAppRect raw{};
  const HWND hwnd =
      reinterpret_cast<HWND>(static_cast<uintptr_t>(info.window_id));
  if (QueryWindowsWindowBounds(hwnd, &ext, &raw)) {
    geom = MakeRemoteAppFrameGeometryWithDwm(raw, ext, 0, 0, 1.0);
  }
#endif
  return geom;
}

struct PolledWindowSnapshot {
  bool valid = false;
  bool closed = false;
  bool minimized = false;
  bool maximized = false;
  bool active = false;
  bool has_popup = false;
  int frame_offset_x = 0;
  int frame_offset_y = 0;
  uint32_t pid = 0;
  std::string title;
  std::string app_name;
  RemoteAppFrameGeometry geometry{};
  RemoteAppRect bounds{};
  RemoteAppRect main_bounds{};
  RemoteAppRect main_raw_bounds{};
};

PolledWindowSnapshot PollCapturerWindowState(
    ScreenCapturer* capturer, uint64_t window_id, int latest_frame_width,
    int latest_frame_height, const RemoteAppState& fallback_state) {
  PolledWindowSnapshot out{};
  out.title = fallback_state.title;
  out.app_name = fallback_state.app_name;
  out.bounds = {fallback_state.left, fallback_state.top, fallback_state.width,
                fallback_state.height};
  bool have_geometry = false;

#if defined(_WIN32)
  const HWND hwnd =
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
  if (auto* wgc = dynamic_cast<WgcPluginCapturer*>(capturer)) {
    CrossDeskWgcWindowState st{};
    st.struct_size = static_cast<uint32_t>(sizeof(st));
    if (wgc->GetWindowState(&st)) {
      out.valid = true;
      out.closed = st.closed;
      out.minimized = st.minimized;
      if (CrossDeskWgcWindowStateHasMaximized(st)) {
        out.maximized = st.maximized;
      }
      out.active = st.active;
      const int fw =
          st.frame_width > 0 ? st.frame_width : latest_frame_width;
      const int fh =
          st.frame_height > 0 ? st.frame_height : latest_frame_height;
      RemoteAppRect ext{st.left, st.top, st.width, st.height};
      RemoteAppRect raw{st.raw_left, st.raw_top, st.raw_width, st.raw_height};
      if (ext.valid()) {
        out.bounds = ext;
        out.main_bounds = ext;
        out.main_raw_bounds = raw.valid() ? raw : ext;
      }
      if (CrossDeskWgcWindowStateHasFrameBounds(st) && st.has_popup &&
          st.frame_bounds_width > 0 && st.frame_bounds_height > 0) {
        out.has_popup = true;
        RemoteAppFrameGeometry popup_geom{};
        popup_geom.window_bounds = {st.frame_left, st.frame_top,
                                    st.frame_bounds_width,
                                    st.frame_bounds_height};
        popup_geom.encoded_width = fw;
        popup_geom.encoded_height = fh;
        popup_geom.scale_factor = 1.0;
        out.geometry = popup_geom;
        if (ext.valid()) {
          out.frame_offset_x = static_cast<int>(std::clamp<int64_t>(
              static_cast<int64_t>(ext.left) - st.frame_left, 0,
              kMaxRemoteAppDimension));
          out.frame_offset_y = static_cast<int>(std::clamp<int64_t>(
              static_cast<int64_t>(ext.top) - st.frame_top, 0,
              kMaxRemoteAppDimension));
        }
        have_geometry = true;
      } else if (ext.valid()) {
        out.geometry = MakeRemoteAppFrameGeometryWithDwm(
            raw.valid() ? raw : ext, ext, fw, fh, 1.0);
        have_geometry = true;
      }
    }
  }
  RemoteAppWindowInfo info{};
  if (QueryWindowsWindowInfo(hwnd, &info)) {
    out.valid = true;
    out.pid = info.pid;
    if (!info.title.empty()) out.title = info.title;
    if (!info.app_name.empty()) out.app_name = info.app_name;
    if (!out.closed) {
      out.minimized = info.minimized;
      out.maximized = info.maximized;
    }
    if (!have_geometry && !out.closed && !out.minimized && info.width > 0 &&
        info.height > 0) {
      out.bounds = {info.left, info.top, info.width, info.height};
      out.main_bounds = out.bounds;
      out.geometry = BuildInitialGeometry(info);
      out.main_raw_bounds = out.geometry.window_bounds;
      out.geometry.encoded_width = latest_frame_width;
      out.geometry.encoded_height = latest_frame_height;
      have_geometry = true;
    }
  } else {
    out.valid = true;
    out.closed = true;
    out.maximized = false;
    out.has_popup = false;
    out.frame_offset_x = 0;
    out.frame_offset_y = 0;
  }
#elif defined(__APPLE__)
  if (auto* sck = dynamic_cast<ScreenCapturerSck*>(capturer)) {
    MacRemoteAppWindowState st{};
    if (sck->GetWindowState(&st)) {
      out.valid = true;
      out.closed = st.closed;
      out.minimized = st.minimized;
      out.maximized = st.maximized;
      out.active = st.active;
      out.pid = st.pid;
      if (!st.title.empty()) out.title = st.title;
      if (!st.app_name.empty()) out.app_name = st.app_name;
      const int fw =
          st.frame_width > 0 ? st.frame_width : latest_frame_width;
      const int fh =
          st.frame_height > 0 ? st.frame_height : latest_frame_height;
      const double scale =
          (std::isfinite(st.scale_factor) && st.scale_factor > 0.0)
              ? st.scale_factor
              : 1.0;
      if (st.width > 0 && st.height > 0) {
        out.bounds = {st.left, st.top, st.width, st.height};
        out.main_bounds = out.bounds;
        out.main_raw_bounds = out.bounds;
      }
      if (st.has_popup && st.frame_bounds_width > 0 &&
          st.frame_bounds_height > 0) {
        out.has_popup = true;
        out.geometry.window_bounds = {st.frame_left, st.frame_top,
                                      st.frame_bounds_width,
                                      st.frame_bounds_height};
        out.geometry.encoded_width = fw;
        out.geometry.encoded_height = fh;
        out.geometry.scale_factor = scale;
        if (st.width > 0 && st.height > 0) {
          const int64_t ox = static_cast<int64_t>(std::llround(
              static_cast<double>(st.left - st.frame_left) * scale));
          const int64_t oy = static_cast<int64_t>(std::llround(
              static_cast<double>(st.top - st.frame_top) * scale));
          out.frame_offset_x = static_cast<int>(
              std::clamp<int64_t>(ox, 0, kMaxRemoteAppDimension));
          out.frame_offset_y = static_cast<int>(
              std::clamp<int64_t>(oy, 0, kMaxRemoteAppDimension));
        }
        have_geometry = true;
      } else if (st.width > 0 && st.height > 0) {
        out.geometry.window_bounds = out.bounds;
        out.geometry.encoded_width = fw;
        out.geometry.encoded_height = fh;
        out.geometry.scale_factor = scale;
        have_geometry = true;
      }
    }
  }
  if (!out.valid || (!have_geometry && !out.closed && !out.minimized)) {
    RemoteAppWindowInfo info{};
    if (QueryMacRemoteAppWindowInfo(window_id, &info)) {
      out.valid = true;
      out.pid = info.pid;
      out.minimized = info.minimized;
      out.maximized = info.maximized;
      out.active = info.active;
      if (!info.title.empty()) out.title = info.title;
      if (!info.app_name.empty()) out.app_name = info.app_name;
      if (info.width > 0 && info.height > 0) {
        out.bounds = {info.left, info.top, info.width, info.height};
        out.main_bounds = out.bounds;
        out.main_raw_bounds = out.bounds;
        out.geometry.window_bounds = out.bounds;
        out.geometry.encoded_width = latest_frame_width;
        out.geometry.encoded_height = latest_frame_height;
        out.geometry.scale_factor = 1.0;
        have_geometry = true;
      }
    } else if (!out.valid) {
      out.valid = true;
      out.closed = true;
      out.maximized = false;
      out.has_popup = false;
      out.frame_offset_x = 0;
      out.frame_offset_y = 0;
    }
  }
#elif defined(__linux__) && !defined(__OHOS__)
  if (auto* x11 = dynamic_cast<ScreenCapturerX11*>(capturer)) {
    X11WindowState st{};
    if (x11->GetWindowState(&st)) {
      out.valid = true;
      out.closed = st.closed;
      out.minimized = st.minimized;
      out.maximized = st.maximized;
      out.active = st.active;
      out.pid = st.pid;
      if (!st.title.empty()) out.title = st.title;
      if (!st.app_name.empty()) out.app_name = st.app_name;
      const int fw =
          st.frame_width > 0 ? st.frame_width : latest_frame_width;
      const int fh =
          st.frame_height > 0 ? st.frame_height : latest_frame_height;
      if (st.width > 0 && st.height > 0) {
        out.bounds = {st.left, st.top, st.width, st.height};
        out.geometry.window_bounds = out.bounds;
        out.geometry.encoded_width = fw;
        out.geometry.encoded_height = fh;
        out.geometry.scale_factor = 1.0;
        have_geometry = true;
      }
    }
  }
  if (!out.valid || (!have_geometry && !out.closed && !out.minimized)) {
    RemoteAppWindowInfo info{};
    if (ScreenCapturerX11::QueryWindowInfo(window_id, &info)) {
      out.valid = true;
      out.pid = info.pid;
      out.minimized = info.minimized;
      out.maximized = info.maximized;
      out.active = info.active;
      if (!info.title.empty()) out.title = info.title;
      if (!info.app_name.empty()) out.app_name = info.app_name;
      if (info.width > 0 && info.height > 0) {
        out.bounds = {info.left, info.top, info.width, info.height};
        out.geometry.window_bounds = out.bounds;
        out.geometry.encoded_width = latest_frame_width;
        out.geometry.encoded_height = latest_frame_height;
        out.geometry.scale_factor = 1.0;
        have_geometry = true;
      }
    } else if (!out.valid) {
      out.valid = true;
      out.closed = true;
      out.maximized = false;
    }
  }
#else
  (void)capturer;
  (void)window_id;
  (void)latest_frame_width;
  (void)latest_frame_height;
  (void)have_geometry;
  out.valid = true;
  out.closed = true;
#endif
  (void)have_geometry;
  return out;
}

}  // namespace

struct RemoteAppRuntime::CaptureShared {
  std::atomic<bool> stopped{false};
  std::atomic<bool> keyframe_pending{true};
  std::atomic<bool> backend_reset{false};
  std::atomic<bool> frame_delivered{false};
  std::atomic<bool> has_popup{false};
  std::atomic<bool> has_frame_bounds_reported{false};
  std::atomic<bool> popup_state_dirty{false};
  std::atomic<int> target_fps{60};
  std::atomic<int> frame_width{0};
  std::atomic<int> frame_height{0};
  std::atomic<int> frame_offset_x{0};
  std::atomic<int> frame_offset_y{0};
#if defined(_WIN32)
  std::atomic<const WgcPluginCapturer*> wgc_capturer{nullptr};
#endif
  mutable std::mutex geom_mutex;
  RemoteAppFrameGeometry geometry{};
  RemoteAppRect main_window_bounds{};
  RemoteAppRect main_window_raw_bounds{};
  int dwm_inset_left = 0;
  int dwm_inset_top = 0;
  int dwm_inset_right = 0;
  int dwm_inset_bottom = 0;
  bool has_dwm_insets = false;
  double scale_factor = 1.0;

  void UpdateDwmInsetsLocked(const RemoteAppRect& raw,
                             const RemoteAppRect& ext) noexcept {
    if (!raw.valid() || !ext.valid()) return;
    const int dl = ext.left - raw.left;
    const int dt = ext.top - raw.top;
    const int dr = (raw.left + raw.width) - (ext.left + ext.width);
    const int db = (raw.top + raw.height) - (ext.top + ext.height);
    if (dl >= 0 && dl <= 32 && dt >= 0 && dt <= 32 &&
        dr >= 0 && dr <= 32 && db >= 0 && db <= 32) {
      dwm_inset_left = dl;
      dwm_inset_top = dt;
      dwm_inset_right = dr;
      dwm_inset_bottom = db;
      has_dwm_insets = true;
    }
  }
};

struct RemoteAppRuntime::SlotSession {
  bool active = false;
  bool rebuild_pending = false;
  int backend_reset_retries = 0;
  uint64_t target_window_id = 0;
  uint32_t target_pid = 0;
  RemoteAppState last_state{};
  RemoteAppDragAnchor drag_anchor{};
  bool local_move_intercepted = false;
  bool left_drag_probe_active = false;
  bool local_move_fallback_sent = false;
  RemoteAppRect left_drag_origin_bounds{};
  std::chrono::steady_clock::time_point last_move_probe{};
  std::shared_ptr<CaptureShared> shared;
  std::unique_ptr<ScreenCapturer> capturer;
  std::chrono::steady_clock::time_point last_poll{};
  std::chrono::steady_clock::time_point last_activate{};
  std::chrono::steady_clock::time_point last_remote_resize{};

  void ResetMoveProbeState() {
    local_move_intercepted = false;
    left_drag_probe_active = false;
    local_move_fallback_sent = false;
    left_drag_origin_bounds = {};
    last_move_probe = {};
  }

  void ClearState(int slot_index) {
    active = false;
    rebuild_pending = false;
    backend_reset_retries = 0;
    target_window_id = 0;
    target_pid = 0;
    last_state = {};
    last_state.slot = slot_index;
    drag_anchor.Reset();
    ResetMoveProbeState();
    last_poll = {};
    last_activate = {};
    last_remote_resize = {};
  }
};

struct RemoteAppRuntime::HostSession {
  std::string remote_id;
  uint64_t connection_epoch = 0;
  bool remote_app_only = false;
  bool view_only = false;
  bool retired = false;
  int focused_slot = 0;
  std::array<SlotSession, kMaxRemoteAppSlots> slots_{};

  HostSession() {
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      slots_[static_cast<std::size_t>(i)].last_state.slot = i;
    }
  }

  int ActiveSlotCount() const {
    int count = 0;
    for (const auto& slot : slots_) {
      if (slot.active) ++count;
    }
    return count;
  }

  bool HasAnyActiveSlot() const { return ActiveSlotCount() > 0; }

  int FirstActiveSlot() const {
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      if (slots_[static_cast<std::size_t>(i)].active) return i;
    }
    return -1;
  }

  int FindSlotByWindowId(uint64_t window_id) const {
    if (window_id == 0) return -1;
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      const auto& s = slots_[static_cast<std::size_t>(i)];
      if (s.active && s.target_window_id == window_id) return i;
    }
    return -1;
  }

  void StopAllSharedLocked() {
    for (auto& slot : slots_) {
      slot.active = false;
      slot.drag_anchor.Reset();
      if (slot.shared) {
        slot.shared->stopped.store(true, std::memory_order_release);
      }
    }
  }

  void CollectCapturersLocked(
      std::vector<std::pair<std::unique_ptr<ScreenCapturer>,
                            std::shared_ptr<CaptureShared>>>* out) {
    if (!out) return;
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      auto& slot = slots_[static_cast<std::size_t>(i)];
      if (slot.shared) {
        slot.shared->stopped.store(true, std::memory_order_release);
      }
      if (slot.capturer || slot.shared) {
        out->emplace_back(std::move(slot.capturer), std::move(slot.shared));
      }
      slot.ClearState(i);
    }
  }
};

RemoteAppRuntime::RemoteAppRuntime(GuiRuntime& owner) : owner_(owner) {}

RemoteAppRuntime::~RemoteAppRuntime() { Shutdown(); }

bool RemoteAppRuntime::HostPlatformSupportsRemoteApp(bool unattended_host) {
  if (unattended_host) return false;
#if defined(_WIN32)
  return !IsCurrentProcessLocalSystem();
#elif defined(__APPLE__)
  return true;
#elif defined(__linux__) && !defined(__OHOS__)
  return !IsWaylandSession();
#else
  return false;
#endif
}

void RemoteAppRuntime::OnControllerConnected(const std::string& remote_id,
                                             uint64_t epoch,
                                             bool remote_app_only) {
  std::lock_guard lock(mutex_);
  auto it = host_sessions_.find(remote_id);
  if (it != host_sessions_.end() && it->second) {
    if (it->second->connection_epoch != epoch || it->second->retired) {
      it->second->retired = true;
      it->second->StopAllSharedLocked();
      retired_sessions_.push_back(std::move(it->second));
      host_sessions_.erase(it);
    } else {
      it->second->remote_app_only = remote_app_only;
      return;
    }
  }
  auto session = std::make_shared<HostSession>();
  session->remote_id = remote_id;
  session->connection_epoch = epoch;
  session->remote_app_only = remote_app_only;
  host_sessions_[remote_id] = std::move(session);
}

void RemoteAppRuntime::NoteControllerCapabilities(const std::string& remote_id,
                                                  bool remote_app_only,
                                                  bool view_only) {
  std::lock_guard lock(mutex_);
  auto& session = host_sessions_[remote_id];
  if (!session) {
    session = std::make_shared<HostSession>();
    session->remote_id = remote_id;
  }
  session->remote_app_only = remote_app_only;
  session->view_only = view_only;
}

void RemoteAppRuntime::MarkControllerDisconnected(
    const std::string& remote_id) {
  std::lock_guard lock(mutex_);
  const auto it = host_sessions_.find(remote_id);
  if (it != host_sessions_.end() && it->second) {
    it->second->retired = true;
    it->second->StopAllSharedLocked();
  }
  std::erase_if(pending_commands_, [&](const PendingCommand& cmd) {
    return cmd.remote_id == remote_id;
  });
}

void RemoteAppRuntime::OnControllerDisconnected(const std::string& remote_id) {
  // Never tear down OS capturers on MiniRTC transport threads; stop frame
  // delivery immediately and defer Stop()/Destroy() to TickHost()/Shutdown().
  MarkControllerDisconnected(remote_id);
}

RemoteAppAccessContext RemoteAppRuntime::BuildAccessContext(
    const std::string& remote_id, PeerEventHandler* source,
    bool view_only) {
  RemoteAppAccessContext ctx{};
  ctx.is_local_system = IsHostLocalSystem();
  ctx.unattended_host = owner_.unattended_host_;
  ctx.uses_host_mirror = owner_.UsesHostMirror(remote_id);
  ctx.host_supported = owner_.SupportsRemoteApp();
  const auto current_events = owner_.ControllerEvents(remote_id);
  ctx.authorized_controller =
      owner_.IsAuthorizedController(remote_id) &&
      (source == nullptr || current_events.get() == source);
  ctx.view_only = view_only;
  ctx.screen_locked = IsHostScreenLocked();
  const auto privacy_snap = owner_.privacy_.Snapshot();
  ctx.privacy_remote_paused = privacy_snap.remote_paused;
  ctx.privacy_input_blocked = privacy_snap.input_blocked;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    ctx.no_screen_only = owner_.privacy_sessions_.IsNoScreenOnly(remote_id);
    if (ctx.authorized_controller &&
        !owner_.privacy_sessions_.AllowsRemoteApp(
            remote_id, ctx.privacy_remote_paused, ctx.privacy_input_blocked,
            ctx.screen_locked)) {
      if (owner_.privacy_sessions_.IsNoScreenOnly(remote_id)) {
        ctx.no_screen_only = true;
      }
    }
  }
  return ctx;
}

void RemoteAppRuntime::SendHostReply(const std::string& remote_id,
                                     const RemoteAppMessage& reply) {
  const std::string encoded = EncodeRemoteAppMessage(reply);
  if (encoded.empty()) return;
  const int ret = owner_.SendControllerData(
      remote_id, encoded.data(), encoded.size(),
      owner_.control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("RemoteApp: failed to send host reply action={}, ret={}",
             RemoteAppActionName(reply.action), ret);
  }
}

void RemoteAppRuntime::HandleControllerMessage(const std::string& remote_id,
                                               PeerEventHandler* source,
                                               std::string_view payload) {
  if (shutting_down_.load(std::memory_order_acquire)) return;

  RemoteAppMessage msg{};
  if (!DecodeRemoteAppMessage(payload, &msg)) {
    LOG_WARN("RemoteApp: ignoring malformed message from controller");
    return;
  }

  bool view_only = false;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second) {
      view_only = it->second->view_only;
    }
  }

  const auto ctx = BuildAccessContext(remote_id, source, view_only);
  const auto decision = EvaluateRemoteAppPolicy(ctx, msg);
  if (!decision.allowed) {
    LOG_WARN("RemoteApp: rejected controller request action={} slot={} reason={}",
             RemoteAppActionName(msg.action), msg.slot, decision.reason);
    if (decision.should_reply_error) {
      if (msg.action == RemoteAppAction::ListWindows) {
        SendHostReply(remote_id,
                      MakeWindowListResponse({}, msg.request_id, msg.slot,
                                             false, decision.reason));
      } else {
        RemoteAppState state{};
        state.active = false;
        state.slot = IsValidRemoteAppSlot(msg.slot) ? msg.slot : 0;
        state.reason = decision.reason;
        SendHostReply(remote_id,
                      MakeWindowStateEvent(state, msg.request_id, false,
                                           decision.reason));
      }
    }
    return;
  }

  const auto events = owner_.ControllerEvents(remote_id);
  if (!events || (source != nullptr && events.get() != source)) return;

  uint64_t epoch = 0;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    const auto it = owner_.controller_connection_epochs_.find(remote_id);
    if (it == owner_.controller_connection_epochs_.end()) return;
    epoch = it->second;
  }

  std::lock_guard lock(mutex_);
  if (pending_commands_.size() >= kMaxPendingCommands) {
    LOG_WARN("RemoteApp: pending command queue full, dropping oldest");
    pending_commands_.pop_front();
  }
  pending_commands_.push_back(
      PendingCommand{remote_id, events, epoch, std::move(msg)});
}

void RemoteAppRuntime::SetControllerDesktopSuppression(
    const std::string& remote_id, bool suppress_desktop, bool remote_app_active,
    bool reset_main_slot_to_primary) {
  std::unique_lock lock(owner_.connection_status_mutex_);
  if (const auto it = owner_.controller_displays_.find(remote_id);
      it != owner_.controller_displays_.end()) {
    it->second.remote_app_suppresses_desktop = suppress_desktop;
    if (reset_main_slot_to_primary) {
      it->second.main_slot = 0;
    }
  }
  owner_.privacy_sessions_.SetRemoteAppActive(remote_id, remote_app_active);
}

void RemoteAppRuntime::UpdateSessionSlotFrameRates(
    const std::string& remote_id,
    const std::shared_ptr<HostSession>& session) {
  if (!session) return;
  const int base_fps = (std::clamp)(
      owner_.preview_subscriptions_.CaptureFrameRate({remote_id}), 15, 144);
  std::array<std::pair<ScreenCapturer*, int>, kMaxRemoteAppSlots> updates{};
  int update_count = 0;
  {
    std::lock_guard lock(mutex_);
    if (session->retired) return;
    const int active_count = session->ActiveSlotCount();
    if (active_count <= 0) return;
    if (!IsValidRemoteAppSlot(session->focused_slot) ||
        !session->slots_[static_cast<std::size_t>(session->focused_slot)].active) {
      const int fallback = session->FirstActiveSlot();
      if (fallback >= 0) session->focused_slot = fallback;
    }
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      auto& slot = session->slots_[static_cast<std::size_t>(i)];
      if (!slot.active || !slot.shared) continue;
      const int target = ComputeRemoteAppSlotTargetFps(
          base_fps, i == session->focused_slot, active_count);
      const int prev =
          slot.shared->target_fps.exchange(target, std::memory_order_relaxed);
      if (prev != target && slot.capturer) {
        updates[static_cast<std::size_t>(update_count++)] = {slot.capturer.get(),
                                                             target};
      }
    }
  }
  // TickHost / ExecuteHostCommand are the sole threads mutating capturers.
  for (int i = 0; i < update_count; ++i) {
    updates[static_cast<std::size_t>(i)].first->SetCaptureFrameRate(
        updates[static_cast<std::size_t>(i)].second);
  }
}

void RemoteAppRuntime::DestroyCapturerOutsideLock(
    std::unique_ptr<ScreenCapturer> capturer,
    std::shared_ptr<CaptureShared> shared) {
  if (shared) {
    shared->stopped.store(true, std::memory_order_release);
  }
  if (capturer) {
    capturer->Stop();
    capturer->Destroy();
#if defined(_WIN32)
    if (shared) {
      shared->wgc_capturer.store(nullptr, std::memory_order_release);
    }
#endif
    // Explicitly destroy the capturer while |shared| (and its target_fps
    // atomic) is guaranteed to remain alive.
    capturer.reset();
  }
  shared.reset();
}

bool RemoteAppRuntime::StartWindowCapturer(
    const std::string& remote_id, int slot, uint64_t window_id,
    const RemoteAppFrameGeometry& initial_geometry, int target_fps,
    bool show_cursor, std::unique_ptr<ScreenCapturer>* out_capturer,
    std::shared_ptr<CaptureShared>* out_shared) {
  if (!out_capturer || !out_shared || window_id == 0 ||
      !IsValidRemoteAppSlot(slot)) {
    return false;
  }

  const std::string wire_stream = MakeRemoteAppStreamId(slot);
  if (wire_stream.empty()) return false;

  auto shared = std::make_shared<CaptureShared>();
  shared->target_fps.store(target_fps, std::memory_order_relaxed);
  {
    std::lock_guard geom_lock(shared->geom_mutex);
    shared->geometry = initial_geometry;
    shared->scale_factor =
        (std::isfinite(initial_geometry.scale_factor) &&
         initial_geometry.scale_factor > 0.0)
            ? initial_geometry.scale_factor
            : 1.0;
    shared->main_window_raw_bounds = initial_geometry.window_bounds;
    if (initial_geometry.window_bounds.valid()) {
      const int ext_w = initial_geometry.window_bounds.width -
                        initial_geometry.border_left -
                        initial_geometry.border_right;
      const int ext_h = initial_geometry.window_bounds.height -
                        initial_geometry.border_top -
                        initial_geometry.border_bottom;
      if (ext_w > 0 && ext_h > 0) {
        shared->main_window_bounds = {
            initial_geometry.window_bounds.left + initial_geometry.border_left,
            initial_geometry.window_bounds.top + initial_geometry.border_top,
            ext_w, ext_h};
      } else {
        shared->main_window_bounds = initial_geometry.window_bounds;
      }
      shared->UpdateDwmInsetsLocked(shared->main_window_raw_bounds,
                                    shared->main_window_bounds);
    }
  }

  auto frame_cb = [this, remote_id, slot, window_id, wire_stream, shared](
                      unsigned char* data, int size, int width, int height,
                      const char* /*source*/,
                      const MiniRtcNativeVideoFrame* native_frame) {
    if (shared->stopped.load(std::memory_order_acquire) ||
        shutting_down_.load(std::memory_order_acquire)) {
      return;
    }
    if (size == ScreenCapturer::kBackendReset) {
      if (!shared->backend_reset.exchange(true, std::memory_order_acq_rel)) {
        LOG_WARN(
            "RemoteApp: capturer signaled backend_reset for slot={} "
            "window_id={}",
            slot, window_id);
      }
      return;
    }
    if (!data && !native_frame) return;
    if (size <= 0 || width <= 0 || height <= 0) return;
    if (owner_.UsesHostMirror(remote_id)) return;
#if defined(_WIN32)
    if (owner_.DeferDisplayPublication()) return;
#endif
    const auto privacy_snap = owner_.privacy_.Snapshot();
    if (privacy_snap.remote_paused) return;

    shared->frame_delivered.store(true, std::memory_order_release);
    shared->frame_width.store(width, std::memory_order_relaxed);
    shared->frame_height.store(height, std::memory_order_relaxed);

    bool popup_changed = false;
    bool next_has_popup = false;
    int next_offset_x = 0;
    int next_offset_y = 0;
#if defined(_WIN32)
    {
      int32_t fl = 0;
      int32_t ft = 0;
      int32_t fw_bounds = 0;
      int32_t fh_bounds = 0;
      bool frame_has_popup = false;
      bool got_frame_bounds = false;
      if (const auto* wgc_ptr =
              shared->wgc_capturer.load(std::memory_order_acquire)) {
        got_frame_bounds = wgc_ptr->GetCurrentFrameBounds(
            &fl, &ft, &fw_bounds, &fh_bounds, &frame_has_popup);
      }
      if (got_frame_bounds) {
        shared->has_frame_bounds_reported.store(true, std::memory_order_release);
        const bool prev_popup =
            shared->has_popup.load(std::memory_order_acquire);
        RemoteAppRect refreshed_ext{};
        RemoteAppRect refreshed_raw{};
        bool have_refreshed = false;
        if (frame_has_popup && fw_bounds > 0 && fh_bounds > 0) {
          RemoteAppRect cached_main{};
          {
            std::lock_guard geom_lock(shared->geom_mutex);
            cached_main = shared->main_window_bounds;
          }
          if (!cached_main.valid() || !prev_popup || cached_main.left < fl ||
              cached_main.top < ft) {
            const HWND main_hwnd =
                reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
            have_refreshed = QueryWindowsWindowBounds(main_hwnd, &refreshed_ext,
                                                      &refreshed_raw);
          }
        }
        {
          std::lock_guard geom_lock(shared->geom_mutex);
          if (have_refreshed && refreshed_ext.valid()) {
            shared->main_window_bounds = refreshed_ext;
            shared->main_window_raw_bounds =
                refreshed_raw.valid() ? refreshed_raw : refreshed_ext;
            shared->UpdateDwmInsetsLocked(shared->main_window_raw_bounds,
                                          shared->main_window_bounds);
          }
          if (frame_has_popup && fw_bounds > 0 && fh_bounds > 0) {
            RemoteAppFrameGeometry popup_geom{};
            popup_geom.window_bounds = {fl, ft, fw_bounds, fh_bounds};
            popup_geom.encoded_width = width;
            popup_geom.encoded_height = height;
            popup_geom.scale_factor = 1.0;
            shared->geometry = popup_geom;
            next_has_popup = true;
            if (shared->main_window_bounds.valid()) {
              next_offset_x = static_cast<int>(std::clamp<int64_t>(
                  static_cast<int64_t>(shared->main_window_bounds.left) - fl, 0,
                  kMaxRemoteAppDimension));
              next_offset_y = static_cast<int>(std::clamp<int64_t>(
                  static_cast<int64_t>(shared->main_window_bounds.top) - ft, 0,
                  kMaxRemoteAppDimension));
            }
          } else {
            next_has_popup = false;
            next_offset_x = 0;
            next_offset_y = 0;
            if (fw_bounds > 0 && fh_bounds > 0) {
              const RemoteAppRect ext{fl, ft, fw_bounds, fh_bounds};
              RemoteAppRect raw = ext;
              if (shared->has_dwm_insets) {
                raw = {ext.left - shared->dwm_inset_left,
                       ext.top - shared->dwm_inset_top,
                       ext.width + shared->dwm_inset_left +
                           shared->dwm_inset_right,
                       ext.height + shared->dwm_inset_top +
                           shared->dwm_inset_bottom};
              }
              shared->main_window_bounds = ext;
              shared->main_window_raw_bounds = raw;
              shared->geometry =
                  MakeRemoteAppFrameGeometryWithDwm(raw, ext, width, height, 1.0);
            } else if (shared->main_window_bounds.valid()) {
              const RemoteAppRect raw = shared->main_window_raw_bounds.valid()
                                            ? shared->main_window_raw_bounds
                                            : shared->main_window_bounds;
              shared->geometry = MakeRemoteAppFrameGeometryWithDwm(
                  raw, shared->main_window_bounds, width, height, 1.0);
            } else {
              shared->geometry.encoded_width = width;
              shared->geometry.encoded_height = height;
            }
          }
        }
        const bool old_popup =
            shared->has_popup.exchange(next_has_popup, std::memory_order_acq_rel);
        const int old_ox = shared->frame_offset_x.exchange(
            next_offset_x, std::memory_order_acq_rel);
        const int old_oy = shared->frame_offset_y.exchange(
            next_offset_y, std::memory_order_acq_rel);
        popup_changed = (old_popup != next_has_popup || old_ox != next_offset_x ||
                         old_oy != next_offset_y);
      } else {
        std::lock_guard geom_lock(shared->geom_mutex);
        shared->geometry.encoded_width = width;
        shared->geometry.encoded_height = height;
      }
    }
#elif defined(__APPLE__)
    {
      int fl = 0;
      int ft = 0;
      int fw_bounds = 0;
      int fh_bounds = 0;
      bool frame_has_popup = false;
      const bool got_frame_bounds = GetCurrentMacRemoteAppFrameBounds(
          &fl, &ft, &fw_bounds, &fh_bounds, &frame_has_popup);
      if (got_frame_bounds) {
        shared->has_frame_bounds_reported.store(true, std::memory_order_release);
        const bool prev_popup =
            shared->has_popup.load(std::memory_order_acquire);
        RemoteAppWindowInfo refreshed_info{};
        bool have_refreshed = false;
        if (frame_has_popup && fw_bounds > 0 && fh_bounds > 0) {
          RemoteAppRect cached_main{};
          {
            std::lock_guard geom_lock(shared->geom_mutex);
            cached_main = shared->main_window_bounds;
          }
          if (!cached_main.valid() || !prev_popup || cached_main.left < fl ||
              cached_main.top < ft) {
            have_refreshed =
                QueryMacRemoteAppWindowInfo(window_id, &refreshed_info);
          }
        }
        {
          std::lock_guard geom_lock(shared->geom_mutex);
          if (have_refreshed && refreshed_info.width > 0 &&
              refreshed_info.height > 0) {
            shared->main_window_bounds = {refreshed_info.left,
                                          refreshed_info.top,
                                          refreshed_info.width,
                                          refreshed_info.height};
            shared->main_window_raw_bounds = shared->main_window_bounds;
          }
          double scale =
              (std::isfinite(shared->scale_factor) && shared->scale_factor > 0.0)
                  ? shared->scale_factor
                  : 1.0;
          if (scale <= 1.01 && fw_bounds > 0) {
            const double ratio =
                static_cast<double>(width) / static_cast<double>(fw_bounds);
            if (ratio > 1.25 && ratio <= 4.0) {
              scale = std::round(ratio * 2.0) / 2.0;
            }
          }
          if (frame_has_popup && fw_bounds > 0 && fh_bounds > 0) {
            RemoteAppFrameGeometry popup_geom{};
            popup_geom.window_bounds = {fl, ft, fw_bounds, fh_bounds};
            popup_geom.encoded_width = width;
            popup_geom.encoded_height = height;
            popup_geom.scale_factor = scale;
            shared->geometry = popup_geom;
            next_has_popup = true;
            if (shared->main_window_bounds.valid()) {
              const int64_t ox = static_cast<int64_t>(std::llround(
                  static_cast<double>(shared->main_window_bounds.left - fl) *
                  scale));
              const int64_t oy = static_cast<int64_t>(std::llround(
                  static_cast<double>(shared->main_window_bounds.top - ft) *
                  scale));
              next_offset_x = static_cast<int>(
                  std::clamp<int64_t>(ox, 0, kMaxRemoteAppDimension));
              next_offset_y = static_cast<int>(
                  std::clamp<int64_t>(oy, 0, kMaxRemoteAppDimension));
            }
          } else {
            next_has_popup = false;
            next_offset_x = 0;
            next_offset_y = 0;
            if (fw_bounds > 0 && fh_bounds > 0) {
              shared->main_window_bounds = {fl, ft, fw_bounds, fh_bounds};
              shared->main_window_raw_bounds = shared->main_window_bounds;
              shared->geometry.window_bounds = shared->main_window_bounds;
              shared->geometry.border_left = 0;
              shared->geometry.border_top = 0;
              shared->geometry.border_right = 0;
              shared->geometry.border_bottom = 0;
              shared->geometry.scale_factor = scale;
            } else if (shared->main_window_bounds.valid()) {
              shared->geometry.window_bounds = shared->main_window_bounds;
              shared->geometry.scale_factor = scale;
            }
            shared->geometry.encoded_width = width;
            shared->geometry.encoded_height = height;
          }
        }
        const bool old_popup =
            shared->has_popup.exchange(next_has_popup, std::memory_order_acq_rel);
        const int old_ox = shared->frame_offset_x.exchange(
            next_offset_x, std::memory_order_acq_rel);
        const int old_oy = shared->frame_offset_y.exchange(
            next_offset_y, std::memory_order_acq_rel);
        popup_changed = (old_popup != next_has_popup || old_ox != next_offset_x ||
                         old_oy != next_offset_y);
      } else {
        std::lock_guard geom_lock(shared->geom_mutex);
        shared->geometry.encoded_width = width;
        shared->geometry.encoded_height = height;
      }
    }
#else
    {
      std::lock_guard geom_lock(shared->geom_mutex);
      shared->geometry.encoded_width = width;
      shared->geometry.encoded_height = height;
    }
#endif

    if (popup_changed) {
      std::optional<RemoteAppState> immediate_state;
      bool updated_slot_state = false;
      {
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (lock.owns_lock()) {
          if (const auto it = host_sessions_.find(remote_id);
              it != host_sessions_.end() && it->second && !it->second->retired &&
              IsValidRemoteAppSlot(slot)) {
            auto& s = it->second->slots_[static_cast<std::size_t>(slot)];
            if (s.active && s.target_window_id == window_id &&
                !s.last_state.closed && !s.last_state.minimized) {
              updated_slot_state = true;
              if (s.last_state.has_popup != next_has_popup ||
                  s.last_state.frame_offset_x != next_offset_x ||
                  s.last_state.frame_offset_y != next_offset_y) {
                s.last_state.has_popup = next_has_popup;
                s.last_state.frame_offset_x = next_offset_x;
                s.last_state.frame_offset_y = next_offset_y;
                immediate_state = s.last_state;
              }
            }
          }
        }
      }
      if (!updated_slot_state) {
        shared->popup_state_dirty.store(true, std::memory_order_release);
      }
      if (immediate_state) {
        SendHostReply(remote_id, MakeWindowStateEvent(*immediate_state));
      }
    }

    const auto now = std::chrono::steady_clock::now();
    if (!owner_.preview_subscriptions_.ShouldSend(remote_id, now, wire_stream)) {
      return;
    }

    MiniRtcVideoFrame frame{};
    frame.data = reinterpret_cast<const char*>(data);
    frame.size = size;
    frame.width = width;
    frame.height = height;
    frame.native_frame = native_frame;

    const bool request_keyframe =
        shared->keyframe_pending.exchange(false, std::memory_order_acq_rel);
    owner_.WithController(
        remote_id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
          if (request_keyframe) {
            MiniRtcRequestVideoKeyFrame(peer, wire_stream.c_str());
          }
          frame.captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
          return PeerSendVideoFrameToPeer(peer, &frame, wire_stream.c_str(),
                                          wire.data(), wire.size());
        });
  };

  std::unique_ptr<ScreenCapturer> capturer;
  bool started = false;
#if defined(_WIN32)
  {
    const HWND hwnd =
        reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
    auto wgc = WgcPluginCapturer::CreateForWindow(hwnd, &shared->target_fps);
    if (!wgc) {
      LOG_WARN("RemoteApp: failed to create WGC window capturer for window_id={}",
               window_id);
    } else if (!wgc->SupportsWindowCapture()) {
      LOG_WARN("RemoteApp: WGC plugin does not support window capture");
      wgc->Destroy();
    } else {
      const bool use_software_device = ShouldUseSoftwareDeviceForRemoteAppWindow(
          hwnd, owner_.devices_.CaptureMethod());
      if (use_software_device) {
        if (wgc->SetSoftwareDevice(true)) {
          wgc->SetNativeOutput(false);
          LOG_INFO(
              "RemoteApp: configured WGC-WARP software device for privacy "
              "window_id={}",
              window_id);
        }
      } else {
        wgc->SetSoftwareDevice(false);
      }
      shared->wgc_capturer.store(wgc.get(), std::memory_order_release);
      const int init_ret = wgc->Init(target_fps, frame_cb);
      if (init_ret != 0) {
        LOG_WARN("RemoteApp: WGC Init failed for window_id={}, ret={}",
                 window_id, init_ret);
        shared->wgc_capturer.store(nullptr, std::memory_order_release);
        wgc->Destroy();
      } else {
        const int start_ret = wgc->Start(show_cursor);
        if (start_ret != 0) {
          LOG_WARN("RemoteApp: WGC Start failed for window_id={}, ret={}",
                   window_id, start_ret);
          shared->wgc_capturer.store(nullptr, std::memory_order_release);
          wgc->Destroy();
        } else {
          capturer = std::move(wgc);
          started = true;
        }
      }
    }
  }
#elif defined(__APPLE__)
  {
    auto sck = std::make_unique<ScreenCapturerSck>();
    const int target_ret = sck->SetTargetWindow(window_id);
    const int init_ret = target_ret == 0 ? sck->Init(target_fps, frame_cb) : -1;
    const int start_ret = init_ret == 0 ? sck->Start(show_cursor) : -1;
    if (target_ret == 0 && init_ret == 0 && start_ret == 0) {
      capturer = std::move(sck);
      started = true;
    } else {
      LOG_WARN(
          "RemoteApp: SCK start failed for window_id={}, target_ret={}, "
          "init_ret={}, start_ret={}",
          window_id, target_ret, init_ret, start_ret);
      sck->Destroy();
    }
  }
#elif defined(__linux__) && !defined(__OHOS__)
  if (!IsWaylandSession()) {
    auto x11 = std::make_unique<ScreenCapturerX11>();
    const int target_ret = x11->SetTargetWindow(window_id);
    const int init_ret = target_ret == 0 ? x11->Init(target_fps, frame_cb) : -1;
    const int start_ret = init_ret == 0 ? x11->Start(show_cursor) : -1;
    if (target_ret == 0 && init_ret == 0 && start_ret == 0) {
      capturer = std::move(x11);
      started = true;
    } else {
      LOG_WARN(
          "RemoteApp: X11 start failed for window_id={}, target_ret={}, "
          "init_ret={}, start_ret={}",
          window_id, target_ret, init_ret, start_ret);
      x11->Destroy();
    }
  }
#else
  (void)frame_cb;
  (void)show_cursor;
#endif

  if (!started || !capturer) {
    shared->stopped.store(true, std::memory_order_release);
    return false;
  }

  *out_capturer = std::move(capturer);
  *out_shared = std::move(shared);
  return true;
}

void RemoteAppRuntime::ExecuteListWindows(const std::string& remote_id,
                                          const RemoteAppMessage& request) {
  auto windows = EnumeratePlatformWindows(/*exclude_current_process=*/true);
  if (windows.size() > kMaxRemoteAppWindows) {
    windows.resize(kMaxRemoteAppWindows);
  }
  SendHostReply(remote_id,
                MakeWindowListResponse(std::move(windows), request.request_id,
                                       request.slot, true));
}

void RemoteAppRuntime::ExecuteSelectWindow(const std::string& remote_id,
                                           uint64_t epoch,
                                           const RemoteAppMessage& request) {
  const int target_slot = request.slot;
  if (!IsValidRemoteAppSlot(target_slot)) {
    RemoteAppState err_state{};
    err_state.active = false;
    err_state.slot = 0;
    err_state.window_id = request.window_id;
    err_state.reason = "unsupported_slot";
    SendHostReply(remote_id, MakeWindowStateEvent(err_state, request.request_id,
                                                  false, "unsupported_slot"));
    return;
  }

  // Prevent binding the same window_id to multiple slots: if already bound,
  // focus the existing slot and return its active state.
  {
    std::shared_ptr<HostSession> existing_session;
    int existing_slot = -1;
    uint32_t existing_pid = 0;
    bool existing_minimized = false;
    RemoteAppState existing_state{};
    {
      std::lock_guard lock(mutex_);
      if (const auto it = host_sessions_.find(remote_id);
          it != host_sessions_.end() && it->second && !it->second->retired) {
        existing_slot = it->second->FindSlotByWindowId(request.window_id);
        if (existing_slot >= 0) {
          existing_session = it->second;
          auto& s = existing_session->slots_[static_cast<std::size_t>(existing_slot)];
          existing_pid = s.target_pid;
          existing_minimized = s.last_state.minimized;
          existing_state = s.last_state;
          existing_state.slot = existing_slot;
          existing_session->focused_slot = existing_slot;
          if (s.shared) {
            s.shared->keyframe_pending.store(true, std::memory_order_release);
          }
        }
      }
    }
    if (existing_session && existing_slot >= 0) {
      if (existing_minimized) {
        RestorePlatformWindow(request.window_id, existing_pid);
        existing_state.minimized = false;
      }
      ActivatePlatformWindow(request.window_id, existing_pid);
      UpdateSessionSlotFrameRates(remote_id, existing_session);
      LOG_INFO(
          "RemoteApp: window_id={} already active in slot={} (requested "
          "slot={}), focusing existing slot",
          request.window_id, existing_slot, target_slot);
      SendHostReply(remote_id,
                    MakeWindowStateEvent(existing_state, request.request_id,
                                         true));
      return;
    }
  }

  const auto allowed =
      EnumeratePlatformWindows(/*exclude_current_process=*/true);
  if (!ValidateRemoteAppTargetWindowId(request.window_id, allowed)) {
    LOG_WARN("RemoteApp: select window rejected, slot={} window_id={} not found",
             target_slot, request.window_id);
    RemoteAppState err_state{};
    err_state.active = false;
    err_state.slot = target_slot;
    err_state.window_id = request.window_id;
    err_state.reason = "window_not_found";
    SendHostReply(remote_id, MakeWindowStateEvent(err_state, request.request_id,
                                                  false, "window_not_found"));
    return;
  }

  RemoteAppWindowInfo target_info{};
  bool found_info = false;
  for (const auto& win : allowed) {
    if (win.window_id == request.window_id) {
      target_info = win;
      found_info = true;
      break;
    }
  }
  if (!found_info && !QueryPlatformWindowInfo(request.window_id, &target_info)) {
    LOG_WARN(
        "RemoteApp: select window rejected, slot={} window_id={} unavailable",
        target_slot, request.window_id);
    RemoteAppState err_state{};
    err_state.active = false;
    err_state.slot = target_slot;
    err_state.window_id = request.window_id;
    err_state.reason = "window_not_found";
    SendHostReply(remote_id, MakeWindowStateEvent(err_state, request.request_id,
                                                  false, "window_not_found"));
    return;
  }

  if (target_info.minimized) {
    RestorePlatformWindow(request.window_id, target_info.pid);
  }
  ActivatePlatformWindow(request.window_id, target_info.pid);

  // Stop any previous window capturer in this slot only, outside the lock.
  std::unique_ptr<ScreenCapturer> old_capturer;
  std::shared_ptr<CaptureShared> old_shared;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second) {
      auto& slot = it->second->slots_[static_cast<std::size_t>(target_slot)];
      old_capturer = std::move(slot.capturer);
      old_shared = std::move(slot.shared);
      slot.ClearState(target_slot);
    }
  }
  DestroyCapturerOutsideLock(std::move(old_capturer), std::move(old_shared));

  const int base_fps = (std::clamp)(
      owner_.preview_subscriptions_.CaptureFrameRate({remote_id}), 15, 144);
  const bool show_cursor = PrivacySessionPolicy::IsWebController(remote_id);

  LOG_INFO(
      "RemoteApp: selecting slot={} stream={} window_id={} app='{}' "
      "bounds=({},{},{}x{}) minimized={} fps={}",
      target_slot, MakeRemoteAppStreamId(target_slot), request.window_id,
      target_info.app_name, target_info.left, target_info.top,
      target_info.width, target_info.height, target_info.minimized, base_fps);

  std::unique_ptr<ScreenCapturer> capturer;
  std::shared_ptr<CaptureShared> shared;
  const bool started = StartWindowCapturer(
      remote_id, target_slot, request.window_id,
      BuildInitialGeometry(target_info), base_fps, show_cursor, &capturer,
      &shared);

  if (!started || !capturer || !shared) {
    LOG_WARN(
        "RemoteApp: capture start failed for slot={} window_id={} app='{}'",
        target_slot, request.window_id, target_info.app_name);
    bool any_remaining = false;
    bool keep_suppressing = false;
    {
      std::lock_guard lock(mutex_);
      if (const auto it = host_sessions_.find(remote_id);
          it != host_sessions_.end() && it->second) {
        any_remaining = it->second->HasAnyActiveSlot();
        keep_suppressing = any_remaining || it->second->remote_app_only;
      }
    }
    if (!any_remaining) {
      SetControllerDesktopSuppression(remote_id, keep_suppressing, false,
                                      false);
      if (!keep_suppressing) {
        owner_.devices_.RequestDesktopKeyframe();
      }
    }
    RemoteAppState err_state{};
    err_state.active = false;
    err_state.slot = target_slot;
    err_state.window_id = request.window_id;
    err_state.reason = "capture_start_failed";
    SendHostReply(remote_id,
                  MakeWindowStateEvent(err_state, request.request_id, false,
                                       "capture_start_failed"));
    return;
  }

  // Verify the controller did not disconnect while the capturer started.
  bool still_same_connection = false;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    const auto status_it = owner_.connection_status_.find(remote_id);
    const auto epoch_it = owner_.controller_connection_epochs_.find(remote_id);
    still_same_connection =
        status_it != owner_.connection_status_.end() &&
        status_it->second == MiniRtcConnectionConnected &&
        epoch_it != owner_.controller_connection_epochs_.end() &&
        epoch_it->second == epoch;
  }
  if (!still_same_connection || shutting_down_.load(std::memory_order_acquire)) {
    DestroyCapturerOutsideLock(std::move(capturer), std::move(shared));
    return;
  }

  RemoteAppState active_state{};
  active_state.active = true;
  active_state.slot = target_slot;
  active_state.window_id = request.window_id;
  active_state.title = target_info.title;
  active_state.app_name = target_info.app_name;
  active_state.left = target_info.left;
  active_state.top = target_info.top;
  active_state.width = target_info.width;
  active_state.height = target_info.height;
  active_state.minimized = false;
  active_state.maximized = target_info.maximized;
  active_state.closed = false;

  std::shared_ptr<HostSession> session_ref;
  {
    std::lock_guard lock(mutex_);
    auto& session = host_sessions_[remote_id];
    if (!session) {
      session = std::make_shared<HostSession>();
      session->remote_id = remote_id;
    }
    session->connection_epoch = epoch;
    session->retired = false;
    session->focused_slot = target_slot;
    auto& slot = session->slots_[static_cast<std::size_t>(target_slot)];
    slot.active = true;
    slot.rebuild_pending = false;
    slot.backend_reset_retries = 0;
    slot.target_window_id = request.window_id;
    slot.target_pid = target_info.pid;
    slot.last_state = active_state;
    slot.drag_anchor.Reset();
    slot.shared = std::move(shared);
    slot.capturer = std::move(capturer);
    slot.last_poll = std::chrono::steady_clock::now();
    slot.last_activate = slot.last_poll;
    session_ref = session;
  }

  UpdateSessionSlotFrameRates(remote_id, session_ref);
  SetControllerDesktopSuppression(
      remote_id, /*suppress_desktop=*/true, /*remote_app_active=*/true,
      /*reset_main_slot_to_primary=*/target_slot == 0);
  LOG_INFO("RemoteApp: capture started for slot={} window_id={} app='{}'",
           target_slot, request.window_id, target_info.app_name);
  SendHostReply(remote_id,
                MakeWindowStateEvent(active_state, request.request_id, true));
}

void RemoteAppRuntime::ExecuteExitRemoteApp(const std::string& remote_id,
                                            const RemoteAppMessage& request) {
  std::vector<
      std::pair<std::unique_ptr<ScreenCapturer>, std::shared_ptr<CaptureShared>>>
      to_destroy;
  std::vector<int> exited_slots;
  std::shared_ptr<HostSession> remaining_session;
  bool any_remaining_active = false;

  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second) {
      auto& session = *it->second;
      if (request.exit_all) {
        for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
          auto& slot = session.slots_[static_cast<std::size_t>(i)];
          if (slot.active || slot.capturer || slot.shared) {
            exited_slots.push_back(i);
          }
        }
        session.CollectCapturersLocked(&to_destroy);
        session.remote_app_only = false;
        session.focused_slot = 0;
      } else {
        const int target_slot = request.slot;
        if (IsValidRemoteAppSlot(target_slot)) {
          auto& slot = session.slots_[static_cast<std::size_t>(target_slot)];
          if (slot.shared) {
            slot.shared->stopped.store(true, std::memory_order_release);
          }
          if (slot.capturer || slot.shared) {
            to_destroy.emplace_back(std::move(slot.capturer),
                                    std::move(slot.shared));
          }
          slot.ClearState(target_slot);
          exited_slots.push_back(target_slot);
        }
        any_remaining_active = session.HasAnyActiveSlot();
        if (any_remaining_active) {
          if (!IsValidRemoteAppSlot(session.focused_slot) ||
              !session.slots_[static_cast<std::size_t>(session.focused_slot)]
                   .active) {
            const int next_focus = session.FirstActiveSlot();
            if (next_focus >= 0) session.focused_slot = next_focus;
          }
          remaining_session = it->second;
        } else {
          session.remote_app_only = false;
          session.focused_slot = 0;
        }
      }
    }
  }

  LOG_INFO(
      "RemoteApp: exiting slot={} exit_all={} remaining_active={} "
      "destroying_capturers={}",
      request.slot, request.exit_all, any_remaining_active, to_destroy.size());

  // Closing any slot only stops capture/encoding and never kills the remote app.
  for (auto& [capturer, shared] : to_destroy) {
    DestroyCapturerOutsideLock(std::move(capturer), std::move(shared));
  }

  if (any_remaining_active) {
    UpdateSessionSlotFrameRates(remote_id, remaining_session);
    SetControllerDesktopSuppression(remote_id, /*suppress_desktop=*/true,
                                    /*remote_app_active=*/true,
                                    /*reset_main_slot_to_primary=*/false);
  } else {
    SetControllerDesktopSuppression(remote_id, /*suppress_desktop=*/false,
                                    /*remote_app_active=*/false,
                                    /*reset_main_slot_to_primary=*/false);
    {
      std::unique_lock lock(owner_.connection_status_mutex_);
      owner_.privacy_sessions_.SetRemoteAppOnly(remote_id, false);
    }

    // All RemoteApp slots exited: recover full desktop cleanly with a Display1 IDR.
    const std::string stream = MakeDisplayStreamId(0);
    owner_.WithController(remote_id, [&](MiniRtcPeerPtr* peer, const std::string&) {
      return MiniRtcRequestVideoKeyFrame(peer, stream.c_str());
    });
    owner_.devices_.RequestDesktopKeyframe();
  }

  if (exited_slots.empty()) {
    exited_slots.push_back(IsValidRemoteAppSlot(request.slot) ? request.slot : 0);
  }
  for (std::size_t i = 0; i < exited_slots.size(); ++i) {
    RemoteAppState exited{};
    exited.active = false;
    exited.slot = exited_slots[i];
    exited.window_id = 0;
    exited.reason = "exited";
    const uint32_t reply_req_id =
        (exited.slot == request.slot || i == 0) ? request.request_id : 0;
    SendHostReply(remote_id, MakeWindowStateEvent(exited, reply_req_id, true));
  }
}

void RemoteAppRuntime::ExecuteWindowControl(const std::string& remote_id,
                                            const RemoteAppMessage& request) {
  int resolved_slot = request.slot;
  uint64_t active_window_id = 0;
  uint32_t pid_hint = 0;
  RemoteAppState current_state{};
  current_state.slot = IsValidRemoteAppSlot(resolved_slot) ? resolved_slot : 0;
  std::shared_ptr<HostSession> session_ref;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second && !it->second->retired) {
      session_ref = it->second;
      const int by_id = session_ref->FindSlotByWindowId(request.window_id);
      if (by_id >= 0) {
        resolved_slot = by_id;
      }
      if (IsValidRemoteAppSlot(resolved_slot)) {
        const auto& s =
            session_ref->slots_[static_cast<std::size_t>(resolved_slot)];
        active_window_id = s.target_window_id;
        pid_hint = s.target_pid;
        current_state = s.last_state;
        current_state.slot = resolved_slot;
      }
    }
  }

  const auto allowed =
      EnumeratePlatformWindows(/*exclude_current_process=*/true);
  if (!ValidateRemoteAppTargetWindowId(request.window_id, allowed,
                                       active_window_id)) {
    current_state.reason = "window_not_found";
    SendHostReply(remote_id,
                  MakeWindowStateEvent(current_state, request.request_id, false,
                                       "window_not_found"));
    return;
  }

  for (const auto& win : allowed) {
    if (win.window_id == request.window_id) {
      pid_hint = win.pid;
      break;
    }
  }

  bool ok = false;
  const char* error_code = "window_action_failed";
  if (request.action == RemoteAppAction::RestoreWindow) {
    ok = RestorePlatformWindow(request.window_id, pid_hint);
    if (ok) ActivatePlatformWindow(request.window_id, pid_hint);
    error_code = "restore_failed";
  } else if (request.action == RemoteAppAction::MaximizeWindow) {
    ok = MaximizePlatformWindow(request.window_id, pid_hint);
    if (ok) ActivatePlatformWindow(request.window_id, pid_hint);
    error_code = "maximize_failed";
  } else if (request.action == RemoteAppAction::FocusWindow) {
    ok = ActivatePlatformWindow(request.window_id, pid_hint);
    error_code = "focus_failed";
  } else if (request.action == RemoteAppAction::CloseWindow) {
    ok = ClosePlatformWindow(request.window_id, pid_hint);
    error_code = "close_failed";
  }

  if (ok && session_ref && IsValidRemoteAppSlot(resolved_slot) &&
      request.window_id == active_window_id &&
      (request.action == RemoteAppAction::RestoreWindow ||
       request.action == RemoteAppAction::MaximizeWindow ||
       request.action == RemoteAppAction::FocusWindow)) {
    {
      std::lock_guard lock(mutex_);
      if (!session_ref->retired) {
        auto& s = session_ref->slots_[static_cast<std::size_t>(resolved_slot)];
        if (s.active && s.target_window_id == request.window_id) {
          session_ref->focused_slot = resolved_slot;
          if (request.action == RemoteAppAction::RestoreWindow) {
            s.last_state.minimized = false;
            s.last_state.maximized = false;
            s.last_poll = {};
            current_state.minimized = false;
            current_state.maximized = false;
          } else if (request.action == RemoteAppAction::MaximizeWindow) {
            s.last_state.minimized = false;
            s.last_state.maximized = true;
            s.last_poll = {};
            current_state.minimized = false;
            current_state.maximized = true;
          }
          if (s.shared) {
            s.shared->keyframe_pending.store(true, std::memory_order_release);
          }
        }
      }
    }
    UpdateSessionSlotFrameRates(remote_id, session_ref);
  }
  SendHostReply(remote_id,
                MakeWindowStateEvent(current_state, request.request_id, ok,
                                     ok ? std::string{} : error_code));
}

void RemoteAppRuntime::ExecuteResizeWindow(const std::string& remote_id,
                                           const RemoteAppMessage& request) {
  const int target_slot = request.slot;
  uint64_t bound_window_id = 0;
  uint32_t pid_hint = 0;
  bool minimized = false;
  bool closed = false;
  RemoteAppState current_state{};
  current_state.slot = IsValidRemoteAppSlot(target_slot) ? target_slot : 0;
  std::shared_ptr<HostSession> session_ref;

  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second && !it->second->retired &&
        IsValidRemoteAppSlot(target_slot)) {
      session_ref = it->second;
      const auto& s =
          session_ref->slots_[static_cast<std::size_t>(target_slot)];
      if (s.active && s.target_window_id == request.window_id) {
        bound_window_id = s.target_window_id;
        pid_hint = s.target_pid;
        minimized = s.last_state.minimized;
        closed = s.last_state.closed;
        current_state = s.last_state;
        current_state.slot = target_slot;
      }
    }
  }

  if (bound_window_id == 0) {
    current_state.reason = "window_not_found";
    SendHostReply(remote_id,
                  MakeWindowStateEvent(current_state, request.request_id, false,
                                       "window_not_found"));
    return;
  }
  if (minimized || closed) {
    current_state.reason = "window_not_resizable";
    SendHostReply(remote_id,
                  MakeWindowStateEvent(current_state, request.request_id, false,
                                       "window_not_resizable"));
    return;
  }

  RemoteAppRect updated_ext{};
  RemoteAppRect updated_raw{};
  const bool resized =
      ResizePlatformWindow(bound_window_id, pid_hint, request.width,
                           request.height, &updated_ext, &updated_raw);
  if (!resized) {
    current_state.reason = "resize_failed";
    SendHostReply(remote_id,
                  MakeWindowStateEvent(current_state, request.request_id, false,
                                       "resize_failed"));
    return;
  }

  if (updated_ext.valid()) {
    current_state.left = updated_ext.left;
    current_state.top = updated_ext.top;
    current_state.width = updated_ext.width;
    current_state.height = updated_ext.height;
  }
  current_state.reason.clear();

  {
    std::lock_guard lock(mutex_);
    if (session_ref && !session_ref->retired) {
      auto& s = session_ref->slots_[static_cast<std::size_t>(target_slot)];
      if (s.active && s.target_window_id == bound_window_id) {
        s.last_state = current_state;
        s.last_remote_resize = std::chrono::steady_clock::now();
        if (s.shared && updated_ext.valid()) {
          std::lock_guard geom_lock(s.shared->geom_mutex);
          s.shared->main_window_bounds = updated_ext;
          s.shared->main_window_raw_bounds =
              updated_raw.valid() ? updated_raw : updated_ext;
          s.shared->UpdateDwmInsetsLocked(s.shared->main_window_raw_bounds,
                                          s.shared->main_window_bounds);
          if (!s.shared->has_popup.load(std::memory_order_acquire)) {
            const int fw = s.shared->frame_width.load(std::memory_order_relaxed);
            const int fh = s.shared->frame_height.load(std::memory_order_relaxed);
#if defined(_WIN32)
            s.shared->geometry = MakeRemoteAppFrameGeometryWithDwm(
                updated_raw.valid() ? updated_raw : updated_ext, updated_ext, fw,
                fh, 1.0);
#else
            s.shared->geometry.window_bounds = updated_ext;
            s.shared->geometry.encoded_width = fw;
            s.shared->geometry.encoded_height = fh;
#endif
          }
        }
      }
    }
  }

  SendHostReply(remote_id,
                MakeWindowStateEvent(current_state, request.request_id, true));
}

void RemoteAppRuntime::ExecuteHostCommand(const PendingCommand& command) {
  auto events = command.source.lock();
  if (!events) return;

  bool view_only = false;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(command.remote_id);
        it != host_sessions_.end() && it->second) {
      view_only = it->second->view_only;
    }
  }

  // Re-verify admission and connection epoch right before executing OS actions.
  bool epoch_matches = false;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    const auto status_it = owner_.connection_status_.find(command.remote_id);
    const auto epoch_it =
        owner_.controller_connection_epochs_.find(command.remote_id);
    epoch_matches =
        status_it != owner_.connection_status_.end() &&
        status_it->second == MiniRtcConnectionConnected &&
        epoch_it != owner_.controller_connection_epochs_.end() &&
        epoch_it->second == command.connection_epoch;
  }
  if (!epoch_matches) return;

  const auto ctx =
      BuildAccessContext(command.remote_id, events.get(), view_only);
  const auto decision = EvaluateRemoteAppPolicy(ctx, command.message);
  if (!decision.allowed) {
    if (decision.should_reply_error) {
      if (command.message.action == RemoteAppAction::ListWindows) {
        SendHostReply(command.remote_id,
                      MakeWindowListResponse({}, command.message.request_id,
                                             command.message.slot, false,
                                             decision.reason));
      } else {
        RemoteAppState state{};
        state.active = false;
        state.slot = IsValidRemoteAppSlot(command.message.slot)
                         ? command.message.slot
                         : 0;
        state.reason = decision.reason;
        SendHostReply(command.remote_id,
                      MakeWindowStateEvent(state, command.message.request_id,
                                           false, decision.reason));
      }
    }
    return;
  }

  switch (command.message.action) {
    case RemoteAppAction::ListWindows:
      ExecuteListWindows(command.remote_id, command.message);
      break;
    case RemoteAppAction::SelectWindow:
      ExecuteSelectWindow(command.remote_id, command.connection_epoch,
                          command.message);
      break;
    case RemoteAppAction::ExitRemoteApp:
      ExecuteExitRemoteApp(command.remote_id, command.message);
      break;
    case RemoteAppAction::RestoreWindow:
    case RemoteAppAction::MaximizeWindow:
    case RemoteAppAction::FocusWindow:
    case RemoteAppAction::CloseWindow:
      ExecuteWindowControl(command.remote_id, command.message);
      break;
    case RemoteAppAction::ResizeWindow:
      ExecuteResizeWindow(command.remote_id, command.message);
      break;
    default:
      break;
  }
}

void RemoteAppRuntime::TickHost() {
  if (shutting_down_.load(std::memory_order_acquire)) return;

  // 1. Drain retired sessions and reconcile against currently connected peers.
  std::vector<
      std::pair<std::unique_ptr<ScreenCapturer>, std::shared_ptr<CaptureShared>>>
      to_destroy;
  std::deque<PendingCommand> commands;
  {
    std::unordered_map<std::string, uint64_t> connected_epochs;
    {
      std::shared_lock lock(owner_.connection_status_mutex_);
      for (const auto& [id, status] : owner_.connection_status_) {
        if (status != MiniRtcConnectionConnected) continue;
        if (const auto ep = owner_.controller_connection_epochs_.find(id);
            ep != owner_.controller_connection_epochs_.end()) {
          connected_epochs.emplace(id, ep->second);
        }
      }
    }

    std::vector<std::shared_ptr<HostSession>> retired;
    std::lock_guard lock(mutex_);
    retired.swap(retired_sessions_);
    commands.swap(pending_commands_);
    for (auto& old_session : retired) {
      if (old_session) {
        old_session->CollectCapturersLocked(&to_destroy);
      }
    }
    for (auto it = host_sessions_.begin(); it != host_sessions_.end();) {
      auto& session = it->second;
      const auto conn_it = connected_epochs.find(it->first);
      const bool disconnected =
          !session || session->retired || conn_it == connected_epochs.end() ||
          (session->connection_epoch != 0 &&
           conn_it->second != session->connection_epoch);
      if (disconnected) {
        if (session) {
          session->CollectCapturersLocked(&to_destroy);
        }
        it = host_sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& [capturer, shared] : to_destroy) {
    DestroyCapturerOutsideLock(std::move(capturer), std::move(shared));
  }
  to_destroy.clear();

  // 2. Execute queued controller commands on the GUI/device thread.
  for (const auto& command : commands) {
    ExecuteHostCommand(command);
  }

  // 3. Periodically poll active RemoteApp slots for geometry/minimize/close
  //    changes and enforce screen-lock / privacy-pause guards.
  const auto now = std::chrono::steady_clock::now();
  std::vector<std::string> active_ids;
  {
    std::lock_guard lock(mutex_);
    for (const auto& [id, session] : host_sessions_) {
      if (!session || session->retired || !session->HasAnyActiveSlot()) continue;
      bool any_due = false;
      for (const auto& slot : session->slots_) {
        const bool popup_dirty =
            slot.shared &&
            slot.shared->popup_state_dirty.load(std::memory_order_acquire);
        if (slot.active &&
            (popup_dirty || now - slot.last_poll >= kHostStatePollInterval)) {
          any_due = true;
          break;
        }
      }
      if (any_due) {
        active_ids.push_back(id);
      }
    }
  }
  if (active_ids.empty()) return;

  const bool screen_locked = IsHostScreenLocked();
  const auto privacy_snap = owner_.privacy_.Snapshot();
  const bool privacy_blocked = privacy_snap.remote_paused;

  for (const auto& id : active_ids) {
    if (screen_locked) {
      std::vector<std::pair<std::unique_ptr<ScreenCapturer>,
                            std::shared_ptr<CaptureShared>>>
          locked_destroy;
      std::vector<std::pair<int, uint64_t>> locked_slots;
      bool keep_suppressing = false;
      {
        std::lock_guard lock(mutex_);
        const auto it = host_sessions_.find(id);
        if (it == host_sessions_.end() || !it->second ||
            !it->second->HasAnyActiveSlot()) {
          continue;
        }
        keep_suppressing = it->second->remote_app_only;
        for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
          const auto& slot = it->second->slots_[static_cast<std::size_t>(i)];
          if (slot.active) {
            locked_slots.emplace_back(i, slot.target_window_id);
          }
        }
        it->second->CollectCapturersLocked(&locked_destroy);
      }
      for (auto& [capturer, shared] : locked_destroy) {
        DestroyCapturerOutsideLock(std::move(capturer), std::move(shared));
      }
      SetControllerDesktopSuppression(id, keep_suppressing, false, false);
      for (const auto& [slot_idx, old_window_id] : locked_slots) {
        RemoteAppState locked_state{};
        locked_state.active = false;
        locked_state.slot = slot_idx;
        locked_state.window_id = old_window_id;
        locked_state.reason = "screen_locked";
        SendHostReply(id, MakeWindowStateEvent(locked_state));
      }
      continue;
    }

    std::shared_ptr<HostSession> session;
    {
      std::lock_guard lock(mutex_);
      const auto it = host_sessions_.find(id);
      if (it == host_sessions_.end() || !it->second || it->second->retired ||
          !it->second->HasAnyActiveSlot()) {
        continue;
      }
      session = it->second;
    }

    if (privacy_blocked) continue;

    // Dynamically adjust focused/unfocused slot frame rates.
    UpdateSessionSlotFrameRates(id, session);
    const int base_fps = (std::clamp)(
        owner_.preview_subscriptions_.CaptureFrameRate({id}), 15, 144);

    for (int slot_idx = 0; slot_idx < kMaxRemoteAppSlots; ++slot_idx) {
      ScreenCapturer* capturer_ptr = nullptr;
      std::shared_ptr<CaptureShared> shared_snapshot;
      uint64_t target_window_id = 0;
      uint64_t session_epoch = 0;
      int retries_snapshot = 0;
      bool rebuild_pending = false;
      bool is_focused_slot = false;
      int active_slot_count = 0;
      RemoteAppState last_state_snapshot{};

      {
        std::lock_guard lock(mutex_);
        const auto it = host_sessions_.find(id);
        if (it == host_sessions_.end() || it->second != session ||
            session->retired) {
          break;
        }
        auto& slot = session->slots_[static_cast<std::size_t>(slot_idx)];
        const bool popup_dirty =
            slot.shared &&
            slot.shared->popup_state_dirty.load(std::memory_order_acquire);
        if (!slot.active ||
            (!popup_dirty && now - slot.last_poll < kHostStatePollInterval)) {
          continue;
        }
        slot.last_poll = now;
        capturer_ptr = slot.capturer.get();
        shared_snapshot = slot.shared;
        target_window_id = slot.target_window_id;
        session_epoch = session->connection_epoch;
        retries_snapshot = slot.backend_reset_retries;
        rebuild_pending = slot.rebuild_pending;
        is_focused_slot = (session->focused_slot == slot_idx);
        active_slot_count = session->ActiveSlotCount();
        last_state_snapshot = slot.last_state;
      }

      const int desired_fps = ComputeRemoteAppSlotTargetFps(
          base_fps, is_focused_slot, active_slot_count);

      const bool backend_reset =
          rebuild_pending ||
          (shared_snapshot &&
           shared_snapshot->backend_reset.load(std::memory_order_acquire));
      const bool frame_delivered =
          shared_snapshot &&
          shared_snapshot->frame_delivered.load(std::memory_order_acquire);
      const int fw =
          shared_snapshot
              ? shared_snapshot->frame_width.load(std::memory_order_relaxed)
              : 0;
      const int fh =
          shared_snapshot
              ? shared_snapshot->frame_height.load(std::memory_order_relaxed)
              : 0;

      PolledWindowSnapshot polled = PollCapturerWindowState(
          capturer_ptr, target_window_id, fw, fh, last_state_snapshot);
      if (backend_reset && !polled.closed) {
        RemoteAppWindowInfo probe_info{};
        if (!QueryPlatformWindowInfo(target_window_id, &probe_info)) {
          polled.valid = true;
          polled.closed = true;
        }
      }
      if (!polled.valid) continue;

      if (!polled.closed && !backend_reset && frame_delivered &&
          retries_snapshot > 0) {
        std::lock_guard lock(mutex_);
        if (!session->retired) {
          auto& slot = session->slots_[static_cast<std::size_t>(slot_idx)];
          if (slot.active && slot.target_window_id == target_window_id) {
            slot.backend_reset_retries = 0;
          }
        }
        retries_snapshot = 0;
      }

      const auto finish_slot = [&](bool is_window_closed,
                                   const char* reason_code,
                                   bool accepted_event,
                                   const char* error_code) {
        std::unique_ptr<ScreenCapturer> old_capturer;
        std::shared_ptr<CaptureShared> old_shared;
        bool any_remaining = false;
        bool keep_suppressing = false;
        uint64_t ended_id = 0;
        std::string ended_title;
        std::string ended_app;
        int retries_used = 0;
        {
          std::lock_guard lock(mutex_);
          const auto it = host_sessions_.find(id);
          if (it == host_sessions_.end() || it->second != session) return;
          auto& slot = session->slots_[static_cast<std::size_t>(slot_idx)];
          if (!slot.active) return;
          ended_id = slot.target_window_id;
          ended_title = slot.last_state.title;
          ended_app = slot.last_state.app_name;
          retries_used = slot.backend_reset_retries;
          old_capturer = std::move(slot.capturer);
          old_shared = std::move(slot.shared);
          slot.ClearState(slot_idx);
          any_remaining = session->HasAnyActiveSlot();
          if (any_remaining && session->focused_slot == slot_idx) {
            const int fallback = session->FirstActiveSlot();
            if (fallback >= 0) session->focused_slot = fallback;
          }
          keep_suppressing = any_remaining || session->remote_app_only;
        }
        if (is_window_closed) {
          LOG_INFO(
              "RemoteApp: slot={} target window closed window_id={} app='{}' "
              "backend_reset={} remaining_active={}",
              slot_idx, ended_id, ended_app, backend_reset, any_remaining);
        } else {
          (void)retries_used;
          LOG_WARN(
              "RemoteApp: slot={} capture failed for alive window_id={} "
              "app='{}' after {} retries; reporting {}",
              slot_idx, ended_id, ended_app, retries_used, reason_code);
        }
        DestroyCapturerOutsideLock(std::move(old_capturer),
                                   std::move(old_shared));
        if (any_remaining) {
          UpdateSessionSlotFrameRates(id, session);
        } else {
          SetControllerDesktopSuppression(id, keep_suppressing, false, false);
          if (!keep_suppressing) {
            const std::string stream = MakeDisplayStreamId(0);
            owner_.WithController(
                id, [&](MiniRtcPeerPtr* peer, const std::string&) {
                  return MiniRtcRequestVideoKeyFrame(peer, stream.c_str());
                });
            owner_.devices_.RequestDesktopKeyframe();
          }
        }
        RemoteAppState end_state{};
        end_state.active = false;
        end_state.slot = slot_idx;
        end_state.window_id = ended_id;
        end_state.title = std::move(ended_title);
        end_state.app_name = std::move(ended_app);
        end_state.closed = is_window_closed;
        end_state.minimized = false;
        end_state.maximized = false;
        end_state.reason = reason_code;
        SendHostReply(id, MakeWindowStateEvent(end_state, /*request_id=*/0,
                                               accepted_event, error_code));
      };

      const auto action = DecideRemoteAppBackendResetAction(
          polled.closed, backend_reset, retries_snapshot);

      if (action == RemoteAppBackendResetAction::ReportWindowClosed) {
        finish_slot(/*is_window_closed=*/true, "window_closed",
                    /*accepted_event=*/true, "");
        continue;
      }

      if (action == RemoteAppBackendResetAction::RetryCaptureRebuild) {
        const int attempt = retries_snapshot + 1;
        const std::string retry_app = last_state_snapshot.app_name;
        RemoteAppFrameGeometry initial_geom = polled.geometry;
        if (!initial_geom.window_bounds.valid() && shared_snapshot) {
          std::lock_guard geom_lock(shared_snapshot->geom_mutex);
          initial_geom = shared_snapshot->geometry;
        }

        LOG_WARN(
            "RemoteApp: backend_reset on slot={} alive window_id={} app='{}', "
            "rebuilding capturer attempt {}/{}",
            slot_idx, target_window_id, retry_app, attempt,
            kMaxRemoteAppBackendResetRetries);

        std::unique_ptr<ScreenCapturer> old_capturer;
        std::shared_ptr<CaptureShared> old_shared;
        bool still_active = false;
        {
          std::lock_guard lock(mutex_);
          const auto it = host_sessions_.find(id);
          if (it != host_sessions_.end() && it->second == session &&
              !session->retired) {
            auto& slot = session->slots_[static_cast<std::size_t>(slot_idx)];
            if (slot.active && slot.target_window_id == target_window_id) {
              still_active = true;
              slot.backend_reset_retries = attempt;
              slot.rebuild_pending = false;
              old_capturer = std::move(slot.capturer);
              old_shared = std::move(slot.shared);
            }
          }
        }
        if (!still_active) continue;
        DestroyCapturerOutsideLock(std::move(old_capturer),
                                   std::move(old_shared));

        const bool show_cursor = PrivacySessionPolicy::IsWebController(id);
        std::unique_ptr<ScreenCapturer> new_capturer;
        std::shared_ptr<CaptureShared> new_shared;
        const bool rebuilt = StartWindowCapturer(
            id, slot_idx, target_window_id, initial_geom, desired_fps,
            show_cursor, &new_capturer, &new_shared);

        bool still_same_connection = false;
        {
          std::shared_lock lock(owner_.connection_status_mutex_);
          const auto status_it = owner_.connection_status_.find(id);
          const auto epoch_it = owner_.controller_connection_epochs_.find(id);
          still_same_connection =
              status_it != owner_.connection_status_.end() &&
              status_it->second == MiniRtcConnectionConnected &&
              epoch_it != owner_.controller_connection_epochs_.end() &&
              epoch_it->second == session_epoch;
        }
        if (!still_same_connection ||
            shutting_down_.load(std::memory_order_acquire)) {
          DestroyCapturerOutsideLock(std::move(new_capturer),
                                     std::move(new_shared));
          continue;
        }

        if (rebuilt && new_capturer && new_shared) {
          bool installed = false;
          {
            std::lock_guard lock(mutex_);
            const auto it = host_sessions_.find(id);
            if (it != host_sessions_.end() && it->second == session &&
                !session->retired) {
              auto& slot = session->slots_[static_cast<std::size_t>(slot_idx)];
              if (slot.active && slot.target_window_id == target_window_id) {
                slot.capturer = std::move(new_capturer);
                slot.shared = std::move(new_shared);
                slot.rebuild_pending = false;
                slot.last_poll = std::chrono::steady_clock::now();
                installed = true;
              }
            }
          }
          if (!installed) {
            DestroyCapturerOutsideLock(std::move(new_capturer),
                                       std::move(new_shared));
          } else {
            LOG_INFO(
                "RemoteApp: slot={} capturer rebuild succeeded for "
                "window_id={} (attempt {}/{})",
                slot_idx, target_window_id, attempt,
                kMaxRemoteAppBackendResetRetries);
          }
          continue;
        }

        LOG_WARN(
            "RemoteApp: slot={} capturer rebuild failed for window_id={} "
            "(attempt {}/{})",
            slot_idx, target_window_id, attempt,
            kMaxRemoteAppBackendResetRetries);

        RemoteAppWindowInfo post_retry_info{};
        if (!QueryPlatformWindowInfo(target_window_id, &post_retry_info)) {
          finish_slot(/*is_window_closed=*/true, "window_closed",
                      /*accepted_event=*/true, "");
          continue;
        }
        if (attempt < kMaxRemoteAppBackendResetRetries) {
          std::lock_guard lock(mutex_);
          const auto it = host_sessions_.find(id);
          if (it != host_sessions_.end() && it->second == session &&
              !session->retired) {
            auto& slot = session->slots_[static_cast<std::size_t>(slot_idx)];
            if (slot.active && slot.target_window_id == target_window_id) {
              slot.rebuild_pending = true;
              slot.last_poll = std::chrono::steady_clock::now();
            }
          }
          continue;
        }

        finish_slot(/*is_window_closed=*/false, "capture_failed",
                    /*accepted_event=*/false, "capture_failed");
        continue;
      }

      if (action == RemoteAppBackendResetAction::ReportCaptureFailed) {
        finish_slot(/*is_window_closed=*/false, "capture_failed",
                    /*accepted_event=*/false, "capture_failed");
        continue;
      }

      if (shared_snapshot && polled.geometry.window_bounds.valid()) {
        std::lock_guard geom_lock(shared_snapshot->geom_mutex);
        if (polled.main_bounds.valid()) {
          shared_snapshot->main_window_bounds = polled.main_bounds;
          shared_snapshot->main_window_raw_bounds =
              polled.main_raw_bounds.valid() ? polled.main_raw_bounds
                                             : polled.main_bounds;
          shared_snapshot->UpdateDwmInsetsLocked(
              shared_snapshot->main_window_raw_bounds,
              shared_snapshot->main_window_bounds);
        }
        if (std::isfinite(polled.geometry.scale_factor) &&
            polled.geometry.scale_factor > 0.0) {
          shared_snapshot->scale_factor = polled.geometry.scale_factor;
        }
        // Never overwrite an active frame-bound popup union canvas with a
        // stale single-window polled rect.
        const bool live_has_popup =
            shared_snapshot->has_popup.load(std::memory_order_acquire);
        if (!live_has_popup || polled.has_popup) {
          shared_snapshot->geometry = polled.geometry;
        }
      }

      RemoteAppState next_state = last_state_snapshot;
      next_state.active = true;
      next_state.slot = slot_idx;
      next_state.window_id = target_window_id;
      if (!polled.title.empty()) next_state.title = polled.title;
      if (!polled.app_name.empty()) next_state.app_name = polled.app_name;
      if (polled.bounds.valid()) {
        next_state.left = polled.bounds.left;
        next_state.top = polled.bounds.top;
        next_state.width = polled.bounds.width;
        next_state.height = polled.bounds.height;
      }
      next_state.minimized = polled.minimized;
      next_state.maximized = polled.maximized;
      next_state.closed = false;
      next_state.reason.clear();
      if (next_state.minimized) {
        next_state.has_popup = false;
        next_state.frame_offset_x = 0;
        next_state.frame_offset_y = 0;
      } else if (shared_snapshot &&
                 shared_snapshot->has_frame_bounds_reported.load(
                     std::memory_order_acquire)) {
        next_state.has_popup =
            shared_snapshot->has_popup.load(std::memory_order_acquire);
        next_state.frame_offset_x =
            shared_snapshot->frame_offset_x.load(std::memory_order_acquire);
        next_state.frame_offset_y =
            shared_snapshot->frame_offset_y.load(std::memory_order_acquire);
        shared_snapshot->popup_state_dirty.store(false,
                                                 std::memory_order_release);
      } else {
        next_state.has_popup = polled.has_popup;
        next_state.frame_offset_x = polled.frame_offset_x;
        next_state.frame_offset_y = polled.frame_offset_y;
        if (shared_snapshot) {
          shared_snapshot->popup_state_dirty.store(false,
                                                   std::memory_order_release);
        }
      }

      bool state_changed = false;
      {
        std::lock_guard lock(mutex_);
        const auto it = host_sessions_.find(id);
        if (it != host_sessions_.end() && it->second == session &&
            !session->retired) {
          auto& slot = session->slots_[static_cast<std::size_t>(slot_idx)];
          if (slot.active && slot.target_window_id == target_window_id) {
            if (polled.pid != 0) slot.target_pid = polled.pid;
            if (next_state != slot.last_state) {
              slot.last_state = next_state;
              state_changed = true;
            }
          }
        }
      }
      if (state_changed) {
        SendHostReply(id, MakeWindowStateEvent(next_state));
      }
    }
  }
}

bool RemoteAppRuntime::SuppressesDesktopVideo(
    const std::string& remote_id) const {
  std::lock_guard lock(mutex_);
  const auto it = host_sessions_.find(remote_id);
  if (it == host_sessions_.end() || !it->second || it->second->retired) {
    return false;
  }
  return it->second->HasAnyActiveSlot() || it->second->remote_app_only;
}

bool RemoteAppRuntime::HasActiveHostSession(
    const std::string& remote_id) const {
  std::lock_guard lock(mutex_);
  const auto it = host_sessions_.find(remote_id);
  return it != host_sessions_.end() && it->second && !it->second->retired &&
         it->second->HasAnyActiveSlot();
}

bool RemoteAppRuntime::HasActiveHostSlot(const std::string& remote_id,
                                         int slot) const {
  if (!IsValidRemoteAppSlot(slot)) return false;
  std::lock_guard lock(mutex_);
  const auto it = host_sessions_.find(remote_id);
  return it != host_sessions_.end() && it->second && !it->second->retired &&
         it->second->slots_[static_cast<std::size_t>(slot)].active;
}

bool RemoteAppRuntime::MapHostPointerEvent(
    const std::string& remote_id, const Mouse& mouse,
    const std::vector<DisplayInfo>& displays, int* out_display,
    float* out_norm_x, float* out_norm_y, bool* out_should_activate,
    int remote_app_slot, bool* out_intercepted_local_move,
    bool* out_release_host_left_button) {
  if (out_intercepted_local_move) *out_intercepted_local_move = false;
  if (out_release_host_left_button) *out_release_host_left_button = false;
  if (!out_display || !out_norm_x || !out_norm_y || !out_should_activate) {
    return false;
  }
  *out_should_activate = false;
  if (mouse.relative) return false;
  if (remote_app_slot >= kMaxRemoteAppSlots) return false;

  RemoteAppRect virtual_desktop_bounds{};
  const bool has_virtual_bounds =
      ComputeVirtualDesktopBounds(displays, &virtual_desktop_bounds);
  const RemoteAppRect* vbounds_ptr =
      has_virtual_bounds ? &virtual_desktop_bounds : nullptr;

#if defined(_WIN32)
  const int left_idx = MouseButtonIndex(MouseFlag::left_down);
  const uint32_t left_bit =
      left_idx >= 0 ? (1u << static_cast<unsigned>(left_idx)) : 0u;

  // On Windows, probe WM_NCHITTEST before injecting left_down so dragging the
  // target app's caption bar seamlessly initiates a local window move instead
  // of starting an invisible host-side modal move loop.
  if (mouse.flag == MouseFlag::left_down) {
    int probe_slot = -1;
    uint64_t probe_window_id = 0;
    bool probe_has_popup = false;
    RemoteAppFrameGeometry probe_geometry{};
    {
      std::lock_guard lock(mutex_);
      const auto it = host_sessions_.find(remote_id);
      if (it == host_sessions_.end() || !it->second || it->second->retired) {
        return false;
      }
      auto& session = *it->second;
      int resolved = remote_app_slot;
      if (resolved < 0) {
        resolved =
            (IsValidRemoteAppSlot(session.focused_slot) &&
             session.slots_[static_cast<std::size_t>(session.focused_slot)].active)
                ? session.focused_slot
                : session.FirstActiveSlot();
      }
      if (!IsValidRemoteAppSlot(resolved)) return false;
      auto& slot = session.slots_[static_cast<std::size_t>(resolved)];
      if (!slot.active || slot.last_state.minimized || slot.last_state.closed ||
          !slot.shared) {
        return false;
      }
      probe_slot = resolved;
      probe_window_id = slot.target_window_id;
      probe_has_popup = slot.shared->has_popup.load(std::memory_order_acquire);
      {
        std::lock_guard geom_lock(slot.shared->geom_mutex);
        probe_geometry = slot.shared->geometry;
      }
    }

    WindowsHitTestKind hit_kind = WindowsHitTestKind::Other;
    bool bypass_caption_probe = false;
    RemoteAppScreenPoint probe_pt{};
    if (probe_window_id != 0 &&
        MapWindowNormalizedToScreen(mouse.x, mouse.y, probe_geometry, &probe_pt,
                                    false)) {
      const HWND hwnd =
          reinterpret_cast<HWND>(static_cast<uintptr_t>(probe_window_id));
      const bool main_enabled = (IsWindowEnabled(hwnd) != FALSE);
      const bool in_menu_mode = IsWindowsTargetWindowInMenuMode(hwnd);
      const bool hit_family_popup =
          (main_enabled && !in_menu_mode)
              ? IsPointInsideWindowsFamilyPopup(hwnd, probe_pt.pixel_x,
                                                probe_pt.pixel_y)
              : false;
      bypass_caption_probe = ShouldBypassWindowsCaptionHitTest(
          probe_has_popup, hit_family_popup, main_enabled, in_menu_mode);
      if (!bypass_caption_probe) {
        hit_kind = ProbeWindowsPointerHitTest(hwnd, probe_pt.pixel_x,
                                              probe_pt.pixel_y);
      }
    }

    if (!bypass_caption_probe && hit_kind == WindowsHitTestKind::Caption) {
      {
        std::lock_guard lock(mutex_);
        if (const auto it = host_sessions_.find(remote_id);
            it != host_sessions_.end() && it->second && !it->second->retired &&
            IsValidRemoteAppSlot(probe_slot)) {
          auto& slot =
              it->second->slots_[static_cast<std::size_t>(probe_slot)];
          if (slot.active && slot.target_window_id == probe_window_id) {
            it->second->focused_slot = probe_slot;
            slot.drag_anchor.Reset();
            slot.ResetMoveProbeState();
            slot.local_move_intercepted = true;
          }
        }
      }
      SendHostReply(remote_id,
                    MakeBeginLocalMoveEvent(probe_window_id, 0, probe_slot));
      if (out_intercepted_local_move) *out_intercepted_local_move = true;
      return false;
    }

    // Arm the fallback move-loop detector only when left_down landed in client
    // area (custom titlebars) with no active family popup/modal/menu; never
    // arm on explicit resize borders, caption buttons, or popup interactions.
    RemoteAppRect origin_ext{};
    if (!bypass_caption_probe && hit_kind == WindowsHitTestKind::Client &&
        probe_window_id != 0) {
      const HWND hwnd =
          reinterpret_cast<HWND>(static_cast<uintptr_t>(probe_window_id));
      if (!QueryWindowsWindowBounds(hwnd, &origin_ext) || !origin_ext.valid()) {
        origin_ext = {};
      }
    }
    {
      std::lock_guard lock(mutex_);
      if (const auto it = host_sessions_.find(remote_id);
          it != host_sessions_.end() && it->second && !it->second->retired &&
          IsValidRemoteAppSlot(probe_slot)) {
        auto& slot = it->second->slots_[static_cast<std::size_t>(probe_slot)];
        if (slot.active && slot.target_window_id == probe_window_id) {
          slot.ResetMoveProbeState();
          if (!bypass_caption_probe && hit_kind == WindowsHitTestKind::Client) {
            RemoteAppRect resolved_origin = origin_ext;
            if (!resolved_origin.valid() && slot.shared) {
              std::lock_guard geom_lock(slot.shared->geom_mutex);
              resolved_origin = slot.shared->main_window_bounds;
            }
            if (resolved_origin.valid()) {
              slot.left_drag_probe_active = true;
              slot.left_drag_origin_bounds = resolved_origin;
            }
          }
        }
      }
    }
  } else if (mouse.flag == MouseFlag::move) {
    // Fallback: if a custom titlebar entered a Win32 move loop or translated
    // the window origin without changing dimensions during a left-button drag,
    // cancel the remote modal move and hand off to local window move.
    int probe_slot = -1;
    uint64_t probe_window_id = 0;
    RemoteAppRect origin_bounds{};
    bool should_probe_fallback = false;
    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard lock(mutex_);
      const auto it = host_sessions_.find(remote_id);
      if (it != host_sessions_.end() && it->second && !it->second->retired) {
        auto& session = *it->second;
        int resolved = remote_app_slot;
        if (resolved < 0) {
          resolved =
              (IsValidRemoteAppSlot(session.focused_slot) &&
               session.slots_[static_cast<std::size_t>(session.focused_slot)]
                   .active)
                  ? session.focused_slot
                  : session.FirstActiveSlot();
        }
        if (IsValidRemoteAppSlot(resolved)) {
          auto& slot = session.slots_[static_cast<std::size_t>(resolved)];
          const bool slot_has_popup =
              slot.shared &&
              slot.shared->has_popup.load(std::memory_order_acquire);
          if (slot.active && slot.left_drag_probe_active &&
              !slot.local_move_fallback_sent && !slot_has_popup &&
              (slot.drag_anchor.PressedButtonsMask() & left_bit) != 0 &&
              (slot.last_move_probe == std::chrono::steady_clock::time_point{} ||
               now - slot.last_move_probe >= kMoveFallbackProbeInterval)) {
            slot.last_move_probe = now;
            probe_slot = resolved;
            probe_window_id = slot.target_window_id;
            origin_bounds = slot.left_drag_origin_bounds;
            should_probe_fallback = (probe_window_id != 0);
          }
        }
      }
    }
    if (should_probe_fallback) {
      const HWND hwnd =
          reinterpret_cast<HWND>(static_cast<uintptr_t>(probe_window_id));
      if (IsWindowEnabled(hwnd) != FALSE &&
          !IsWindowsTargetWindowInMenuMode(hwnd) &&
          DetectWindowsWindowMoveStarted(hwnd, origin_bounds)) {
        PostMessageW(hwnd, WM_CANCELMODE, 0, 0);
        {
          std::lock_guard lock(mutex_);
          if (const auto it = host_sessions_.find(remote_id);
              it != host_sessions_.end() && it->second && !it->second->retired &&
              IsValidRemoteAppSlot(probe_slot)) {
            auto& slot =
                it->second->slots_[static_cast<std::size_t>(probe_slot)];
            if (slot.active && slot.target_window_id == probe_window_id) {
              slot.drag_anchor.Reset();
              slot.ResetMoveProbeState();
              slot.local_move_intercepted = true;
              slot.local_move_fallback_sent = true;
            }
          }
        }
        SendHostReply(remote_id,
                      MakeBeginLocalMoveEvent(probe_window_id, 0, probe_slot));
        if (out_intercepted_local_move) *out_intercepted_local_move = true;
        if (out_release_host_left_button) *out_release_host_left_button = true;
        return false;
      }
    }
  }
#endif

  RemoteAppFrameGeometry current_geometry{};
  RemoteAppScreenPoint screen_pt{};
  bool mapped = false;
  {
    std::lock_guard lock(mutex_);
    const auto it = host_sessions_.find(remote_id);
    if (it == host_sessions_.end() || !it->second || it->second->retired) {
      return false;
    }
    auto& session = *it->second;
    int resolved_slot = remote_app_slot;
    if (resolved_slot < 0) {
      if (IsValidRemoteAppSlot(session.focused_slot) &&
          session.slots_[static_cast<std::size_t>(session.focused_slot)].active) {
        resolved_slot = session.focused_slot;
      } else {
        resolved_slot = session.FirstActiveSlot();
      }
    }
    if (!IsValidRemoteAppSlot(resolved_slot)) return false;

    auto& slot = session.slots_[static_cast<std::size_t>(resolved_slot)];
    if (!slot.active || slot.last_state.minimized || slot.last_state.closed ||
        !slot.shared) {
      return false;
    }
    if (slot.local_move_intercepted) {
      if (mouse.flag == MouseFlag::left_up) {
        slot.ResetMoveProbeState();
        if (out_intercepted_local_move) *out_intercepted_local_move = true;
        return false;
      }
      if (mouse.flag == MouseFlag::move) {
        if (out_intercepted_local_move) *out_intercepted_local_move = true;
        return false;
      }
      slot.ResetMoveProbeState();
    }
    {
      std::lock_guard geom_lock(slot.shared->geom_mutex);
      current_geometry = slot.shared->geometry;
    }
    const int btn_idx = MouseButtonIndex(mouse.flag);
    const uint32_t btn_bit =
        btn_idx >= 0 ? (1u << static_cast<unsigned>(btn_idx)) : 0u;
    if (btn_bit != 0 && !IsMouseButtonUp(mouse.flag)) {
      mapped = slot.drag_anchor.OnButtonDown(
          btn_bit, mouse.x, mouse.y, current_geometry, &screen_pt,
          /*allow_extrapolation=*/true, vbounds_ptr);
      const auto now = std::chrono::steady_clock::now();
      const bool slot_switched = (session.focused_slot != resolved_slot);
      if (mapped && (slot_switched ||
                     now - slot.last_activate >= kClickActivateMinInterval)) {
        session.focused_slot = resolved_slot;
        slot.last_activate = now;
        *out_should_activate = true;
      }
    } else if (btn_bit != 0 && IsMouseButtonUp(mouse.flag)) {
      if (mouse.flag == MouseFlag::left_up) {
        slot.ResetMoveProbeState();
      }
      mapped = slot.drag_anchor.OnButtonUp(
          btn_bit, mouse.x, mouse.y, current_geometry, &screen_pt,
          /*allow_extrapolation=*/true, vbounds_ptr);
    } else {
      mapped = slot.drag_anchor.OnMove(
          mouse.x, mouse.y, current_geometry, &screen_pt,
          /*allow_extrapolation=*/true, vbounds_ptr);
    }
  }
  if (!mapped) return false;
  return MapScreenPointToDisplayNormalized(screen_pt.x, screen_pt.y, displays,
                                           out_display, out_norm_x, out_norm_y);
}

void RemoteAppRuntime::ActivateHostTargetWindow(const std::string& remote_id,
                                                int slot) {
  uint64_t window_id = 0;
  uint32_t pid = 0;
  std::shared_ptr<HostSession> session_ref;
  bool focus_changed = false;
  {
    std::lock_guard lock(mutex_);
    const auto it = host_sessions_.find(remote_id);
    if (it == host_sessions_.end() || !it->second || it->second->retired) {
      return;
    }
    auto& session = *it->second;
    int resolved_slot = slot;
    if (resolved_slot < 0) {
      resolved_slot =
          IsValidRemoteAppSlot(session.focused_slot) &&
                  session.slots_[static_cast<std::size_t>(session.focused_slot)]
                      .active
              ? session.focused_slot
              : session.FirstActiveSlot();
    }
    if (!IsValidRemoteAppSlot(resolved_slot)) return;
    auto& s = session.slots_[static_cast<std::size_t>(resolved_slot)];
    if (!s.active) return;
    window_id = s.target_window_id;
    pid = s.target_pid;
    if (session.focused_slot != resolved_slot) {
      session.focused_slot = resolved_slot;
      focus_changed = true;
      session_ref = it->second;
    }
  }
  if (window_id != 0) {
    ActivatePlatformWindow(window_id, pid);
  }
  if (focus_changed && session_ref) {
    UpdateSessionSlotFrameRates(remote_id, session_ref);
  }
}

void RemoteAppRuntime::ResetDragAnchor(const std::string& remote_id, int slot) {
  std::lock_guard lock(mutex_);
  if (const auto it = host_sessions_.find(remote_id);
      it != host_sessions_.end() && it->second) {
    if (slot < 0) {
      for (auto& s : it->second->slots_) {
        s.drag_anchor.Reset();
        s.ResetMoveProbeState();
      }
    } else if (IsValidRemoteAppSlot(slot)) {
      auto& s = it->second->slots_[static_cast<std::size_t>(slot)];
      s.drag_anchor.Reset();
      s.ResetMoveProbeState();
    }
  }
}

bool RemoteAppRuntime::RemapCursorStateForController(
    const std::string& remote_id, const std::vector<DisplayInfo>& displays,
    CursorState* state, int* out_remote_app_slot) const {
  if (out_remote_app_slot) *out_remote_app_slot = -1;
  if (!state) return false;

  struct SlotGeometry {
    int slot = -1;
    RemoteAppFrameGeometry geometry{};
  };
  std::array<SlotGeometry, kMaxRemoteAppSlots> candidates{};
  int candidate_count = 0;
  int focused_slot = 0;
  {
    std::lock_guard lock(mutex_);
    const auto it = host_sessions_.find(remote_id);
    if (it == host_sessions_.end() || !it->second || it->second->retired) {
      return false;
    }
    const auto& session = *it->second;
    focused_slot = session.focused_slot;
    for (int i = 0; i < kMaxRemoteAppSlots; ++i) {
      const auto& s = session.slots_[static_cast<std::size_t>(i)];
      if (!s.active || s.last_state.minimized || s.last_state.closed ||
          !s.shared) {
        continue;
      }
      RemoteAppFrameGeometry geom{};
      {
        std::lock_guard geom_lock(s.shared->geom_mutex);
        geom = s.shared->geometry;
      }
      if (geom.window_bounds.valid()) {
        candidates[static_cast<std::size_t>(candidate_count++)] = {i, geom};
      }
    }
  }
  if (candidate_count == 0) return false;

  // Test the focused slot first so overlapping windows prefer the active one.
  int focused_idx = -1;
  for (int i = 0; i < candidate_count; ++i) {
    if (candidates[static_cast<std::size_t>(i)].slot == focused_slot) {
      focused_idx = i;
      break;
    }
  }
  if (focused_idx > 0) {
    std::swap(candidates[0],
              candidates[static_cast<std::size_t>(focused_idx)]);
  }

  CursorState fallback_state = *state;
  int fallback_slot = candidates[0].slot;
  bool have_fallback = false;

  for (int i = 0; i < candidate_count; ++i) {
    CursorState probe = *state;
    const auto& cand = candidates[static_cast<std::size_t>(i)];
    const bool mapped =
        MapHostCursorStateToRemoteApp(displays, cand.geometry, &probe);
    if (mapped && probe.position_valid) {
      *state = probe;
      if (out_remote_app_slot) *out_remote_app_slot = cand.slot;
      return true;
    }
    if (i == 0 && mapped) {
      fallback_state = probe;
      fallback_slot = cand.slot;
      have_fallback = true;
    }
  }

  if (have_fallback) {
    *state = fallback_state;
    if (out_remote_app_slot) *out_remote_app_slot = fallback_slot;
    return true;
  }
  return false;
}

void RemoteAppRuntime::SetBeginLocalMoveCallback(
    BeginLocalMoveCallback callback) {
  std::lock_guard lock(begin_local_move_mutex_);
  begin_local_move_callback_ = std::move(callback);
}

void RemoteAppRuntime::NoteHostCapabilities(const std::string& remote_id,
                                            bool multi_app_supported,
                                            int max_slots,
                                            bool resize_supported) {
  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return;
  const int effective_slots =
      multi_app_supported
          ? (std::clamp)(max_slots > 0 ? max_slots : kMaxRemoteAppSlots, 1,
                         kMaxRemoteAppSlots)
          : 1;
  std::lock_guard lock(props->remote_app_mutex_);
  auto& state = props->remote_app_;
  if (state.multi_app_supported != multi_app_supported ||
      state.max_slots != effective_slots ||
      state.resize_supported != resize_supported) {
    state.multi_app_supported = multi_app_supported;
    state.max_slots = effective_slots;
    state.resize_supported = resize_supported;
    ++state.revision;
  }
}

void RemoteAppRuntime::HandleHostMessage(const std::string& remote_id,
                                         std::string_view payload) {
  RemoteAppMessage msg{};
  if (!DecodeRemoteAppMessage(payload, &msg)) {
    LOG_WARN("RemoteApp: ignoring malformed message from host");
    return;
  }

  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return;

  if (msg.action == RemoteAppAction::BeginLocalMove) {
    if (!IsValidRemoteAppSlot(msg.slot) || msg.window_id == 0) return;
    BeginLocalMoveCallback callback;
    {
      std::lock_guard cb_lock(begin_local_move_mutex_);
      callback = begin_local_move_callback_;
    }
    if (callback) {
      callback(remote_id, msg.slot, msg.window_id);
    }
    return;
  }

  std::lock_guard lock(props->remote_app_mutex_);
  auto& state = props->remote_app_;
  if (msg.action == RemoteAppAction::WindowList) {
    if (msg.request_id != 0 && msg.request_id < state.list_request_id) {
      return;
    }
    if (msg.accepted) {
      state.windows = std::move(msg.windows);
      state.last_error.clear();
    } else {
      state.last_error = msg.error;
    }
    if (msg.request_id == 0 || msg.request_id == state.list_request_id ||
        msg.request_id == state.pending_request_id) {
      state.loading = false;
      if (state.pending_request_id == msg.request_id) {
        state.pending_request_id = 0;
      }
    }
    ++state.revision;
  } else if (msg.action == RemoteAppAction::WindowState) {
    const int slot_idx = msg.state.slot;
    if (!IsValidRemoteAppSlot(slot_idx)) return;
    auto& slot_state = state.slots[static_cast<std::size_t>(slot_idx)];

    if (msg.accepted) {
      slot_state = msg.state;
      slot_state.slot = slot_idx;
      state.last_error.clear();
      if (msg.state.active) {
        state.focused_slot = slot_idx;
        if (slot_idx == 0) {
          props->selected_display_ = 0;
        }
      }
    } else {
      const std::string err = !msg.error.empty() ? msg.error : msg.state.reason;
      const bool benign_resize_reject =
          (err == "resize_failed" || err == "window_not_resizable");
      const bool terminal_slot_failure =
          (err == "capture_start_failed" || err == "capture_failed" ||
           err == "screen_locked");
      if (msg.request_id == 0 || terminal_slot_failure) {
        slot_state = msg.state;
        slot_state.slot = slot_idx;
      }
      if (!benign_resize_reject) {
        state.last_error = err;
        if (!msg.state.reason.empty()) {
          slot_state.reason = msg.state.reason;
        } else {
          slot_state.reason = state.last_error;
        }
      }
    }

    // Keep slot 0 mirrored onto legacy top-level fields for backward compat.
    if (slot_idx == 0) {
      state.active = slot_state.active;
      state.state = slot_state;
    }
    if (msg.request_id == 0 || msg.request_id == state.pending_request_id) {
      state.loading = false;
      state.pending_request_id = 0;
    }
    ++state.revision;
  }
}

bool RemoteAppRuntime::SendClientRequest(const std::string& remote_id,
                                         RemoteAppMessage message,
                                         bool is_list_request) {
  if (!IsValidRemoteAppSlot(message.slot)) return false;
  std::shared_lock sessions_lock(owner_.remote_sessions_mutex_);
  const auto it = owner_.remote_sessions_.find(remote_id);
  if (it == owner_.remote_sessions_.end() || !it->second) return false;
  const auto& props = it->second;
  if (props->closing_.load() || !props->peer_ ||
      props->connection_status_.load() != MiniRtcConnectionConnected ||
      props->view_only_.load() || props->IsNoScreenOnly() ||
      !props->remote_app_supported_.load()) {
    return false;
  }

  uint32_t req_id = 0;
  {
    std::lock_guard lock(props->remote_app_mutex_);
    req_id = ++props->remote_app_.next_request_id;
    if (req_id == 0) req_id = ++props->remote_app_.next_request_id;
  }
  message.request_id = req_id;
  const std::string encoded = EncodeRemoteAppMessage(message);
  if (encoded.empty()) return false;

  const int ret = MiniRtcSendReliableDataFrame(
      props->peer_, encoded.data(), encoded.size(),
      props->control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("RemoteApp: failed to send client request action={}, slot={}, ret={}",
             RemoteAppActionName(message.action), message.slot, ret);
    return false;
  }

  const bool track_loading =
      message.action != RemoteAppAction::ResizeWindow &&
      message.action != RemoteAppAction::FocusWindow &&
      message.action != RemoteAppAction::MaximizeWindow;
  {
    std::lock_guard lock(props->remote_app_mutex_);
    auto& state = props->remote_app_;
    if (track_loading) {
      state.loading = true;
      state.pending_request_id = req_id;
      if (is_list_request) state.list_request_id = req_id;
      state.last_error.clear();
    }
    if (message.action == RemoteAppAction::FocusWindow) {
      state.focused_slot = message.slot;
    }
    ++state.revision;
  }
  return true;
}

bool RemoteAppRuntime::RequestWindowList(const std::string& remote_id) {
  return SendClientRequest(remote_id, MakeListWindowsRequest(0, 0),
                           /*is_list_request=*/true);
}

bool RemoteAppRuntime::SelectWindow(const std::string& remote_id,
                                    uint64_t window_id, int slot) {
  if (window_id == 0 || !IsValidRemoteAppSlot(slot)) return false;
  return SendClientRequest(remote_id, MakeSelectWindowRequest(window_id, 0, slot),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::ExitRemoteApp(const std::string& remote_id, int slot,
                                     bool exit_all) {
  if (!IsValidRemoteAppSlot(slot)) return false;
  return SendClientRequest(remote_id,
                           MakeExitRemoteAppRequest(0, slot, exit_all),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::RestoreWindow(const std::string& remote_id,
                                     uint64_t window_id, int slot) {
  if (!IsValidRemoteAppSlot(slot)) return false;
  if (window_id == 0) {
    window_id = GetSnapshot(remote_id)
                    .slots[static_cast<std::size_t>(slot)]
                    .window_id;
  }
  if (window_id == 0) return false;
  return SendClientRequest(remote_id,
                           MakeRestoreWindowRequest(window_id, 0, slot),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::MaximizeWindow(const std::string& remote_id,
                                      uint64_t window_id, int slot) {
  if (!IsValidRemoteAppSlot(slot)) return false;
  if (window_id == 0) {
    window_id = GetSnapshot(remote_id)
                    .slots[static_cast<std::size_t>(slot)]
                    .window_id;
  }
  if (window_id == 0) return false;
  return SendClientRequest(remote_id,
                           MakeMaximizeWindowRequest(window_id, 0, slot),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::FocusWindow(const std::string& remote_id,
                                   uint64_t window_id, int slot) {
  if (!IsValidRemoteAppSlot(slot)) return false;
  if (window_id == 0) {
    window_id = GetSnapshot(remote_id)
                    .slots[static_cast<std::size_t>(slot)]
                    .window_id;
  }
  if (window_id == 0) return false;
  return SendClientRequest(remote_id, MakeFocusWindowRequest(window_id, 0, slot),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::CloseWindow(const std::string& remote_id,
                                   uint64_t window_id, int slot) {
  if (!IsValidRemoteAppSlot(slot)) return false;
  if (window_id == 0) {
    window_id = GetSnapshot(remote_id)
                    .slots[static_cast<std::size_t>(slot)]
                    .window_id;
  }
  if (window_id == 0) return false;
  return SendClientRequest(remote_id, MakeCloseWindowRequest(window_id, 0, slot),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::ResizeWindow(const std::string& remote_id,
                                    uint64_t window_id, int width, int height,
                                    int slot) {
  if (!IsValidRemoteAppSlot(slot)) return false;
  if (window_id == 0) {
    window_id = GetSnapshot(remote_id)
                    .slots[static_cast<std::size_t>(slot)]
                    .window_id;
  }
  if (window_id == 0 || width < kMinRemoteAppResizeWidth ||
      width > kMaxRemoteAppDimension || height < kMinRemoteAppResizeHeight ||
      height > kMaxRemoteAppDimension) {
    return false;
  }
  return SendClientRequest(
      remote_id, MakeResizeWindowRequest(window_id, width, height, 0, slot),
      /*is_list_request=*/false);
}

RemoteAppSnapshot RemoteAppRuntime::GetSnapshot(
    const std::string& remote_id) const {
  RemoteAppSnapshot snap{};
  std::shared_lock sessions_lock(owner_.remote_sessions_mutex_);
  const auto it = owner_.remote_sessions_.find(remote_id);
  if (it == owner_.remote_sessions_.end() || !it->second) return snap;
  const auto& props = it->second;
  snap.supported = props->remote_app_supported_.load();
  snap.protocol_version = props->remote_app_protocol_version_.load();
  snap.remote_app_only = props->remote_app_only_.load();
  std::lock_guard lock(props->remote_app_mutex_);
  const auto& state = props->remote_app_;
  snap.multi_app_supported = state.multi_app_supported;
  snap.max_slots = state.max_slots;
  snap.resize_supported = state.resize_supported;
  snap.active = state.active;
  snap.focused_slot = state.focused_slot;
  snap.loading = state.loading;
  snap.list_request_id = state.list_request_id;
  snap.pending_request_id = state.pending_request_id;
  snap.revision = state.revision;
  snap.windows = state.windows;
  snap.state = state.state;
  snap.slots = state.slots;
  snap.any_active = false;
  for (const auto& s : snap.slots) {
    if (s.active) {
      snap.any_active = true;
      break;
    }
  }
  snap.last_error = state.last_error;
  return snap;
}

void RemoteAppRuntime::Shutdown() {
  shutting_down_.store(true, std::memory_order_release);
  {
    std::lock_guard cb_lock(begin_local_move_mutex_);
    begin_local_move_callback_ = {};
  }
  std::vector<
      std::pair<std::unique_ptr<ScreenCapturer>, std::shared_ptr<CaptureShared>>>
      to_destroy;
  {
    std::vector<std::shared_ptr<HostSession>> retired;
    std::lock_guard lock(mutex_);
    retired.swap(retired_sessions_);
    pending_commands_.clear();
    for (auto& old_session : retired) {
      if (old_session) {
        old_session->CollectCapturersLocked(&to_destroy);
      }
    }
    for (auto& [_, session] : host_sessions_) {
      if (session) {
        session->CollectCapturersLocked(&to_destroy);
      }
    }
    host_sessions_.clear();
  }
  for (auto& [capturer, shared] : to_destroy) {
    DestroyCapturerOutsideLock(std::move(capturer), std::move(shared));
  }
}

}  // namespace crossdesk
