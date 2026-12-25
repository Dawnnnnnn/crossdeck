/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_CROSSDECK_VDA_CLIENT_H_
#define CROSSDESK_CROSSDECK_VDA_CLIENT_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "crossdeck_vda_ioctl.h"

#if defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)
// clang-format off
#include <Windows.h>
#include <SetupAPI.h>
#include <dxgi.h>
// clang-format on

#include "rd_log.h"

namespace crossdesk {
namespace vda {

namespace client_detail {

// Explicit WINAPI typedefs (avoid deduced pointer types on __stdcall) for MSVC x86/x64 /WX.
using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID riid, void** ppFactory);

inline CreateDXGIFactory1Fn ResolveCreateDXGIFactory1() {
  static const CreateDXGIFactory1Fn fn = []() -> CreateDXGIFactory1Fn {
    HMODULE dxgi =
        LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dxgi == nullptr) return nullptr;
    return reinterpret_cast<CreateDXGIFactory1Fn>(
        GetProcAddress(dxgi, "CreateDXGIFactory1"));
  }();
  return fn;
}

inline void SetError(std::string* error, const std::string& message) {
  if (error != nullptr) *error = message;
}

}  // namespace client_detail

// Enumerates the active CrossDeckVda device interface path via SetupAPI.
inline std::wstring FindCrossDeckVdaDevicePath() {
  GUID interface_guid = kCrossDeckVdaInterfaceGuid;
  HDEVINFO dev_info = SetupDiGetClassDevsW(
      &interface_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (dev_info == INVALID_HANDLE_VALUE) return {};

  std::wstring result;
  SP_DEVICE_INTERFACE_DATA interface_data{};
  interface_data.cbSize = sizeof(interface_data);
  for (DWORD index = 0;
       SetupDiEnumDeviceInterfaces(dev_info, nullptr, &interface_guid, index,
                                   &interface_data);
       ++index) {
    DWORD required_bytes = 0;
    SetupDiGetDeviceInterfaceDetailW(dev_info, &interface_data, nullptr, 0,
                                     &required_bytes, nullptr);
    if (required_bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
    std::vector<BYTE> buffer(required_bytes, 0);
    SP_DEVICE_INTERFACE_DETAIL_DATA_W* detail =
        reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
    if (SetupDiGetDeviceInterfaceDetailW(dev_info, &interface_data, detail,
                                         required_bytes, nullptr, nullptr) &&
        detail->DevicePath[0] != L'\0') {
      result = detail->DevicePath;
      break;
    }
  }
  SetupDiDestroyDeviceInfoList(dev_info);
  return result;
}

// Opens CrossDeckVda with GENERIC_READ | GENERIC_WRITE ONLY.
// NEVER pass GENERIC_ALL: the INF ACL grants GRGW (not GA) to Interactive Users
// (IU) so non-elevated CrossDeck.exe can operate virtual displays directly.
inline HANDLE OpenCrossDeckVdaDevice(DWORD* last_error = nullptr) {
  if (last_error != nullptr) *last_error = ERROR_SUCCESS;
  const std::wstring path = FindCrossDeckVdaDevicePath();
  if (path.empty()) {
    if (last_error != nullptr) *last_error = ERROR_DEV_NOT_EXIST;
    return INVALID_HANDLE_VALUE;
  }
  HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE && last_error != nullptr) {
    *last_error = GetLastError();
  }
  return handle;
}

inline bool QueryCrossDeckVdaProtocolVersion(HANDLE device,
                                             VdaProtocolVersion* version_out,
                                             DWORD* error_out = nullptr) {
  if (error_out != nullptr) *error_out = ERROR_SUCCESS;
  if (device == INVALID_HANDLE_VALUE || device == nullptr) {
    if (error_out != nullptr) *error_out = ERROR_INVALID_HANDLE;
    return false;
  }
  VdaGetProtocolVersionOut out{};
  DWORD bytes_returned = 0;
  if (!DeviceIoControl(device, kIoctlGetProtocolVersion, nullptr, 0, &out,
                       static_cast<DWORD>(sizeof(out)), &bytes_returned,
                       nullptr)) {
    if (error_out != nullptr) *error_out = GetLastError();
    return false;
  }
  if (bytes_returned < sizeof(out)) {
    if (error_out != nullptr) *error_out = ERROR_INVALID_DATA;
    return false;
  }
  if (version_out != nullptr) *version_out = out.Version;
  return true;
}

inline bool ProbeCrossDeckVdaInterface(VdaProtocolVersion* version_out = nullptr,
                                       std::string* error = nullptr,
                                       DWORD* win32_error_out = nullptr) {
  DWORD open_err = ERROR_SUCCESS;
  HANDLE device = OpenCrossDeckVdaDevice(&open_err);
  if (device == INVALID_HANDLE_VALUE) {
    if (win32_error_out != nullptr) *win32_error_out = open_err;
    client_detail::SetError(
        error, "vda_device_open_failed:" + std::to_string(open_err));
    return false;
  }
  VdaProtocolVersion version{};
  DWORD ioctl_err = ERROR_SUCCESS;
  const bool ok =
      QueryCrossDeckVdaProtocolVersion(device, &version, &ioctl_err);
  CloseHandle(device);
  if (!ok) {
    if (win32_error_out != nullptr) *win32_error_out = ioctl_err;
    client_detail::SetError(
        error, "vda_protocol_query_failed:" + std::to_string(ioctl_err));
    return false;
  }
  if (!IsProtocolVersionCompatible(version)) {
    if (win32_error_out != nullptr) *win32_error_out = ERROR_REVISION_MISMATCH;
    client_detail::SetError(error, "vda_protocol_version_incompatible");
    return false;
  }
  if (version_out != nullptr) *version_out = version;
  if (win32_error_out != nullptr) *win32_error_out = ERROR_SUCCESS;
  return true;
}

inline bool QueryCrossDeckVdaWatchdog(HANDLE device,
                                      VdaGetWatchdogOut* out,
                                      DWORD* error_out = nullptr) {
  if (error_out != nullptr) *error_out = ERROR_SUCCESS;
  if (device == INVALID_HANDLE_VALUE || device == nullptr || out == nullptr) {
    if (error_out != nullptr) *error_out = ERROR_INVALID_PARAMETER;
    return false;
  }
  DWORD bytes_returned = 0;
  if (!DeviceIoControl(device, kIoctlGetWatchdog, nullptr, 0, out,
                       static_cast<DWORD>(sizeof(*out)), &bytes_returned,
                       nullptr)) {
    if (error_out != nullptr) *error_out = GetLastError();
    return false;
  }
  return bytes_returned >= sizeof(*out);
}

inline bool PingCrossDeckVda(HANDLE device, DWORD* error_out = nullptr) {
  if (error_out != nullptr) *error_out = ERROR_SUCCESS;
  if (device == INVALID_HANDLE_VALUE || device == nullptr) {
    if (error_out != nullptr) *error_out = ERROR_INVALID_HANDLE;
    return false;
  }
  DWORD bytes_returned = 0;
  if (!DeviceIoControl(device, kIoctlDriverPing, nullptr, 0, nullptr, 0,
                       &bytes_returned, nullptr)) {
    if (error_out != nullptr) *error_out = GetLastError();
    return false;
  }
  return true;
}

inline bool SetCrossDeckVdaRenderAdapter(HANDLE device, const LUID& luid,
                                         DWORD* error_out = nullptr) {
  if (error_out != nullptr) *error_out = ERROR_SUCCESS;
  if (device == INVALID_HANDLE_VALUE || device == nullptr ||
      !VdaLuidValid(luid)) {
    if (error_out != nullptr) *error_out = ERROR_INVALID_PARAMETER;
    return false;
  }
  VdaSetRenderAdapterParams params{};
  params.AdapterLuid = luid;
  DWORD bytes_returned = 0;
  if (!DeviceIoControl(device, kIoctlSetRenderAdapter, &params,
                       static_cast<DWORD>(sizeof(params)), nullptr, 0,
                       &bytes_returned, nullptr)) {
    if (error_out != nullptr) *error_out = GetLastError();
    return false;
  }
  return true;
}

inline bool UpdateCrossDeckVdaMonitorModes(HANDLE device, const VdaGuid& guid,
                                           int width, int height,
                                           int refresh_hz,
                                           DWORD* error_out = nullptr) {
  if (error_out != nullptr) *error_out = ERROR_SUCCESS;
  if (device == INVALID_HANDLE_VALUE || device == nullptr) {
    if (error_out != nullptr) *error_out = ERROR_INVALID_HANDLE;
    return false;
  }
  VdaUpdateModesParams params =
      BuildVdaUpdateModesParams(guid, width, height, refresh_hz);
  DWORD bytes_returned = 0;
  if (!DeviceIoControl(device, kIoctlUpdateVirtualDisplayModes, &params,
                       static_cast<DWORD>(sizeof(params)), nullptr, 0,
                       &bytes_returned, nullptr)) {
    if (error_out != nullptr) *error_out = GetLastError();
    return false;
  }
  return true;
}

// Enumerates DXGI adapters via dynamically loaded dxgi.dll, filters out WARP /
// Microsoft Basic Render Driver (VendorId == 0x1414 or DXGI_ADAPTER_FLAG_SOFTWARE),
// and selects the hardware GPU with the largest dedicated VRAM so CrossDeckVda
// renders on the same GPU as NVENC/AMF/QSV for zero-copy DXGI DDA capture.
inline bool SelectPreferredHardwareAdapterLuid(LUID* luid_out) {
  if (luid_out == nullptr) return false;
  *luid_out = LUID{0, 0};
  const client_detail::CreateDXGIFactory1Fn create_factory =
      client_detail::ResolveCreateDXGIFactory1();
  if (create_factory == nullptr) return false;

  IDXGIFactory1* factory = nullptr;
  if (FAILED(create_factory(__uuidof(IDXGIFactory1),
                            reinterpret_cast<void**>(&factory))) ||
      factory == nullptr) {
    return false;
  }

  std::vector<GpuAdapterCandidate> candidates;
  for (UINT i = 0; i < 32u; ++i) {
    IDXGIAdapter1* adapter = nullptr;
    const HRESULT hr = factory->EnumAdapters1(i, &adapter);
    if (hr == DXGI_ERROR_NOT_FOUND || adapter == nullptr) break;
    if (SUCCEEDED(hr)) {
      DXGI_ADAPTER_DESC1 desc{};
      if (SUCCEEDED(adapter->GetDesc1(&desc))) {
        GpuAdapterCandidate candidate{};
        candidate.vendor_id = desc.VendorId;
        candidate.dedicated_video_memory =
            static_cast<uint64_t>(desc.DedicatedVideoMemory);
        candidate.shared_system_memory =
            static_cast<uint64_t>(desc.SharedSystemMemory);
        candidate.is_software =
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u;
        candidate.luid = desc.AdapterLuid;
        candidates.push_back(candidate);
      }
      adapter->Release();
    }
  }
  factory->Release();

  const int best_idx = SelectPreferredGpuIndex(candidates);
  if (best_idx < 0) return false;
  *luid_out = candidates[static_cast<size_t>(best_idx)].luid;
  return true;
}

// RAII virtual display lease backed by CrossDeckVda IOCTL + 2s heartbeat ping.
// Normal Release() or destruction sends IOCTL_REMOVE_VIRTUAL_DISPLAY and closes
// the file handle. Hard process crash triggers UMDF2 EvtFileClose for instant
// 0ms monitor removal, with an 8s driver watchdog as secondary safety net.
class CrossDeckVdaMonitorLease {
 public:
  CrossDeckVdaMonitorLease() = default;
  ~CrossDeckVdaMonitorLease() { Release(); }

  CrossDeckVdaMonitorLease(const CrossDeckVdaMonitorLease&) = delete;
  CrossDeckVdaMonitorLease& operator=(const CrossDeckVdaMonitorLease&) = delete;

  bool Acquire(VdaMonitorRole role, int width, int height, int refresh_hz,
               std::string* error = nullptr, uint32_t slot = 0u) {
    Release();

    DWORD open_err = ERROR_SUCCESS;
    HANDLE device = OpenCrossDeckVdaDevice(&open_err);
    if (device == INVALID_HANDLE_VALUE) {
      client_detail::SetError(
          error, "vda_device_open_failed:" + std::to_string(open_err));
      return false;
    }

    VdaProtocolVersion version{};
    DWORD proto_err = ERROR_SUCCESS;
    if (!QueryCrossDeckVdaProtocolVersion(device, &version, &proto_err) ||
        !IsProtocolVersionCompatible(version)) {
      CloseHandle(device);
      client_detail::SetError(
          error, proto_err != ERROR_SUCCESS
                     ? ("vda_protocol_query_failed:" +
                        std::to_string(proto_err))
                     : "vda_protocol_version_incompatible");
      return false;
    }

    // Bind the preferred real hardware GPU before adding the monitor so DXGI
    // Desktop Duplication and hardware video encoders share the same adapter.
    LUID preferred_luid{};
    if (SelectPreferredHardwareAdapterLuid(&preferred_luid)) {
      DWORD adapter_err = ERROR_SUCCESS;
      if (!SetCrossDeckVdaRenderAdapter(device, preferred_luid, &adapter_err)) {
        LOG_WARN("CrossDeckVda: IOCTL_SET_RENDER_ADAPTER failed, err={}",
                 adapter_err);
      }
    }

    VdaAddParams params =
        BuildVdaAddParams(role, width, height, refresh_hz, slot);
    VdaAddOut out{};
    DWORD bytes_returned = 0;
    if (!DeviceIoControl(device, kIoctlAddVirtualDisplay, &params,
                         static_cast<DWORD>(sizeof(params)), &out,
                         static_cast<DWORD>(sizeof(out)), &bytes_returned,
                         nullptr) ||
        bytes_returned < sizeof(out)) {
      const DWORD add_err = GetLastError();
      CloseHandle(device);
      client_detail::SetError(
          error, "vda_add_display_failed:" + std::to_string(add_err));
      return false;
    }

    HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event == nullptr) {
      const DWORD ev_err = GetLastError();
      VdaRemoveParams remove_params{params.MonitorGuid};
      DWORD ignored = 0;
      DeviceIoControl(device, kIoctlRemoveVirtualDisplay, &remove_params,
                      static_cast<DWORD>(sizeof(remove_params)), nullptr, 0,
                      &ignored, nullptr);
      CloseHandle(device);
      client_detail::SetError(
          error, "vda_heartbeat_event_failed:" + std::to_string(ev_err));
      return false;
    }

    {
      std::lock_guard<std::mutex> lock(ioctl_mutex_);
      device_ = device;
      stop_event_ = stop_event;
      monitor_guid_ = params.MonitorGuid;
      adapter_luid_ = out.AdapterLuid;
      target_id_ = out.TargetId;
      role_ = role;
      slot_ = slot;
      active_.store(true, std::memory_order_release);
    }

    // Immediate initial ping + 2s background heartbeat loop.
    PingCrossDeckVda(device);
    heartbeat_thread_ = std::thread([this, stop_event]() {
      while (WaitForSingleObject(stop_event, kCrossDeckVdaHeartbeatIntervalMs) ==
             WAIT_TIMEOUT) {
        std::lock_guard<std::mutex> lock(ioctl_mutex_);
        if (device_ == INVALID_HANDLE_VALUE ||
            !active_.load(std::memory_order_acquire)) {
          break;
        }
        DWORD ping_err = ERROR_SUCCESS;
        if (!PingCrossDeckVda(device_, &ping_err)) {
          LOG_WARN("CrossDeckVda: heartbeat ping failed, err={}", ping_err);
        }
      }
    });

    LOG_INFO("CrossDeckVda: acquired monitor role={} {}x{}@{} target_id={}",
             static_cast<int>(role), params.Width, params.Height,
             params.RefreshRate, out.TargetId);
    return true;
  }

  // Zero-unplug in-place mode table update via IOCTL_UPDATE_VIRTUAL_DISPLAY_MODES
  // (backed by IddCxMonitorUpdateModes2 on IddCx 1.10+). Falls back cleanly when
  // talking to an older driver lacking this IOCTL.
  bool UpdateModes(int width, int height, int refresh_hz,
                   std::string* error = nullptr) {
    std::lock_guard<std::mutex> lock(ioctl_mutex_);
    if (!active_.load(std::memory_order_acquire) ||
        device_ == INVALID_HANDLE_VALUE) {
      client_detail::SetError(error, "vda_lease_inactive");
      return false;
    }
    DWORD ioctl_err = ERROR_SUCCESS;
    if (!UpdateCrossDeckVdaMonitorModes(device_, monitor_guid_, width, height,
                                        refresh_hz, &ioctl_err)) {
      client_detail::SetError(
          error, "vda_update_modes_failed:" + std::to_string(ioctl_err));
      return false;
    }
    LOG_INFO(
        "CrossDeckVda: updated modes in-place role={} {}x{}@{} target_id={}",
        static_cast<int>(role_), ClampVdaWidth(width), ClampVdaHeight(height),
        ClampVdaRefreshHz(refresh_hz), target_id_);
    return true;
  }

  void Release() {
    HANDLE stop_to_signal = nullptr;
    std::thread heartbeat_to_join;
    {
      std::lock_guard<std::mutex> lock(ioctl_mutex_);
      active_.store(false, std::memory_order_release);
      stop_to_signal = stop_event_;
      if (stop_to_signal != nullptr) {
        SetEvent(stop_to_signal);
      }
      if (heartbeat_thread_.joinable() &&
          heartbeat_thread_.get_id() != std::this_thread::get_id()) {
        heartbeat_to_join = std::move(heartbeat_thread_);
      }
    }
    if (heartbeat_to_join.joinable()) {
      heartbeat_to_join.join();
    }

    HANDLE device_to_close = INVALID_HANDLE_VALUE;
    HANDLE event_to_close = nullptr;
    VdaGuid guid_to_remove{};
    {
      std::lock_guard<std::mutex> lock(ioctl_mutex_);
      device_to_close = device_;
      device_ = INVALID_HANDLE_VALUE;
      event_to_close = stop_event_;
      stop_event_ = nullptr;
      guid_to_remove = monitor_guid_;
      monitor_guid_ = {};
      adapter_luid_ = {};
      target_id_ = 0u;
    }

    if (device_to_close != INVALID_HANDLE_VALUE) {
      VdaRemoveParams remove_params{guid_to_remove};
      DWORD bytes_returned = 0;
      if (!DeviceIoControl(device_to_close, kIoctlRemoveVirtualDisplay,
                           &remove_params,
                           static_cast<DWORD>(sizeof(remove_params)), nullptr,
                           0, &bytes_returned, nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_NOT_FOUND && err != ERROR_DEV_NOT_EXIST) {
          LOG_WARN("CrossDeckVda: IOCTL_REMOVE_VIRTUAL_DISPLAY failed, err={}",
                   err);
        }
      }
      CloseHandle(device_to_close);
    }
    if (event_to_close != nullptr) {
      CloseHandle(event_to_close);
    }
  }

  bool Active() const { return active_.load(std::memory_order_acquire); }
  VdaLuid AdapterLuid() const {
    std::lock_guard<std::mutex> lock(ioctl_mutex_);
    return adapter_luid_;
  }
  uint32_t TargetId() const {
    std::lock_guard<std::mutex> lock(ioctl_mutex_);
    return target_id_;
  }
  VdaGuid MonitorGuid() const {
    std::lock_guard<std::mutex> lock(ioctl_mutex_);
    return monitor_guid_;
  }
  VdaMonitorRole Role() const {
    std::lock_guard<std::mutex> lock(ioctl_mutex_);
    return role_;
  }
  uint32_t Slot() const {
    std::lock_guard<std::mutex> lock(ioctl_mutex_);
    return slot_;
  }

 private:
  mutable std::mutex ioctl_mutex_;
  HANDLE device_ = INVALID_HANDLE_VALUE;
  HANDLE stop_event_ = nullptr;
  std::thread heartbeat_thread_;
  std::atomic<bool> active_{false};
  VdaGuid monitor_guid_{};
  VdaLuid adapter_luid_{};
  uint32_t target_id_ = 0u;
  VdaMonitorRole role_ = VdaMonitorRole::kHeadless;
  uint32_t slot_ = 0u;
};

}  // namespace vda
}  // namespace crossdesk

#endif  // defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)

#endif  // CROSSDESK_CROSSDECK_VDA_CLIENT_H_
