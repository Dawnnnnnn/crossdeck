/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "virtual_display_provisioner.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "adaptive_display_matcher.h"
#include "display_info.h"
#include "display_label.h"
#include "display_presence.h"
#include "display_resolution_win.h"
#include "interactive_desktop.h"
#include "named_pipe_deadline.h"
#include "pipe_security.h"
#include "rd_log.h"
#include "screen_capturer.h"
#include "session_helper_shared.h"
#include "usbmmidd_virtual_display.h"
#include "../privacy/privacy_display_off.h"

namespace crossdesk {

namespace {

using Json = nlohmann::json;

constexpr DWORD kHelperStatusTimeoutMs = 500;
constexpr DWORD kHelperCommandTimeoutMs = 2000;
constexpr DWORD kHelperPollIntervalMs = 250;
constexpr DWORD kPlugTimeoutMs = 20 * 1000;
constexpr DWORD kInstallAndPlugTimeoutMs = 120 * 1000;
constexpr DWORD kUnplugTimeoutMs = 10 * 1000;
constexpr DWORD kPresenceSettleTimeoutMs = 5 * 1000;

bool HasProvisioningPrivileges() {
  BYTE admin_sid[SECURITY_MAX_SID_SIZE];
  DWORD size = sizeof(admin_sid);
  BOOL member = FALSE;
  return CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid, &size) &&
         CheckTokenMembership(nullptr, admin_sid, &member) && member;
}

struct HelperVirtualDisplayStatus {
  bool ok = false;
  bool package_available = false;
  bool driver_installed = false;
  int plugged_monitors = 0;
  bool busy = false;
  std::string last_error;
  std::string error;  // transport or helper-reported error
};

std::wstring OwnSessionHelperPipeName() {
  DWORD session_id = 0xFFFFFFFF;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) return {};
  std::vector<uint8_t> raw;
  std::string err;
  DWORD code = ERROR_SUCCESS;
  if (QueryNamedPipeWithDeadline(L"\\\\.\\pipe\\CrossDeckService", "status",
                                 300, &raw, &err, &code) &&
      IsJsonNestingWithinLimit(std::string_view(
          reinterpret_cast<const char*>(raw.data()), raw.size()))) {
    const Json st = Json::parse(raw.begin(), raw.end(), nullptr, false);
    if (st.is_object() && st.value("ok", false)) {
      const std::string pipe_utf8 =
          st.value("session_helper_pipe_name", std::string());
      if (!pipe_utf8.empty()) {
        const int needed = MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, pipe_utf8.c_str(),
            static_cast<int>(pipe_utf8.size()), nullptr, 0);
        if (needed > 0) {
          std::wstring pipe_w(static_cast<size_t>(needed), L'\0');
          if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                  pipe_utf8.c_str(),
                                  static_cast<int>(pipe_utf8.size()),
                                  pipe_w.data(), needed) == needed &&
              pipe_w.rfind(kCrossDeskSessionHelperPipePrefix, 0) == 0) {
            return pipe_w;
          }
        }
      }
    }
  }
  return GetCrossDeskSessionHelperPipeName(session_id);
}

bool QueryHelper(const std::wstring& pipe, const std::string& command,
                 DWORD timeout_ms, Json* json, std::string* error) {
  std::vector<uint8_t> response;
  DWORD code = 0;
  if (!QueryNamedPipeWithDeadline(pipe, command, timeout_ms, &response, error,
                                  &code)) {
    *error += ":" + std::to_string(code);
    return false;
  }
  if (!IsJsonNestingWithinLimit(
          std::string_view(reinterpret_cast<const char*>(response.data()),
                           response.size()))) {
    *error = "invalid_helper_json_depth";
    return false;
  }
  *json = Json::parse(response.begin(), response.end(), nullptr, false);
  if (json->is_discarded() || !json->is_object()) {
    *error = "invalid_helper_json";
    return false;
  }
  if (!json->value("ok", false)) {
    *error = json->value("error", std::string("helper_error"));
    return false;
  }
  return true;
}

HelperVirtualDisplayStatus QueryHelperStatus(const std::wstring& pipe) {
  HelperVirtualDisplayStatus status;
  Json json;
  if (!QueryHelper(pipe, kCrossDeskVirtualDisplayStatusCommand,
                   kHelperStatusTimeoutMs, &json, &status.error)) {
    return status;
  }
  status.ok = true;
  status.package_available = json.value("package_available", false);
  status.driver_installed = json.value("driver_installed", false);
  status.plugged_monitors = json.value("plugged_monitors", 0);
  status.busy = json.value("busy", false);
  status.last_error = json.value("last_error", std::string());
  return status;
}

