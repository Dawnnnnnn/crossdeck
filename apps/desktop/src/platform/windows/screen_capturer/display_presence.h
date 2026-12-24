/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_DISPLAY_PRESENCE_H_
#define CROSSDESK_DISPLAY_PRESENCE_H_

// clang-format off
#include <Windows.h>
#include <SetupAPI.h>
// clang-format on

#include <algorithm>
#include <cstddef>
#include <cwchar>
#include <string>
#include <vector>

#include "../virtual_display/usbmmidd_policy.h"

namespace crossdesk {

// Without any attached monitor, Windows keeps the desktop on a phantom display
// target with an OS-chosen resolution. DXGI has no output to duplicate there,
// but GDI still reads the composed desktop and input injection keeps working.
enum class DisplayPresence { present, headless, unknown };

struct DisplayPresenceProbe {
  bool query_succeeded = false;   // QueryDisplayConfig returned a topology
  size_t active_paths = 0;        // active display paths, phantom included
  size_t available_targets = 0;   // active paths whose monitor is present
  size_t desktop_devices = 0;     // adapters attached to the desktop
  size_t attached_monitors = 0;   // monitor devices reported active
  size_t identified_targets = 0; // EDID, monitor interface or built-in/IDD target
  size_t unidentified_targets = 0; // available targets with no monitor identity
  size_t target_query_failures = 0;
  size_t embedded_or_virtual_targets = 0; // independent of an external monitor
  size_t internal_panel_targets = 0;
  size_t edid_targets = 0;
  size_t monitor_path_targets = 0;
  LONG query_error = ERROR_SUCCESS;
};

// Pure policy, kept separate from Win32 so it can be tested with fixtures.
inline DisplayPresence ClassifyDisplayPresence(
    const DisplayPresenceProbe& probe, bool capture_stalled = false) {
  if (probe.query_succeeded) {
    if (probe.available_targets > 0) {
      // KVMs can leave an available phantom target with no monitor identity.
      // NVIDIA can also retain an old EDID after unplug; only that ambiguous
      // case needs stalled capture as additional evidence. An active monitor,
      // built-in/IDD target, or failed target query still prevents takeover.
      const bool unidentified_only = probe.identified_targets == 0 &&
          probe.unidentified_targets == probe.available_targets;
      if ((unidentified_only || capture_stalled) && probe.desktop_devices > 0 &&
          probe.attached_monitors == 0 &&
          probe.embedded_or_virtual_targets == 0 &&
          probe.target_query_failures == 0) {
        return DisplayPresence::headless;
      }
      return DisplayPresence::present;
    }
    // A successful empty topology is also headless (e.g. hot unplug), not an
    // API failure. The caller suppresses recovery on the secure desktop.
    return DisplayPresence::headless;
  }
  if (probe.attached_monitors > 0) return DisplayPresence::present;
  if (probe.desktop_devices > 0) return DisplayPresence::headless;
  return DisplayPresence::unknown;
}

// A disconnected session can report zero devices and only a WinDisc desktop.
// Access failures and racing buffer sizes cannot establish display loss.
inline bool HasUnknownEmptyDisplayTopology(const DisplayPresenceProbe& probe) {
  return !probe.query_succeeded && probe.query_error != ERROR_ACCESS_DENIED &&
         probe.query_error != ERROR_INSUFFICIENT_BUFFER &&
         probe.active_paths == 0 && probe.available_targets == 0 &&
         probe.desktop_devices == 0 && probe.attached_monitors == 0;
}

inline bool IsInternalPanelTarget(
    DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY technology) {
  switch (technology) {
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL:
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS:
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED:
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED:
      return true;
    default:
      return false;
  }
}

inline bool IsEmbeddedOrVirtualTarget(
    DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY technology) {
  return IsInternalPanelTarget(technology) ||
         technology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_MIRACAST ||
         technology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED ||
         technology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL;
}

// A closed laptop can keep its EDID and logical desktop after the panel's
// monitor interface disappears. GDI can still read this composed desktop.
inline bool PreferGdiForClosedPanel(const DisplayPresenceProbe& probe,
                                    bool lid_closed, bool previously_preferred) {
  if (!probe.query_succeeded || probe.target_query_failures != 0)
    return previously_preferred;
  // The lid-open event can arrive before the panel's monitor interface. Keep
  // serving frames until CCD or EnumDisplayDevices shows the topology changed.
  return (lid_closed || previously_preferred) && probe.active_paths == 1 &&
         probe.available_targets == 1 && probe.internal_panel_targets == 1 &&
         probe.monitor_path_targets == 0 &&
         probe.desktop_devices == 1 && probe.attached_monitors == 0;
}

inline bool HasDisplayTargetIdentity(
    const DISPLAYCONFIG_TARGET_DEVICE_NAME& target) {
  return IsEmbeddedOrVirtualTarget(target.outputTechnology) ||
         target.flags.edidIdsValid ||
         (target.monitorDevicePath[0] != L'\0' &&
          !ContainsCaseInsensitive(target.monitorDevicePath, L"Default_Monitor"));
}

inline bool IsCrossDeckVdaAdapterInterface(const wchar_t* adapter_device_path) {
  if (adapter_device_path == nullptr || adapter_device_path[0] == L'\0') {
    return false;
  }
  const std::wstring path(adapter_device_path);
  if (IsCrossDeckVdaAdapterDevicePath(path)) return true;

  // Root-enumerated devices created via DICD_GENERATE_ID have an interface path
  // like "\\?\ROOT#DISPLAY#0001#{...}". Resolve SPDRP_HARDWAREID via SetupAPI
  // so CrossDeckVda ("Root\CrossDeck\VDA") is identified reliably.
  HDEVINFO set = SetupDiCreateDeviceInfoList(nullptr, nullptr);
  if (set == INVALID_HANDLE_VALUE) return false;
  SP_DEVICE_INTERFACE_DATA iface{};
  iface.cbSize = sizeof(iface);
  SP_DEVINFO_DATA device{};
  device.cbSize = sizeof(device);
  std::vector<std::wstring> hardware_ids;
  if (SetupDiOpenDeviceInterfaceW(set, adapter_device_path, 0, &iface)) {
    DWORD needed = 0;
    SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &needed, nullptr);
    if (needed >= sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
      std::vector<BYTE> buffer(needed, 0);
      SP_DEVICE_INTERFACE_DETAIL_DATA_W* detail =
          reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
      detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
      if (SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, needed, nullptr,
                                           &device)) {
        DWORD hwid_bytes = 0;
        SetupDiGetDeviceRegistryPropertyW(set, &device, SPDRP_HARDWAREID,
                                          nullptr, nullptr, 0, &hwid_bytes);
        if (hwid_bytes >= sizeof(wchar_t)) {
          std::vector<wchar_t> hwid_buf(hwid_bytes / sizeof(wchar_t) + 2u,
                                        L'\0');
          if (SetupDiGetDeviceRegistryPropertyW(
                  set, &device, SPDRP_HARDWAREID, nullptr,
                  reinterpret_cast<BYTE*>(hwid_buf.data()),
                  static_cast<DWORD>(hwid_buf.size() * sizeof(wchar_t)),
                  nullptr)) {
            for (const wchar_t* id = hwid_buf.data(); *id != L'\0';
                 id += std::wcslen(id) + 1u) {
              hardware_ids.emplace_back(id);
            }
          }
        }
      }
    }
  }
  SetupDiDestroyDeviceInfoList(set);
  return IsCrossDeckVdaTargetByPathOrHardwareIds(path, hardware_ids);
}

