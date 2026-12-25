/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_CROSSDECK_VDA_IOCTL_H_
#define CROSSDESK_CROSSDECK_VDA_IOCTL_H_

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)
#include <Windows.h>
#include <winioctl.h>
#endif

namespace crossdesk {
namespace vda {

// CrossDeck Virtual Display Adapter (IddCx UMDF2) canonical constants.
// Must stay byte-for-byte aligned with drivers/crossdeck_vda/crossdeck_vda_ioctl.h.
inline constexpr wchar_t kCrossDeckVdaDirectoryName[] = L"crossdeck_vda";
inline constexpr wchar_t kCrossDeckVdaDllName[] = L"CrossDeckVda.dll";
inline constexpr wchar_t kCrossDeckVdaInfName[] = L"CrossDeckVda.inf";
inline constexpr wchar_t kCrossDeckVdaCatName[] = L"CrossDeckVda.cat";
inline constexpr wchar_t kCrossDeckVdaCerName[] = L"CrossDeckVda.cer";

inline constexpr wchar_t kCrossDeckVdaHardwareId[] = L"Root\\CrossDeck\\VDA";
inline constexpr char kCrossDeckVdaHardwareIdNarrow[] = "Root\\CrossDeck\\VDA";
inline constexpr wchar_t kCrossDeckVdaHardwareIdPathToken[] =
    L"ROOT#CROSSDECK#VDA";
inline constexpr wchar_t kCrossDeckVdaAdapterDescription[] =
    L"CrossDeck Virtual Display Adapter";

inline constexpr wchar_t kCrossDeckVdaInstallMarkerKey[] =
    L"SOFTWARE\\CrossDeck";
inline constexpr wchar_t kCrossDeckVdaInstalledValue[] =
    L"CrossDeckVdaInstalled";
inline constexpr wchar_t kCrossDeckVdaOemInfValue[] = L"CrossDeckVdaOemInf";
inline constexpr wchar_t kCrossDeckVdaCertThumbprintValue[] =
    L"CrossDeckVdaCertThumbprint";
inline constexpr wchar_t kCrossDeckVdaSetupMutexName[] =
    L"Global\\CrossDeck.VdaDriverSetup";

// Compile-time pinned SHA-1 thumbprint of the 20-year CrossDeck Virtual Display
// Signing certificate. Disk CrossDeckVda.cer MUST match this exact SHA-1 before
// any certificate store write is permitted.
inline constexpr char kCrossDeckVdaCertThumbprintHex[] =
    "06FAD5BE53F60335BD89396275110B73E7A782F2";
inline constexpr wchar_t kCrossDeckVdaCertThumbprintWide[] =
    L"06FAD5BE53F60335BD89396275110B73E7A782F2";
inline constexpr std::array<uint8_t, 20> kCrossDeckVdaCertSha1Bytes = {
    0x06u, 0xFAu, 0xD5u, 0xBEu, 0x53u, 0xF6u, 0x03u, 0x35u, 0xBDu, 0x89u,
    0x39u, 0x62u, 0x75u, 0x11u, 0x0Bu, 0x73u, 0xE7u, 0xA7u, 0x82u, 0xF2u};

// Minimum OS build required by IddCx 1.4 (Windows 10 1903).
inline constexpr uint32_t kCrossDeckVdaMinOsMajor = 10u;
inline constexpr uint32_t kCrossDeckVdaMinOsBuild = 18362u;

// Watchdog heartbeat cadence (driver defaults to 8s timeout; client pings every 2s).
inline constexpr uint32_t kCrossDeckVdaHeartbeatIntervalMs = 2000u;
inline constexpr uint32_t kCrossDeckVdaDefaultWatchdogSeconds = 8u;

// Valid driver mode ranges enforced by the driver IOCTL handler.
inline constexpr uint32_t kCrossDeckVdaMinWidth = 320u;
inline constexpr uint32_t kCrossDeckVdaMaxWidth = 7680u;
inline constexpr uint32_t kCrossDeckVdaMinHeight = 240u;
inline constexpr uint32_t kCrossDeckVdaMaxHeight = 4320u;
inline constexpr uint32_t kCrossDeckVdaMinRefreshHz = 24u;
inline constexpr uint32_t kCrossDeckVdaMaxRefreshHz = 360u;
inline constexpr uint32_t kCrossDeckVdaMinRefreshMHz = 24000u;
inline constexpr uint32_t kCrossDeckVdaMaxRefreshMHz = 360000u;

#if defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)
using VdaGuid = ::GUID;
using VdaLuid = ::LUID;
#else
struct VdaGuid {
  uint32_t Data1 = 0;
  uint16_t Data2 = 0;
  uint16_t Data3 = 0;
  uint8_t Data4[8] = {};
};

struct VdaLuid {
  uint32_t LowPart = 0;
  int32_t HighPart = 0;
};
#endif

static_assert(sizeof(VdaGuid) == 16, "VdaGuid must be 16 bytes");
static_assert(sizeof(VdaLuid) == 8, "VdaLuid must be 8 bytes");

inline bool VdaGuidEqual(const VdaGuid& a, const VdaGuid& b) {
  return std::memcmp(&a, &b, sizeof(VdaGuid)) == 0;
}

inline bool VdaLuidValid(const VdaLuid& luid) {
  return luid.LowPart != 0u || luid.HighPart != 0;
}

// Display class GUID: {4D36E968-E325-11CE-BFC1-08002BE10318}
inline constexpr VdaGuid kCrossDeckVdaClassGuid = {
    0x4d36e968u,
    0xe325u,
    0x11ceu,
    {0xbfu, 0xc1u, 0x08u, 0x00u, 0x2bu, 0xe1u, 0x03u, 0x18u}};

// CrossDeckVda device interface GUID: {08B2F5B3-B7BB-4410-A55F-CBD55A08C607}
inline constexpr VdaGuid kCrossDeckVdaInterfaceGuid = {
    0x08b2f5b3u,
    0xb7bbu,
    0x4410u,
    {0xa5u, 0x5fu, 0xcbu, 0xd5u, 0x5au, 0x08u, 0xc6u, 0x07u}};

inline constexpr uint32_t MakeVdaCtlCode(uint32_t device_type,
                                         uint32_t function_code,
                                         uint32_t method, uint32_t access) {
  return (device_type << 16u) | (access << 14u) | (function_code << 2u) |
         method;
}

inline constexpr uint32_t kFileDeviceUnknown = 0x00000022u;
inline constexpr uint32_t kMethodBuffered = 0u;
inline constexpr uint32_t kFileAnyAccess = 0u;

inline constexpr uint32_t kIoctlAddVirtualDisplay =
    MakeVdaCtlCode(kFileDeviceUnknown, 0x800u, kMethodBuffered, kFileAnyAccess);
inline constexpr uint32_t kIoctlRemoveVirtualDisplay =
    MakeVdaCtlCode(kFileDeviceUnknown, 0x801u, kMethodBuffered, kFileAnyAccess);
inline constexpr uint32_t kIoctlSetRenderAdapter =
    MakeVdaCtlCode(kFileDeviceUnknown, 0x802u, kMethodBuffered, kFileAnyAccess);
inline constexpr uint32_t kIoctlGetWatchdog =
    MakeVdaCtlCode(kFileDeviceUnknown, 0x803u, kMethodBuffered, kFileAnyAccess);
inline constexpr uint32_t kIoctlUpdateVirtualDisplayModes =
    MakeVdaCtlCode(kFileDeviceUnknown, 0x804u, kMethodBuffered, kFileAnyAccess);
inline constexpr uint32_t kIoctlDriverPing =
    MakeVdaCtlCode(kFileDeviceUnknown, 0x888u, kMethodBuffered, kFileAnyAccess);
inline constexpr uint32_t kIoctlGetProtocolVersion =
    MakeVdaCtlCode(kFileDeviceUnknown, 0x8FFu, kMethodBuffered, kFileAnyAccess);

static_assert(kIoctlAddVirtualDisplay == 0x00222000u,
              "IOCTL ADD control code mismatch");
static_assert(kIoctlRemoveVirtualDisplay == 0x00222004u,
              "IOCTL REMOVE control code mismatch");
static_assert(kIoctlSetRenderAdapter == 0x00222008u,
              "IOCTL SET_RENDER_ADAPTER control code mismatch");
static_assert(kIoctlGetWatchdog == 0x0022200Cu,
              "IOCTL GET_WATCHDOG control code mismatch");
static_assert(kIoctlUpdateVirtualDisplayModes == 0x00222010u,
              "IOCTL UPDATE_VIRTUAL_DISPLAY_MODES control code mismatch");
static_assert(kIoctlDriverPing == 0x00222220u,
              "IOCTL PING control code mismatch");
static_assert(kIoctlGetProtocolVersion == 0x002223FCu,
              "IOCTL GET_PROTOCOL_VERSION control code mismatch");

#if defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)
static_assert(kIoctlAddVirtualDisplay ==
                  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED,
                           FILE_ANY_ACCESS),
              "CTL_CODE mismatch for ADD");
static_assert(kIoctlRemoveVirtualDisplay ==
                  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED,
                           FILE_ANY_ACCESS),
              "CTL_CODE mismatch for REMOVE");