// Waits for the helper job to finish; returns false with the job's error.
// |cancelled| stops the wait early (the helper job itself keeps running).
bool WaitForHelperJob(const std::wstring& pipe, DWORD timeout_ms,
                      const std::function<bool()>& cancelled,
                      HelperVirtualDisplayStatus* final_status,
                      std::string* error) {
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (true) {
    *final_status = QueryHelperStatus(pipe);
    if (!final_status->ok) {
      *error = final_status->error;
      return false;
    }
    if (!final_status->busy) {
      if (!final_status->last_error.empty()) {
        *error = final_status->last_error;
        return false;
      }
      return true;
    }
    if (cancelled()) {
      *error = "cancelled";
      return false;
    }
    if (GetTickCount64() >= deadline) {
      *error = "helper_job_timeout";
      return false;
    }
    Sleep(kHelperPollIntervalMs);
  }
}

bool WaitForDisplayPresence(DWORD timeout_ms,
                            const std::function<bool()>& cancelled) {
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (true) {
    if (ClassifyDisplayPresence(ProbeDisplayPresence()) ==
        DisplayPresence::present) {
      return true;
    }
    if (cancelled() || GetTickCount64() >= deadline) return false;
    Sleep(kHelperPollIntervalMs);
  }
}

}  // namespace

bool VirtualDisplayProvisioner::AcquireViaCrossDeckVda(
    VirtualDisplayMode mode, int refresh_hz, std::string* error,
    bool for_privacy) {
  if (IsCrossDeckVdaPolicyBlocked() ||
      !vda::IsCurrentSystemEligibleForCrossDeckVda()) {
    return false;
  }

  bool interface_ready = vda::ProbeCrossDeckVdaInterface();
  if (!interface_ready && !Cancelled()) {
    const auto pkg = vda::LocateCrossDeckVdaPackage();
    if (pkg.Available()) {
      if (HasProvisioningPrivileges()) {
        const auto install_res = vda::InstallCrossDeckVdaDriver(pkg);
        if (install_res.status ==
            vda::CrossDeckVdaInstallStatus::kBlockedByPolicy) {
          MarkCrossDeckVdaPolicyBlocked();
        }
        if (install_res.status == vda::CrossDeckVdaInstallStatus::kSuccess) {
          interface_ready = vda::ProbeCrossDeckVdaInterface();
        } else if (!install_res.error.empty()) {
          *error = install_res.error;
        }
      } else {
        // Non-elevated process: ask session helper to install driver once, then
        // open the CrossDeckVda IOCTL handle directly in this process.
        const std::wstring pipe = OwnSessionHelperPipeName();
        if (!pipe.empty()) {
          HelperVirtualDisplayStatus status = QueryHelperStatus(pipe);
          const auto cancelled = [this] { return Cancelled(); };
          if (status.ok && status.busy) {
            std::string busy_err;
            WaitForHelperJob(pipe, kUnplugTimeoutMs, cancelled, &status,
                             &busy_err);
          }
          if (status.ok && !status.busy && !Cancelled()) {
            Json json;
            std::string cmd_err;
            if (QueryHelper(pipe, kCrossDeskVirtualDisplayInstallDriverCommand,
                            kHelperCommandTimeoutMs, &json, &cmd_err)) {
              std::string job_err;
              WaitForHelperJob(pipe, kInstallAndPlugTimeoutMs, cancelled,
                               &status, &job_err);
              interface_ready = vda::ProbeCrossDeckVdaInterface();
            }
          }
        }
      }
    }
  }

  if (!interface_ready || Cancelled()) {
    if (Cancelled()) *error = "cancelled";
    return false;
  }

  if (vda_lease_ != nullptr) {
    vda_lease_->Release();
    vda_lease_.reset();
  }
  auto lease = std::make_shared<vda::CrossDeckVdaMonitorLease>();
  const vda::VdaMonitorRole role = for_privacy ? vda::VdaMonitorRole::kPrivacy
                                               : vda::VdaMonitorRole::kHeadless;
  std::string vda_err;
  if (!lease->Acquire(role, mode.width, mode.height, refresh_hz, &vda_err)) {
    *error = vda_err;
    return false;
  }
  vda_lease_ = std::move(lease);
  active_backend_ = VirtualDisplayBackendKind::kCrossDeckVda;
  via_helper_ = false;
  privacy_helper_ = false;
  return true;
}

