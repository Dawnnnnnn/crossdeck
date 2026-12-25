/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _PRIVACY_DDCCI_WIN_H_
#define _PRIVACY_DDCCI_WIN_H_

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32) && !defined(CROSSDESK_PRIVACY_DDCCI_POLICY_ONLY)
#include <Windows.h>

#include <cwchar>

#include "../virtual_display/usbmmidd_virtual_display.h"
#include "privacy_cursor_process.h"

#if defined(__has_include)
#if __has_include("rd_log.h")
#include "rd_log.h"
#endif
#endif
#endif  // _WIN32 && !CROSSDESK_PRIVACY_DDCCI_POLICY_ONLY

namespace crossdesk {

// MCCS VCP code 0xD6: Display Power Mode.
inline constexpr uint8_t kDdcVcpPowerMode = 0xD6u;
inline constexpr uint32_t kDdcPowerOn = 0x01u;
inline constexpr uint32_t kDdcPowerStandby = 0x04u;
inline constexpr uint32_t kDdcPowerOff = 0x05u;

// Windows DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY numeric values kept
// platform-neutral so eligibility logic is unit-testable on non-Windows hosts.
inline constexpr uint32_t kDdcOutputTechHdmi = 5u;
inline constexpr uint32_t kDdcOutputTechLvds = 6u;
inline constexpr uint32_t kDdcOutputTechDisplayPortExternal = 10u;
inline constexpr uint32_t kDdcOutputTechDisplayPortEmbedded = 11u;
inline constexpr uint32_t kDdcOutputTechUdiEmbedded = 13u;
inline constexpr uint32_t kDdcOutputTechMiracast = 15u;
inline constexpr uint32_t kDdcOutputTechIndirectWired = 16u;
inline constexpr uint32_t kDdcOutputTechIndirectVirtual = 17u;
inline constexpr uint32_t kDdcOutputTechInternal = 0x80000000u;

inline bool IsEmbeddedDisplayOutputTechnology(uint32_t technology) {
  return technology == kDdcOutputTechInternal ||
         technology == kDdcOutputTechDisplayPortEmbedded ||
         technology == kDdcOutputTechLvds ||
         technology == kDdcOutputTechUdiEmbedded;
}

inline bool IsVirtualDisplayOutputTechnology(uint32_t technology) {
  return technology == kDdcOutputTechIndirectVirtual ||
         technology == kDdcOutputTechMiracast;
}

struct DdcMonitorCandidate {
  std::string device_name;
  uint32_t output_technology = 0;
  bool is_virtual = false;
  bool has_embedded_target = false;
  bool has_topology_info = true;
  bool has_physical_handles = false;
  bool vcp_d6_supported = false;
  uint32_t initial_vcp_d6_value = kDdcPowerOn;
};

struct DdcEligibilityDecision {
  bool eligible = false;
  size_t active_physical_monitors = 0;
  size_t skipped_virtual_monitors = 0;
  std::string reason;
};

// Evaluates whether hardware DDC/CI power-off can cover EVERY active physical
// display with zero topology changes. Virtual displays (e.g. usbmmidd) are
// ignored; any embedded/internal laptop panel or any physical monitor lacking
// verified VCP 0xD6 support causes a clean fallback to virtual isolation.
inline DdcEligibilityDecision EvaluateDdcEligibility(
    const std::vector<DdcMonitorCandidate>& candidates) {
  DdcEligibilityDecision decision;
  for (const auto& candidate : candidates) {
    if (candidate.is_virtual ||
        IsVirtualDisplayOutputTechnology(candidate.output_technology)) {
      ++decision.skipped_virtual_monitors;
      continue;
    }
    ++decision.active_physical_monitors;
    const std::string label = candidate.device_name.empty()
                                  ? std::string("unknown")
                                  : candidate.device_name;
    if (!candidate.has_topology_info) {
      decision.eligible = false;
      decision.reason =
          "Display topology unavailable to verify panel type for '" + label +
          "'";
      return decision;
    }
    if (candidate.has_embedded_target ||
        IsEmbeddedDisplayOutputTechnology(candidate.output_technology)) {
      decision.eligible = false;
      decision.reason = "Embedded/internal panel '" + label +
                        "' does not support DDC/CI hardware power-off";
      return decision;
    }
    if (!candidate.has_physical_handles) {
      decision.eligible = false;
      decision.reason =
          "No DDC/CI physical monitor handle available for '" + label + "'";
      return decision;
    }
    if (!candidate.vcp_d6_supported) {
      decision.eligible = false;
      decision.reason = "Monitor '" + label +
                        "' does not support DDC/CI VCP 0xD6 power mode";
      return decision;
    }
  }
  if (decision.active_physical_monitors == 0) {
    decision.eligible = false;
    decision.reason = "No active physical monitors found for DDC/CI power-off";
    return decision;
  }
  decision.eligible = true;
  decision.reason = "All active physical monitors support DDC/CI VCP 0xD6";
  return decision;
}

template <typename HandleT>
struct DdcPoweredOffMonitor {
  HandleT handle{};
  uint32_t applied_off_value = kDdcPowerOff;
  uint32_t original_value = kDdcPowerOn;
};

// Pure state machine for atomic DDC/CI power-off with 0x05 -> 0x04 fallback,
// immediate rollback of previously powered-off displays on partial failure,
// and idempotent power-on restoration.
template <typename HandleT>
class DdcPowerStateMachine {
 public:
  struct Target {
    HandleT handle{};
    uint32_t original_value = kDdcPowerOn;
  };

