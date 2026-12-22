/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _H26X_BITSTREAM_H_
#define _H26X_BITSTREAM_H_

/*
 * Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 * Adapted from WebRTC's common_video/h264/h264_bitstream_parser,
 * h264_common, sps_parser, and pps_parser at
 * 17c6ed323acc09bd305318b557f9c50aa438a624. The parsing flow and bounds
 * follow WebRTC while the implementation is self-contained and uses the
 * C++17 standard library. See thirdparty/webrtc/LICENSE and
 * thirdparty/webrtc/PATENTS.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "../../../api/minirtc_types.h"

namespace minirtc::h26x {

class BitReader {
 public:
  BitReader(const uint8_t* data, size_t size)
      : data_(data), size_bits_(size <= std::numeric_limits<size_t>::max() / 8
                                   ? size * 8
                                   : 0),
        ok_(data != nullptr || size == 0) {}

  bool Ok() const { return ok_; }

  bool ReadBit(bool* value) {
    uint32_t bit = 0;
    if (!ReadBits(1, &bit)) {
      return false;
    }
    *value = bit != 0;
    return true;
  }

  bool ReadBits(size_t count, uint32_t* value) {
    if (!value || count > 32 || !ok_ || count > BitsRemaining()) {
      ok_ = false;
      return false;
    }

    uint32_t result = 0;
    for (size_t i = 0; i < count; ++i) {
      result = static_cast<uint32_t>(
          (result << 1) |
          ((data_[bit_offset_ / 8] >> (7 - bit_offset_ % 8)) & 1));
      ++bit_offset_;
    }
    *value = result;
    return true;
  }

  bool SkipBits(size_t count) {
    if (!ok_ || count > BitsRemaining()) {
      ok_ = false;
      return false;
    }
    bit_offset_ += count;
    return true;
  }

  bool ReadUnsignedGolomb(uint32_t* value) {
    if (!value || !ok_) {
      ok_ = false;
      return false;
    }

    size_t leading_zeros = 0;
    bool bit = false;
    while (true) {
      if (!ReadBit(&bit)) {
        return false;
      }
      if (bit) {
        break;
      }
      ++leading_zeros;
      if (leading_zeros > 31) {
        ok_ = false;
        return false;
      }
    }

    uint32_t suffix = 0;
    if (leading_zeros > 0 && !ReadBits(leading_zeros, &suffix)) {
      return false;
    }
    const uint64_t code_num =
        ((uint64_t{1} << leading_zeros) - 1) + suffix;
    if (code_num > std::numeric_limits<uint32_t>::max()) {
      ok_ = false;
      return false;
    }
    *value = static_cast<uint32_t>(code_num);
    return true;
  }

  bool ReadSignedGolomb(int32_t* value) {
    uint32_t code_num = 0;
    if (!value || !ReadUnsignedGolomb(&code_num)) {
      return false;
    }

    const int64_t magnitude = (static_cast<int64_t>(code_num) + 1) / 2;
    const int64_t signed_value = code_num & 1 ? magnitude : -magnitude;
    if (signed_value < std::numeric_limits<int32_t>::min() ||
        signed_value > std::numeric_limits<int32_t>::max()) {
      ok_ = false;
      return false;
    }
    *value = static_cast<int32_t>(signed_value);
    return true;
  }

 private:
  size_t BitsRemaining() const {
    return bit_offset_ <= size_bits_ ? size_bits_ - bit_offset_ : 0;
  }

  const uint8_t* data_ = nullptr;
  size_t size_bits_ = 0;
  size_t bit_offset_ = 0;
  bool ok_ = true;
};

inline bool SkipHevcProfileTierLevel(BitReader& bits, unsigned sub_layers) {
  // H.265 7.3.3. Each profile occupies 88 bits including constraint flags.
  if (sub_layers > 6 || !bits.SkipBits(88 + 8)) return false;
  uint32_t flags[6]{};
  for (unsigned i = 0; i < sub_layers; ++i)
    if (!bits.ReadBits(2, &flags[i])) return false;
  if (sub_layers && !bits.SkipBits((8 - sub_layers) * 2)) return false;
  for (unsigned i = 0; i < sub_layers; ++i) {
    if ((flags[i] & 2) && !bits.SkipBits(88)) return false;
    if ((flags[i] & 1) && !bits.SkipBits(8)) return false;
  }
  return true;
}

inline bool FindStartCode(const uint8_t* data, size_t size, size_t from,
                   size_t* offset, size_t* length) {
  if (!data || !offset || !length || from >= size) {
    return false;
  }
  for (size_t i = from; i + 2 < size; ++i) {
    if (data[i] != 0 || data[i + 1] != 0) {
      continue;
    }
    if (i + 3 < size && data[i + 2] == 0 && data[i + 3] == 1) {
      *offset = i;
      *length = 4;
      return true;
    }
    if (data[i + 2] == 1) {
      *offset = i;
      *length = 3;
      return true;
    }
  }
  return false;
}

inline std::vector<uint8_t> ParseRbsp(const uint8_t* data, size_t size) {
  std::vector<uint8_t> rbsp;
  rbsp.reserve(size);
  for (size_t i = 0; i < size;) {
    if (size - i >= 3 && data[i] == 0 && data[i + 1] == 0 &&
        data[i + 2] == 3) {
      rbsp.push_back(data[i++]);
      rbsp.push_back(data[i++]);
      ++i;
    } else {
      rbsp.push_back(data[i++]);
    }
  }
  return rbsp;
}

struct HevcSpsHeaderInfo {
  uint32_t vps_id = 0;
  uint32_t sps_id = 0;
  uint32_t chroma_format_idc = 1;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t bit_depth_luma_minus8 = 0;
  uint32_t bit_depth_chroma_minus8 = 0;
  bool vui_present = false;
  bool video_signal_type_present = false;
  bool video_full_range_flag = false;
  bool colour_description_present = false;
  uint32_t colour_primaries = 2;
  uint32_t transfer_characteristics = 2;
  uint32_t matrix_coeffs = 2;

  bool Is10Bit() const { return bit_depth_luma_minus8 == 2u; }
  bool IsHdrPq() const {
    return colour_description_present && transfer_characteristics == 16u;
  }
  bool IsHdrHlg() const {
    return colour_description_present && transfer_characteristics == 18u;
  }
  bool IsHdr() const { return IsHdrPq() || IsHdrHlg(); }
  bool IsBt2020() const {
    return colour_description_present &&
           (colour_primaries == 9u || matrix_coeffs == 9u || matrix_coeffs == 10u);
  }
};

inline bool SkipHevcScalingListData(BitReader& bits) {
  for (unsigned size_id = 0; size_id < 4; ++size_id) {
    const unsigned step = (size_id == 3u) ? 3u : 1u;
    for (unsigned matrix_id = 0; matrix_id < 6u; matrix_id += step) {
      bool pred_mode = false;
      if (!bits.ReadBit(&pred_mode)) return false;
      if (!pred_mode) {
        uint32_t delta = 0;
        if (!bits.ReadUnsignedGolomb(&delta)) return false;
      } else {
        const unsigned raw_count = 1u << (4u + (size_id << 1u));
        const unsigned coef_num = raw_count < 64u ? raw_count : 64u;
        if (size_id > 1u) {
          int32_t dc_coef = 0;
          if (!bits.ReadSignedGolomb(&dc_coef)) return false;
        }
        for (unsigned k = 0; k < coef_num; ++k) {
          int32_t delta_coef = 0;
          if (!bits.ReadSignedGolomb(&delta_coef)) return false;
        }
      }
    }
  }
  return true;
}

inline bool ParseHevcSpsHeader(const uint8_t* rbsp, size_t size,
                               HevcSpsHeaderInfo* info) {
  if (!rbsp || !size || !info) return false;
  *info = {};
  BitReader bits(rbsp, size);
  uint32_t vps_id = 0;
  uint32_t max_sub_layers_minus1 = 0;
  uint32_t sps_id = 0;
  uint32_t chroma_format_idc = 0;
  if (!bits.ReadBits(4, &vps_id) ||
      !bits.ReadBits(3, &max_sub_layers_minus1) || !bits.SkipBits(1) ||
      !SkipHevcProfileTierLevel(bits, max_sub_layers_minus1) ||
      !bits.ReadUnsignedGolomb(&sps_id) || sps_id > 15u ||
      !bits.ReadUnsignedGolomb(&chroma_format_idc) || chroma_format_idc > 3u) {
    return false;
  }
  info->vps_id = vps_id;
  info->sps_id = sps_id;
  info->chroma_format_idc = chroma_format_idc;

  // Continue parsing dimensions, bit depth, and VUI colorimetry. If a truncated
  // prefix only carried the header, keep the already-parsed fields and succeed.
  if (chroma_format_idc == 3u && !bits.SkipBits(1)) {
    return true;
  }
  uint32_t pic_width = 0, pic_height = 0;
  if (!bits.ReadUnsignedGolomb(&pic_width) ||
      !bits.ReadUnsignedGolomb(&pic_height)) {
    return true;
  }
  info->width = pic_width;
  info->height = pic_height;

  bool conformance_window = false;
  if (!bits.ReadBit(&conformance_window)) return true;
  if (conformance_window) {
    for (int i = 0; i < 4; ++i) {
      uint32_t offset = 0;
      if (!bits.ReadUnsignedGolomb(&offset)) return true;
    }
  }

  uint32_t bit_depth_luma_minus8 = 0;
  uint32_t bit_depth_chroma_minus8 = 0;
  if (!bits.ReadUnsignedGolomb(&bit_depth_luma_minus8) ||
      !bits.ReadUnsignedGolomb(&bit_depth_chroma_minus8) ||
      bit_depth_luma_minus8 > 8u || bit_depth_chroma_minus8 > 8u) {
    return true;
  }
  info->bit_depth_luma_minus8 = bit_depth_luma_minus8;
  info->bit_depth_chroma_minus8 = bit_depth_chroma_minus8;

  uint32_t log2_max_poc_lsb_minus4 = 0;
  bool sub_layer_ordering = false;
  if (!bits.ReadUnsignedGolomb(&log2_max_poc_lsb_minus4) ||
      log2_max_poc_lsb_minus4 > 12u || !bits.ReadBit(&sub_layer_ordering)) {
    return true;
  }
  for (uint32_t i = sub_layer_ordering ? 0u : max_sub_layers_minus1;
       i <= max_sub_layers_minus1; ++i) {
    uint32_t tmp = 0;
    if (!bits.ReadUnsignedGolomb(&tmp) || !bits.ReadUnsignedGolomb(&tmp) ||
        !bits.ReadUnsignedGolomb(&tmp)) {
      return true;
    }
  }
  for (int i = 0; i < 6; ++i) {
    uint32_t tmp = 0;
    if (!bits.ReadUnsignedGolomb(&tmp)) return true;
  }
  bool scaling_list_enabled = false;
  if (!bits.ReadBit(&scaling_list_enabled)) return true;
  if (scaling_list_enabled) {
    bool scaling_list_present = false;
    if (!bits.ReadBit(&scaling_list_present)) return true;
    if (scaling_list_present && !SkipHevcScalingListData(bits)) return true;
  }
  if (!bits.SkipBits(2)) return true;  // amp_enabled + sao_enabled
  bool pcm_enabled = false;
  if (!bits.ReadBit(&pcm_enabled)) return true;
  if (pcm_enabled) {
    uint32_t tmp = 0;
    if (!bits.SkipBits(8) || !bits.ReadUnsignedGolomb(&tmp) ||
        !bits.ReadUnsignedGolomb(&tmp) || !bits.SkipBits(1)) {
      return true;
    }
  }
  uint32_t num_st_rps = 0;
  if (!bits.ReadUnsignedGolomb(&num_st_rps) || num_st_rps > 64u) return true;
  std::array<uint32_t, 64> rps_delta_pocs{};
  for (uint32_t st_idx = 0; st_idx < num_st_rps; ++st_idx) {
    bool inter_pred = false;
    if (st_idx != 0 && !bits.ReadBit(&inter_pred)) return true;
    if (inter_pred) {
      uint32_t abs_delta_rps_minus1 = 0;
      if (!bits.SkipBits(1) || !bits.ReadUnsignedGolomb(&abs_delta_rps_minus1)) {
        return true;
      }
      const uint32_t prev_pocs = rps_delta_pocs[st_idx - 1u];
      uint32_t count = 0;
      for (uint32_t j = 0; j <= prev_pocs; ++j) {
        bool used = false;
        if (!bits.ReadBit(&used)) return true;
        bool use_delta = true;
        if (!used && !bits.ReadBit(&use_delta)) return true;
        if (used || use_delta) ++count;
      }
      rps_delta_pocs[st_idx] = count;
    } else {
      uint32_t num_neg = 0, num_pos = 0;
      if (!bits.ReadUnsignedGolomb(&num_neg) ||
          !bits.ReadUnsignedGolomb(&num_pos) || num_neg > 64u ||
          num_pos > 64u) {
        return true;
      }
      for (uint32_t i = 0; i < num_neg; ++i) {
        uint32_t delta = 0;
        if (!bits.ReadUnsignedGolomb(&delta) || !bits.SkipBits(1)) return true;
      }
      for (uint32_t i = 0; i < num_pos; ++i) {
        uint32_t delta = 0;
        if (!bits.ReadUnsignedGolomb(&delta) || !bits.SkipBits(1)) return true;
      }
      rps_delta_pocs[st_idx] = num_neg + num_pos;
    }
  }
  bool lt_ref_present = false;
  if (!bits.ReadBit(&lt_ref_present)) return true;
  if (lt_ref_present) {
    uint32_t num_lt = 0;
    if (!bits.ReadUnsignedGolomb(&num_lt) || num_lt > 32u) return true;
    const size_t poc_bits = static_cast<size_t>(log2_max_poc_lsb_minus4) + 4u;
    for (uint32_t i = 0; i < num_lt; ++i) {
      if (!bits.SkipBits(poc_bits + 1u)) return true;
    }
  }
  if (!bits.SkipBits(2)) return true;  // temporal_mvp + strong_intra_smoothing

  bool vui_present = false;
  if (!bits.ReadBit(&vui_present)) return true;
  info->vui_present = vui_present;
  if (!vui_present) return true;

  bool aspect_ratio_present = false;
  if (!bits.ReadBit(&aspect_ratio_present)) return true;
  if (aspect_ratio_present) {
    uint32_t aspect_idc = 0;
    if (!bits.ReadBits(8, &aspect_idc)) return true;
    if (aspect_idc == 255u && !bits.SkipBits(32)) return true;
  }
  bool overscan_present = false;
  if (!bits.ReadBit(&overscan_present)) return true;
  if (overscan_present && !bits.SkipBits(1)) return true;

  bool video_signal_type_present = false;
  if (!bits.ReadBit(&video_signal_type_present)) return true;
  info->video_signal_type_present = video_signal_type_present;
  if (!video_signal_type_present) return true;

  bool full_range = false;
  bool colour_desc_present = false;
  if (!bits.SkipBits(3) || !bits.ReadBit(&full_range) ||
      !bits.ReadBit(&colour_desc_present)) {
    return true;
  }
  info->video_full_range_flag = full_range;
  info->colour_description_present = colour_desc_present;
  if (colour_desc_present) {
    uint32_t primaries = 2u, transfer = 2u, matrix = 2u;
    if (bits.ReadBits(8, &primaries) && bits.ReadBits(8, &transfer) &&
        bits.ReadBits(8, &matrix)) {
      info->colour_primaries = primaries;
      info->transfer_characteristics = transfer;
      info->matrix_coeffs = matrix;
    }
  }
  return true;
}

inline bool ParseHevcSpsNalu(const uint8_t* nalu, size_t size,
                             HevcSpsHeaderInfo* info) {
  if (!nalu || size <= 2 || !info) return false;
  const unsigned nal_type = (nalu[0] >> 1) & 0x3fu;
  if (nal_type != 33u) return false;
  const size_t body = size - 2u < 4096u ? size - 2u : 4096u;
  const auto rbsp = ParseRbsp(nalu + 2, body);
  return ParseHevcSpsHeader(rbsp.data(), rbsp.size(), info);
}

inline bool IsHevc444SpsNalu(const uint8_t* nalu, size_t size) {
  HevcSpsHeaderInfo info{};
  return ParseHevcSpsNalu(nalu, size, &info) && info.chroma_format_idc == 3u;
}

inline bool IsHevc10BitSpsNalu(const uint8_t* nalu, size_t size) {
  HevcSpsHeaderInfo info{};
  return ParseHevcSpsNalu(nalu, size, &info) && info.Is10Bit();
}

// ITU-T H.265 Annex D HDR10 static metadata SEI payload types.
inline constexpr uint32_t kHevcSeiTypeMasteringDisplayColourVolume = 137u;
inline constexpr uint32_t kHevcSeiTypeContentLightLevelInfo = 144u;

inline void WriteBigEndianU16(uint8_t* dst, uint16_t val) {
  dst[0] = static_cast<uint8_t>((val >> 8) & 0xFFu);
  dst[1] = static_cast<uint8_t>(val & 0xFFu);
}

inline void WriteBigEndianU32(uint8_t* dst, uint32_t val) {
  dst[0] = static_cast<uint8_t>((val >> 24) & 0xFFu);
  dst[1] = static_cast<uint8_t>((val >> 16) & 0xFFu);
  dst[2] = static_cast<uint8_t>((val >> 8) & 0xFFu);
  dst[3] = static_cast<uint8_t>(val & 0xFFu);
}

// H.265 D.2.28 Mastering Display Colour Volume SEI payload (24 bytes):
// BT.2020 primaries (G, B, R) + D65 white point in 0.00002 units, followed by
// max/min mastering luminance in 0.0001 cd/m^2 units.
inline std::array<uint8_t, 24> BuildHevcMasteringDisplaySeiPayload(
    const MiniRtcHdrMetadata& meta) {
  std::array<uint8_t, 24> payload{};
  // ITU-R BT.2020 primaries ordered G, B, R per SMPTE ST 2086 / H.265 D.2.28:
  // G(0.170, 0.797), B(0.131, 0.046), R(0.708, 0.292), D65(0.3127, 0.3290).
  WriteBigEndianU16(&payload[0], 8500u);   // Gx
  WriteBigEndianU16(&payload[2], 39850u);  // Gy
  WriteBigEndianU16(&payload[4], 6550u);   // Bx
  WriteBigEndianU16(&payload[6], 2300u);   // By
  WriteBigEndianU16(&payload[8], 35400u);  // Rx
  WriteBigEndianU16(&payload[10], 14600u); // Ry
  WriteBigEndianU16(&payload[12], 15635u); // WPx
  WriteBigEndianU16(&payload[14], 16450u); // WPy

  const uint32_t max_nits =
      (meta.valid && meta.max_display_mastering_luminance > 0u)
          ? (meta.max_display_mastering_luminance <= 10000u
                 ? meta.max_display_mastering_luminance
                 : 10000u)
          : 1000u;
  const uint32_t max_lum_10000 = max_nits * 10000u;
  const uint32_t min_lum_10000 =
      (meta.valid && meta.min_display_mastering_luminance > 0u)
          ? (meta.min_display_mastering_luminance < max_lum_10000
                 ? meta.min_display_mastering_luminance
                 : 50u)
          : 50u;
  WriteBigEndianU32(&payload[16], max_lum_10000);
  WriteBigEndianU32(&payload[20], min_lum_10000);
  return payload;
}

// H.265 D.2.35 Content Light Level Information SEI payload (4 bytes):
// max_content_light_level (nits) and max_pic_average_light_level (nits).
inline std::array<uint8_t, 4> BuildHevcContentLightLevelSeiPayload(
    const MiniRtcHdrMetadata& meta) {
  std::array<uint8_t, 4> payload{};
  const uint16_t max_cll = (meta.valid && meta.max_cll > 0u)
                               ? meta.max_cll
                               : static_cast<uint16_t>(1000u);
  const uint16_t max_fall =
      (meta.valid && meta.max_fall > 0u)
          ? (meta.max_fall <= max_cll ? meta.max_fall : max_cll)
          : static_cast<uint16_t>(400u);
  WriteBigEndianU16(&payload[0], max_cll);
  WriteBigEndianU16(&payload[2], max_fall);
  return payload;
}

}  // namespace minirtc::h26x

#endif