bool VirtualDisplayProvisioner::AcquireViaHelper(VirtualDisplayMode mode,
                                                 std::string* error,
                                                 bool* helper_reachable, bool for_privacy) {
  *helper_reachable = false;
  const std::wstring pipe = OwnSessionHelperPipeName();
  if (pipe.empty()) {
    *error = "session_id_unavailable";
    return false;
  }
  HelperVirtualDisplayStatus status = QueryHelperStatus(pipe);
  if (!status.ok) {
    *error = status.error;
    return false;
  }
  *helper_reachable = true;
  if (!status.package_available) {
    *error = "usbmmidd_package_missing";
    return false;
  }
  const auto cancelled = [this] { return Cancelled(); };
  if (status.busy) {
    // A previous unplug may still be running; let it finish first.
    if (!WaitForHelperJob(pipe, kUnplugTimeoutMs, cancelled, &status, error))
      return false;
  }
  Json json;
  privacy_helper_ = for_privacy;
  const auto command = BuildVirtualDisplayPlugCommand(mode, for_privacy);
  if (!QueryHelper(pipe, command, kHelperCommandTimeoutMs, &json, error)) {
    if (!for_privacy || *error != "invalid_virtual_display_mode") return false;
    error->clear();
    if (!QueryHelper(pipe, kCrossDeskPrivacyDisplayPlugCommand,
                     kHelperCommandTimeoutMs, &json, error)) {
      // Helpers predating privacy ownership can only provision a missing display.
      if (*error != "invalid_virtual_display_mode" || CountConnectedUsbmmiddTargets() != 0)
        return false;
      privacy_helper_ = false;
      error->clear();
      if (!QueryHelper(pipe, BuildVirtualDisplayPlugCommand(mode),
                       kHelperCommandTimeoutMs, &json, error)) return false;
    }
  }
  const DWORD timeout =
      status.driver_installed ? kPlugTimeoutMs : kInstallAndPlugTimeoutMs;
  if (!WaitForHelperJob(pipe, timeout, cancelled, &status, error)) {
    // A privacy plug can still finish after an IPC failure or cancellation.
    // The matching unplug only releases monitors owned by this privacy job.
    if (privacy_helper_ || *error == "cancelled") pending_helper_release_ = true;
    return false;
  }
  if (!for_privacy && status.plugged_monitors <= 0) {
    *error = "usbmmidd_monitor_not_attached";
    return false;
  }
  return true;
}

bool VirtualDisplayProvisioner::AcquireLocally(VirtualDisplayMode mode,
                                               std::string* error, bool for_privacy) {
  if (!LocateUsbmmiddPackage().Available()) {
    *error = "usbmmidd_package_missing";
    return false;
  }
  // A failed or detached plug can still occupy a driver connector. Reconcile
  // its identity before a retry overwrites the local ownership record.
  if (plugged_locally_ > 0 &&
      !ReleaseUsbmmiddDisplays(plugged_locally_, error, &local_plug_)) return false;
  return ProvisionUsbmmiddDisplay(mode, &plugged_locally_, error, &local_plug_, for_privacy);
}