  template <typename SetVcpFn>
  bool PowerOffAll(const std::vector<Target>& targets, SetVcpFn&& set_vcp,
                   std::string* error_out = nullptr) {
    if (targets.empty()) {
      if (error_out) *error_out = "No physical monitors supplied for DDC/CI";
      return false;
    }
    powered_off_.clear();
    powered_off_.reserve(targets.size());
    for (size_t i = 0; i < targets.size(); ++i) {
      const auto& target = targets[i];
      uint32_t applied = 0;
      if (set_vcp(target.handle, kDdcVcpPowerMode, kDdcPowerOff)) {
        applied = kDdcPowerOff;
      } else if (set_vcp(target.handle, kDdcVcpPowerMode, kDdcPowerStandby)) {
        applied = kDdcPowerStandby;
      } else {
        // Roll back every monitor already powered off in reverse order.
        for (auto it = powered_off_.rbegin(); it != powered_off_.rend(); ++it) {
          set_vcp(it->handle, kDdcVcpPowerMode, kDdcPowerOn);
        }
        powered_off_.clear();
        active_ = false;
        if (error_out) {
          *error_out =
              "SetVCPFeature(0xD6, 0x05/0x04) failed on physical monitor #" +
              std::to_string(i) + "; rolled back prior monitors";
        }
        return false;
      }
      powered_off_.push_back({target.handle, applied, target.original_value});
    }
    active_ = true;
    if (error_out) error_out->clear();
    return true;
  }

  template <typename SetVcpFn>
  bool PowerOnAll(SetVcpFn&& set_vcp) {
    if (!active_ && powered_off_.empty()) return true;
    std::vector<DdcPoweredOffMonitor<HandleT>> remaining;
    for (auto it = powered_off_.rbegin(); it != powered_off_.rend(); ++it) {
      if (!set_vcp(it->handle, kDdcVcpPowerMode, kDdcPowerOn)) {
        remaining.push_back(*it);
      }
    }
    if (remaining.empty()) {
      powered_off_.clear();
      active_ = false;
      return true;
    }
    // Preserve unrecovered monitors in original order for subsequent retries.
    std::reverse(remaining.begin(), remaining.end());
    powered_off_ = std::move(remaining);
    active_ = true;
    return false;
  }

  bool active() const { return active_; }
  const std::vector<DdcPoweredOffMonitor<HandleT>>& powered_off() const {
    return powered_off_;
  }

