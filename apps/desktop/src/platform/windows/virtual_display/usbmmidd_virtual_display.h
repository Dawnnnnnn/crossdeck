/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_USBMMIDD_VIRTUAL_DISPLAY_H_
#define CROSSDESK_USBMMIDD_VIRTUAL_DISPLAY_H_

#include <Windows.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "crossdeck_vda_client.h"
#include "extended_display_topology_win.h"
#include "usbmmidd_policy.h"
#include "virtual_display_backend.h"

namespace crossdesk {

// Plug/unplug talks to the driver through Amyuni's installer and needs
// administrator rights inside the interactive session. An elevated GUI or
// SYSTEM host provisions locally with its own token.

struct UsbmmiddPackage {
  std::filesystem::path directory;
  std::filesystem::path installer;
  std::filesystem::path inf;  // empty when only the installer is present
  bool Available() const { return !installer.empty(); }
};

// Looks next to the running executable (usbmmidd_v2\, usbmmidd\,
// drivers\usbmmidd_v2\). Both the GUI and the helper live in the same folder.
UsbmmiddPackage LocateUsbmmiddPackage();

struct UsbmmiddStatus {
  bool package_available = false;
  bool driver_installed = false;
  int plugged_monitors = 0;
  std::string package_directory;
};
UsbmmiddStatus QueryUsbmmiddStatus();

// Remember an attached display's current pixel mode for GUI/SYSTEM startup.
// Phantom targets and our own fallback monitor must not overwrite that mode.
VirtualDisplayMode ResolveVirtualDisplayMode(bool remember_attached = true);
// A real active monitor's current mode, or {0, 0} for headless/RDP desktops.
// This probe does not update the remembered mode or change display settings.
VirtualDisplayMode QueryAttachedPhysicalDisplayMode(
    std::wstring* device_name = nullptr);
// After a headless/virtual-display handoff, recover each real screen's native
// preferred pixel mode. Keep rotation and layout; never persist fallback modes.
// Returns false while topology/EDID is settling, so the owner can retry.
bool RestoreAttachedPhysicalDisplayModes(std::string* error = nullptr);

// CCD can enumerate connected targets that Windows has left off the desktop.
bool ReadWindowsDisplayConfig(UINT32 flags, std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                              std::vector<DISPLAYCONFIG_MODE_INFO>& modes);

// GDI adapters attached to the desktop (usbmmidd ONLY).
int CountUsbmmiddMonitors();
// Includes plugged targets which Windows has left off the desktop, or -1 on error.
int CountConnectedUsbmmiddTargets();
// GDI device name of an attached usbmmidd output, or empty while settling.
std::wstring FindUsbmmiddDisplayDeviceName();
// Strictly matches Amyuni usbmmidd ONLY (used by screen_capturer_dxgi.cpp to
// isolate software-cursor / NVIDIA #1105 workaround without affecting
// CrossDeckVda hardware zero-copy capture).
bool IsUsbmmiddDisplayDevice(const std::wstring& device_name);
bool IsUsbmmiddDisplayTarget(const DISPLAYCONFIG_PATH_TARGET_INFO& target);
// Root-enumerated device node present, plugged or not.
bool IsUsbmmiddDriverInstalled();

// Strictly matches CrossDeckVda ONLY.
int CountCrossDeckVdaMonitors();
std::wstring FindCrossDeckVdaDisplayDeviceName();
bool IsCrossDeckVdaDisplayDevice(const std::wstring& device_name);
bool IsCrossDeckVdaDisplayTarget(const DISPLAYCONFIG_PATH_TARGET_INFO& target);
bool FindCrossDeckVdaDeviceNameForTarget(const LUID& adapter_luid,
                                         UINT32 target_id,
                                         std::wstring* device_out,
                                         bool* cloned_out = nullptr);

// Managed virtual display predicates (CrossDeckVda || usbmmidd) for topology,
// headless, privacy, adaptive, and DPI management.
int CountManagedVirtualMonitors();
std::wstring FindManagedVirtualDisplayDeviceName();
bool IsManagedVirtualDisplayDevice(const std::wstring& device_name);
bool IsManagedVirtualDisplayTarget(const DISPLAYCONFIG_PATH_TARGET_INFO& target);

// Unified driver installation entry point: on x64 Win10 1903+, prefers
// CrossDeckVda and seamlessly falls back to usbmmidd_v2 if missing or blocked
// by WDAC / signing policy. On x86, installs usbmmidd_v2 directly.
DWORD InstallPreferredVirtualDisplayDriver(
    std::string* error, VirtualDisplayBackendKind* installed_kind_out = nullptr);

// Each step is idempotent so a retry after a partial failure converges.
DWORD InstallUsbmmiddDriver(const UsbmmiddPackage& package, std::string* error);
bool PlugUsbmmiddMonitor(const UsbmmiddPackage& package, DWORD timeout_ms,
                         std::string* error);
bool UnplugUsbmmiddMonitor(const UsbmmiddPackage& package, DWORD timeout_ms,
                           std::string* error);
bool ChooseUsbmmiddDisplayMode(const std::wstring& device,
                              VirtualDisplayMode requested, VirtualDisplayMode* chosen);
bool ChooseManagedVirtualDisplayMode(const std::wstring& device,
                                     VirtualDisplayMode requested,
                                     VirtualDisplayMode* chosen);
// Returns true when |device_name| currently exposes an exact (width x height)
// 32-bpp mode in its active virtual display driver mode table.
bool UsbmmiddDeviceSupportsMode(const std::wstring& device_name, int width,
                                int height);
// Applies a temporary mode to the managed virtual display only while no
// physical screen is active. Never persists the virtual resolution.
bool ApplyUsbmmiddDisplayMode(VirtualDisplayMode requested, std::string* error);
bool ApplyManagedVirtualDisplayMode(VirtualDisplayMode requested,
                                    std::string* error);
// Applies a temporary (non-persistent) mode to a specific attached managed
// virtual output even when physical monitors exist, after verifying it is not
// cloned with any physical target.
bool ApplyUsbmmiddDisplayModeOnDevice(const std::wstring& device_name,
                                      VirtualDisplayMode requested,
                                      VirtualDisplayMode* applied_mode_out,
                                      std::string* error);
bool ApplyManagedVirtualDisplayModeOnDevice(
    const std::wstring& device_name, VirtualDisplayMode requested,
    VirtualDisplayMode* applied_mode_out, std::string* error);

// usbmmidd unplugs in reverse arrival order. Remember the other connectors
// so recovery cannot unplug a display belonging to another application.
struct UsbmmiddPlug {
  using Target = std::tuple<LONG, DWORD, UINT32>;
  std::optional<std::set<Target>> previous;
  std::optional<Target> added;
};
// Capture waits for a desktop source and applies its mode. A privacy guard
// activates the connected target itself and later releases any owned plug.
bool ProvisionUsbmmiddDisplay(VirtualDisplayMode mode, int* plugged,
                              std::string* error, UsbmmiddPlug* owner = nullptr,
                              bool for_privacy = false);
// Provisions a dedicated usbmmidd virtual display for adaptive resolution
// matching alongside existing physical or headless displays. Ownership is
// tracked strictly in |owner| so it never interferes with headless or privacy
// plugs. Rolls back automatically on any partial failure after plugging.
bool ProvisionAdaptiveUsbmmiddDisplay(VirtualDisplayMode mode, int* plugged,
                                      std::wstring* device_name_out,
                                      VirtualDisplayMode* applied_mode_out,
                                      std::string* error, UsbmmiddPlug* owner,
                                      bool allow_driver_install = false);
// Unplugs up to |count| usbmmidd monitors, including connected inactive ones. A
// monitor plugged by the user or another program is left alone.
bool ReleaseUsbmmiddDisplays(int count, std::string* error, UsbmmiddPlug* owner = nullptr);

// Low-level helper used by both direct elevated provisioning and session_helper
// to plug one usbmmidd connector with strict CCD target identity tracking.
bool ProvisionExtendedUsbmmiddMonitorRaw(
    VirtualDisplayMode mode, int* plugged, UsbmmiddPlug* owner,
    ExtendedDisplayTargetInfo* target_out, std::string* error,
    bool allow_driver_install = false);

// Host readiness snapshot for advertising HostInfo extended-display capability
// and guiding UI prompts (driver missing vs elevation required).
struct ExtendedDisplayHostReadiness {
  bool supported = true;
  bool package_available = false;
  bool driver_installed = false;
  bool has_local_privileges = false;
  bool helper_available = false;
  bool can_provision_now = false;
  bool can_install_driver = false;
  int active_usbmmidd_monitors = 0;
  uint8_t max_extended_displays = kDefaultHostExtendedDisplayMaxCount;
};

ExtendedDisplayHostReadiness QueryExtendedDisplayHostReadiness();

struct ExtendedDisplayDriverInstallResult {
  bool ok = false;
  bool reboot_required = false;
  bool requires_elevation = false;
  bool package_missing = false;
  bool via_helper = false;
  std::string error;
};

// Installs the bundled usbmmidd driver locally (when elevated/SYSTEM) or via
// session_helper (when available and authorized). Idempotent when already
// installed.
ExtendedDisplayDriverInstallResult EnsureUsbmmiddDriverInstalled();

// Ownership handle for an active Windows extended virtual display.
struct ExtendedDisplayHandle {
  bool active = false;
  bool via_helper = false;
  VirtualDisplayBackendKind backend_kind = VirtualDisplayBackendKind::kNone;
  std::shared_ptr<vda::CrossDeckVdaMonitorLease> vda_lease;
  int plugged_count = 0;
  UsbmmiddPlug local_plug;
  ExtendedDisplayTargetInfo target;
  std::wstring device_name;
  HMONITOR monitor = nullptr;
  RECT bounds{0, 0, 0, 0};
  ExtendedDisplayPlacement placement = ExtendedDisplayPlacement::right;
  int applied_width = 0;
  int applied_height = 0;
  int applied_refresh_rate = 0;
  int applied_dpi_percent = 0;
  std::filesystem::path recovery_file_path;
  ExtendedDisplayRecoveryIo recovery_io;
};

struct ExtendedDisplayProvisionRequest {
  ExtendedDisplayPlacement placement = ExtendedDisplayPlacement::right;
  int width = kDefaultExtendedDisplayWidth;
  int height = kDefaultExtendedDisplayHeight;
  int refresh_rate = kDefaultExtendedDisplayRefreshRate;
  int dpi_percent = 0;
  bool has_custom_position = false;
  int custom_left = 0;
  int custom_top = 0;
  bool allow_driver_install = false;
  std::filesystem::path recovery_file_path;
  ExtendedDisplayRecoveryIo recovery_io;
};

struct ExtendedDisplayProvisionOutcome {
  bool ok = false;
  ExtendedDisplayState failure_state = ExtendedDisplayState::failed;
  std::string reason;
  ExtendedDisplayHandle handle;
};

// Default DPI callbacks backed by display_dpi_win.h (MakeDefaultWindowsDpiApi /
// QueryWindowsDpiForDevice / ApplyWindowsDpiForDevice).
ExtendedDisplayDpiOps MakeDefaultExtendedDisplayDpiOps();
int QueryExtendedDisplayDpiPercent(const std::wstring& device_name);
int ApplyExtendedDisplayDpiPercent(const std::wstring& device_name,
                                   int dpi_percent,
                                   bool* applied_out = nullptr,
                                   std::string* reason = nullptr);

// Provisions an independent extended virtual display (auto-selecting direct
// elevated/SYSTEM token or session_helper pipe), persists crash recovery state
// before plugging, breaks Clone/Inactive topology without saving to the Windows
// display database, places the display relative to existing monitors (honoring
// optional custom staggered coordinates and DPI scale), and rolls back
// automatically on any partial failure.
ExtendedDisplayProvisionOutcome ProvisionExtendedUsbmmiddDisplay(
    const ExtendedDisplayProvisionRequest& request);

// Updates placement, resolution, refresh rate, optional DPI scale and optional
// custom coordinates of an active extended virtual display without unplugging,
// without modifying physical primary displays, and without persisting to
// registry/database.
bool UpdateExtendedUsbmmiddLayout(ExtendedDisplayHandle* handle,
                                  ExtendedDisplayPlacement placement, int width,
                                  int height, int refresh_rate,
                                  std::string* error, int dpi_percent = 0,
                                  bool has_custom_position = false,
                                  int custom_left = 0, int custom_top = 0);

// Live geometry probe result for refreshing an active extended virtual display
// after local Windows Display Settings changes (resolution, drag position, DPI).
struct ExtendedDisplayGeometryRefreshResult {
  bool ok = false;
  bool changed = false;
  bool monitor_or_mode_changed = false;
  bool bounds_changed = false;
  bool dpi_changed = false;
  bool placement_changed = false;
  std::wstring device_name;
  HMONITOR monitor = nullptr;
  RECT bounds{0, 0, 0, 0};
  ExtendedDisplayPlacement placement = ExtendedDisplayPlacement::right;
  int applied_width = 0;
  int applied_height = 0;
  int applied_refresh_rate = 0;
  int applied_dpi_percent = 0;
};

// Low-overhead physical-coordinate refresh of HMONITOR, RECT bounds,
// width/height/refresh_rate, inferred placement and optional DPI scale for an
// active extended virtual display. Updates |handle| in place on success.
ExtendedDisplayGeometryRefreshResult RefreshExtendedDisplayGeometry(
    ExtendedDisplayHandle* handle, bool query_dpi = true);

// Releases an owned extended virtual display (local or via session_helper) and
// removes its crash recovery record.
bool ReleaseExtendedUsbmmiddDisplay(ExtendedDisplayHandle* handle,
                                    std::string* error = nullptr);

struct ExtendedDisplayRecoveryCleanupResult {
  bool found_record = false;
  bool owner_still_alive = false;
  bool cleaned = false;
  std::string error;
};

// Startup self-check: inspects extended_display_recovery.json and, if the
// recording owner PID is no longer alive, releases only the recorded virtual
// display target and removes the stale recovery file.
ExtendedDisplayRecoveryCleanupResult CleanupStaleExtendedDisplayRecovery(
    const std::filesystem::path& recovery_file_path = {},
    const ExtendedDisplayRecoveryIo& recovery_io = {},
    bool allow_helper_pipe = true);

}  // namespace crossdesk

#endif  // CROSSDESK_USBMMIDD_VIRTUAL_DISPLAY_H_
