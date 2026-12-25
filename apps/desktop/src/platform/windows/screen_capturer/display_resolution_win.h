/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-11
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DISPLAY_RESOLUTION_WIN_H_
#define _DISPLAY_RESOLUTION_WIN_H_

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "display_info.h"
#include "display_label.h"
#include "display_mode_record.h"
#include "rd_log.h"
#include <display_resolution.h>

namespace crossdesk {

// Injectable Win32 calls keep mode selection and failure handling testable
// without changing the developer's desktop.
struct WindowsResolutionApi {
  decltype(&EnumDisplaySettingsW) enumerate = &EnumDisplaySettingsW;
  decltype(&ChangeDisplaySettingsExW) change = &ChangeDisplaySettingsExW;
};

inline DisplayModeRecord::Mode WindowsModeSignature(const DEVMODEW &mode) {
  return {mode.dmPelsWidth, mode.dmPelsHeight, mode.dmBitsPerPel,
          mode.dmDisplayFrequency, mode.dmDisplayFlags,
          mode.dmDisplayOrientation, mode.dmDisplayFixedOutput};
}

inline void KeepWindowsDisplayLayout(DEVMODEW &mode, const DEVMODEW &current) {
  mode.dmPosition = current.dmPosition;
  mode.dmDisplayOrientation = current.dmDisplayOrientation;
  mode.dmDisplayFixedOutput = current.dmDisplayFixedOutput;
  mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                  DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY |
                  (current.dmFields & (DM_POSITION | DM_DISPLAYORIENTATION |
                                       DM_DISPLAYFIXEDOUTPUT));
}

inline std::vector<DEVMODEW>
WindowsResolutionModes(const wchar_t *device, const DEVMODEW &current,
                       const WindowsResolutionApi &api = {}) {
  std::map<std::pair<int, int>, DEVMODEW> modes;
  for (DWORD index = 0; index < 16384; ++index) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!api.enumerate(device, index, &mode))
      break;
    if (mode.dmBitsPerPel != current.dmBitsPerPel ||
        (mode.dmDisplayFlags & DM_INTERLACED) || mode.dmPelsWidth > 32768 ||
        mode.dmPelsHeight > 32768 ||
        !ValidDisplayResolution(
            {int(mode.dmPelsWidth), int(mode.dmPelsHeight)}))
      continue;
    // Keep orientation, placement and scaling while choosing the nearest
    // supported refresh rate to the existing desktop mode.
    KeepWindowsDisplayLayout(mode, current);
    const auto key =
        std::make_pair(int(mode.dmPelsWidth), int(mode.dmPelsHeight));
    const auto found = modes.find(key);
    if (found == modes.end() ||
        std::abs(double(mode.dmDisplayFrequency) - current.dmDisplayFrequency) <
            std::abs(double(found->second.dmDisplayFrequency) -
                     current.dmDisplayFrequency))
      modes[key] = mode;
  }
  std::vector<DEVMODEW> result;
  for (auto it = modes.rbegin(); it != modes.rend(); ++it) {
    result.push_back(it->second);
    if (result.size() == kMaxDisplayResolutionModes)
      break;
  }
  return result;
}