static_assert(kIoctlSetRenderAdapter ==
                  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED,
                           FILE_ANY_ACCESS),
              "CTL_CODE mismatch for SET_RENDER_ADAPTER");
static_assert(kIoctlGetWatchdog ==
                  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED,
                           FILE_ANY_ACCESS),
              "CTL_CODE mismatch for GET_WATCHDOG");
static_assert(kIoctlUpdateVirtualDisplayModes ==
                  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED,
                           FILE_ANY_ACCESS),
              "CTL_CODE mismatch for UPDATE_VIRTUAL_DISPLAY_MODES");
static_assert(kIoctlDriverPing ==
                  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x888, METHOD_BUFFERED,
                           FILE_ANY_ACCESS),
              "CTL_CODE mismatch for PING");
static_assert(kIoctlGetProtocolVersion ==
                  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8FF, METHOD_BUFFERED,
                           FILE_ANY_ACCESS),
              "CTL_CODE mismatch for GET_PROTOCOL_VERSION");
#endif

// Natural alignment (matches MSVC x64/x86 UMDF2 driver ABI).
struct VdaProtocolVersion {
  uint8_t Major = 0;
  uint8_t Minor = 0;
  uint8_t Incremental = 0;
  bool TestBuild = false;
};

inline constexpr VdaProtocolVersion kCrossDeckVdaProtocolVersion = {
    1u, 0u, 0u, false};

