#include "stream_fullscreen.h"

#include <algorithm>
#include <mutex>
#include <vector>

namespace crossdesk {
namespace {

struct DirectScanoutBypassEntry {
  HWND window = nullptr;
  bool had_clipped_region = false;
};

std::mutex& BypassMutex() {
  static std::mutex mutex;
  return mutex;
}

std::vector<DirectScanoutBypassEntry>& BypassEntries() {
  static std::vector<DirectScanoutBypassEntry> entries;
  return entries;
}

bool HasWindowRegion(HWND window) {
  RECT rgn_box{};
  return GetWindowRgnBox(window, &rgn_box) != ERROR;
}

bool ApplyFullscreenClip(HWND window, const RECT& monitor_rect,
                         const RECT& current, RECT* out_target,
                         bool activate_window = false) {
  RECT target = monitor_rect;
  --target.top;
  if (out_target) *out_target = target;
  if (EqualRect(&current, &target) && HasWindowRegion(window)) {
    return true;
  }
  const int width = target.right - target.left;
  const int height = target.bottom - target.top;
  if (width <= 0 || height <= 1) return false;
  HRGN region = CreateRectRgn(0, 1, width, height);
  if (!region) return false;
  const UINT flags =
      SWP_NOZORDER | SWP_NOOWNERZORDER | (activate_window ? 0u : SWP_NOACTIVATE);
  constexpr UINT rollback_flags =
      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER;
  if (SetWindowPos(window, nullptr, target.left, target.top, width, height, flags)) {
    if (SetWindowRgn(window, region, TRUE)) {
      return true;  // The window now owns the region.
    }
    SetWindowPos(window, nullptr, current.left, current.top,
                 current.right - current.left, current.bottom - current.top,
                 rollback_flags);
  }
  DeleteObject(region);
  return false;
}

void SnapToExactMonitor(HWND window, const RECT& monitor_rect,
                        const RECT& current, bool activate_window = false) {
  if (HasWindowRegion(window)) {
    SetWindowRgn(window, nullptr, TRUE);
  }
  if (!EqualRect(&current, &monitor_rect)) {
    const int width = monitor_rect.right - monitor_rect.left;
    const int height = monitor_rect.bottom - monitor_rect.top;
    if (width > 0 && height > 0) {
      const UINT flags = SWP_NOZORDER | SWP_NOOWNERZORDER |
                         (activate_window ? 0u : SWP_NOACTIVATE);
      SetWindowPos(window, nullptr, monitor_rect.left, monitor_rect.top,
                   width, height, flags);
    }
  }
}

}  // namespace

void WindowsStreamFullscreen::SetDirectScanoutBypass(HWND window, bool active) {
  if (!window) return;
  std::lock_guard lock(BypassMutex());
  auto& entries = BypassEntries();
  auto it = std::find_if(entries.begin(), entries.end(),
                         [window](const DirectScanoutBypassEntry& e) {
                           return e.window == window;
                         });
  if (active) {
    if (it == entries.end()) {
      entries.push_back({window, false});
    }
  } else if (it != entries.end()) {
    entries.erase(it);
  }
}

bool WindowsStreamFullscreen::IsDirectScanoutBypassActive(HWND window) {
  if (!window) return false;
  std::lock_guard lock(BypassMutex());
  const auto& entries = BypassEntries();
  return std::any_of(entries.begin(), entries.end(),
                     [window](const DirectScanoutBypassEntry& e) {
                       return e.window == window;
                     });
}

bool WindowsStreamFullscreen::SyncFullscreenRegionForDirectScanout(
    HWND window, bool direct_scanout_active) {
  if (!window) return false;
  if (direct_scanout_active) {
    bool was_clipped = false;
    bool covers_monitor = false;
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    RECT current{};
    if (IsWindow(window) && !IsIconic(window) &&
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST),
                        &monitor) &&
        GetWindowRect(window, &current)) {
      RECT expected_clipped = monitor.rcMonitor;
      --expected_clipped.top;
      was_clipped = HasWindowRegion(window) || EqualRect(&current, &expected_clipped);
      covers_monitor =
          was_clipped || EqualRect(&current, &monitor.rcMonitor);
    }
    {
      std::lock_guard lock(BypassMutex());
      auto& entries = BypassEntries();
      auto it = std::find_if(entries.begin(), entries.end(),
                             [window](const DirectScanoutBypassEntry& e) {
                               return e.window == window;
                             });
      if (it == entries.end()) {
        entries.push_back({window, was_clipped});
      } else {
        it->had_clipped_region = it->had_clipped_region || was_clipped;
      }
    }
    if (covers_monitor) {
      SnapToExactMonitor(window, monitor.rcMonitor, current);
    }
    return false;
  }

  bool should_restore_clip = false;
  {
    std::lock_guard lock(BypassMutex());
    auto& entries = BypassEntries();
    auto it = std::find_if(entries.begin(), entries.end(),
                           [window](const DirectScanoutBypassEntry& e) {
                             return e.window == window;
                           });
    if (it != entries.end()) {
      should_restore_clip = it->had_clipped_region;
      entries.erase(it);
    }
  }
  if (!should_restore_clip || !IsWindow(window) || IsIconic(window)) {
    return false;
  }
  MONITORINFO monitor{};
  monitor.cbSize = sizeof(monitor);
  RECT current{};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST),
                       &monitor) ||
      !GetWindowRect(window, &current)) {
    return false;
  }
  if (!EqualRect(&current, &monitor.rcMonitor)) {
    return false;
  }
  return ApplyFullscreenClip(window, monitor.rcMonitor, current, nullptr);
}