inline bool ApplyWindowsResolutionMode(const wchar_t *device,
                                       DisplayResolution requested,
                                       const WindowsResolutionApi &api = {},
                                       const BeforeDisplayModeChange &before = {},
                                       bool defer_verification = false) {
  const auto label = GetDisplayLabel(device);
  if (!ValidDisplayResolution(requested))
    return false;
  DEVMODEW current{};
  current.dmSize = sizeof(current);
  if (!api.enumerate(device, ENUM_CURRENT_SETTINGS, &current)) {
    LOG_WARN("Display resolution: {} cannot read current mode", label);
    return false;
  }
  for (auto mode : WindowsResolutionModes(device, current, api)) {
    if (mode.dmPelsWidth != requested.width ||
        mode.dmPelsHeight != requested.height)
      continue;
    if (current.dmPelsWidth == requested.width &&
        current.dmPelsHeight == requested.height)
      return true;
    const LONG test = api.change(device, &mode, nullptr, CDS_TEST, nullptr);
    LOG_INFO("Display resolution: {} {}x{}@{} -> {}x{}@{}, CDS_TEST={}", label,
             current.dmPelsWidth, current.dmPelsHeight, current.dmDisplayFrequency,
             mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency, test);
    if (test != DISP_CHANGE_SUCCESSFUL)
      return false;
    if (before) {
      if (!before({WindowsModeSignature(current), WindowsModeSignature(mode)})) {
        LOG_WARN("Display resolution: {} recovery preparation or identity check failed", label);
        return false;
      }
      DEVMODEW latest{};
      latest.dmSize = sizeof(latest);
      if (!api.enumerate(device, ENUM_CURRENT_SETTINGS, &latest) ||
          WindowsModeSignature(latest) != WindowsModeSignature(current)) {
        LOG_WARN("Display resolution: {} mode unavailable or changed before apply", label);
        return false;
      }
      KeepWindowsDisplayLayout(mode, latest);
    }
    // Dynamic change only; never persist remote choices in the user's registry.
    const LONG result = api.change(device, &mode, nullptr, 0, nullptr);
    LOG_INFO("Display resolution: {} ChangeDisplaySettingsExW result={}", label, result);
    if (result != DISP_CHANGE_SUCCESSFUL) return false;
    // Live requests verify against the actual snapshot used for the reply.
    // Startup preferences still use the synchronous path and its own retry loop.
    if (defer_verification) return true;
    DEVMODEW applied{};
    applied.dmSize = sizeof(applied);
    if (api.enumerate(device, ENUM_CURRENT_SETTINGS, &applied) &&
        applied.dmPelsWidth == requested.width &&
        applied.dmPelsHeight == requested.height)
      return true;
    const LONG rollback = api.change(device, &current, nullptr, 0, nullptr);
    LOG_WARN("Display resolution: {} verification failed, read {}x{}@{}, rollback={}",
             label, applied.dmPelsWidth, applied.dmPelsHeight, applied.dmDisplayFrequency, rollback);
    return false;
  }
  LOG_WARN("Display resolution: {} mode {}x{} no longer available", label,
           requested.width, requested.height);
  return false;
}

inline bool WindowsResolutionDeviceKey(const std::wstring &device,
                                       std::string &key) {
  DISPLAY_DEVICEW target{};
  target.cb = sizeof(target);
  if (!EnumDisplayDevicesW(device.c_str(), 0, &target,
                           EDD_GET_DEVICE_INTERFACE_NAME) ||
      !target.DeviceID[0])
    return false;
  key = WideToUtf8(device) + "|" + WideToUtf8(target.DeviceID);
  return true;
}

inline std::string_view ExtractWindowsResolutionDeviceId(
    std::string_view key) noexcept {
  const size_t sep = key.find('|');
  if (sep == std::string_view::npos || sep + 1 >= key.size()) return {};
  return key.substr(sep + 1);
}

inline bool WindowsResolutionKeyMatches(
    std::string_view actual_key, std::string_view expected_key,
    bool allow_device_id_fallback = true) noexcept {
  if (actual_key.empty() || expected_key.empty()) return false;
  if (actual_key == expected_key) return true;
  if (!allow_device_id_fallback) return false;
  const std::string_view actual_id = ExtractWindowsResolutionDeviceId(actual_key);
  const std::string_view expected_id =
      ExtractWindowsResolutionDeviceId(expected_key);
  return !actual_id.empty() && actual_id == expected_id;
}

inline bool ResolveWindowsResolutionDisplay(const DisplayInfo &display,
                                            std::wstring &device,
                                            std::string &key) {
  if (display.width <= 0 || display.height <= 0)
    return false;
  MONITORINFOEXW monitor{};
  monitor.cbSize = sizeof(monitor);
  if (display.handle &&
      GetMonitorInfoW(static_cast<HMONITOR>(display.handle), &monitor) &&
      GetDisplayLabel(monitor.szDevice) == display.name) {
    device = monitor.szDevice;
  } else {
    // Windows can invalidate or recycle HMONITOR before capture updates.
    // Resolve by name and still check the interface key before any change.
    for (DWORD index = 0; index < 256; ++index) {
      DISPLAY_DEVICEW adapter{};
      adapter.cb = sizeof(adapter);
      if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0))
        break;
      if ((adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
          GetDisplayLabel(adapter.DeviceName) == display.name) {
        device = adapter.DeviceName;
        break;
      }
    }
    if (device.empty())
      return false;
  }
  return WindowsResolutionDeviceKey(device, key);
}

inline bool SameWindowsResolutionMode(const DEVMODEW &mode,
                                      const DEVMODEW &original) {
  return mode.dmPelsWidth == original.dmPelsWidth &&
         mode.dmPelsHeight == original.dmPelsHeight &&
         mode.dmBitsPerPel == original.dmBitsPerPel &&
         mode.dmDisplayFrequency == original.dmDisplayFrequency &&
         mode.dmDisplayFlags == original.dmDisplayFlags &&
         (!(original.dmFields & DM_DISPLAYORIENTATION) ||
          mode.dmDisplayOrientation == original.dmDisplayOrientation) &&
         (!(original.dmFields & DM_DISPLAYFIXEDOUTPUT) ||
          mode.dmDisplayFixedOutput == original.dmDisplayFixedOutput);
}