bool VirtualDisplayProvisioner::Acquire(VirtualDisplayMode mode,
                                        std::string* error, bool for_privacy,
                                        int refresh_hz) {
  std::string local_error;
  if (error == nullptr) error = &local_error;
  if (Cancelled()) {
    *error = "cancelled";
    return false;
  }
  if (active_.load(std::memory_order_relaxed)) {
    if (active_backend_ == VirtualDisplayBackendKind::kCrossDeckVda &&
        vda_lease_ && vda_lease_->Active() && CountCrossDeckVdaMonitors() > 0) {
      if (ApplyManagedVirtualDisplayMode(mode, error)) {
        return true;
      }
      std::string update_err;
      if (vda_lease_->UpdateModes(mode.width, mode.height, refresh_hz,
                                  &update_err)) {
        const ULONGLONG deadline = GetTickCount64() + 800u;
        while (true) {
          if (ApplyManagedVirtualDisplayMode(mode, error)) {
            return true;
          }
          if (Cancelled() || GetTickCount64() >= deadline) break;
          Sleep(50u);
        }
      }
      return false;
    }
    if (active_backend_ != VirtualDisplayBackendKind::kCrossDeckVda &&
        CountUsbmmiddMonitors() > 0) {
      return ApplyUsbmmiddDisplayMode(mode, error);
    }
    // Windows can remove a boot-time target while restoring display topology.
    LOG_WARN("Virtual display target disappeared; recreating it");
    active_.store(false, std::memory_order_relaxed);
    if (vda_lease_ != nullptr) {
      vda_lease_->Release();
      vda_lease_.reset();
    }
    active_backend_ = VirtualDisplayBackendKind::kNone;
    via_helper_ = pending_helper_release_ = false;
  }

  const ULONGLONG started = GetTickCount64();
  std::string vda_error;
  if (AcquireViaCrossDeckVda(mode, refresh_hz, &vda_error, for_privacy)) {
    if (!for_privacy) {
      if (!WaitForDisplayPresence(kPresenceSettleTimeoutMs,
                                  [this] { return Cancelled(); })) {
        LOG_WARN("Virtual display (CrossDeckVda): monitor attached but no "
                 "display target became available within {} ms",
                 kPresenceSettleTimeoutMs);
      }
      std::string mode_error;
      if (!ApplyManagedVirtualDisplayMode(mode, &mode_error)) {
        LOG_WARN("Virtual display (CrossDeckVda): keeping driver mode, "
                 "error={}",
                 mode_error);
      }
    }
    active_.store(true, std::memory_order_relaxed);
    LOG_INFO("Virtual display: CrossDeckVda monitor ready via IOCTL in {} ms "
             "(requested {}x{}@{}Hz)",
             GetTickCount64() - started, mode.width, mode.height, refresh_hz);
    return true;
  }
  if (Cancelled()) {
    *error = "cancelled";
    return false;
  }
  if (!vda_error.empty()) {
    LOG_INFO("Virtual display: CrossDeckVda unavailable ({}); falling back to "
             "usbmmidd_v2",
             vda_error);
  }

  bool helper_reachable = false;
  bool ok = false;
  if (HasProvisioningPrivileges()) {
    // A user-token helper cannot inspect/authorize a SYSTEM caller. SYSTEM
    // and elevated GUI hosts already have the rights required by the driver.
    LOG_INFO("Virtual display: provisioning with this host's administrator/SYSTEM token");
    ok = AcquireLocally(mode, error, for_privacy);
    via_helper_ = false;
  } else {
    ok = AcquireViaHelper(mode, error, &helper_reachable, for_privacy);
    via_helper_ = ok;
    if (!ok && !helper_reachable && *error != "cancelled") {
      LOG_INFO("Virtual display: session helper unreachable ({}), trying in-process provisioning", *error);
      error->clear();
      ok = AcquireLocally(mode, error, for_privacy);
    }
  }
  if (!ok) {
    LOG_WARN("Virtual display: provisioning failed after {} ms, error={}",
             GetTickCount64() - started, *error);
    return false;
  }
  // The desktop moves onto the new target asynchronously; DXGI needs it.
  if (!for_privacy &&
      !WaitForDisplayPresence(kPresenceSettleTimeoutMs, [this] { return Cancelled(); })) {
    LOG_WARN("Virtual display: monitor plugged but no display target became "
             "available within {} ms",
             kPresenceSettleTimeoutMs);
  }
  active_backend_ = VirtualDisplayBackendKind::kUsbmmidd;
  active_.store(true, std::memory_order_relaxed);
  LOG_INFO("Virtual display: usbmmidd monitor ready via {} in {} ms "
           "(requested {}x{})",
           via_helper_ ? "session helper" : "this process",
           GetTickCount64() - started, mode.width, mode.height);
  return true;
}