struct VdaAddParams {
  uint32_t Width = 0;
  uint32_t Height = 0;
  uint32_t RefreshRate = 0;
  VdaGuid MonitorGuid{};
  char DeviceName[14] = {};
  char SerialNumber[14] = {};
};

struct VdaRemoveParams {
  VdaGuid MonitorGuid{};
};

struct VdaAddOut {
  VdaLuid AdapterLuid{};
  uint32_t TargetId = 0;
};

struct VdaSetRenderAdapterParams {
  VdaLuid AdapterLuid{};
};

struct VdaGetWatchdogOut {
  uint32_t Timeout = 0;
  uint32_t Countdown = 0;
};

struct VdaGetProtocolVersionOut {
  VdaProtocolVersion Version{};
};

struct VdaUpdateModesParams {
  VdaGuid MonitorGuid{};
  uint32_t Width = 0;
  uint32_t Height = 0;
  uint32_t RefreshRate = 0;
  uint32_t Flags = 0;
};

static_assert(sizeof(VdaProtocolVersion) == 4,
              "VdaProtocolVersion must be 4 bytes");
static_assert(sizeof(VdaAddParams) == 56, "VdaAddParams must be 56 bytes");
static_assert(offsetof(VdaAddParams, Width) == 0,
              "VdaAddParams::Width offset mismatch");
static_assert(offsetof(VdaAddParams, Height) == 4,
              "VdaAddParams::Height offset mismatch");
static_assert(offsetof(VdaAddParams, RefreshRate) == 8,
              "VdaAddParams::RefreshRate offset mismatch");
static_assert(offsetof(VdaAddParams, MonitorGuid) == 12,
              "VdaAddParams::MonitorGuid offset mismatch");
static_assert(offsetof(VdaAddParams, DeviceName) == 28,
              "VdaAddParams::DeviceName offset mismatch");
static_assert(offsetof(VdaAddParams, SerialNumber) == 42,
              "VdaAddParams::SerialNumber offset mismatch");
static_assert(sizeof(VdaRemoveParams) == 16,
              "VdaRemoveParams must be 16 bytes");