bool WindowsStreamFullscreen::ActivateWindow(HWND window) {
  if (!window || !IsWindow(window)) return false;
  if (IsIconic(window)) {
    ShowWindow(window, SW_RESTORE);
  }
  BringWindowToTop(window);
  const bool foreground = (SetForegroundWindow(window) != FALSE) ||
                          (GetForegroundWindow() == window);
  const DWORD target_tid = GetWindowThreadProcessId(window, nullptr);
  if (target_tid == GetCurrentThreadId()) {
    SetActiveWindow(window);
    SetFocus(window);
  }
  return foreground || GetForegroundWindow() == window;
}

bool WindowsStreamFullscreen::Update(HWND window, bool fullscreen,
                                     bool direct_scanout_active,
                                     bool activate_window) {
  if (window != clipped_window_) clipped_window_ = nullptr;
  if (!window) return false;
  if (!fullscreen) {
    SetDirectScanoutBypass(window, false);
    if (clipped_window_ || HasWindowRegion(window)) {
      SetWindowRgn(window, nullptr, TRUE);
      clipped_window_ = nullptr;
      clipped_bounds_ = {};
    }
    return false;
  }
  if (IsIconic(window)) return clipped_window_ != nullptr;

  MONITORINFO monitor{};
  monitor.cbSize = sizeof(monitor);
  RECT current{};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) ||
      !GetWindowRect(window, &current)) {
    if (activate_window) ActivateWindow(window);
    return clipped_window_ != nullptr;
  }

  if (direct_scanout_active || IsDirectScanoutBypassActive(window)) {
    SnapToExactMonitor(window, monitor.rcMonitor, current, activate_window);
    clipped_window_ = nullptr;
    clipped_bounds_ = {};
    if (activate_window) ActivateWindow(window);
    return false;
  }

  // An OpenGL drawable exactly the size of the monitor can bypass DWM.
  // Switching back to composition for a local popup stalls presentation.
  // Keep one extra physical row above the monitor and clip it from both
  // painting and hit testing, including on vertically stacked monitors.
  RECT target = monitor.rcMonitor;
  --target.top;
  if (clipped_window_ && EqualRect(&current, &target) &&
      EqualRect(&clipped_bounds_, &target) && HasWindowRegion(window)) {
    if (activate_window) ActivateWindow(window);
    return true;
  }
  if (ApplyFullscreenClip(window, monitor.rcMonitor, current, &target,
                          activate_window)) {
    clipped_window_ = window;
    clipped_bounds_ = target;
    if (activate_window) ActivateWindow(window);
    return true;
  }
  if (activate_window) ActivateWindow(window);
  return clipped_window_ != nullptr;
}

}  // namespace crossdesk