 private:
  bool active_ = false;
  std::vector<DdcPoweredOffMonitor<HandleT>> powered_off_;
};

#if defined(_WIN32) && !defined(CROSSDESK_PRIVACY_DDCCI_POLICY_ONLY)

namespace privacy_ddcci_detail {

#ifdef LOG_INFO
#define CROSSDECK_DDCCI_INFO(...) LOG_INFO(__VA_ARGS__)
#define CROSSDECK_DDCCI_WARN(...) LOG_WARN(__VA_ARGS__)
#define CROSSDECK_DDCCI_ERR(...) LOG_ERROR(__VA_ARGS__)
#else
template <typename... Args>
inline void DiscardDdcLog(const Args&...) {}
#define CROSSDECK_DDCCI_INFO(...) \
  ::crossdesk::privacy_ddcci_detail::DiscardDdcLog(__VA_ARGS__)
#define CROSSDECK_DDCCI_WARN(...) \
  ::crossdesk::privacy_ddcci_detail::DiscardDdcLog(__VA_ARGS__)
#define CROSSDECK_DDCCI_ERR(...) \
  ::crossdesk::privacy_ddcci_detail::DiscardDdcLog(__VA_ARGS__)
#endif

inline constexpr wchar_t kPrivacyHardwareDisplayOffEvent[] =
    L"Local\\CrossDeck.PrivacyHardwareDisplayOff";

#pragma pack(push, 1)
struct DdcPhysicalMonitor {
  HANDLE hPhysicalMonitor;
  WCHAR szPhysicalMonitorDescription[128];
};
#pragma pack(pop)

// Explicit __stdcall/WINAPI typedefs (never auto*) for MSVC x86/x64 /WX safety.
using GetNumPhysicalMonitorsFn = BOOL(WINAPI*)(HMONITOR, LPDWORD);
using GetPhysicalMonitorsFn = BOOL(WINAPI*)(HMONITOR, DWORD,
                                            DdcPhysicalMonitor*);
using DestroyPhysicalMonitorsFn = BOOL(WINAPI*)(DWORD, DdcPhysicalMonitor*);
using GetVcpFeatureFn = BOOL(WINAPI*)(HANDLE, BYTE, DWORD*, LPDWORD, LPDWORD);
using SetVcpFeatureFn = BOOL(WINAPI*)(HANDLE, BYTE, DWORD);

class Dxva2Api {
 public:
  Dxva2Api() = default;
  Dxva2Api(const Dxva2Api&) = delete;
  Dxva2Api& operator=(const Dxva2Api&) = delete;
  ~Dxva2Api() { Unload(); }

  bool Load(std::string* error_out = nullptr) {
    if (module_ != nullptr) return true;
    // Hardened replacement for legacy LoadLibraryW(L"dxva2.dll"): restrict DLL
    // lookup strictly to System32 to prevent working-directory hijacking.
    module_ = LoadLibraryExW(L"dxva2.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (module_ == nullptr) {
      if (error_out) {
        *error_out = "LoadLibraryExW(dxva2.dll) failed (Windows error " +
                     std::to_string(GetLastError()) + ")";
      }
      return false;
    }
    const auto num_fn = reinterpret_cast<GetNumPhysicalMonitorsFn>(
        GetProcAddress(module_, "GetNumberOfPhysicalMonitorsFromHMONITOR"));
    const auto get_fn = reinterpret_cast<GetPhysicalMonitorsFn>(
        GetProcAddress(module_, "GetPhysicalMonitorsFromHMONITOR"));
    const auto destroy_fn = reinterpret_cast<DestroyPhysicalMonitorsFn>(
        GetProcAddress(module_, "DestroyPhysicalMonitors"));
    const auto get_vcp_fn = reinterpret_cast<GetVcpFeatureFn>(
        GetProcAddress(module_, "GetVCPFeatureAndVCPFeatureReply"));
    const auto set_vcp_fn = reinterpret_cast<SetVcpFeatureFn>(
        GetProcAddress(module_, "SetVCPFeature"));
    if (!num_fn || !get_fn || !destroy_fn || !get_vcp_fn || !set_vcp_fn) {
      Unload();
      if (error_out) {
        *error_out = "dxva2.dll is missing required DDC/CI exports";
      }
      return false;
    }
    get_num_physical_monitors = num_fn;
    get_physical_monitors = get_fn;
    destroy_physical_monitors = destroy_fn;
    get_vcp_feature = get_vcp_fn;
    set_vcp_feature = set_vcp_fn;
    return true;
  }

  void Unload() {
    if (module_ != nullptr) {
      FreeLibrary(module_);
      module_ = nullptr;
    }
    get_num_physical_monitors = nullptr;
    get_physical_monitors = nullptr;
    destroy_physical_monitors = nullptr;
    get_vcp_feature = nullptr;
    set_vcp_feature = nullptr;
  }

  bool loaded() const { return module_ != nullptr; }

  GetNumPhysicalMonitorsFn get_num_physical_monitors = nullptr;
  GetPhysicalMonitorsFn get_physical_monitors = nullptr;
  DestroyPhysicalMonitorsFn destroy_physical_monitors = nullptr;
  GetVcpFeatureFn get_vcp_feature = nullptr;
  SetVcpFeatureFn set_vcp_feature = nullptr;

 private:
  HMODULE module_ = nullptr;
};

inline std::string WideToUtf8Compact(const wchar_t* wide) {
  if (!wide || !*wide) return {};
  const int needed =
      WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) return {};
  std::string out(static_cast<size_t>(needed - 1), '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed, nullptr,
                          nullptr) <= 0) {
    return {};
  }
  return out;
}