void VirtualDisplayProvisioner::Release() {
  const bool was_active = active_.exchange(false, std::memory_order_relaxed);
  if (vda_lease_ != nullptr) {
    vda_lease_->Release();
    vda_lease_.reset();
    active_backend_ = VirtualDisplayBackendKind::kNone;
    LOG_INFO("Virtual display: CrossDeckVda monitor released");
    return;
  }
  // via_helper_ is only set by a completed helper plug; a cancelled one is
  // tracked by pending_helper_release_ instead.
  const bool release_helper =
      (via_helper_ && was_active) || pending_helper_release_;
  const bool release_local = !release_helper && plugged_locally_ > 0;
  if (!release_helper && !release_local) return;
  std::string error;
  bool ok = false;
  if (release_helper) {
    const std::wstring pipe = OwnSessionHelperPipeName();
    Json json;
    HelperVirtualDisplayStatus status;
    const char* command = privacy_helper_ ? kCrossDeskPrivacyDisplayUnplugCommand
                                          : kCrossDeskVirtualDisplayUnplugCommand;
    ok = !pipe.empty() &&
         QueryHelper(pipe, command,
                     kHelperCommandTimeoutMs, &json, &error);
    // Privacy restores the saved topology after Release. Even a queued
    // unplug must finish first, since driver removal changes the desktop.
    if (ok) {
      const bool queued = json.value("queued", false);
      if (privacy_helper_ || !queued) {
        const DWORD timeout = queued ? kInstallAndPlugTimeoutMs + kUnplugTimeoutMs : kUnplugTimeoutMs;
        ok = WaitForHelperJob(pipe, timeout, [] { return false; }, &status, &error);
      }
    }
    if (ok) pending_helper_release_ = false;
  } else {
    ok = ReleaseUsbmmiddDisplays(plugged_locally_, &error, &local_plug_);
    if (ok) plugged_locally_ = 0;
  }
  if (ok) {
    active_backend_ = VirtualDisplayBackendKind::kNone;
    LOG_INFO("Virtual display: usbmmidd monitor released");
  } else {
    LOG_WARN("Virtual display: release failed, error={}", error);
    // Keep the owner eligible to retry after a physical-monitor hotplug.
    active_.store(was_active, std::memory_order_relaxed);
  }
}