inline bool RestoreWindowsResolutionMode(const wchar_t *device, DEVMODEW mode,
                                         const WindowsResolutionApi &api) {
  const LONG test = api.change(device, &mode, nullptr, CDS_TEST, nullptr);
  if (test != DISP_CHANGE_SUCCESSFUL) {
    LOG_WARN("Display resolution: {} restore {}x{}@{} CDS_TEST={}", GetDisplayLabel(device),
             mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency, test);
    return false;
  }
  const LONG result = api.change(device, &mode, nullptr, 0, nullptr);
  LOG_INFO("Display resolution: {} restore {}x{}@{} result={}", GetDisplayLabel(device),
           mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency, result);
  if (result != DISP_CHANGE_SUCCESSFUL) return false;
  DEVMODEW current{};
  current.dmSize = sizeof(current);
  if (api.enumerate(device, ENUM_CURRENT_SETTINGS, &current) &&
      SameWindowsResolutionMode(current, mode)) return true;
  LOG_WARN("Display resolution: {} restore verification failed, read {}x{}@{}",
           GetDisplayLabel(device), current.dmPelsWidth, current.dmPelsHeight,
           current.dmDisplayFrequency);
  return false;
}

inline bool RecoverWindowsResolutionMode(const wchar_t *device, const std::string &key,
                                         const DisplayModeRecord &record,
                                         const WindowsResolutionApi &api = {}) {
  DEVMODEW current{};
  current.dmSize = sizeof(current);
  if (!api.enumerate(device, ENUM_CURRENT_SETTINGS, &current)) return false;
  if (!record.Matches(WindowsModeSignature(current))) return true;
  if (WindowsModeSignature(current) == record.original) return true;
  // Enumerate all timings, including the original refresh rate, rather than
  // using the menu's one choice per resolution. Keep the user's placement.
  for (DWORD index = 0; index < 16384; ++index) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!api.enumerate(device, index, &mode)) break;
    KeepWindowsDisplayLayout(mode, current);
    if (WindowsModeSignature(mode) != record.original) continue;
    // A driver enumeration may take long enough for a local settings change.
    std::string current_key;
    if (!WindowsResolutionDeviceKey(device, current_key) ||
        !WindowsResolutionKeyMatches(current_key, key))
      return false;
    if (!api.enumerate(device, ENUM_CURRENT_SETTINGS, &current)) return false;
    if (!record.Matches(WindowsModeSignature(current))) return true;
    KeepWindowsDisplayLayout(mode, current);
    return RestoreWindowsResolutionMode(device, mode, api);
  }
  return false;
}

inline std::vector<std::wstring> EnumerateWindowsAttachedDisplayDevices() {
  std::vector<std::wstring> devices;
  for (DWORD index = 0; index < 256; ++index) {
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) break;
    if ((adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
        adapter.DeviceName[0]) {
      devices.emplace_back(adapter.DeviceName);
    }
  }
  return devices;
}

inline bool FindWindowsDisplayDeviceByKey(const std::string &key,
                                          std::wstring &device) {
  if (key.empty()) return false;
  const auto candidates = EnumerateWindowsAttachedDisplayDevices();
  for (const auto &candidate : candidates) {
    std::string current_key;
    if (WindowsResolutionDeviceKey(candidate, current_key) &&
        current_key == key) {
      device = candidate;
      return true;
    }
  }
  // Fall back to matching the stable hardware DeviceID suffix when Windows
  // renumbered \\.\DISPLAYn across a hot-plug or virtual display change.
  // Require a unique match so identical monitors are never misidentified.
  const std::string_view expected_id = ExtractWindowsResolutionDeviceId(key);
  if (expected_id.empty()) return false;
  std::wstring fallback_device;
  int fallback_matches = 0;
  for (const auto &candidate : candidates) {
    std::string current_key;
    if (WindowsResolutionDeviceKey(candidate, current_key) &&
        ExtractWindowsResolutionDeviceId(current_key) == expected_id) {
      fallback_device = candidate;
      ++fallback_matches;
    }
  }
  if (fallback_matches == 1) {
    device = std::move(fallback_device);
    return true;
  }
  return false;
}

inline bool RecoverWindowsDisplayResolution(const std::string &key, const DisplayModeRecord &record) {
  std::wstring device;
  if (FindWindowsDisplayDeviceByKey(key, device))
    return RecoverWindowsResolutionMode(device.c_str(), key, record);
  return false;
}