struct DeviceTopologyInfo {
  std::wstring device_name;
  bool has_physical_target = false;
  bool has_embedded_target = false;
  uint32_t output_technology = 0;
};

inline bool QueryActiveDisplayTopology(std::vector<DeviceTopologyInfo>& out) {
  out.clear();
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!ReadWindowsDisplayConfig(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE,
                                paths, modes) ||
      paths.empty()) {
    return false;
  }

  for (const auto& path : paths) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name{};
    source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    source_name.header.size = sizeof(source_name);
    source_name.header.adapterId = path.sourceInfo.adapterId;
    source_name.header.id = path.sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS ||
        source_name.viewGdiDeviceName[0] == L'\0') {
      continue;
    }

    const std::wstring gdi_name(source_name.viewGdiDeviceName);
    const uint32_t tech = static_cast<uint32_t>(path.targetInfo.outputTechnology);
    const bool is_virtual_target =
        IsManagedVirtualDisplayTarget(path.targetInfo) ||
        IsManagedVirtualDisplayDevice(gdi_name) ||
        IsVirtualDisplayOutputTechnology(tech);
    const bool is_embedded = IsEmbeddedDisplayOutputTechnology(tech);

    auto found = std::find_if(out.begin(), out.end(),
                              [&](const DeviceTopologyInfo& entry) {
                                return _wcsicmp(entry.device_name.c_str(),
                                                gdi_name.c_str()) == 0;
                              });
    if (found == out.end()) {
      DeviceTopologyInfo info;
      info.device_name = gdi_name;
      info.has_physical_target = !is_virtual_target;
      info.has_embedded_target = !is_virtual_target && is_embedded;
      info.output_technology = tech;
      out.push_back(std::move(info));
    } else {
      if (!is_virtual_target) {
        if (!found->has_physical_target) {
          found->output_technology = tech;
        }
        found->has_physical_target = true;
        if (is_embedded) {
          found->has_embedded_target = true;
          found->output_technology = tech;
        }
      }
    }
  }
  return !out.empty();
}

struct EnumeratedMonitor {
  HMONITOR monitor = nullptr;
  std::wstring device_name;
};

inline BOOL CALLBACK EnumActiveMonitorProc(HMONITOR monitor, HDC, LPRECT,
                                           LPARAM data) {
  auto* list = reinterpret_cast<std::vector<EnumeratedMonitor>*>(data);
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (GetMonitorInfoW(monitor, &info)) {
    list->push_back({monitor, info.szDevice});
  }
  return TRUE;
}

inline bool EnumerateActiveMonitors(std::vector<EnumeratedMonitor>& out) {
  out.clear();
  return EnumDisplayMonitors(nullptr, nullptr, EnumActiveMonitorProc,
                             reinterpret_cast<LPARAM>(&out)) != FALSE;
}

inline bool SetVcpPowerWithRetry(const Dxva2Api& api, HANDLE physical_handle,
                                 DWORD value, int attempts = 2) {
  if (!api.loaded() || !physical_handle) return false;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (attempt > 0) Sleep(50);
    if (api.set_vcp_feature(physical_handle, kDdcVcpPowerMode, value)) {
      return true;
    }
  }
  return false;
}

inline bool PowerOnAllActiveExternalMonitors() {
  Dxva2Api api;
  if (!api.Load()) return false;
  std::vector<DeviceTopologyInfo> topology;
  const bool have_topology = QueryActiveDisplayTopology(topology);
  std::vector<EnumeratedMonitor> monitors;
  if (!EnumerateActiveMonitors(monitors)) return false;

  bool any_attempted = false;
  bool all_ok = true;
  for (const auto& mon : monitors) {
    if (IsManagedVirtualDisplayDevice(mon.device_name)) continue;
    if (have_topology) {
      const auto it = std::find_if(topology.begin(), topology.end(),
                                   [&](const DeviceTopologyInfo& entry) {
                                     return _wcsicmp(entry.device_name.c_str(),
                                                     mon.device_name.c_str()) ==
                                            0;
                                   });
      if (it != topology.end() &&
          (!it->has_physical_target || it->has_embedded_target)) {
        continue;
      }
    }
    DWORD count = 0;
    if (!api.get_num_physical_monitors(mon.monitor, &count) || count == 0) {
      continue;
    }
    std::vector<DdcPhysicalMonitor> phys(count);
    if (!api.get_physical_monitors(mon.monitor, count, phys.data())) {
      continue;
    }
    for (const auto& pm : phys) {
      any_attempted = true;
      if (!SetVcpPowerWithRetry(api, pm.hPhysicalMonitor, kDdcPowerOn, 3)) {
        all_ok = false;
      }
    }
    api.destroy_physical_monitors(count, phys.data());
  }
  return any_attempted && all_ok;
}

