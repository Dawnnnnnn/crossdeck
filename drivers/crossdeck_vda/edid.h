#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace CrossDeckVda {

inline constexpr size_t kEdidBlockSize = 128;
inline constexpr size_t kEdidBlockCount = 3;
inline constexpr size_t kEdidSize = kEdidBlockSize * kEdidBlockCount;  // 384 bytes
inline constexpr size_t kEdidOffsetSerial = 0x0C;
inline constexpr size_t kEdidOffsetSerialStr = 0x4D;
inline constexpr size_t kEdidOffsetProdName = 0x71;
inline constexpr size_t kEdidOffsetExtensionFlag = 0x7E;
inline constexpr size_t kEdidStringFieldSize = 13;
inline constexpr size_t kDisplayIdBlockOffset = kEdidBlockSize * 2;
inline constexpr uint8_t kDisplayIdExtensionTag = 0x70u;
inline constexpr uint8_t kDisplayIdVersion20 = 0x20u;
inline constexpr uint8_t kDisplayIdTagType7Timing = 0x22u;
inline constexpr uint8_t kDisplayIdTagDynamicRange = 0x25u;

// Base 384-byte E-EDID:
// - Block 0 (bytes 0..127):   EDID 1.3 Base Block (Extension Flag = 2)
//   - Manufacturer ID [8..9]:   0x0C, 0x8B ("CDK")
//   - Product Code    [10..11]: 0x01, 0xCD
//   - Mfg Week/Year   [16..17]: Week 32, Year 2026 (0x20, 0x24)
//   - Serial String   [0x4D..0x59]: "CDK0000000001"
//   - Product Name    [0x71..0x7D]: "CrossDeckVDA\n"
//   - Extension Flag  [126]:    0x02 (CEA-861 v3 + DisplayID 2.0)
//   - Block 0 checksum [127]:   0x14 (sum(block0) % 256 == 0)
// - Block 1 (bytes 128..255): CEA-861 v3 (HDMI 2.0 + BT.2020 + HDR10 Static Metadata Type 1)
//   - Block 1 checksum [255]:   0x1E (sum(block1) % 256 == 0)
// - Block 2 (bytes 256..383): VESA DisplayID 2.0 Extension Block (Tag 0x70)
//   - Populated dynamically by WriteDisplayId20Block() with Type VII Detailed
//     Timings (up to 360Hz + arbitrary custom aspect ratios) and Dynamic Video
//     Timing Range Limits (24-360Hz, up to 6 GHz pixel clock).
inline constexpr uint8_t kEdidBase[kEdidBlockSize * 2] = {
    // Block 0 (128 bytes)
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x0c, 0x8b, 0x01, 0xcd, 0xef, 0x2d, 0xbc, 0x1a,
    0x20, 0x24, 0x01, 0x03, 0x80, 0x46, 0x27, 0x78, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xa5, 0x6b, 0x80, 0xd1, 0xc0, 0xb3, 0x00, 0xa9, 0xc0, 0x81, 0x80, 0x81, 0x00,
    0x81, 0xc0, 0x01, 0x01, 0x01, 0x01, 0x4d, 0xd0, 0x00, 0xa0, 0xf0, 0x70, 0x3e, 0x80, 0x30, 0x20,
    0x35, 0x00, 0xba, 0x89, 0x21, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0xff, 0x00, 0x43, 0x44, 0x4b,
    0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x31, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x0f,
    0xff, 0x14, 0xff, 0xff, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc,
    0x00, 0x43, 0x72, 0x6f, 0x73, 0x73, 0x44, 0x65, 0x63, 0x6b, 0x56, 0x44, 0x41, 0x0a, 0x02, 0x14,
    // Block 1 (128 bytes, CEA-861 v3 HDMI 2.0 + BT.2020 + HDR10 Static Metadata Type 1)
    0x02, 0x03, 0x44, 0xf0, 0x51, 0x5d, 0x5e, 0x5f, 0x60, 0x61, 0x10, 0x1f, 0x22, 0x21, 0x20, 0x05,
    0x14, 0x04, 0x13, 0x12, 0x03, 0x01, 0x23, 0x0f, 0x56, 0x05, 0x83, 0x0f, 0x08, 0x00, 0x6d, 0x03,
    0x0c, 0x00, 0x10, 0x00, 0x38, 0x78, 0x20, 0x00, 0x60, 0x01, 0x02, 0x03, 0x67, 0xd8, 0x5d, 0xc4,
    0x01, 0x78, 0x80, 0x03, 0xe3, 0x05, 0xe0, 0x01, 0xe4, 0x0f, 0x18, 0x00, 0x00, 0xe6, 0x06, 0x0f,
    0x01, 0xc8, 0xc8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e,
};