inline DisplayPresenceProbe ProbeDisplayPresence() {
  DisplayPresenceProbe probe;
  // The buffer size can change between the two calls during a topology
  // change; a few retries cover that window.
  for (int attempt = 0; attempt < 4 && !probe.query_succeeded; ++attempt) {
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    probe.query_error = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS,
                                                   &path_count, &mode_count);
    if (probe.query_error != ERROR_SUCCESS) break;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths((std::max)(path_count, 1u));
    std::vector<DISPLAYCONFIG_MODE_INFO> modes((std::max)(mode_count, 1u));
    probe.query_error = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count,
                                           paths.data(), &mode_count,
                                           modes.data(), nullptr);
    if (probe.query_error == ERROR_INSUFFICIENT_BUFFER) continue;
    if (probe.query_error != ERROR_SUCCESS) break;
    probe.query_succeeded = true;
    for (UINT32 index = 0; index < path_count; ++index) {
      if (!(paths[index].flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
      ++probe.active_paths;
      // A removed monitor can leave its path active while the target is gone.
      const auto& info = paths[index].targetInfo;
      if (!info.targetAvailable) continue;
      ++probe.available_targets;
      if (IsInternalPanelTarget(info.outputTechnology)) ++probe.internal_panel_targets;
      bool is_vda_target = false;
      if (IsEmbeddedOrVirtualTarget(info.outputTechnology)) {
        ++probe.embedded_or_virtual_targets;
      } else {
        // CrossDeckVda reports HDMI outputTechnology for Win11 HDR10 support.
        // Classify it as a virtual target so capture_stalled never mistakes an
        // active CrossDeckVda desktop for a headless phantom monitor.
        DISPLAYCONFIG_ADAPTER_NAME adapter_name{};
        adapter_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
        adapter_name.header.size = sizeof(adapter_name);
        adapter_name.header.adapterId = info.adapterId;
        if (DisplayConfigGetDeviceInfo(&adapter_name.header) == ERROR_SUCCESS &&
            IsCrossDeckVdaAdapterInterface(adapter_name.adapterDevicePath)) {
          is_vda_target = true;
          ++probe.embedded_or_virtual_targets;
        }
      }
      DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
      target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
      target.header.size = sizeof(target);
      target.header.adapterId = info.adapterId;
      target.header.id = info.id;
      if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS) {
        ++probe.target_query_failures;
      } else {
        if (target.flags.edidIdsValid) ++probe.edid_targets;
        if (target.monitorDevicePath[0] != L'\0') ++probe.monitor_path_targets;
        if (is_vda_target || HasDisplayTargetIdentity(target)) {
          ++probe.identified_targets;
        } else {
          ++probe.unidentified_targets;
        }
      }
    }
  }
  for (DWORD index = 0;; ++index) {
    DISPLAY_DEVICEW adapter{sizeof(adapter)};
    if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) break;
    if (!(adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
    ++probe.desktop_devices;
    for (DWORD child = 0;; ++child) {
      DISPLAY_DEVICEW monitor{sizeof(monitor)};
      if (!EnumDisplayDevicesW(adapter.DeviceName, child, &monitor, 0)) break;
      if (monitor.StateFlags & DISPLAY_DEVICE_ACTIVE) ++probe.attached_monitors;
    }
  }
  return probe;
}

}  // namespace crossdesk

#endif  // CROSSDESK_DISPLAY_PRESENCE_H_