inline std::atomic<bool>& GlobalDdcNeedsRestoreFlag() {
  static std::atomic<bool> flag{false};
  return flag;
}

inline void EmergencyRestoreDdcMonitorsAtExit() {
  if (!GlobalDdcNeedsRestoreFlag().exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  PowerOnAllActiveExternalMonitors();
}

inline void RegisterDdcAtExitGuard() {
  static std::once_flag once;
  std::call_once(once, [] { std::atexit(&EmergencyRestoreDdcMonitorsAtExit); });
}

}  // namespace privacy_ddcci_detail

// Runs inside `CrossDeck.exe --windows-privacy-display-guard --ddcci-watchdog
// <parent_handle> <stop_handle>`. Sleeps with zero CPU until either the parent
// cleanly signals stop or exits unexpectedly; on abnormal parent death, powers
// every active external physical monitor back on via DDC/CI VCP 0xD6 = 0x01.
inline int RunWindowsDdcRecoveryWatchdog(HANDLE parent, HANDLE stop) {
  if (!parent || !stop) return ERROR_INVALID_HANDLE;
  HANDLE watched[2] = {parent, stop};
  const DWORD wait = WaitForMultipleObjects(2, watched, FALSE, INFINITE);
  const bool stop_signaled =
      wait == WAIT_OBJECT_0 + 1 || WaitForSingleObject(stop, 0) == WAIT_OBJECT_0;
  CloseHandle(parent);
  CloseHandle(stop);
  if (stop_signaled) {
    return ERROR_SUCCESS;
  }
  privacy_ddcci_detail::PowerOnAllActiveExternalMonitors();
  // Extra software wake nudge in case display power state also entered standby.
  SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, -1);
  return ERROR_SUCCESS;
}

// Layer-1 Windows hardware display-off controller using dynamic dxva2.dll
// DDC/CI VCP 0xD6 with zero display-topology changes, strict embedded-panel
// filtering, atomic rollback, and out-of-process crash recovery watchdog.
class WindowsDdcDisplayOff {
 public:
  WindowsDdcDisplayOff() = default;
  WindowsDdcDisplayOff(const WindowsDdcDisplayOff&) = delete;
  WindowsDdcDisplayOff& operator=(const WindowsDdcDisplayOff&) = delete;
  ~WindowsDdcDisplayOff() { Stop(/*force_final=*/true); }

