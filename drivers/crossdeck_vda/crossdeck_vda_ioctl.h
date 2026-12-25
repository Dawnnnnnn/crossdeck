#pragma once

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) \
  (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#endif
#ifndef FILE_DEVICE_UNKNOWN
#define FILE_DEVICE_UNKNOWN 0x00000022u
#endif
#ifndef METHOD_BUFFERED
#define METHOD_BUFFERED 0u
#endif
#ifndef FILE_ANY_ACCESS
#define FILE_ANY_ACCESS 0u
#endif
typedef uint32_t UINT;
typedef char CHAR;
#ifndef CROSSDECK_VDA_PORTABLE_GUID_DEFINED
#define CROSSDECK_VDA_PORTABLE_GUID_DEFINED
typedef struct _GUID {
  uint32_t Data1;
  uint16_t Data2;
  uint16_t Data3;
  uint8_t Data4[8];
} GUID;
typedef struct _LUID {
  uint32_t LowPart;
  int32_t HighPart;
} LUID;
#endif
#endif

#define IOCTL_ADD_VIRTUAL_DISPLAY \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_REMOVE_VIRTUAL_DISPLAY \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SET_RENDER_ADAPTER \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_GET_WATCHDOG \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_UPDATE_VIRTUAL_DISPLAY_MODES \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_DRIVER_PING \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x888, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_GET_PROTOCOL_VERSION \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8FF, METHOD_BUFFERED, FILE_ANY_ACCESS)

namespace CrossDeckVda {

typedef struct _CROSSDECK_VDA_PROTOCOL_VERSION {
  uint8_t Major;
  uint8_t Minor;
  uint8_t Incremental;
  bool TestBuild;
} CROSSDECK_VDA_PROTOCOL_VERSION, *PCROSSDECK_VDA_PROTOCOL_VERSION;

inline constexpr CROSSDECK_VDA_PROTOCOL_VERSION kProtocolVersion = {
    1, 1, 0, false};

inline constexpr const char* kHardwareId = "Root\\CrossDeck\\VDA";
inline constexpr const wchar_t* kHardwareIdW = L"Root\\CrossDeck\\VDA";
inline constexpr const wchar_t* kDeviceFriendlyNameW =
    L"CrossDeck Virtual Display Adapter";
inline constexpr const wchar_t* kRegistrySettingsSubKeyW =
    L"SOFTWARE\\CrossDeck\\CrossDeckVda";
inline constexpr const char* kExpectedCertThumbprintSha1 =
    "06FAD5BE53F60335BD89396275110B73E7A782F2";

// Display device setup class GUID: {4D36E968-E325-11CE-BFC1-08002BE10318}
inline constexpr GUID kClassGuid = {
    0x4d36e968u,
    0xe325u,
    0x11ceu,
    {0xbfu, 0xc1u, 0x08u, 0x00u, 0x2bu, 0xe1u, 0x03u, 0x18u}};

// CrossDeckVda device interface GUID: {08B2F5B3-B7BB-4410-A55F-CBD55A08C607}
inline constexpr GUID kInterfaceGuid = {
    0x08b2f5b3u,
    0xb7bbu,
    0x4410u,
    {0xa5u, 0x5fu, 0xcbu, 0xd5u, 0x5au, 0x08u, 0xc6u, 0x07u}};

inline constexpr uint32_t kMinDisplayWidth = 320u;
inline constexpr uint32_t kMaxDisplayWidth = 7680u;
inline constexpr uint32_t kMinDisplayHeight = 240u;
inline constexpr uint32_t kMaxDisplayHeight = 4320u;
inline constexpr uint32_t kMinRefreshHz = 24u;
inline constexpr uint32_t kMaxRefreshHz = 360u;
inline constexpr uint32_t kMinRefreshMHz = 24000u;
inline constexpr uint32_t kMaxRefreshMHz = 360000u;
inline constexpr uint32_t kDefaultWatchdogTimeoutSec = 8u;
inline constexpr uint32_t kDefaultMaxVirtualMonitors = 10u;
inline constexpr uint32_t kMaxAllowedVirtualMonitors = 16u;
inline constexpr uint32_t kMaxMonitorsPerFileObject = 4u;

typedef struct _VIRTUAL_DISPLAY_ADD_PARAMS {
  uint32_t Width;
  uint32_t Height;
  uint32_t RefreshRate;
  GUID MonitorGuid;
  CHAR DeviceName[14];
  CHAR SerialNumber[14];
} VIRTUAL_DISPLAY_ADD_PARAMS, *PVIRTUAL_DISPLAY_ADD_PARAMS;

typedef struct _VIRTUAL_DISPLAY_REMOVE_PARAMS {
  GUID MonitorGuid;
} VIRTUAL_DISPLAY_REMOVE_PARAMS, *PVIRTUAL_DISPLAY_REMOVE_PARAMS;

typedef struct _VIRTUAL_DISPLAY_ADD_OUT {
  LUID AdapterLuid;
  uint32_t TargetId;
} VIRTUAL_DISPLAY_ADD_OUT, *PVIRTUAL_DISPLAY_ADD_OUT;

typedef struct _VIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS {
  LUID AdapterLuid;
} VIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS,
    *PVIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS;

typedef struct _VIRTUAL_DISPLAY_GET_WATCHDOG_OUT {
  uint32_t Timeout;
  uint32_t Countdown;
} VIRTUAL_DISPLAY_GET_WATCHDOG_OUT, *PVIRTUAL_DISPLAY_GET_WATCHDOG_OUT;

typedef struct _VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT {
  CROSSDECK_VDA_PROTOCOL_VERSION Version;
} VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT,
    *PVIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT;

typedef struct _VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS {
  GUID MonitorGuid;
  uint32_t Width;
  uint32_t Height;
  uint32_t RefreshRate;
  uint32_t Flags;
} VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS, *PVIRTUAL_DISPLAY_UPDATE_MODES_PARAMS;

static_assert(IOCTL_ADD_VIRTUAL_DISPLAY == 0x00222000u,
              "IOCTL_ADD_VIRTUAL_DISPLAY code mismatch");
static_assert(IOCTL_REMOVE_VIRTUAL_DISPLAY == 0x00222004u,
              "IOCTL_REMOVE_VIRTUAL_DISPLAY code mismatch");
static_assert(IOCTL_SET_RENDER_ADAPTER == 0x00222008u,
              "IOCTL_SET_RENDER_ADAPTER code mismatch");
static_assert(IOCTL_GET_WATCHDOG == 0x0022200Cu,
              "IOCTL_GET_WATCHDOG code mismatch");
static_assert(IOCTL_UPDATE_VIRTUAL_DISPLAY_MODES == 0x00222010u,
              "IOCTL_UPDATE_VIRTUAL_DISPLAY_MODES code mismatch");
static_assert(IOCTL_DRIVER_PING == 0x00222220u,
              "IOCTL_DRIVER_PING code mismatch");
static_assert(IOCTL_GET_PROTOCOL_VERSION == 0x002223FCu,
              "IOCTL_GET_PROTOCOL_VERSION code mismatch");

static_assert(sizeof(CROSSDECK_VDA_PROTOCOL_VERSION) == 4,
              "CROSSDECK_VDA_PROTOCOL_VERSION ABI size mismatch");
static_assert(sizeof(VIRTUAL_DISPLAY_ADD_PARAMS) == 56,
              "VIRTUAL_DISPLAY_ADD_PARAMS ABI size mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_ADD_PARAMS, Width) == 0,
              "VIRTUAL_DISPLAY_ADD_PARAMS::Width offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_ADD_PARAMS, Height) == 4,
              "VIRTUAL_DISPLAY_ADD_PARAMS::Height offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_ADD_PARAMS, RefreshRate) == 8,
              "VIRTUAL_DISPLAY_ADD_PARAMS::RefreshRate offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_ADD_PARAMS, MonitorGuid) == 12,
              "VIRTUAL_DISPLAY_ADD_PARAMS::MonitorGuid offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_ADD_PARAMS, DeviceName) == 28,
              "VIRTUAL_DISPLAY_ADD_PARAMS::DeviceName offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_ADD_PARAMS, SerialNumber) == 42,
              "VIRTUAL_DISPLAY_ADD_PARAMS::SerialNumber offset mismatch");
static_assert(sizeof(VIRTUAL_DISPLAY_REMOVE_PARAMS) == 16,
              "VIRTUAL_DISPLAY_REMOVE_PARAMS ABI size mismatch");
static_assert(sizeof(VIRTUAL_DISPLAY_ADD_OUT) == 12,
              "VIRTUAL_DISPLAY_ADD_OUT ABI size mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_ADD_OUT, AdapterLuid) == 0,
              "VIRTUAL_DISPLAY_ADD_OUT::AdapterLuid offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_ADD_OUT, TargetId) == 8,
              "VIRTUAL_DISPLAY_ADD_OUT::TargetId offset mismatch");
static_assert(sizeof(VIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS) == 8,
              "VIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS ABI size mismatch");
static_assert(sizeof(VIRTUAL_DISPLAY_GET_WATCHDOG_OUT) == 8,
              "VIRTUAL_DISPLAY_GET_WATCHDOG_OUT ABI size mismatch");
static_assert(sizeof(VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT) == 4,
              "VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT ABI size mismatch");
static_assert(sizeof(VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS) == 32,
              "VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS ABI size mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS, MonitorGuid) == 0,
              "VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS::MonitorGuid offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS, Width) == 16,
              "VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS::Width offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS, Height) == 20,
              "VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS::Height offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS, RefreshRate) == 24,
              "VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS::RefreshRate offset mismatch");
static_assert(offsetof(VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS, Flags) == 28,
              "VIRTUAL_DISPLAY_UPDATE_MODES_PARAMS::Flags offset mismatch");

inline bool NormalizeRefreshRateMHz(uint32_t raw_refresh, uint32_t& out_mhz) {
  if (raw_refresh >= kMinRefreshHz && raw_refresh <= kMaxRefreshHz) {
    out_mhz = raw_refresh * 1000u;
    return true;
  }
  if (raw_refresh >= kMinRefreshMHz && raw_refresh <= kMaxRefreshMHz) {
    out_mhz = raw_refresh;
    return true;
  }
  return false;
}

inline bool ValidateVirtualDisplayParams(uint32_t width,
                                         uint32_t height,
                                         uint32_t raw_refresh,
                                         uint32_t& out_mhz) {
  if (width < kMinDisplayWidth || width > kMaxDisplayWidth) {
    return false;
  }
  if (height < kMinDisplayHeight || height > kMaxDisplayHeight) {
    return false;
  }
  return NormalizeRefreshRateMHz(raw_refresh, out_mhz);
}

}  // namespace CrossDeckVda