static_assert(sizeof(VdaAddOut) == 12, "VdaAddOut must be 12 bytes");
static_assert(offsetof(VdaAddOut, TargetId) == 8,
              "VdaAddOut::TargetId offset mismatch");
static_assert(sizeof(VdaSetRenderAdapterParams) == 8,
              "VdaSetRenderAdapterParams must be 8 bytes");
static_assert(sizeof(VdaGetWatchdogOut) == 8,
              "VdaGetWatchdogOut must be 8 bytes");
static_assert(sizeof(VdaGetProtocolVersionOut) == 4,
              "VdaGetProtocolVersionOut must be 4 bytes");
static_assert(sizeof(VdaUpdateModesParams) == 32,
              "VdaUpdateModesParams must be 32 bytes");
static_assert(offsetof(VdaUpdateModesParams, MonitorGuid) == 0,
              "VdaUpdateModesParams::MonitorGuid offset mismatch");
static_assert(offsetof(VdaUpdateModesParams, Width) == 16,
              "VdaUpdateModesParams::Width offset mismatch");
static_assert(offsetof(VdaUpdateModesParams, Height) == 20,
              "VdaUpdateModesParams::Height offset mismatch");
static_assert(offsetof(VdaUpdateModesParams, RefreshRate) == 24,
              "VdaUpdateModesParams::RefreshRate offset mismatch");
static_assert(offsetof(VdaUpdateModesParams, Flags) == 28,
              "VdaUpdateModesParams::Flags offset mismatch");

inline bool IsProtocolVersionCompatible(const VdaProtocolVersion& reported) {
  return reported.Major == kCrossDeckVdaProtocolVersion.Major &&
         reported.Minor >= kCrossDeckVdaProtocolVersion.Minor;
}

// Deterministic, role-isolated MonitorGuid slots so Windows HDR/DPI per-monitor
// preferences never leak between headless, extended, adaptive, and privacy
// displays.
enum class VdaMonitorRole {
  kHeadless = 0,
  kExtended = 1,
  kAdaptive = 2,
  kPrivacy = 3,
};

inline constexpr VdaGuid GetDeterministicMonitorGuid(VdaMonitorRole role,
                                                     uint32_t slot = 0u) {
  const uint8_t role_tag = static_cast<uint8_t>(static_cast<uint32_t>(role) + 1u);
  const uint8_t slot_hi = static_cast<uint8_t>((slot >> 8u) & 0xFFu);
  const uint8_t slot_lo = static_cast<uint8_t>(slot & 0xFFu);
  using Data1T = decltype(VdaGuid{}.Data1);
  return VdaGuid{
      static_cast<Data1T>(0x6d8e1a00u + static_cast<uint32_t>(role_tag)),
      0x4c9bu,
      0x4e7au,
      {0x91u, 0x30u, 0xc0u, 0xdeu, role_tag, 0x01u, slot_hi, slot_lo}};
}

inline const char* GetRoleDeviceName(VdaMonitorRole role) {
  switch (role) {
    case VdaMonitorRole::kHeadless:
      return "CrossDeckHDL";
    case VdaMonitorRole::kExtended:
      return "CrossDeckEXT";
    case VdaMonitorRole::kAdaptive:
      return "CrossDeckADP";
    case VdaMonitorRole::kPrivacy:
      return "CrossDeckPRV";
  }
  return "CrossDeckVDA";
}

inline const char* GetRoleSerialPrefix(VdaMonitorRole role) {
  switch (role) {
    case VdaMonitorRole::kHeadless:
      return "CDKHDL000001";
    case VdaMonitorRole::kExtended:
      return "CDKEXT000001";
    case VdaMonitorRole::kAdaptive:
      return "CDKADP000001";
    case VdaMonitorRole::kPrivacy:
      return "CDKPRV000001";
  }
  return "CDK000000001";
}

inline uint32_t ClampVdaWidth(int width) {
  if (width <= 0) return 1920u;
  const uint32_t clamped = static_cast<uint32_t>(
      (std::clamp)(width, static_cast<int>(kCrossDeckVdaMinWidth),
                   static_cast<int>(kCrossDeckVdaMaxWidth)));
  return clamped & ~1u;
}

inline uint32_t ClampVdaHeight(int height) {
  if (height <= 0) return 1080u;
  const uint32_t clamped = static_cast<uint32_t>(
      (std::clamp)(height, static_cast<int>(kCrossDeckVdaMinHeight),
                   static_cast<int>(kCrossDeckVdaMaxHeight)));
  return clamped & ~1u;
}