  bool Start(std::string& reason_out) {
    using namespace privacy_ddcci_detail;
    if (active_) {
      reason_out = "DDC/CI hardware display-off is already active";
      return true;
    }

    if (!api_.Load(&reason_out)) {
      return false;
    }

    std::vector<DeviceTopologyInfo> topology;
    const bool have_topology = QueryActiveDisplayTopology(topology);
    if (!have_topology) {
      reason_out =
          "QueryDisplayConfig unavailable to verify external vs internal panel";
      api_.Unload();
      return false;
    }

    std::vector<EnumeratedMonitor> monitors;
    if (!EnumerateActiveMonitors(monitors) || monitors.empty()) {
      reason_out = "EnumDisplayMonitors found no active displays";
      api_.Unload();
      return false;
    }

    struct OpenedGroup {
      std::wstring device_name;
      std::vector<DdcPhysicalMonitor> handles;
    };
    std::vector<OpenedGroup> opened_groups;
    std::vector<DdcMonitorCandidate> candidates;
    std::vector<DdcPowerStateMachine<HANDLE>::Target> targets;
    candidates.reserve(monitors.size());

    const auto release_opened = [&]() {
      for (auto& group : opened_groups) {
        if (!group.handles.empty() && api_.loaded()) {
          api_.destroy_physical_monitors(
              static_cast<DWORD>(group.handles.size()), group.handles.data());
        }
      }
      opened_groups.clear();
    };

    for (const auto& mon : monitors) {
      DdcMonitorCandidate candidate;
      candidate.device_name = WideToUtf8Compact(mon.device_name.c_str());

      if (IsManagedVirtualDisplayDevice(mon.device_name)) {
        candidate.is_virtual = true;
        candidates.push_back(std::move(candidate));
        continue;
      }

      const auto topo_it = std::find_if(
          topology.begin(), topology.end(),
          [&](const DeviceTopologyInfo& entry) {
            return _wcsicmp(entry.device_name.c_str(),
                            mon.device_name.c_str()) == 0;
          });
      if (topo_it == topology.end()) {
        candidate.has_topology_info = false;
        candidates.push_back(std::move(candidate));
        continue;
      }
      candidate.has_topology_info = true;
      candidate.output_technology = topo_it->output_technology;
      candidate.has_embedded_target = topo_it->has_embedded_target;
      if (!topo_it->has_physical_target) {
        candidate.is_virtual = true;
        candidates.push_back(std::move(candidate));
        continue;
      }
      if (candidate.has_embedded_target ||
          IsEmbeddedDisplayOutputTechnology(candidate.output_technology)) {
        candidates.push_back(std::move(candidate));
        continue;
      }

      DWORD count = 0;
      if (!api_.get_num_physical_monitors(mon.monitor, &count) || count == 0) {
        candidate.has_physical_handles = false;
        candidates.push_back(std::move(candidate));
        continue;
      }

      OpenedGroup group;
      group.device_name = mon.device_name;
      group.handles.resize(count);
      if (!api_.get_physical_monitors(mon.monitor, count,
                                      group.handles.data())) {
        candidate.has_physical_handles = false;
        candidates.push_back(std::move(candidate));
        continue;
      }
      candidate.has_physical_handles = true;

      bool all_handles_supported = true;
      uint32_t recorded_initial = kDdcPowerOn;
      for (const auto& pm : group.handles) {
        DWORD vcp_type = 0;
        DWORD current_value = 0;
        DWORD max_value = 0;
        if (!api_.get_vcp_feature(pm.hPhysicalMonitor, kDdcVcpPowerMode,
                                  &vcp_type, &current_value, &max_value)) {
          all_handles_supported = false;
          break;
        }
        recorded_initial = static_cast<uint32_t>(current_value);
        targets.push_back({pm.hPhysicalMonitor, recorded_initial});
      }
      candidate.vcp_d6_supported = all_handles_supported;
      candidate.initial_vcp_d6_value = recorded_initial;
      opened_groups.push_back(std::move(group));
      candidates.push_back(std::move(candidate));
    }

    const DdcEligibilityDecision eligibility =
        EvaluateDdcEligibility(candidates);
    if (!eligibility.eligible) {
      reason_out = eligibility.reason;
      CROSSDECK_DDCCI_INFO(
          "Privacy DDC/CI: ineligible ({}; physical={}, skipped_virtual={}); "
          "falling back to virtual display isolation",
          eligibility.reason, eligibility.active_physical_monitors,
          eligibility.skipped_virtual_monitors);
      release_opened();
      api_.Unload();
      return false;
    }

    // Start and verify the out-of-process crash-recovery watchdog BEFORE
    // powering off any physical monitor so a hard crash can never strand the
    // displays dark.
    if (!StartRecoveryWatchdog()) {
      reason_out = "DDC/CI crash-recovery watchdog failed to start";
      CROSSDECK_DDCCI_WARN(
          "Privacy DDC/CI: aborting hardware power-off because crash-recovery "
          "watchdog could not start; falling back to virtual display isolation");
      release_opened();
      api_.Unload();
      return false;
    }

    RegisterDdcAtExitGuard();
    GlobalDdcNeedsRestoreFlag().store(true, std::memory_order_release);

    std::string power_error;
    const bool powered_off = state_machine_.PowerOffAll(
        targets,
        [this](HANDLE handle, uint8_t vcp_code, uint32_t value) {
          return api_.set_vcp_feature(handle, vcp_code,
                                      static_cast<DWORD>(value)) != FALSE;
        },
        &power_error);
    if (!powered_off) {
      GlobalDdcNeedsRestoreFlag().store(false, std::memory_order_release);
      StopRecoveryWatchdog();
      reason_out = power_error;
      CROSSDECK_DDCCI_WARN(
          "Privacy DDC/CI: power-off failed ({}); falling back to virtual "
          "display isolation",
          power_error);
      release_opened();
      api_.Unload();
      return false;
    }

    for (auto& group : opened_groups) {
      owned_handles_.insert(owned_handles_.end(), group.handles.begin(),
                            group.handles.end());
    }
    opened_groups.clear();

    hw_state_event_ =
        CreateEventW(nullptr, TRUE, TRUE, kPrivacyHardwareDisplayOffEvent);
    if (hw_state_event_ != nullptr) {
      // Explicitly signal in case an existing event handle was still open in
      // another thread during a rapid off->on toggle (ERROR_ALREADY_EXISTS).
      SetEvent(hw_state_event_);
    }

    active_ = true;
    recovery_pending_ = false;
    recovery_started_tick_ = 0;
    last_recovery_attempt_tick_ = 0;
    recovery_attempts_ = 0;
    reason_out = eligibility.reason;
    CROSSDECK_DDCCI_INFO(
        "Privacy DDC/CI: hardware power-off succeeded on {} physical monitor(s) "
        "(skipped_virtual={}, watchdog_active={})",
        owned_handles_.size(), eligibility.skipped_virtual_monitors,
        watchdog_process_ != nullptr);
    return true;
  }

