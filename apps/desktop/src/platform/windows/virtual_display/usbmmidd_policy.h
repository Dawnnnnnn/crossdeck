/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_USBMMIDD_POLICY_H_
#define CROSSDESK_USBMMIDD_POLICY_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cwctype>
#include <limits>
#include <string>
#include <vector>

namespace crossdesk {

// Amyuni "USB Mobile Monitor" indirect display driver (usbmmidd_v2). The
// package ships x86/x64 installers, usbmmIdd.inf/.cat and usbmmIdd.dll. It
// is bundled from apps/desktop/resources/windows/usbmmidd_v2 by the installer
// and the portable archive; a user may also drop it next to the executables.
inline constexpr wchar_t kUsbmmiddHardwareId[] = L"usbmmidd";
// Set when CrossDeck itself installed the driver. The NSIS uninstaller reads
// it (64-bit registry view) and removes the driver only in that case.
inline constexpr wchar_t kUsbmmiddInstallMarkerKey[] = L"SOFTWARE\\CrossDeck";
inline constexpr wchar_t kUsbmmiddInstallMarkerValue[] =
    L"UsbmmiddDriverInstalled";
inline constexpr wchar_t kUsbmmiddAdapterDescription[] =
    L"USB Mobile Monitor Virtual Display";
inline constexpr wchar_t kUsbmmiddInfName[] = L"usbmmidd.inf";
inline constexpr const wchar_t* kUsbmmiddPackageDirectories[] = {
    L"usbmmidd_v2", L"usbmmidd", L"drivers\\usbmmidd_v2"};
// The driver accepts up to four monitors; remote capture needs one.
inline constexpr int kUsbmmiddMaxMonitors = 4;

// Session helper IPC sub-protocol (see session_helper_shared.h for the pipe).
// Plug/unplug run asynchronously in the helper; poll the status command.
inline constexpr char kCrossDeskVirtualDisplayStatusCommand[] =
    "virtual-display-status";
inline constexpr char kCrossDeskVirtualDisplayPlugCommandPrefix[] =
    "virtual-display-plug:";
inline constexpr char kCrossDeskPrivacyDisplayPlugCommand[] = "virtual-display-plug:privacy";
inline constexpr char kCrossDeskVirtualDisplayUnplugCommand[] =
    "virtual-display-unplug";
inline constexpr char kCrossDeskPrivacyDisplayUnplugCommand[] = "virtual-display-unplug:privacy";
inline constexpr char kCrossDeskExtendedDisplayPlugCommandPrefix[] =
    "virtual-display-plug:extended:";
inline constexpr char kCrossDeskExtendedDisplayUnplugCommand[] =
    "virtual-display-unplug:extended";
inline constexpr char kCrossDeskVirtualDisplayInstallDriverCommand[] =
    "virtual-display-install-driver";

struct VirtualDisplayMode {
  int width = 0;
  int height = 0;
  bool operator==(const VirtualDisplayMode& other) const {
    return width == other.width && height == other.height;
  }
  bool operator!=(const VirtualDisplayMode& other) const {
    return !(*this == other);
  }
};

inline constexpr VirtualDisplayMode kDefaultVirtualDisplayMode{1920, 1080};

inline bool ContainsCaseInsensitive(const std::wstring& haystack,
                                    const std::wstring& needle) {
  if (needle.empty()) return true;
  if (haystack.size() < needle.size()) return false;
  const auto it = std::search(
      haystack.begin(), haystack.end(), needle.begin(), needle.end(),
      [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
  return it != haystack.end();
}

// EnumDisplayDevices reports the adapter description plus a PnP id such as
// "PCI\VEN_..." or "ROOT\DISPLAY\0000".
//
// CRITICAL PREDICATE ISOLATION:
// - IsUsbmmiddAdapter MUST ONLY match Amyuni usbmmidd (software cursor / NVIDIA
//   WGC-WARP workaround in screen_capturer_dxgi.cpp:468-481).
// - IsCrossDeckVdaAdapter MUST ONLY match CrossDeckVda (native DXGI DDA GPU
//   zero-copy + hardware cursor + 4:4:4 + HDR10).
// - IsManagedVirtualDisplayAdapter matches either CrossDeck-managed virtual
//   display driver for topology, privacy, DPI, and headless management.
inline bool IsUsbmmiddAdapter(const std::wstring& device_string,
                              const std::wstring& device_id) {
  return ContainsCaseInsensitive(device_id, kUsbmmiddHardwareId) ||
         ContainsCaseInsensitive(device_string, kUsbmmiddAdapterDescription);
}

inline constexpr wchar_t kCrossDeckVdaPolicyHardwareId[] =
    L"Root\\CrossDeck\\VDA";
inline constexpr wchar_t kCrossDeckVdaPolicyHardwareIdPathToken[] =
    L"ROOT#CROSSDECK#VDA";
inline constexpr wchar_t kCrossDeckVdaPolicyAdapterDescription[] =
    L"CrossDeck Virtual Display Adapter";

inline bool IsCrossDeckVdaAdapterDevicePath(const std::wstring& adapter_path) {
  return ContainsCaseInsensitive(adapter_path,
                                 kCrossDeckVdaPolicyHardwareIdPathToken) ||
         ContainsCaseInsensitive(adapter_path, kCrossDeckVdaPolicyHardwareId);
}

inline bool EqualsCaseInsensitive(const std::wstring& a,
                                  const std::wstring& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::towlower(a[i]) != std::towlower(b[i])) return false;
  }
  return true;
}

inline bool MatchesCrossDeckVdaHardwareIds(
    const std::vector<std::wstring>& hardware_ids) {
  const std::wstring expected(kCrossDeckVdaPolicyHardwareId);
  for (const auto& id : hardware_ids) {
    if (EqualsCaseInsensitive(id, expected)) return true;
  }
  return false;
}

// DICD_GENERATE_ID assigns root-enumerated display adapters an instance path
// like "\\?\ROOT#DISPLAY#0001#{...}" that does NOT contain "ROOT#CROSSDECK#VDA".
// Always combine fast path matching with SetupAPI SPDRP_HARDWAREID verification.
inline bool IsCrossDeckVdaTargetByPathOrHardwareIds(
    const std::wstring& adapter_path,
    const std::vector<std::wstring>& hardware_ids) {
  return IsCrossDeckVdaAdapterDevicePath(adapter_path) ||
         MatchesCrossDeckVdaHardwareIds(hardware_ids);
}

inline bool IsCrossDeckVdaAdapter(const std::wstring& device_string,
                                  const std::wstring& device_id) {
  return ContainsCaseInsensitive(device_string,
                                 kCrossDeckVdaPolicyAdapterDescription) ||
         IsCrossDeckVdaAdapterDevicePath(device_id);
}

inline bool IsManagedVirtualDisplayAdapter(const std::wstring& device_string,
                                           const std::wstring& device_id) {
  return IsCrossDeckVdaAdapter(device_string, device_id) ||
         IsUsbmmiddAdapter(device_string, device_id);
}

// Exact match first; otherwise the largest mode that fits inside the request,
// so a 4K request on a 1080p-only package still yields the best available
// picture; otherwise the smallest mode the driver offers.
inline bool ChooseVirtualDisplayMode(
    const std::vector<VirtualDisplayMode>& supported,
    VirtualDisplayMode requested, VirtualDisplayMode* chosen) {
  if (chosen == nullptr || supported.empty()) return false;
  const VirtualDisplayMode* best = nullptr;
  const VirtualDisplayMode* smallest = nullptr;
  auto area = [](const VirtualDisplayMode& mode) {
    return static_cast<long long>(mode.width) * mode.height;
  };
  for (const auto& mode : supported) {
    if (mode.width <= 0 || mode.height <= 0) continue;
    if (mode == requested) {
      *chosen = mode;
      return true;
    }
    if (mode.width <= requested.width && mode.height <= requested.height &&
        (best == nullptr || area(mode) > area(*best))) {
      best = &mode;
    }
    if (smallest == nullptr || area(mode) < area(*smallest)) smallest = &mode;
  }
  if (best != nullptr) {
    *chosen = *best;
    return true;
  }
  if (smallest != nullptr) {
    *chosen = *smallest;
    return true;
  }
  return false;
}

// "virtual-display-plug:1920x1080"
inline std::string BuildVirtualDisplayPlugCommand(VirtualDisplayMode mode,
                                                  bool for_privacy = false) {
  return (for_privacy ? std::string(kCrossDeskPrivacyDisplayPlugCommand) + ":"
                      : std::string(kCrossDeskVirtualDisplayPlugCommandPrefix)) +
         std::to_string(mode.width) + "x" + std::to_string(mode.height);
}

inline bool ParseVirtualDisplayPlugCommand(const std::string& command,
                                           VirtualDisplayMode* mode,
                                           bool for_privacy = false) {
  if (mode == nullptr) return false;
  const std::string prefix = for_privacy ? std::string(kCrossDeskPrivacyDisplayPlugCommand) + ":"
                                         : kCrossDeskVirtualDisplayPlugCommandPrefix;
  if (command.rfind(prefix, 0) != 0) return false;
  const std::string payload = command.substr(prefix.size());
  const size_t separator = payload.find('x');
  if (separator == std::string::npos || separator == 0 ||
      separator + 1 >= payload.size()) {
    return false;
  }
  char* end = nullptr;
  const long width = std::strtol(payload.c_str(), &end, 10);
  if (end != payload.c_str() + separator) return false;
  const long height = std::strtol(payload.c_str() + separator + 1, &end, 10);
  if (end == nullptr || *end != '\0') return false;
  if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return false;
  mode->width = static_cast<int>(width);
  mode->height = static_cast<int>(height);
  return true;
}

// "virtual-display-plug:extended:1920x1080:12345"
inline std::string BuildExtendedDisplayPlugCommand(VirtualDisplayMode mode,
                                                   uint32_t caller_pid) {
  return std::string(kCrossDeskExtendedDisplayPlugCommandPrefix) +
         std::to_string(mode.width) + "x" + std::to_string(mode.height) + ":" +
         std::to_string(caller_pid);
}

inline bool ParseExtendedDisplayPlugCommand(const std::string& command,
                                            VirtualDisplayMode* mode,
                                            uint32_t* caller_pid) {
  if (mode == nullptr || caller_pid == nullptr) return false;
  const std::string prefix(kCrossDeskExtendedDisplayPlugCommandPrefix);
  if (command.rfind(prefix, 0) != 0) return false;
  const std::string payload = command.substr(prefix.size());
  const size_t x_pos = payload.find('x');
  if (x_pos == std::string::npos || x_pos == 0) return false;
  const size_t colon_pos = payload.find(':', x_pos + 1);
  if (colon_pos == std::string::npos || colon_pos <= x_pos + 1 ||
      colon_pos + 1 >= payload.size()) {
    return false;
  }

  auto parse_uint = [](const std::string& text, size_t begin, size_t end,
                       uint64_t max_value, uint64_t* out) -> bool {
    if (begin >= end || end - begin > 10) return false;
    uint64_t value = 0;
    for (size_t i = begin; i < end; ++i) {
      const unsigned char ch = static_cast<unsigned char>(text[i]);
      if (ch < '0' || ch > '9') return false;
      value = value * 10u + static_cast<uint64_t>(ch - '0');
      if (value > max_value) return false;
    }
    *out = value;
    return true;
  };

  uint64_t width = 0;
  uint64_t height = 0;
  uint64_t pid = 0;
  if (!parse_uint(payload, 0, x_pos, 16384u, &width) ||
      !parse_uint(payload, x_pos + 1, colon_pos, 16384u, &height) ||
      !parse_uint(payload, colon_pos + 1, payload.size(),
                  static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)()),
                  &pid)) {
    return false;
  }
  if (width == 0 || height == 0) return false;
  mode->width = static_cast<int>(width);
  mode->height = static_cast<int>(height);
  *caller_pid = static_cast<uint32_t>(pid);
  return true;
}

}  // namespace crossdesk

#endif  // CROSSDESK_USBMMIDD_POLICY_H_