inline uint8_t ComputeByteRangeChecksum(const uint8_t* data, size_t count) {
  uint32_t sum = 0;
  for (size_t i = 0; i < count; ++i) {
    sum += data[i];
  }
  return static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

inline uint8_t ComputeEdidBlockChecksum(const uint8_t* block) {
  return ComputeByteRangeChecksum(block, kEdidBlockSize - 1);
}

inline uint8_t EncodeDisplayIdAspectRatioCode(uint32_t width, uint32_t height) {
  if (width == 0u || height == 0u) {
    return 0x08u;  // Undefined / custom aspect ratio
  }
  const uint64_t w = width;
  const uint64_t h = height;
  if (w == h) return 0x00u;              // 1:1
  if (w * 4u == h * 5u) return 0x01u;    // 5:4
  if (w * 3u == h * 4u) return 0x02u;    // 4:3
  if (w * 9u == h * 15u) return 0x03u;   // 15:9
  if (w * 9u == h * 16u) return 0x04u;   // 16:9
  if (w * 10u == h * 16u) return 0x05u;  // 16:10
  if (w * 27u == h * 64u) return 0x06u;  // 64:27 (21:9)
  if (w * 135u == h * 256u) return 0x07u;  // 256:135
  return 0x08u;  // Arbitrary custom ratio (e.g. 32:9, 3:2, foldable, tablet)
}

inline void WriteLe16(uint8_t* dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFFu);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
}

inline void WriteLe24(uint8_t* dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFFu);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  dst[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
}

// Encodes one VESA DisplayID 2.0 Type VII Detailed Timing descriptor (20 bytes)
// using CVT-RBv2-style compact blanking so arbitrary resolutions/aspect ratios
// and refresh rates up to 360Hz fit cleanly within 24-bit 1 kHz pixel clocks.
inline void WriteDisplayIdType7Timing(uint8_t* dst,
                                      uint32_t width,
                                      uint32_t height,
                                      uint32_t refresh_mhz,
                                      bool preferred) {
  const uint32_t clamped_w =
      (width < 320u) ? 320u : ((width > 7680u) ? 7680u : (width & ~1u));
  const uint32_t clamped_h =
      (height < 240u) ? 240u : ((height > 4320u) ? 4320u : (height & ~1u));
  uint32_t clamped_mhz =
      (refresh_mhz < 1000u) ? (refresh_mhz * 1000u) : refresh_mhz;
  if (clamped_mhz < 24000u) clamped_mhz = 24000u;
  if (clamped_mhz > 360000u) clamped_mhz = 360000u;

  constexpr uint32_t kHBlank = 80u;
  constexpr uint32_t kHFrontPorch = 8u;
  constexpr uint32_t kHSyncWidth = 32u;
  constexpr uint32_t kVFrontPorch = 3u;
  constexpr uint32_t kVSyncWidth = 8u;
  const uint32_t vblank = (clamped_h >= 2160u) ? 60u : 32u;

  const uint64_t htotal = static_cast<uint64_t>(clamped_w) + kHBlank;
  const uint64_t vtotal = static_cast<uint64_t>(clamped_h) + vblank;
  uint64_t pclk_khz = (htotal * vtotal * static_cast<uint64_t>(clamped_mhz) +
                       500000ULL) /
                      1000000ULL;
  if (pclk_khz < 1000ULL) pclk_khz = 1000ULL;
  if (pclk_khz > 0x00FFFFFFULL) pclk_khz = 0x00FFFFFFULL;

  // Bytes 0..2: Pixel clock in 1 kHz units minus 1 (24-bit LE).
  WriteLe24(dst + 0, static_cast<uint32_t>(pclk_khz - 1ULL));

  // Byte 3: Timing flags (bit 7 = preferred, bits 3:0 = aspect ratio code).
  const uint8_t aspect_code = EncodeDisplayIdAspectRatioCode(clamped_w, clamped_h);
  dst[3] = static_cast<uint8_t>((preferred ? 0x80u : 0x00u) | (aspect_code & 0x0Fu));

  // Bytes 4..11: Horizontal active, blanking, front porch (+HSync), sync width.
  WriteLe16(dst + 4, static_cast<uint16_t>(clamped_w - 1u));
  WriteLe16(dst + 6, static_cast<uint16_t>(kHBlank - 1u));
  WriteLe16(dst + 8, static_cast<uint16_t>((kHFrontPorch - 1u) | 0x8000u));
  WriteLe16(dst + 10, static_cast<uint16_t>(kHSyncWidth - 1u));

  // Bytes 12..19: Vertical active, blanking, front porch (-VSync), sync width.
  WriteLe16(dst + 12, static_cast<uint16_t>(clamped_h - 1u));
  WriteLe16(dst + 14, static_cast<uint16_t>(vblank - 1u));
  WriteLe16(dst + 16, static_cast<uint16_t>(kVFrontPorch - 1u));
  WriteLe16(dst + 18, static_cast<uint16_t>(kVSyncWidth - 1u));
}