  void Stop(bool force_final = false) {
    using namespace privacy_ddcci_detail;
    const bool was_active = active_ || recovery_pending_ ||
                            !owned_handles_.empty() || state_machine_.active();
    if (!was_active) {
      return;
    }

    const ULONGLONG now = GetTickCount64();
    if (recovery_pending_ && !force_final && last_recovery_attempt_tick_ != 0) {
      const ULONGLONG backoff_ms =
          (recovery_attempts_ <= 2u) ? 400u : 1000u;
      if (now >= last_recovery_attempt_tick_ &&
          (now - last_recovery_attempt_tick_) < backoff_ms) {
        return;
      }
    }
    if (recovery_started_tick_ == 0) {
      recovery_started_tick_ = now;
    }
    last_recovery_attempt_tick_ = now;
    ++recovery_attempts_;

    // Wake DP/HDMI AUX channels before issuing VCP 0xD6 = 0x01; deep-sleep
    // monitors frequently drop I2C/AUX links until software display wake runs.
    SendMessageTimeoutW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER,
                        static_cast<LPARAM>(-1),
                        SMTO_ABORTIFHUNG | SMTO_NORMAL, 200u, nullptr);
    Sleep(80u);

    bool restored_all = state_machine_.PowerOnAll(
        [this](HANDLE handle, uint8_t vcp_code, uint32_t value) {
          (void)vcp_code;
          return SetVcpPowerWithRetry(api_, handle, static_cast<DWORD>(value),
                                      3);
        });
    if (!restored_all) {
      CROSSDECK_DDCCI_WARN(
          "Privacy DDC/CI: saved handle power-on failed (attempt {}); "
          "re-enumerating active monitors to force VCP 0xD6 = 0x01",
          recovery_attempts_);
      restored_all = PowerOnAllActiveExternalMonitors();
    }

    constexpr ULONGLONG kMaxRecoveryRetryWindowMs = 12000u;
    const bool retry_budget_exhausted =
        force_final ||
        (now >= recovery_started_tick_ &&
         (now - recovery_started_tick_) >= kMaxRecoveryRetryWindowMs);

    if (!restored_all && !retry_budget_exhausted) {
      // Keep handles, global restore flag, and external watchdog alive so
      // PrivacyController observes IsRecovered() == false and retries with
      // backoff instead of abandoning monitors powered off.
      recovery_pending_ = true;
      active_ = true;
      CROSSDECK_DDCCI_WARN(
          "Privacy DDC/CI: could not verify VCP 0xD6 = 0x01 on every monitor "
          "(attempt {}); keeping handles and watchdog alive for backoff retry",
          recovery_attempts_);
      return;
    }

    if (!restored_all) {
      CROSSDECK_DDCCI_ERR(
          "Privacy DDC/CI: monitor power-on verification remained incomplete "
          "after {} attempt(s); releasing handles",
          recovery_attempts_);
    } else {
      CROSSDECK_DDCCI_INFO(
          "Privacy DDC/CI: restored hardware power (VCP 0xD6 = 0x01) on {} "
          "monitor handle(s) (attempts={})",
          owned_handles_.size(), recovery_attempts_);
    }

    if (!owned_handles_.empty() && api_.loaded()) {
      api_.destroy_physical_monitors(
          static_cast<DWORD>(owned_handles_.size()), owned_handles_.data());
    }
    owned_handles_.clear();
    GlobalDdcNeedsRestoreFlag().store(false, std::memory_order_release);

    if (hw_state_event_ != nullptr) {
      ResetEvent(hw_state_event_);
      CloseHandle(hw_state_event_);
      hw_state_event_ = nullptr;
    }