inline std::function<bool()> CaptureWindowsDisplayResolution(
    const std::vector<DisplayInfo> &displays,
    const DisplayResolutionChange &change,
    const WindowsResolutionApi &api = {}) {
  if (change.display_id < 0 || change.display_id >= int(displays.size()))
    return {};
  std::wstring device;
  std::string key;
  if (!ResolveWindowsResolutionDisplay(displays[change.display_id], device, key) ||
      key != change.display_key)
    return {};
  DEVMODEW original{};
  original.dmSize = sizeof(original);
  if (!api.enumerate(device.c_str(), ENUM_CURRENT_SETTINGS, &original)) return {};
  return [device, key, original, api] {
    std::wstring target_device = device;
    std::string current_key;
    // Resolve the native output, falling back to stable DeviceID if Windows
    // renumbered \\.\DISPLAYn. Never apply a saved mode to a different monitor.
    if (!WindowsResolutionDeviceKey(target_device, current_key) ||
        !WindowsResolutionKeyMatches(current_key, key)) {
      if (!FindWindowsDisplayDeviceByKey(key, target_device) ||
          !WindowsResolutionDeviceKey(target_device, current_key) ||
          !WindowsResolutionKeyMatches(current_key, key)) {
        return false;
      }
    }
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (!api.enumerate(target_device.c_str(), ENUM_CURRENT_SETTINGS, &current))
      return false;
    if (SameWindowsResolutionMode(current, original)) return true;
    DEVMODEW restore_mode = original;
    KeepWindowsDisplayLayout(restore_mode, current);
    return RestoreWindowsResolutionMode(target_device.c_str(), restore_mode, api);
  };
}

inline std::vector<DisplayResolutionInfo>
QueryWindowsDisplayResolutions(const std::vector<DisplayInfo> &displays) {
  std::vector<DisplayResolutionInfo> result;
  for (int index = 0;
       index < int(displays.size()) && index < kMaxResolutionDisplays;
       ++index) {
    DisplayResolutionInfo info;
    info.display_id = index;
    std::wstring device;
    if (!ResolveWindowsResolutionDisplay(displays[index], device,
                                         info.display_key))
      continue;
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsW(device.c_str(), ENUM_CURRENT_SETTINGS, &current))
      continue;
    info.current = {int(current.dmPelsWidth), int(current.dmPelsHeight)};
    if (!ValidDisplayResolution(info.current))
      continue;
    for (const auto &mode : WindowsResolutionModes(device.c_str(), current))
      info.modes.push_back({int(mode.dmPelsWidth), int(mode.dmPelsHeight)});
    result.push_back(std::move(info));
  }
  return result;
}

inline bool
ApplyWindowsDisplayResolution(const std::vector<DisplayInfo> &displays,
                              const DisplayResolutionChange &change,
                              const BeforeDisplayModeChange &before = {},
                              bool defer_verification = false) {
  if (change.display_id < 0 || change.display_id >= int(displays.size()))
    return false;
  std::wstring device;
  std::string key;
  if (!ResolveWindowsResolutionDisplay(displays[change.display_id], device,
                                       key) ||
      key != change.display_key) {
    LOG_WARN("Display resolution: request={} slot={} target unavailable or replaced",
             change.request_id, change.display_id);
    return false;
  }
  return ApplyWindowsResolutionMode(device.c_str(), change.resolution, {},
      [&](const DisplayModeRecord &record) {
        return (!before || before(record)) && WindowsResolutionDeviceKey(device, key) &&
               key == change.display_key;
      }, defer_verification);
}

inline bool QueryWindowsCurrentResolution(const wchar_t *device, DEVMODEW *out,
                                          const WindowsResolutionApi &api = {}) {
  if (!device || !device[0] || !out)
    return false;
  DEVMODEW current{};
  current.dmSize = sizeof(current);
  if (!api.enumerate(device, ENUM_CURRENT_SETTINGS, &current))
    return false;
  *out = current;
  return ValidDisplayResolution(
      {int(current.dmPelsWidth), int(current.dmPelsHeight)});
}

inline bool SupportsWindowsResolutionMode(const wchar_t *device,
                                          DisplayResolution requested,
                                          const WindowsResolutionApi &api = {}) {
  if (!device || !device[0] || !ValidDisplayResolution(requested))
    return false;
  DEVMODEW current{};
  if (!QueryWindowsCurrentResolution(device, &current, api))
    return false;
  for (const auto &mode : WindowsResolutionModes(device, current, api)) {
    if (int(mode.dmPelsWidth) == requested.width &&
        int(mode.dmPelsHeight) == requested.height)
      return true;
  }
  return false;
}

} // namespace crossdesk

#endif