// Writes Block 2 (128 bytes): VESA DisplayID 2.0 extension block (tag 0x70)
// containing:
//   - Type VII Detailed Timings Data Block (0x22): 4 modes (preferred custom
//     mode + 1080p@360Hz + 1440p@360Hz + 4K@240Hz)
//   - Dynamic Video Timing Range Limits Data Block (0x25): 24-360Hz, up to
//     6.0 GHz pixel clock
//   - Exact inner DisplayID section checksum AND outer EDID block checksum == 0.
inline void WriteDisplayId20Block(uint8_t block[kEdidBlockSize],
                                  uint32_t pref_width,
                                  uint32_t pref_height,
                                  uint32_t pref_refresh_mhz) {
  std::memset(block, 0, kEdidBlockSize);

  const uint32_t w0 = (pref_width > 0u) ? pref_width : 1920u;
  const uint32_t h0 = (pref_height > 0u) ? pref_height : 1080u;
  const uint32_t hz0 = (pref_refresh_mhz > 0u) ? pref_refresh_mhz : 360000u;

  // Data Block A: Type VII Detailed Timings (tag 0x22), 4 descriptors = 80 bytes.
  constexpr size_t kType7Count = 4;
  constexpr size_t kType7PayloadBytes = kType7Count * 20;
  constexpr size_t kType7TotalBytes = 3 + kType7PayloadBytes;  // 83 bytes

  // Data Block B: Dynamic Video Timing Range Limits (tag 0x25), 9 bytes payload.
  constexpr size_t kRangePayloadBytes = 9;
  constexpr size_t kRangeTotalBytes = 3 + kRangePayloadBytes;  // 12 bytes

  constexpr size_t kSectionPayloadBytes = kType7TotalBytes + kRangeTotalBytes;  // 95 bytes
  static_assert(kSectionPayloadBytes <= 121u,
                "DisplayID 2.0 section payload exceeds 128-byte EDID block");

  block[0] = kDisplayIdExtensionTag;
  block[1] = kDisplayIdVersion20;
  block[2] = static_cast<uint8_t>(kSectionPayloadBytes);
  block[3] = 0x02u;  // Primary Use Case: Desktop Productivity
  block[4] = 0x00u;  // Extension count = 0

  size_t cursor = 5;
  block[cursor++] = kDisplayIdTagType7Timing;
  block[cursor++] = 0x00u;  // Revision 0
  block[cursor++] = static_cast<uint8_t>(kType7PayloadBytes);

  // Timing 0: Caller-requested preferred mode (arbitrary aspect ratio / up to 360Hz).
  WriteDisplayIdType7Timing(block + cursor, w0, h0, hz0, true);
  cursor += 20;
  // Timing 1: 1920x1080 @ 360Hz (or 2560x1440 @ 240Hz if Timing 0 is already 1080p@360Hz).
  if (w0 == 1920u && h0 == 1080u && (hz0 == 360u || hz0 == 360000u)) {
    WriteDisplayIdType7Timing(block + cursor, 2560u, 1440u, 240000u, false);
  } else {
    WriteDisplayIdType7Timing(block + cursor, 1920u, 1080u, 360000u, false);
  }
  cursor += 20;
  // Timing 2: 2560x1440 @ 360Hz.
  WriteDisplayIdType7Timing(block + cursor, 2560u, 1440u, 360000u, false);
  cursor += 20;
  // Timing 3: 3840x2160 @ 240Hz.
  WriteDisplayIdType7Timing(block + cursor, 3840u, 2160u, 240000u, false);
  cursor += 20;

  // Dynamic Video Timing Range Limits (tag 0x25): 25 MHz - 6.0 GHz, 24 - 360 Hz.
  block[cursor++] = kDisplayIdTagDynamicRange;
  block[cursor++] = 0x00u;
  block[cursor++] = static_cast<uint8_t>(kRangePayloadBytes);
  WriteLe24(block + cursor, 25000u - 1u);     // Min pixel clock: 25 MHz
  cursor += 3;
  WriteLe24(block + cursor, 6000000u - 1u);   // Max pixel clock: 6.0 GHz
  cursor += 3;
  block[cursor++] = 24u;                      // Min vertical refresh: 24 Hz
  WriteLe16(block + cursor, 360u);            // Max vertical refresh: 360 Hz (bits 9:0)
  cursor += 2;

  // Inner DisplayID 2.0 section checksum covers block[1 .. 5 + section_len] inclusive.
  block[cursor] = ComputeByteRangeChecksum(block + 1, cursor - 1);

  // Outer 128-byte EDID block checksum covers block[0 .. 127] inclusive.
  block[kEdidBlockSize - 1] = ComputeEdidBlockChecksum(block);
}