    StopRecoveryWatchdog();
    api_.Unload();
    active_ = false;
    recovery_pending_ = false;
    recovery_started_tick_ = 0;
    last_recovery_attempt_tick_ = 0;
    recovery_attempts_ = 0;
  }

  bool active() const { return active_; }
  bool recovery_pending() const { return recovery_pending_; }
  size_t monitor_count() const { return owned_handles_.size(); }

 private:
  bool StartRecoveryWatchdog() {
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE stop_event = CreateEventW(&security, TRUE, FALSE, nullptr);
    HANDLE parent_handle = nullptr;
    if (!stop_event ||
        !DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(),
                         GetCurrentProcess(), &parent_handle, SYNCHRONIZE, TRUE,
                         0)) {
      if (stop_event) CloseHandle(stop_event);
      if (parent_handle) CloseHandle(parent_handle);
      return false;
    }

    std::vector<wchar_t> exe_path(32768);
    const DWORD length = GetModuleFileNameW(
        nullptr, exe_path.data(), static_cast<DWORD>(exe_path.size()));
    if (!length || length >= static_cast<DWORD>(exe_path.size())) {
      CloseHandle(stop_event);
      CloseHandle(parent_handle);
      return false;
    }

    HANDLE inherited[2] = {parent_handle, stop_event};
    SIZE_T attr_bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_bytes);
    if (attr_bytes == 0) {
      CloseHandle(stop_event);
      CloseHandle(parent_handle);
      return false;
    }
    std::vector<BYTE> attr_storage(attr_bytes);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0,
                                           &attr_bytes)) {
      CloseHandle(stop_event);
      CloseHandle(parent_handle);
      return false;
    }

    std::wstring command =
        L"\"" + std::wstring(exe_path.data()) +
        L"\" --windows-privacy-display-guard --ddcci-watchdog " +
        std::to_wstring(reinterpret_cast<uintptr_t>(parent_handle)) + L" " +
        std::to_wstring(reinterpret_cast<uintptr_t>(stop_event));
    PROCESS_INFORMATION child{};
    bool used_job_fallback = false;
    const bool ok =
        UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                  PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                  sizeof(inherited), nullptr, nullptr) !=
            FALSE &&
        CreatePrivacyCursorProcess(exe_path.data(), command, startup, child,
                                   used_job_fallback);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    CloseHandle(parent_handle);
    if (!ok) {
      CROSSDECK_DDCCI_WARN(
          "Privacy DDC/CI: crash-recovery watchdog launch failed (Windows "
          "error {})",
          GetLastError());
      CloseHandle(stop_event);
      return false;
    }
    CloseHandle(child.hThread);
    // Confirm the watchdog process did not fail immediately during startup.
    if (WaitForSingleObject(child.hProcess, 50u) != WAIT_TIMEOUT) {
      DWORD exit_code = 0;
      GetExitCodeProcess(child.hProcess, &exit_code);
      CROSSDECK_DDCCI_WARN(
          "Privacy DDC/CI: crash-recovery watchdog exited prematurely "
          "(exit_code={})",
          exit_code);
      CloseHandle(child.hProcess);
      CloseHandle(stop_event);
      return false;
    }
    watchdog_process_ = child.hProcess;
    watchdog_stop_ = stop_event;
    return true;
  }

  void StopRecoveryWatchdog() {
    if (watchdog_stop_ != nullptr) {
      SetEvent(watchdog_stop_);
    }
    if (watchdog_process_ != nullptr) {
      WaitForSingleObject(watchdog_process_, 500);
      CloseHandle(watchdog_process_);
      watchdog_process_ = nullptr;
    }
    if (watchdog_stop_ != nullptr) {
      CloseHandle(watchdog_stop_);
      watchdog_stop_ = nullptr;
    }
  }

  privacy_ddcci_detail::Dxva2Api api_;
  DdcPowerStateMachine<HANDLE> state_machine_;
  std::vector<privacy_ddcci_detail::DdcPhysicalMonitor> owned_handles_;
  HANDLE hw_state_event_ = nullptr;
  HANDLE watchdog_process_ = nullptr;
  HANDLE watchdog_stop_ = nullptr;
  bool active_ = false;
  bool recovery_pending_ = false;
  ULONGLONG recovery_started_tick_ = 0;
  ULONGLONG last_recovery_attempt_tick_ = 0;
  uint32_t recovery_attempts_ = 0;
};

#endif  // _WIN32 && !CROSSDESK_PRIVACY_DDCCI_POLICY_ONLY

}  // namespace crossdesk

#endif  // _PRIVACY_DDCCI_WIN_H_
