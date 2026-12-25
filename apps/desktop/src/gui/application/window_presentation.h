#pragma once

#include <slint.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace crossdesk {

inline constexpr int kMiniWindowMinOpacityPercent = 30;
inline constexpr int kMiniWindowMaxOpacityPercent = 100;
inline constexpr float kMiniWindowMinWidth = 260.0f;
inline constexpr float kMiniWindowMinHeight = 160.0f;
inline constexpr float kMiniWindowDefaultWidth = 440.0f;
inline constexpr float kMiniWindowDefaultHeight = 260.0f;

inline int ClampMiniWindowOpacityPercent(int percent) noexcept {
  return std::clamp(percent, kMiniWindowMinOpacityPercent,
                    kMiniWindowMaxOpacityPercent);
}

inline float MiniWindowOpacityFraction(int percent) noexcept {
  return static_cast<float>(ClampMiniWindowOpacityPercent(percent)) / 100.0f;
}

inline slint::LogicalSize ComputeMiniWindowLogicalSize(
    float work_width, float work_height, float remote_aspect = 16.0f / 9.0f) noexcept {
  const float aspect = (remote_aspect > 0.4f && remote_aspect < 4.0f)
                           ? remote_aspect
                           : (16.0f / 9.0f);
  const float max_w = std::max(kMiniWindowMinWidth, work_width * 0.45f);
  const float max_h = std::max(kMiniWindowMinHeight, work_height * 0.45f);
  float w = std::clamp(kMiniWindowDefaultWidth, kMiniWindowMinWidth, max_w);
  float h = std::round(w / aspect);
  if (h > max_h) {
    h = max_h;
    w = std::clamp(std::round(h * aspect), kMiniWindowMinWidth, max_w);
  }
  if (h < kMiniWindowMinHeight) {
    h = kMiniWindowMinHeight;
  }
  return slint::LogicalSize({w, h});
}

// Applies native always-on-top & window opacity on Windows and macOS.
// Linux X11 applies _NET_WM_STATE_ABOVE and _NET_WM_WINDOW_OPACITY in GuiApplication
// so headers included by non-X11 targets stay free of X11 header/library dependencies.
inline bool ApplyMiniWindowNativeState(const slint::Window& window,
                                       bool enabled, int opacity_percent) {
  const int clamped_pct = ClampMiniWindowOpacityPercent(opacity_percent);
  const float alpha = enabled ? MiniWindowOpacityFraction(clamped_pct) : 1.0f;
#if defined(_WIN32)
  const HWND hwnd = window.win32_hwnd();
  if (!hwnd) return false;
  SetWindowPos(hwnd, enabled ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  const bool need_layered = enabled && clamped_pct < kMiniWindowMaxOpacityPercent;
  if (need_layered) {
    if ((ex_style & WS_EX_LAYERED) == 0) {
      SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style | WS_EX_LAYERED);
    }
    const BYTE byte_alpha = static_cast<BYTE>(std::clamp<long>(
        std::lround(alpha * 255.0f), 76L, 255L));
    SetLayeredWindowAttributes(hwnd, 0, byte_alpha, LWA_ALPHA);
  } else if ((ex_style & WS_EX_LAYERED) != 0) {
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style & ~WS_EX_LAYERED);
  }
  return true;
#elif defined(__APPLE__)
  void* appkit_view = window.appkit_view();
  if (!appkit_view) return false;
  using GetWindowFn = id (*)(id, SEL);
  using SetLevelFn = void (*)(id, SEL, long);
  using SetAlphaFn = void (*)(id, SEL, double);
  using SetOpaqueFn = void (*)(id, SEL, signed char);
  id ns_window = reinterpret_cast<GetWindowFn>(objc_msgSend)(
      reinterpret_cast<id>(appkit_view), sel_registerName("window"));
  if (!ns_window) return false;
  constexpr long kNSNormalWindowLevel = 0;
  constexpr long kNSFloatingWindowLevel = 3;
  reinterpret_cast<SetLevelFn>(objc_msgSend)(
      ns_window, sel_registerName("setLevel:"),
      enabled ? kNSFloatingWindowLevel : kNSNormalWindowLevel);
  reinterpret_cast<SetOpaqueFn>(objc_msgSend)(
      ns_window, sel_registerName("setOpaque:"),
      static_cast<signed char>((enabled && clamped_pct < 100) ? 0 : 1));
  reinterpret_cast<SetAlphaFn>(objc_msgSend)(
      ns_window, sel_registerName("setAlphaValue:"), static_cast<double>(alpha));
  return true;
#else
  (void)window;
  (void)enabled;
  (void)alpha;
  return false;
#endif
}

#if defined(_WIN32)
inline bool CenterWindowOnMonitor(const slint::Window& window, const slint::Window& anchor,
                                  float logical_width, float logical_height) {
  const HWND hwnd = window.win32_hwnd();
  if (!hwnd) return false;
  const HWND anchor_hwnd = anchor.win32_hwnd();
  const auto target = MonitorFromWindow(anchor_hwnd ? anchor_hwnd : hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO monitor{sizeof(monitor)};
  RECT frame{}, client{};
  if (!GetMonitorInfoW(target, &monitor) || !GetWindowRect(hwnd, &frame) ||
      !GetClientRect(hwnd, &client)) return false;

  // The first placement moves the hidden HWND to the target monitor. Recompute
  // from the saved client size after its DPI and custom frame have settled.
  const auto& work = monitor.rcWork;
  const LONG available_width = work.right - work.left;
  const LONG available_height = work.bottom - work.top;
  const float scale = window.scale_factor();
  if (available_width <= 0 || available_height <= 0 || !(scale > 0)) return false;
  const LONG border_width = (frame.right - frame.left) - client.right;
  const LONG border_height = (frame.bottom - frame.top) - client.bottom;
  const LONG width = std::min(available_width, std::lround(logical_width * scale) + border_width);
  const LONG height = std::min(available_height, std::lround(logical_height * scale) + border_height);
  return SetWindowPos(hwnd, nullptr, work.left + (available_width - width) / 2,
                      work.top + (available_height - height) / 2, width, height,
                      SWP_NOZORDER | SWP_NOACTIVATE) != 0;
}

// Estimate a standard titled window until the native frame can be measured.
inline slint::LogicalSize EstimateWindowsFrame(const slint::Window& window) {
  const HWND hwnd = window.win32_hwnd();
  const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : GetDpiForSystem();
  RECT frame{};
  if (!dpi || !AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE,
                                        WS_EX_WINDOWEDGE, dpi))
    return slint::LogicalSize({16, 39});
  const float scale = static_cast<float>(dpi) / USER_DEFAULT_SCREEN_DPI;
  return slint::LogicalSize({(frame.right - frame.left) / scale,
                             (frame.bottom - frame.top) / scale});
}

inline slint::LogicalSize WindowsGalleryClientSize(const slint::Window& window,
                                                  slint::LogicalSize outer) {
  const auto frame = EstimateWindowsFrame(window);
  return slint::LogicalSize({outer.width - frame.width, outer.height - frame.height});
}
#endif

// Winit creates hidden native windows on a later event-loop turn. Wait for
// that window before applying geometry that depends on its frame or DPI.
inline bool NativeWindowReady([[maybe_unused]] const slint::Window& window) {
#if defined(_WIN32)
  return window.win32_hwnd() != nullptr;
#elif defined(__APPLE__)
  return window.appkit_view() != nullptr;
#else
  // Other backends accept initial geometry before show(); Wayland placement
  // is controlled by the compositor and must not wait for a mapped surface.
  return true;
#endif
}

}  // namespace crossdesk