inline uint32_t ClampVdaRefreshHz(int refresh_hz) {
  if (refresh_hz <= 0) return 60u;
  if (refresh_hz >= static_cast<int>(kCrossDeckVdaMinRefreshMHz) &&
      refresh_hz <= static_cast<int>(kCrossDeckVdaMaxRefreshMHz)) {
    return static_cast<uint32_t>(refresh_hz);
  }
  return static_cast<uint32_t>(
      (std::clamp)(refresh_hz, static_cast<int>(kCrossDeckVdaMinRefreshHz),
                   static_cast<int>(kCrossDeckVdaMaxRefreshHz)));
}

inline void CopyBoundedAscii(char (&dest)[14], const char* src) {
  std::memset(dest, 0, sizeof(dest));
  if (src == nullptr) return;
  const size_t max_chars = sizeof(dest) - 1u;
  size_t len = 0;
  while (len < max_chars && src[len] != '\0') {
    dest[len] = src[len];
    ++len;
  }
  dest[len] = '\0';
}

inline VdaAddParams BuildVdaAddParams(VdaMonitorRole role, int width,
                                      int height, int refresh_hz,
                                      uint32_t slot = 0u) {
  VdaAddParams params{};
  params.Width = ClampVdaWidth(width);
  params.Height = ClampVdaHeight(height);
  params.RefreshRate = ClampVdaRefreshHz(refresh_hz);
  params.MonitorGuid = GetDeterministicMonitorGuid(role, slot);
  CopyBoundedAscii(params.DeviceName, GetRoleDeviceName(role));
  CopyBoundedAscii(params.SerialNumber, GetRoleSerialPrefix(role));
  return params;
}

inline VdaUpdateModesParams BuildVdaUpdateModesParams(const VdaGuid& guid,
                                                      int width, int height,
                                                      int refresh_hz) {
  VdaUpdateModesParams params{};
  params.MonitorGuid = guid;
  params.Width = ClampVdaWidth(width);
  params.Height = ClampVdaHeight(height);
  params.RefreshRate = ClampVdaRefreshHz(refresh_hz);
  params.Flags = 0u;
  return params;
}

// SHA-1 thumbprint helpers for certificate anti-tampering and targeted cleanup.
inline bool ParseHexSha1Thumbprint(std::string_view hex,
                                   std::array<uint8_t, 20>* out) {
  if (out == nullptr) return false;
  std::string cleaned;
  cleaned.reserve(40);
  for (char ch : hex) {
    if (ch == ' ' || ch == ':' || ch == '-') continue;
    cleaned.push_back(ch);
  }
  if (cleaned.size() != 40u) return false;
  auto hex_nibble = [](char ch, uint8_t* nibble) -> bool {
    if (ch >= '0' && ch <= '9') {
      *nibble = static_cast<uint8_t>(ch - '0');
      return true;
    }
    if (ch >= 'a' && ch <= 'f') {
      *nibble = static_cast<uint8_t>(10 + (ch - 'a'));
      return true;
    }
    if (ch >= 'A' && ch <= 'F') {
      *nibble = static_cast<uint8_t>(10 + (ch - 'A'));
      return true;
    }
    return false;
  };
  for (size_t i = 0; i < 20u; ++i) {
    uint8_t hi = 0;
    uint8_t lo = 0;
    if (!hex_nibble(cleaned[i * 2u], &hi) ||
        !hex_nibble(cleaned[i * 2u + 1u], &lo)) {
      return false;
    }
    (*out)[i] = static_cast<uint8_t>((hi << 4u) | lo);
  }
  return true;
}

inline std::string FormatSha1HexUpper(const uint8_t* bytes, size_t len) {
  static constexpr char kHexDigits[] = "0123456789ABCDEF";
  if (bytes == nullptr || len == 0u) return {};
  std::string out;
  out.reserve(len * 2u);
  for (size_t i = 0; i < len; ++i) {
    out.push_back(kHexDigits[(bytes[i] >> 4u) & 0x0Fu]);
    out.push_back(kHexDigits[bytes[i] & 0x0Fu]);
  }
  return out;
}