inline void WriteEdidStringDescriptor(uint8_t* dest, const char* src) {
  if (!dest || !src) {
    return;
  }

  // Strictly bound read length to kEdidStringFieldSize (13) so unterminated
  // fixed-width IOCTL buffers (e.g. CHAR[14]) can never be read out of bounds.
  const size_t raw_len = strnlen(src, kEdidStringFieldSize);
  if (raw_len == 0) {
    return;
  }

  size_t len = 0;
  for (size_t i = 0; i < raw_len; ++i) {
    const unsigned char ch = static_cast<unsigned char>(src[i]);
    if (ch == '\r' || ch == '\n') {
      break;
    }
    // Replace non-printable control/non-ASCII bytes with space per VESA E-EDID.
    dest[len++] = (ch >= 0x20u && ch <= 0x7Eu) ? ch : static_cast<uint8_t>(' ');
  }

  if (len == 0) {
    return;
  }

  if (len < kEdidStringFieldSize) {
    dest[len++] = 0x0Au;
  }
  if (len < kEdidStringFieldSize) {
    std::memset(dest + len, ' ', kEdidStringFieldSize - len);
  }
}

inline void FillEdid(uint8_t out_edid[kEdidSize],
                     uint32_t serial,
                     const char* serial_str,
                     const char* prod_name,
                     uint32_t pref_width = 1920u,
                     uint32_t pref_height = 1080u,
                     uint32_t pref_refresh_mhz = 360000u) {
  std::memcpy(out_edid, kEdidBase, kEdidBlockSize * 2);

  out_edid[kEdidOffsetSerial + 0] = static_cast<uint8_t>(serial & 0xFFu);
  out_edid[kEdidOffsetSerial + 1] = static_cast<uint8_t>((serial >> 8) & 0xFFu);
  out_edid[kEdidOffsetSerial + 2] = static_cast<uint8_t>((serial >> 16) & 0xFFu);
  out_edid[kEdidOffsetSerial + 3] = static_cast<uint8_t>((serial >> 24) & 0xFFu);

  WriteEdidStringDescriptor(out_edid + kEdidOffsetSerialStr, serial_str);
  WriteEdidStringDescriptor(out_edid + kEdidOffsetProdName, prod_name);
  out_edid[kEdidOffsetExtensionFlag] = static_cast<uint8_t>(kEdidBlockCount - 1);

  out_edid[kEdidBlockSize - 1] = ComputeEdidBlockChecksum(out_edid);
  out_edid[kEdidBlockSize * 2 - 1] =
      ComputeEdidBlockChecksum(out_edid + kEdidBlockSize);

  WriteDisplayId20Block(out_edid + kDisplayIdBlockOffset, pref_width,
                        pref_height, pref_refresh_mhz);
}

inline uint8_t* GenerateEdid(uint32_t serial,
                             const char* serial_str,
                             const char* prod_name,
                             uint32_t pref_width = 1920u,
                             uint32_t pref_height = 1080u,
                             uint32_t pref_refresh_mhz = 360000u) {
  auto* edid_data = static_cast<uint8_t*>(std::malloc(kEdidSize));
  if (!edid_data) {
    return nullptr;
  }
  FillEdid(edid_data, serial, serial_str, prod_name, pref_width, pref_height,
           pref_refresh_mhz);
  return edid_data;
}

// Verifies every 128-byte EDID block checksum AND the inner DisplayID 2.0
// section checksum all sum to 0 modulo 256.
inline bool ValidateEdidChecksums(const uint8_t* edid, size_t size) {
  if (!edid || size < kEdidSize || (size % kEdidBlockSize) != 0) {
    return false;
  }
  const size_t block_count = size / kEdidBlockSize;
  if (edid[kEdidOffsetExtensionFlag] != static_cast<uint8_t>(block_count - 1)) {
    return false;
  }
  for (size_t b = 0; b < block_count; ++b) {
    const uint8_t* blk = edid + b * kEdidBlockSize;
    uint32_t sum = 0;
    for (size_t i = 0; i < kEdidBlockSize; ++i) {
      sum += blk[i];
    }
    if ((sum & 0xFFu) != 0u) {
      return false;
    }
  }
  const uint8_t* did = edid + kDisplayIdBlockOffset;
  if (did[0] != kDisplayIdExtensionTag || did[1] != kDisplayIdVersion20) {
    return false;
  }
  const size_t section_len = did[2];
  if (section_len == 0u || section_len > 121u) {
    return false;
  }
  uint32_t section_sum = 0;
  for (size_t i = 1; i <= 5 + section_len; ++i) {
    section_sum += did[i];
  }
  return (section_sum & 0xFFu) == 0u;
}

}  // namespace CrossDeckVda
