/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _PRIVACY_DDCCI_MAC_POLICY_H_
#define _PRIVACY_DDCCI_MAC_POLICY_H_

#include <array>
#include <cstddef>
#include <cstdint>

namespace crossdesk {

// Pure C++ VESA DDC/CI v1.1 packet framing, checksum verification, and
// external-display eligibility policy for Apple Silicon IOAVService I2C.

inline constexpr uint32_t kMacDdcI2cChipAddress = 0x37u;
inline constexpr uint32_t kMacDdcI2cDataAddress = 0x51u;
inline constexpr uint8_t kMacDdcWriteAddrByte = 0x6Eu;  // (0x37 << 1) | 0
inline constexpr uint8_t kMacDdcReplyHostByte = 0x50u;  // Host virtual address

inline constexpr uint8_t kMacDdcOpcodeGetVcp = 0x01u;
inline constexpr uint8_t kMacDdcOpcodeVcpReply = 0x02u;
inline constexpr uint8_t kMacDdcOpcodeSetVcp = 0x03u;

// MCCS VCP 0xD6: Display Power Mode.
inline constexpr uint8_t kMacDdcVcpPowerMode = 0xD6u;
inline constexpr uint16_t kMacDdcPowerOn = 0x0001u;
// DPM Off / Standby (0x04): turns off panel & backlight while keeping the
// monitor's DDC/CI I2C MCU awake so VCP 0xD6 = 0x01 reliably wakes it.
inline constexpr uint16_t kMacDdcPowerStandby = 0x0004u;
// DPM Hard Power Off (0x05): fallback when a monitor rejects 0x04.
inline constexpr uint16_t kMacDdcPowerOff = 0x0005u;

// Known display vendor/model IDs excluded from external DDC/CI power-off.
inline constexpr uint32_t kMacAppleDisplayVendorId = 0x0610u;
inline constexpr uint32_t kMacCrossDeckVirtualVendorId = 0x4352u;
inline constexpr uint32_t kMacCrossDeckVirtualProductId = 1u;
inline constexpr uint32_t kMacSystemPlaceholderVendorId = 0x756e6b6eu;  // 'unkn'
inline constexpr uint32_t kMacSystemPlaceholderModelId = 0x76697274u;   // 'virt'

// Returns true only for external third-party (non-Apple, non-built-in,
// non-virtual) monitors eligible for Apple Silicon IOAVService DDC/CI control.
inline bool IsMacExternalDdcEligibleDisplay(bool is_builtin, uint32_t vendor_id,
                                            uint32_t model_id) {
  if (is_builtin) return false;
  if (vendor_id == kMacAppleDisplayVendorId) return false;
  if (vendor_id == kMacCrossDeckVirtualVendorId &&
      model_id == kMacCrossDeckVirtualProductId) {
    return false;
  }
  if (vendor_id == kMacSystemPlaceholderVendorId &&
      model_id == kMacSystemPlaceholderModelId) {
    return false;
  }
  return true;
}

// Builds the 6-byte DDC/CI Set VCP Feature payload passed to
// IOAVServiceWriteI2C(service, 0x37, 0x51, buf, 6).
// Wire sequence: [0x6E][0x51][0x84][0x03][vcp][hi][lo][xor_checksum].
inline std::array<uint8_t, 6> BuildMacDdcSetVcpPacket(uint8_t vcp_code,
                                                      uint16_t value) {
  std::array<uint8_t, 6> packet{};
  packet[0] = 0x84u;  // 0x80 | 4 payload bytes
  packet[1] = kMacDdcOpcodeSetVcp;
  packet[2] = vcp_code;
  packet[3] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  packet[4] = static_cast<uint8_t>(value & 0xFFu);
  uint8_t checksum =
      static_cast<uint8_t>(kMacDdcWriteAddrByte ^ kMacDdcI2cDataAddress);
  for (size_t i = 0; i < 5; ++i) {
    checksum ^= packet[i];
  }
  packet[5] = checksum;
  return packet;
}

// Builds the 4-byte DDC/CI Get VCP Feature request payload passed to
// IOAVServiceWriteI2C(service, 0x37, 0x51, buf, 4).
// Wire sequence: [0x6E][0x51][0x82][0x01][vcp][xor_checksum].
inline std::array<uint8_t, 4> BuildMacDdcGetVcpPacket(uint8_t vcp_code) {
  std::array<uint8_t, 4> packet{};
  packet[0] = 0x82u;  // 0x80 | 2 payload bytes
  packet[1] = kMacDdcOpcodeGetVcp;
  packet[2] = vcp_code;
  uint8_t checksum =
      static_cast<uint8_t>(kMacDdcWriteAddrByte ^ kMacDdcI2cDataAddress);
  for (size_t i = 0; i < 3; ++i) {
    checksum ^= packet[i];
  }
  packet[3] = checksum;
  return packet;
}

enum class MacDdcReplyStatus : uint8_t {
  kInvalid = 0,
  kSupported = 1,
  kUnsupportedVcp = 2,
};

struct MacDdcGetVcpReply {
  MacDdcReplyStatus status = MacDdcReplyStatus::kInvalid;
  uint16_t current_value = 0;
  uint16_t max_value = 0;
};

// Parses an 11+ byte DDC/CI Get VCP Feature Reply read via IOAVServiceReadI2C.
// Standard layout:
//   [0]=0x6E, [1]=0x88, [2]=0x02, [3]=result_code, [4]=vcp_code, [5]=vcp_type,
//   [6..7]=max_be16, [8..9]=cur_be16, [10]=checksum (0x50 ^ buf[0..9]).
inline MacDdcGetVcpReply ParseMacDdcGetVcpReply(const uint8_t* data,
                                                size_t size,
                                                uint8_t expected_vcp) {
  MacDdcGetVcpReply out{};
  if (!data || size < 11) return out;
  if (data[0] != kMacDdcWriteAddrByte || data[1] != 0x88u ||
      data[2] != kMacDdcOpcodeVcpReply || data[4] != expected_vcp) {
    return out;
  }
  uint8_t checksum = kMacDdcReplyHostByte;
  for (size_t i = 0; i < 10; ++i) {
    checksum ^= data[i];
  }
  if (checksum != data[10]) {
    return out;
  }
  if (data[3] == 0x01u) {
    out.status = MacDdcReplyStatus::kUnsupportedVcp;
    return out;
  }
  if (data[3] != 0x00u) {
    return out;
  }
  out.status = MacDdcReplyStatus::kSupported;
  out.max_value =
      static_cast<uint16_t>((static_cast<uint16_t>(data[6]) << 8) | data[7]);
  out.current_value =
      static_cast<uint16_t>((static_cast<uint16_t>(data[8]) << 8) | data[9]);
  return out;
}

}  // namespace crossdesk

#endif  // _PRIVACY_DDCCI_MAC_POLICY_H_