inline bool VerifyCertSha1Thumbprint(const uint8_t* sha1_bytes, size_t len) {
  if (sha1_bytes == nullptr || len != kCrossDeckVdaCertSha1Bytes.size()) {
    return false;
  }
  uint8_t diff = 0u;
  for (size_t i = 0; i < kCrossDeckVdaCertSha1Bytes.size(); ++i) {
    diff |= static_cast<uint8_t>(sha1_bytes[i] ^ kCrossDeckVdaCertSha1Bytes[i]);
  }
  return diff == 0u;
}

inline bool VerifyCertSha1ThumbprintHex(std::string_view hex) {
  std::array<uint8_t, 20> parsed{};
  return ParseHexSha1Thumbprint(hex, &parsed) &&
         VerifyCertSha1Thumbprint(parsed.data(), parsed.size());
}

// Win32 / HRESULT / CM_PROB policy-block classifiers for automatic fallback to
// usbmmidd_v2 when WDAC, Smart App Control, or enterprise code-signing policy
// rejects the self-signed UMDF2 package.
inline bool IsPolicyBlockedInstallError(uint32_t error_code) {
  switch (error_code) {
    case 577u:         // ERROR_INVALID_IMAGE_HASH
    case 1260u:        // ERROR_ACCESS_DISABLED_BY_POLICY
    case 1275u:        // ERROR_DRIVER_BLOCKED
    case 4551u:        // ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION
    case 0x800B0004u:  // TRUST_E_SUBJECT_NOT_TRUSTED
    case 0x800B0100u:  // TRUST_E_NOSIGNATURE
    case 0x800B0109u:  // CERT_E_UNTRUSTEDROOT
    case 0x800B010Au:  // CERT_E_CHAINING
    case 0x800B010Bu:  // TRUST_E_FAIL
    case 0x800B0110u:  // CERT_E_WRONG_USAGE
    case 0x800B0111u:  // TRUST_E_EXPLICIT_DISTRUST
    case 0x80092026u:  // CRYPT_E_SECURITY_SETTINGS
    case 0x80096001u:  // TRUST_E_SYSTEM_ERROR
    case 0x80096010u:  // TRUST_E_BAD_DIGEST
    case 0xE000022Fu:  // ERROR_AUTHENTICODE_PUBLISHER_NOT_TRUSTED
    case 0xE0000242u:  // ERROR_NO_AUTHENTICODE_CATALOG
    case 0xE0000243u:  // ERROR_SIGNATURE_OSATTRIBUTE_MISMATCH
    case 0xE0000244u:  // ERROR_ONLY_VALIDATE_VIA_AUTHENTICODE
    case 0xE0000246u:  // ERROR_AUTHENTICODE_TRUST_NOT_ESTABLISHED
    case 0xE0000247u:  // ERROR_AUTHENTICODE_TRUSTED_PUBLISHER
      return true;
    default:
      return false;
  }
}

inline bool IsPolicyBlockedProblemCode(uint32_t cm_problem_code) {
  switch (cm_problem_code) {
    case 10u:  // CM_PROB_FAILED_START
    case 32u:  // CM_PROB_DISABLED_SERVICE
    case 39u:  // CM_PROB_DRIVER_FAILED_LOAD
    case 48u:  // CM_PROB_DRIVER_BLOCKED
    case 52u:  // CM_PROB_UNSIGNED_DRIVER
      return true;
    default:
      return false;
  }
}

// Packs a 4-part Windows driver version ("1.7.13.37") into a comparable uint64.
inline bool ParseDriverVersionQuad(std::string_view text, uint64_t* packed_out) {
  if (packed_out == nullptr) return false;
  *packed_out = 0u;
  uint64_t parts[4] = {0u, 0u, 0u, 0u};
  size_t idx = 0u;
  size_t pos = 0u;
  while (pos < text.size() &&
         std::isspace(static_cast<unsigned char>(text[pos]))) {
    ++pos;
  }
  if (pos >= text.size()) return false;
  while (pos < text.size() && idx < 4u) {
    if (!std::isdigit(static_cast<unsigned char>(text[pos]))) return false;
    uint64_t value = 0u;
    while (pos < text.size() &&
           std::isdigit(static_cast<unsigned char>(text[pos]))) {
      value = value * 10u + static_cast<uint64_t>(text[pos] - '0');
      if (value > 65535u) return false;
      ++pos;
    }
    parts[idx++] = value;
    if (pos < text.size() && text[pos] == '.') {
      ++pos;
      if (pos >= text.size()) return false;
    } else {
      break;
    }
  }
  if (idx == 0u) return false;
  while (pos < text.size() &&
         (std::isspace(static_cast<unsigned char>(text[pos])) ||
          text[pos] == ';')) {
    if (text[pos] == ';') break;
    ++pos;
  }
  if (pos < text.size() && text[pos] != ';') return false;
  *packed_out = (parts[0] << 48u) | (parts[1] << 32u) | (parts[2] << 16u) |
                parts[3];
  return true;
}

