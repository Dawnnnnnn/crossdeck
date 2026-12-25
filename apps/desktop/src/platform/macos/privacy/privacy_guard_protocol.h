/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PRIVACY_GUARD_PROTOCOL_H_
#define _PRIVACY_GUARD_PROTOCOL_H_

#include <cstdint>
#include <type_traits>

namespace crossdesk {

inline constexpr int kMacPrivacyGuardSocketFd = 3;
inline constexpr uint32_t kMacGuardModeHardwareBlackout = 0x4857424Fu;  // 'HWBO'
inline constexpr uint32_t kMacGuardModeVirtualDisplay = 0x56444953u;    // 'VDIS'
inline constexpr uint32_t kMacGuardModeDisarm = 0x4453524Du;            // 'DSRM'
inline constexpr uint8_t kMacGuardAckByte = 0xA5u;
inline constexpr uint32_t kMacGuardMaxDisplays = 64u;

enum class MacBrightnessBackend : uint8_t {
  kNone = 0,
  kDisplayServices = 1,
  kCoreDisplay = 2,
  kIOKit = 3,
};

struct MacGuardPacketHeader {
  uint32_t mode = 0;
  uint32_t count = 0;
};

struct MacSavedDisplayBrightness {
  uint32_t display_id = 0;
  float brightness = 1.0f;
  uint8_t has_brightness = 0;
  uint8_t backend = 0;
  uint8_t ddc_powered_off = 0;
  uint8_t reserved = 0;
};

static_assert(std::is_trivially_copyable_v<MacGuardPacketHeader>,
              "MacGuardPacketHeader must be trivially copyable");
static_assert(std::is_trivially_copyable_v<MacSavedDisplayBrightness>,
              "MacSavedDisplayBrightness must be trivially copyable");

inline bool IsValidMacGuardPacketHeader(const MacGuardPacketHeader& header) {
  switch (header.mode) {
    case kMacGuardModeHardwareBlackout:
      return header.count <= kMacGuardMaxDisplays;
    case kMacGuardModeVirtualDisplay:
    case kMacGuardModeDisarm:
      return header.count == 0;
    default:
      return false;
  }
}

inline float ClampMacBrightness(float value) {
  if (!(value >= 0.0f)) return 0.0f;
  if (value > 1.0f) return 1.0f;
  return value;
}

}  // namespace crossdesk

#endif  // _PRIVACY_GUARD_PROTOCOL_H_