namespace {

std::wstring Utf8ToWideLocal(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int needed = MultiByteToWideChar(
      CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring result(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                      result.data(), needed);
  return result;
}

struct AdaptiveVirtualOwnership {
  std::shared_ptr<vda::CrossDeckVdaMonitorLease> vda_lease;
  UsbmmiddPlug plug;
  int plugged = 0;
};

bool ResolveAdaptivePhysicalTarget(
    const std::function<ScreenCapturer*()>& capturer_provider,
    int display_slot, const std::string& requested_key,
    AdaptivePhysicalTarget* out) {
  if (!out) return false;
  *out = {};

  const PrivacyOutputState privacy_state = GetWindowsPrivacyOutputState();
  if (privacy_state == PrivacyOutputState::transitioning) {
    // Avoid racing display mode changes while privacy isolation is plugging or
    // restoring display topology.
    return false;
  }
  const bool allow_privacy_usbmmidd =
      (privacy_state == PrivacyOutputState::isolated);

  std::wstring device;
  std::string key;

  // Prefer resolving through the active capturer's logical display list so
  // multi-monitor slot numbering stays consistent with remote actions.
  if (capturer_provider) {
    if (ScreenCapturer* capturer = capturer_provider()) {
      const auto displays = capturer->GetDisplayInfoList();
      if (!requested_key.empty()) {
        for (const auto& display : displays) {
          std::wstring candidate_device;
          std::string candidate_key;
          if (ResolveWindowsResolutionDisplay(display, candidate_device,
                                              candidate_key) &&
              candidate_key == requested_key &&
              (allow_privacy_usbmmidd ||
               !IsManagedVirtualDisplayDevice(candidate_device))) {
            device = std::move(candidate_device);
            key = std::move(candidate_key);
            break;
          }
        }
      } else if (display_slot >= 0 &&
                 display_slot < static_cast<int>(displays.size())) {
        std::wstring candidate_device;
        std::string candidate_key;
        if (ResolveWindowsResolutionDisplay(displays[display_slot],
                                            candidate_device, candidate_key) &&
            (allow_privacy_usbmmidd ||
             !IsManagedVirtualDisplayDevice(candidate_device))) {
          device = std::move(candidate_device);
          key = std::move(candidate_key);
        }
      }
    }
  }

  // Fall back to direct Win32 enumeration of attached displays (including the
  // active isolated usbmmidd display when privacy mode is isolated).
  if (device.empty()) {
    std::wstring fallback_device;
    std::string fallback_key;
    for (DWORD index = 0; index < 256; ++index) {
      DISPLAY_DEVICEW adapter{};
      adapter.cb = sizeof(adapter);
      if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) break;
      if (!(adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
          (adapter.StateFlags &
           (DISPLAY_DEVICE_MIRRORING_DRIVER | DISPLAY_DEVICE_REMOTE)) ||
          (!allow_privacy_usbmmidd &&
           IsManagedVirtualDisplayAdapter(adapter.DeviceString,
                                          adapter.DeviceID))) {
        continue;
      }
      std::wstring candidate_device = adapter.DeviceName;
      std::string candidate_key;
      if (!WindowsResolutionDeviceKey(candidate_device, candidate_key)) continue;
      if (!requested_key.empty()) {
        if (candidate_key == requested_key) {
          device = std::move(candidate_device);
          key = std::move(candidate_key);
          break;
        }
        continue;
      }
      if (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
        device = std::move(candidate_device);
        key = std::move(candidate_key);
        break;
      }
      if (fallback_device.empty()) {
        fallback_device = std::move(candidate_device);
        fallback_key = std::move(candidate_key);
      }
    }
    if (device.empty() && requested_key.empty() && !fallback_device.empty()) {
      device = std::move(fallback_device);
      key = std::move(fallback_key);
    }
  }

  if (device.empty() || key.empty()) return false;

  DEVMODEW current{};
  if (!QueryWindowsCurrentResolution(device.c_str(), &current)) return false;

  out->device_name = WideToUtf8(device);
  out->display_key = key;
  out->current_width = static_cast<int>(current.dmPelsWidth);
  out->current_height = static_cast<int>(current.dmPelsHeight);
  out->is_privacy_isolated =
      allow_privacy_usbmmidd && IsManagedVirtualDisplayDevice(device);
  for (const auto& mode : WindowsResolutionModes(device.c_str(), current)) {
    out->supported_modes.emplace_back(static_cast<int>(mode.dmPelsWidth),
                                      static_cast<int>(mode.dmPelsHeight));
  }
  const bool was_privacy_isolated = out->is_privacy_isolated;
  out->capture_restore_fn = [device, key, original = current,
                             was_privacy_isolated]() -> bool {
    std::string current_key;
    if (!WindowsResolutionDeviceKey(device, current_key) || current_key != key) {
      // Once privacy isolation ends, privacy_display_off unplugs its usbmmidd
      // display and restores the original physical topology.
      return was_privacy_isolated &&
             GetWindowsPrivacyOutputState() == PrivacyOutputState::inactive;
    }
    DEVMODEW live{};
    live.dmSize = sizeof(live);
    if (!EnumDisplaySettingsW(device.c_str(), ENUM_CURRENT_SETTINGS, &live)) {
      return was_privacy_isolated &&
             GetWindowsPrivacyOutputState() == PrivacyOutputState::inactive;
    }
    if (SameWindowsResolutionMode(live, original)) return true;
    return RestoreWindowsResolutionMode(device.c_str(), original, {});
  };
  return true;
}

}  // namespace

AdaptiveDisplayBackend MakeWindowsAdaptiveDisplayBackend(
    std::function<ScreenCapturer*()> capturer_provider) {
  AdaptiveDisplayBackend backend;

  backend.is_user_desktop_active = []() {
    return IsCurrentSessionUserDesktopActive();
  };

  backend.is_privacy_display_active = []() {
    return GetWindowsPrivacyOutputState() != PrivacyOutputState::inactive;
  };

  backend.is_privacy_display_transitioning = []() {
    return GetWindowsPrivacyOutputState() == PrivacyOutputState::transitioning;
  };

  backend.resolve_physical_target =
      [capturer_provider](int display_slot, const std::string& display_key,
                          AdaptivePhysicalTarget* out) {
        return ResolveAdaptivePhysicalTarget(capturer_provider, display_slot,
                                             display_key, out);
      };

  backend.apply_physical_mode = [](const std::string& device_utf8,
                                   const std::string& expected_key, int width,
                                   int height, std::string* error) -> bool {
    const std::wstring device = Utf8ToWideLocal(device_utf8);
    if (device.empty()) {
      if (error) *error = "invalid_display_device";
      return false;
    }
    std::string live_key;
    if (!WindowsResolutionDeviceKey(device, live_key) ||
        live_key != expected_key) {
      if (error) *error = "display_identity_mismatch";
      return false;
    }
    const bool ok = ApplyWindowsResolutionMode(
        device.c_str(), {width, height}, {},
        [&](const DisplayModeRecord&) {
          std::string check_key;
          return WindowsResolutionDeviceKey(device, check_key) &&
                 check_key == expected_key;
        },
        /*defer_verification=*/false);
    if (!ok && error) *error = "physical_mode_change_failed";
    return ok;
  };

  backend.query_virtual_driver_status = []() {
    AdaptiveVirtualDriverStatus status;
    const bool vda_ready = IsCrossDeckVdaReadyForUse();
    const bool vda_pkg = !IsCrossDeckVdaPolicyBlocked() &&
                         vda::IsCurrentSystemEligibleForCrossDeckVda() &&
                         vda::LocateCrossDeckVdaPackage().Available();
    const UsbmmiddStatus driver = QueryUsbmmiddStatus();
    status.has_admin_privileges = vda_ready || HasProvisioningPrivileges();
    status.package_available = vda_ready || vda_pkg || driver.package_available;
    status.driver_installed = vda_ready || driver.driver_installed;
    status.plugged_monitors = CountManagedVirtualMonitors();
    return status;
  };

  backend.provision_virtual_display =
      [](int width, int height, bool allow_driver_install,
         AdaptiveVirtualProvisionOutput* out, std::string* error) -> bool {
    if (!out) return false;
    *out = {};
    auto ownership = std::make_shared<AdaptiveVirtualOwnership>();

    // Prefer CrossDeckVda IOCTL on x64 Win10 1903+ (exact arbitrary resolution,
    // hardware DXGI DDA zero-copy, instant EvtFileClose cleanup, non-elevated).
    if (!IsCrossDeckVdaPolicyBlocked() &&
        vda::IsCurrentSystemEligibleForCrossDeckVda()) {
      bool vda_ready = vda::ProbeCrossDeckVdaInterface();
      if (!vda_ready && allow_driver_install &&
          vda::LocateCrossDeckVdaPackage().Available() &&
          HasProvisioningPrivileges()) {
        const auto install_res =
            vda::InstallCrossDeckVdaDriver(vda::LocateCrossDeckVdaPackage());
        if (install_res.status ==
            vda::CrossDeckVdaInstallStatus::kBlockedByPolicy) {
          MarkCrossDeckVdaPolicyBlocked();
        }
        if (install_res.status == vda::CrossDeckVdaInstallStatus::kSuccess) {
          vda_ready = vda::ProbeCrossDeckVdaInterface();
        }
      }
      if (vda_ready) {
        auto lease = std::make_shared<vda::CrossDeckVdaMonitorLease>();
        std::string vda_err;
        if (lease->Acquire(vda::VdaMonitorRole::kAdaptive, width, height, 60,
                           &vda_err)) {
          const LUID luid = lease->AdapterLuid();
          const UINT32 target_id = lease->TargetId();
          std::wstring vda_device;
          bool cloned = false;
          const ULONGLONG settle_deadline = GetTickCount64() + 3500u;
          bool extend_attempted = false;
          while (true) {
            if (FindCrossDeckVdaDeviceNameForTarget(luid, target_id,
                                                    &vda_device, &cloned)) {
              break;
            }
            if (!extend_attempted &&
                (cloned || GetTickCount64() + 2500u >= settle_deadline)) {
              extend_attempted = true;
              SetDisplayConfig(
                  0, nullptr, 0, nullptr,
                  SDC_APPLY | SDC_TOPOLOGY_EXTEND | SDC_ALLOW_CHANGES);
            }
            if (GetTickCount64() >= settle_deadline) break;
            Sleep(100u);
          }
          if (!vda_device.empty()) {
            VirtualDisplayMode applied{};
            std::string mode_err;
            if (ApplyManagedVirtualDisplayModeOnDevice(
                    vda_device, {width, height}, &applied, &mode_err)) {
              ownership->vda_lease = std::move(lease);
              ownership->plugged = 1;
              out->device_name = WideToUtf8(vda_device);
              out->display_label = GetDisplayLabel(vda_device);
              out->applied_width = applied.width;
              out->applied_height = applied.height;
              out->ownership_token = std::move(ownership);
              if (!out->display_label.empty()) return true;
              ownership =
                  std::static_pointer_cast<AdaptiveVirtualOwnership>(
                      out->ownership_token);
            } else {
              LOG_WARN("CrossDeckVda: adaptive mode apply failed ({}), "
                       "releasing lease",
                       mode_err);
            }
          }
          if (ownership && ownership->vda_lease) {
            ownership->vda_lease->Release();
            ownership->vda_lease.reset();
            ownership->plugged = 0;
          } else if (lease) {
            lease->Release();
          }
        } else {
          LOG_WARN("CrossDeckVda: adaptive IOCTL acquire failed ({}); "
                   "falling back to usbmmidd_v2",
                   vda_err);
        }
      }
    }

    *out = {};
    ownership = std::make_shared<AdaptiveVirtualOwnership>();
    std::wstring device_name;
    VirtualDisplayMode applied{};
    if (!ProvisionAdaptiveUsbmmiddDisplay({width, height}, &ownership->plugged,
                                          &device_name, &applied, error,
                                          &ownership->plug,
                                          allow_driver_install)) {
      return false;
    }
    out->device_name = WideToUtf8(device_name);
    out->display_label = GetDisplayLabel(device_name);
    out->applied_width = applied.width;
    out->applied_height = applied.height;
    out->ownership_token = std::move(ownership);
    return !out->display_label.empty();
  };

  backend.resize_virtual_display =
      [](const std::string& device_utf8, int width, int height,
         int* applied_width, int* applied_height, std::string* error) -> bool {
    const std::wstring device = Utf8ToWideLocal(device_utf8);
    if (device.empty()) {
      if (error) *error = "invalid_virtual_device";
      return false;
    }
    VirtualDisplayMode applied{};
    if (!ApplyManagedVirtualDisplayModeOnDevice(device, {width, height},
                                                &applied, error)) {
      return false;
    }
    if (applied_width) *applied_width = applied.width;
    if (applied_height) *applied_height = applied.height;
    return true;
  };

  backend.update_virtual_display_modes =
      [](const std::shared_ptr<void>& token, const std::string& device_utf8,
         int width, int height, int refresh_hz, int* applied_width,
         int* applied_height, std::string* error) -> bool {
    auto ownership = std::static_pointer_cast<AdaptiveVirtualOwnership>(token);
    if (!ownership || !ownership->vda_lease || !ownership->vda_lease->Active()) {
      if (error) *error = "vda_lease_unavailable";
      return false;
    }
    const std::wstring device = Utf8ToWideLocal(device_utf8);
    if (device.empty()) {
      if (error) *error = "invalid_virtual_device";
      return false;
    }
    std::string ioctl_err;
    if (!ownership->vda_lease->UpdateModes(width, height, refresh_hz,
                                           &ioctl_err)) {
      if (error) *error = ioctl_err;
      return false;
    }
    // Wait briefly for Windows display mode table to publish the new target
    // mode emitted by IddCxMonitorUpdateModes2, then apply in place.
    const ULONGLONG deadline = GetTickCount64() + 800u;
    while (true) {
      VirtualDisplayMode applied{};
      std::string mode_err;
      if (ApplyManagedVirtualDisplayModeOnDevice(device, {width, height},
                                                 &applied, &mode_err) &&
          applied.width == width && applied.height == height) {
        if (applied_width) *applied_width = applied.width;
        if (applied_height) *applied_height = applied.height;
        return true;
      }
      if (GetTickCount64() >= deadline) {
        if (error) *error = mode_err.empty() ? "vda_mode_settle_timeout" : mode_err;
        return false;
      }
      Sleep(50u);
    }
  };

  backend.release_virtual_display =
      [](const std::shared_ptr<void>& token, bool* deferred,
         std::string* error) -> bool {
    if (deferred) *deferred = false;
    auto ownership = std::static_pointer_cast<AdaptiveVirtualOwnership>(token);
    if (!ownership || (ownership->plugged <= 0 && !ownership->vda_lease)) {
      return true;
    }
    const PrivacyOutputState privacy_state = GetWindowsPrivacyOutputState();
    if (privacy_state != PrivacyOutputState::inactive) {
      if (deferred) *deferred = true;
      if (error) {
        *error = (privacy_state == PrivacyOutputState::transitioning)
                     ? "privacy_display_transitioning"
                     : "privacy_display_active";
      }
      return false;
    }
    if (ownership->vda_lease != nullptr) {
      ownership->vda_lease->Release();
      ownership->vda_lease.reset();
      ownership->plugged = 0;
      return true;
    }
    std::string release_err;
    if (ReleaseUsbmmiddDisplays(ownership->plugged, &release_err,
                                &ownership->plug)) {
      ownership->plugged = 0;
      return true;
    }
    if (release_err == "usbmmidd_target_order_changed" ||
        release_err == "usbmmidd_target_order_unknown") {
      if (deferred) *deferred = true;
    }
    if (error) *error = release_err;
    return false;
  };

  if (capturer_provider) {
    backend.bind_virtual_capture =
        [capturer_provider](const std::string& display_label,
                            int display_slot) -> bool {
      ScreenCapturer* capturer = capturer_provider();
      return capturer != nullptr &&
             capturer->BindAdaptiveVirtualDisplay(display_label, display_slot);
    };
    backend.unbind_virtual_capture = [capturer_provider]() {
      if (ScreenCapturer* capturer = capturer_provider()) {
        capturer->ClearAdaptiveVirtualDisplay();
      }
    };
  }

  return backend;
}

}  // namespace crossdesk