// Parses "DriverVer = MM/DD/YYYY,1.7.13.37" from an INF file body.
inline bool ParseInfDriverVersionString(std::string_view inf_contents,
                                        uint64_t* packed_out) {
  if (packed_out == nullptr) return false;
  *packed_out = 0u;
  size_t line_start = 0u;
  while (line_start < inf_contents.size()) {
    size_t line_end = inf_contents.find('\n', line_start);
    if (line_end == std::string_view::npos) line_end = inf_contents.size();
    std::string_view line = inf_contents.substr(line_start, line_end - line_start);
    line_start = (line_end < inf_contents.size()) ? (line_end + 1u) : line_end;

    const size_t comment = line.find(';');
    if (comment != std::string_view::npos) line = line.substr(0u, comment);

    size_t first = 0u;
    while (first < line.size() &&
           std::isspace(static_cast<unsigned char>(line[first]))) {
      ++first;
    }
    line = line.substr(first);
    if (line.size() < 9u) continue;

    std::string lower_prefix;
    lower_prefix.reserve(9u);
    for (size_t i = 0u; i < 9u; ++i) {
      lower_prefix.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(line[i]))));
    }
    if (lower_prefix != "driverver") continue;
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    const size_t comma = line.find(',', eq + 1u);
    if (comma == std::string_view::npos) continue;
    if (ParseDriverVersionQuad(line.substr(comma + 1u), packed_out)) {
      return true;
    }
  }
  return false;
}

inline bool IsWindowsVersionEligibleForVda(uint32_t os_major, uint32_t os_minor,
                                           uint32_t os_build,
                                           bool is_64bit_process,
                                           bool is_64bit_os) {
  (void)os_minor;
  if (!is_64bit_process || !is_64bit_os) return false;
  if (os_major > kCrossDeckVdaMinOsMajor) return true;
  if (os_major < kCrossDeckVdaMinOsMajor) return false;
  return os_build >= kCrossDeckVdaMinOsBuild;
}

// Pure GPU selection policy for IOCTL_SET_RENDER_ADAPTER: filters out WARP /
// Microsoft Basic Render Driver (VendorId == 0x1414 or software flag) and picks
// the real hardware adapter with the largest dedicated video memory so DXGI DDA
// shares the same GPU as NVENC/AMF/QSV without cross-adapter copies.
struct GpuAdapterCandidate {
  uint32_t vendor_id = 0u;
  uint64_t dedicated_video_memory = 0u;
  uint64_t shared_system_memory = 0u;
  bool is_software = false;
  VdaLuid luid{};
};

inline constexpr uint32_t kMicrosoftSoftwareVendorId = 0x1414u;

inline int SelectPreferredGpuIndex(
    const std::vector<GpuAdapterCandidate>& candidates) {
  int best_index = -1;
  uint64_t best_dedicated = 0u;
  uint64_t best_shared = 0u;
  for (size_t i = 0; i < candidates.size(); ++i) {
    const auto& c = candidates[i];
    if (c.is_software || c.vendor_id == kMicrosoftSoftwareVendorId ||
        !VdaLuidValid(c.luid)) {
      continue;
    }
    if (best_index < 0 || c.dedicated_video_memory > best_dedicated ||
        (c.dedicated_video_memory == best_dedicated &&
         c.shared_system_memory > best_shared)) {
      best_index = static_cast<int>(i);
      best_dedicated = c.dedicated_video_memory;
      best_shared = c.shared_system_memory;
    }
  }
  return best_index;
}

}  // namespace vda
}  // namespace crossdesk

#endif  // CROSSDESK_CROSSDECK_VDA_IOCTL_H_
