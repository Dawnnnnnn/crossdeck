/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-23
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SDR_COLOR_H_
#define _SDR_COLOR_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "../api/minirtc_types.h"

namespace minirtc {

// The untagged NV12 API uses the same BT.601 limited-range matrix as libyuv.
// Convert tagged SDR at the decoder boundary, including snapshots and native
// CPU uploads. Chroma is shared by each 2x2 block, so no RGB buffer is needed.
struct SdrColor {
  bool full_range = false;
  bool bt709 = false;

  bool NeedsConversion() const { return full_range || bt709; }

  void Normalize(uint8_t* nv12, int width, int height) const {
    if (!NeedsConversion() || !nv12 || width <= 0 || height <= 0 || ((width | height) & 1)) {
      return;
    }
    auto* uv = nv12 + size_t(width) * height;
    const float y_scale = full_range ? 219.f / 255 : 1.f;
    const float c_scale = full_range ? 1.f / 255 : 1.f / 224;
    const float y_offset = full_range ? 16.f : 0.f;
    auto code = [](float x, float hi) {
      return static_cast<uint8_t>(std::clamp(x, 16.f, hi) + .5f);
    };
    for (int row = 0; row < height; row += 2) {
      for (int x = 0; x < width; x += 2) {
        auto* c = uv + size_t(row / 2) * width + x;
        float cb = (c[0] - 128) * c_scale, cr = (c[1] - 128) * c_scale;
        // Substitute BT.709 R',G',B' into the BT.601 luma equation.
        float dy = bt709 ? .101579f * cb + .196076f * cr : 0.f;
        c[0] = code(128 + 224 * (bt709 ? (1.8556f * cb - dy) / 1.772f : cb), 240);
        c[1] = code(128 + 224 * (bt709 ? (1.5748f * cr - dy) / 1.402f : cr), 240);
        for (int j = 0; j < 2; ++j) {
          auto* y = nv12 + size_t(row + j) * width + x;
          y[0] = code(y[0] * y_scale + y_offset + 219 * dy, 235);
          y[1] = code(y[1] * y_scale + y_offset + 219 * dy, 235);
        }
      }
    }
  }
};

// Full colorimetry descriptor covering SDR (BT.601/BT.709) and HDR10 (BT.2020 + PQ/HLG).
struct VideoColorInfo {
  MiniRtcColorMatrix matrix = MiniRtcColorMatrixBt601;
  MiniRtcColorRange range = MiniRtcColorRangeLimited;
  MiniRtcColorTransfer transfer = MiniRtcColorTransferSdr;
  MiniRtcVideoBitDepth bit_depth = MiniRtcVideoBitDepth8;
  MiniRtcHdrMetadata hdr_metadata = {0, 0, 0, 0, false};

  bool IsFullRange() const { return range == MiniRtcColorRangeFull; }
  bool IsBt709() const { return matrix == MiniRtcColorMatrixBt709; }
  bool IsBt2020() const { return matrix == MiniRtcColorMatrixBt2020; }
  bool IsHdr() const {
    return transfer == MiniRtcColorTransferPqSt2084 ||
           transfer == MiniRtcColorTransferHlg;
  }
  bool Is10Bit() const { return bit_depth == MiniRtcVideoBitDepth10; }

  SdrColor ToSdrColor() const {
    return {range == MiniRtcColorRangeFull, matrix == MiniRtcColorMatrixBt709};
  }

  MiniRtcVideoColorSpace ToAbi() const {
    MiniRtcVideoColorSpace cs{};
    cs.matrix = matrix;
    cs.range = range;
    cs.transfer = transfer;
    cs.bit_depth = bit_depth
                       ? bit_depth
                       : static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth8);
    cs.hdr_metadata = hdr_metadata;
    return cs;
  }

  static VideoColorInfo FromAbi(const MiniRtcVideoColorSpace& cs) {
    VideoColorInfo info{};
    info.matrix = cs.matrix;
    info.range = cs.range;
    info.transfer = cs.transfer;
    info.bit_depth = cs.bit_depth == MiniRtcVideoBitDepth10
                         ? MiniRtcVideoBitDepth10
                         : MiniRtcVideoBitDepth8;
    info.hdr_metadata = cs.hdr_metadata;
    return info;
  }

  static VideoColorInfo FromNativeFrame(const MiniRtcNativeVideoFrame* frame) {
    return FromAbi(MiniRtcNativeVideoFrameGetColorSpace(frame));
  }

  static VideoColorInfo Hdr10Default(bool full_range = false,
                                     MiniRtcHdrMetadata meta = {1000, 400, 1000, 50, true}) {
    VideoColorInfo info{};
    info.matrix = MiniRtcColorMatrixBt2020;
    info.range = full_range ? MiniRtcColorRangeFull : MiniRtcColorRangeLimited;
    info.transfer = MiniRtcColorTransferPqSt2084;
    info.bit_depth = MiniRtcVideoBitDepth10;
    info.hdr_metadata = meta;
    return info;
  }

  static VideoColorInfo FromH273(bool full_range, uint32_t primaries,
                                 uint32_t transfer_code, uint32_t matrix_code,
                                 bool is_10bit) {
    VideoColorInfo info{};
    info.range = full_range ? MiniRtcColorRangeFull : MiniRtcColorRangeLimited;
    info.bit_depth = is_10bit ? MiniRtcVideoBitDepth10 : MiniRtcVideoBitDepth8;
    if (matrix_code == 9u || matrix_code == 10u || primaries == 9u) {
      info.matrix = MiniRtcColorMatrixBt2020;
    } else if (matrix_code == 1u) {
      info.matrix = MiniRtcColorMatrixBt709;
    } else {
      info.matrix = MiniRtcColorMatrixBt601;
    }
    if (transfer_code == 16u) {
      info.transfer = MiniRtcColorTransferPqSt2084;
    } else if (transfer_code == 18u) {
      info.transfer = MiniRtcColorTransferHlg;
    } else {
      info.transfer = MiniRtcColorTransferSdr;
    }
    return info;
  }

  bool SameSignaling(const VideoColorInfo& other) const {
    return matrix == other.matrix && range == other.range &&
           transfer == other.transfer && bit_depth == other.bit_depth;
  }

  bool operator==(const VideoColorInfo& other) const {
    return SameSignaling(other) &&
           hdr_metadata.valid == other.hdr_metadata.valid &&
           hdr_metadata.max_cll == other.hdr_metadata.max_cll &&
           hdr_metadata.max_fall == other.hdr_metadata.max_fall &&
           hdr_metadata.max_display_mastering_luminance ==
               other.hdr_metadata.max_display_mastering_luminance &&
           hdr_metadata.min_display_mastering_luminance ==
               other.hdr_metadata.min_display_mastering_luminance;
  }

  bool operator!=(const VideoColorInfo& other) const {
    return !(*this == other);
  }
};

// -----------------------------------------------------------------------------
// SMPTE ST 2084 (PQ), HLG, ITU-R BT.2390 Tone-Mapping, and BT.2020->BT.709 math
// -----------------------------------------------------------------------------

namespace hdr_math {

inline constexpr float kPqM1 = 2610.0f / 16384.0f;            // 0.1593017578125
inline constexpr float kPqM2 = (2523.0f / 4096.0f) * 128.0f;  // 78.84375
inline constexpr float kPqC1 = 3424.0f / 4096.0f;             // 0.8359375
inline constexpr float kPqC2 = (2413.0f / 4096.0f) * 32.0f;   // 18.8515625
inline constexpr float kPqC3 = (2392.0f / 4096.0f) * 32.0f;   // 18.6875
inline constexpr float kPqMaxNits = 10000.0f;
inline constexpr float kSdrReferenceWhiteNits = 203.0f;

// SMPTE ST 2084 EOTF: normalized signal [0, 1] -> absolute linear luminance in nits [0, 10000].
inline float PqSt2084EotfNits(float signal) {
  const float v = std::clamp(signal, 0.0f, 1.0f);
  if (v <= 0.0f) return 0.0f;
  const float p = std::pow(v, 1.0f / kPqM2);
  const float num = p > kPqC1 ? (p - kPqC1) : 0.0f;
  const float den = kPqC2 - kPqC3 * p;
  if (den <= 1e-6f) return kPqMaxNits;
  return kPqMaxNits * std::pow(num / den, 1.0f / kPqM1);
}

// SMPTE ST 2084 OETF (inverse EOTF): absolute linear luminance in nits [0, 10000] -> [0, 1].
inline float PqSt2084OetfFromNits(float nits) {
  const float y = std::clamp(nits / kPqMaxNits, 0.0f, 1.0f);
  if (y <= 0.0f) return 0.0f;
  const float ym1 = std::pow(y, kPqM1);
  return std::pow((kPqC1 + kPqC2 * ym1) / (1.0f + kPqC3 * ym1), kPqM2);
}

// ARIB STD-B67 (HLG) inverse OETF scaled to 1000-nit reference peak.
inline float HlgToLinearNits(float signal) {
  const float v = std::clamp(signal, 0.0f, 1.0f);
  constexpr float kA = 0.17883277f;
  constexpr float kB = 0.28466892f;
  constexpr float kC = 0.55991073f;
  const float scene =
      v <= 0.5f ? (v * v) / 3.0f : (std::exp((v - kC) / kA) + kB) / 12.0f;
  return std::clamp(scene, 0.0f, 1.0f) * 1000.0f;
}

// ITU-R BT.2390 Hermite soft-rolloff EETF mapping absolute HDR nits to SDR
// relative linear luminance [0, 1] where 1.0 == target_nits (203 nits).
inline float Bt2390ToneMapNitsToSdrLinear(float nits,
                                          float max_source_nits = 1000.0f,
                                          float target_nits = kSdrReferenceWhiteNits) {
  if (nits <= 0.0f) return 0.0f;
  const float safe_target = target_nits > 1.0f ? target_nits : kSdrReferenceWhiteNits;
  const float safe_max = max_source_nits > safe_target ? max_source_nits : safe_target;
  if (safe_max <= safe_target + 1e-3f) {
    return std::clamp(nits / safe_target, 0.0f, 1.0f);
  }
  const float pq_max = PqSt2084OetfFromNits(safe_max);
  const float pq_target = PqSt2084OetfFromNits(safe_target);
  const float max_lum = pq_target / pq_max;
  const float ks = std::clamp(1.5f * max_lum - 0.5f, 0.0f, max_lum);
  const float e1 = PqSt2084OetfFromNits(nits) / pq_max;
  float e2 = e1;
  if (e1 >= 1.0f) {
    e2 = max_lum;
  } else if (e1 > ks && (1.0f - ks) > 1e-6f) {
    const float t = (e1 - ks) / (1.0f - ks);
    const float t2 = t * t;
    const float t3 = t2 * t;
    e2 = (2.0f * t3 - 3.0f * t2 + 1.0f) * ks +
         (t3 - 2.0f * t2 + t) * (1.0f - ks) +
         (-2.0f * t3 + 3.0f * t2) * max_lum;
  }
  const float mapped_nits = PqSt2084EotfNits(e2 * pq_max);
  return std::clamp(mapped_nits / safe_target, 0.0f, 1.0f);
}

// ITU-R BT.2020 linear RGB -> BT.709 linear RGB gamut matrix.
inline void Bt2020ToBt709Linear(float r2020, float g2020, float b2020,
                                float* r709, float* g709, float* b709) {
  *r709 = 1.6604910f * r2020 - 0.5876411f * g2020 - 0.0728499f * b2020;
  *g709 = -0.1245505f * r2020 + 1.1328999f * g2020 - 0.0083494f * b2020;
  *b709 = -0.0181508f * r2020 - 0.1005789f * g2020 + 1.1187297f * b2020;
}

// ITU-R BT.709 linear RGB -> BT.2020 linear RGB gamut matrix.
inline void Bt709ToBt2020Linear(float r709, float g709, float b709,
                                float* r2020, float* g2020, float* b2020) {
  *r2020 = std::max(0.0f, 0.6274040f * r709 + 0.3292820f * g709 + 0.0433136f * b709);
  *g2020 = std::max(0.0f, 0.0690970f * r709 + 0.9195400f * g709 + 0.0113612f * b709);
  *b2020 = std::max(0.0f, 0.0163916f * r709 + 0.0880132f * g709 + 0.8955950f * b709);
}

inline const std::array<float, 256>& SrgbEotfLut8Bit() {
  static const std::array<float, 256> lut = []() {
    std::array<float, 256> table{};
    for (size_t i = 0; i < table.size(); ++i) {
      const float x = static_cast<float>(i) / 255.0f;
      table[i] = (x <= 0.04045f) ? (x / 12.92f)
                                 : std::pow((x + 0.055f) / 1.055f, 2.4f);
    }
    return table;
  }();
  return lut;
}

inline float FastSrgbToLinear(float srgb) {
  const auto& lut = SrgbEotfLut8Bit();
  const float scaled = std::clamp(srgb, 0.0f, 1.0f) * 255.0f;
  const size_t idx = static_cast<size_t>(scaled);
  if (idx >= 255u) return lut[255u];
  const float frac = scaled - static_cast<float>(idx);
  return lut[idx] + (lut[idx + 1u] - lut[idx]) * frac;
}

inline const std::array<float, 4096>& PqOetfSdrRangeLut() {
  // Maps normalized BT.2020 linear [0, 1] at 203-nit SDR reference white to ST.2084 PQ [0, 1].
  static const std::array<float, 4096> lut = []() {
    std::array<float, 4096> table{};
    for (size_t i = 0; i < table.size(); ++i) {
      const float nits =
          (static_cast<float>(i) / 4095.0f) * kSdrReferenceWhiteNits;
      table[i] = PqSt2084OetfFromNits(nits);
    }
    return table;
  }();
  return lut;
}

inline float FastSdrLinearToPq203Nits(float linear_2020) {
  const auto& lut = PqOetfSdrRangeLut();
  const float scaled = std::clamp(linear_2020, 0.0f, 1.0f) * 4095.0f;
  const size_t idx = static_cast<size_t>(scaled);
  if (idx >= 4095u) return lut[4095u];
  const float frac = scaled - static_cast<float>(idx);
  return lut[idx] + (lut[idx + 1u] - lut[idx]) * frac;
}

inline uint16_t PackP010Sample10Bit(float code_10bit, float lo, float hi) {
  const uint32_t v = static_cast<uint32_t>(std::clamp(code_10bit, lo, hi) + 0.5f);
  return static_cast<uint16_t>((v > 1023u ? 1023u : v) << 6);
}

// Standard sRGB OETF: linear [0, 1] -> display-referred [0, 1].
inline float LinearToSrgbOetf(float linear) {
  const float x = std::clamp(linear, 0.0f, 1.0f);
  if (x <= 0.0031308f) return 12.92f * x;
  return 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}

inline float SrgbEotfToLinear(float srgb) {
  const float x = std::clamp(srgb, 0.0f, 1.0f);
  if (x <= 0.04045f) return x / 12.92f;
  return std::pow((x + 0.055f) / 1.055f, 2.4f);
}

inline const std::array<float, 1024>& PqEotfLut10Bit() {
  static const std::array<float, 1024> lut = []() {
    std::array<float, 1024> table{};
    for (size_t i = 0; i < table.size(); ++i) {
      table[i] = PqSt2084EotfNits(static_cast<float>(i) / 1023.0f);
    }
    return table;
  }();
  return lut;
}

inline const std::array<float, 1024>& HlgEotfLut10Bit() {
  static const std::array<float, 1024> lut = []() {
    std::array<float, 1024> table{};
    for (size_t i = 0; i < table.size(); ++i) {
      table[i] = HlgToLinearNits(static_cast<float>(i) / 1023.0f);
    }
    return table;
  }();
  return lut;
}

inline const std::array<float, 4096>& LinearToSrgbLut() {
  static const std::array<float, 4096> lut = []() {
    std::array<float, 4096> table{};
    for (size_t i = 0; i < table.size(); ++i) {
      table[i] = LinearToSrgbOetf(static_cast<float>(i) / 4095.0f);
    }
    return table;
  }();
  return lut;
}

inline float LookupLut10(const std::array<float, 1024>& lut, float normalized) {
  const float scaled = std::clamp(normalized, 0.0f, 1.0f) * 1023.0f;
  const size_t idx = static_cast<size_t>(scaled);
  if (idx >= 1023u) return lut[1023u];
  const float frac = scaled - static_cast<float>(idx);
  return lut[idx] + (lut[idx + 1u] - lut[idx]) * frac;
}

inline float FastLinearToSrgb(float linear) {
  const auto& lut = LinearToSrgbLut();
  const float scaled = std::clamp(linear, 0.0f, 1.0f) * 4095.0f;
  const size_t idx = static_cast<size_t>(scaled);
  if (idx >= 4095u) return lut[4095u];
  const float frac = scaled - static_cast<float>(idx);
  return lut[idx] + (lut[idx + 1u] - lut[idx]) * frac;
}

inline float EffectiveSourceMaxNits(const VideoColorInfo& color) {
  if (color.hdr_metadata.valid) {
    if (color.hdr_metadata.max_cll >= 250u && color.hdr_metadata.max_cll <= 10000u) {
      return static_cast<float>(color.hdr_metadata.max_cll);
    }
    if (color.hdr_metadata.max_display_mastering_luminance >= 250u &&
        color.hdr_metadata.max_display_mastering_luminance <= 10000u) {
      return static_cast<float>(color.hdr_metadata.max_display_mastering_luminance);
    }
  }
  return 1000.0f;
}

// Tone-map a single normalized YCbCr sample (Y in [0,1], Cb/Cr in [-0.5, 0.5])
// to sRGB [0,1]^3.
inline void HdrYcbcrToSrgb(float y, float cb, float cr,
                           const VideoColorInfo& color, float max_source_nits,
                           float* out_r, float* out_g, float* out_b) {
  float r_prime = 0.0f;
  float g_prime = 0.0f;
  float b_prime = 0.0f;
  if (color.matrix == MiniRtcColorMatrixBt2020) {
    r_prime = y + 1.4746f * cr;
    g_prime = y - 0.1645531f * cb - 0.5713531f * cr;
    b_prime = y + 1.8814f * cb;
  } else if (color.matrix == MiniRtcColorMatrixBt709) {
    r_prime = y + 1.5748f * cr;
    g_prime = y - 0.1873243f * cb - 0.4681243f * cr;
    b_prime = y + 1.8556f * cb;
  } else {
    r_prime = y + 1.402f * cr;
    g_prime = y - 0.3441363f * cb - 0.7141363f * cr;
    b_prime = y + 1.772f * cb;
  }

  const auto& eotf_lut = (color.transfer == MiniRtcColorTransferHlg)
                             ? HlgEotfLut10Bit()
                             : PqEotfLut10Bit();
  float r_nits = LookupLut10(eotf_lut, r_prime);
  float g_nits = LookupLut10(eotf_lut, g_prime);
  float b_nits = LookupLut10(eotf_lut, b_prime);

  const float lum_nits =
      color.matrix == MiniRtcColorMatrixBt2020
          ? (0.2627f * r_nits + 0.6780f * g_nits + 0.0593f * b_nits)
          : (0.2126f * r_nits + 0.7152f * g_nits + 0.0722f * b_nits);

  float r_lin = 0.0f;
  float g_lin = 0.0f;
  float b_lin = 0.0f;
  if (lum_nits > 1e-6f) {
    const float mapped_sdr_lum =
        Bt2390ToneMapNitsToSdrLinear(lum_nits, max_source_nits, kSdrReferenceWhiteNits);
    const float scale = mapped_sdr_lum / lum_nits;
    r_lin = r_nits * scale;
    g_lin = g_nits * scale;
    b_lin = b_nits * scale;
  }

  if (color.matrix == MiniRtcColorMatrixBt2020) {
    float r709 = 0.0f, g709 = 0.0f, b709 = 0.0f;
    Bt2020ToBt709Linear(r_lin, g_lin, b_lin, &r709, &g709, &b709);
    r_lin = r709;
    g_lin = g709;
    b_lin = b709;
  }

  *out_r = FastLinearToSrgb(r_lin);
  *out_g = FastLinearToSrgb(g_lin);
  *out_b = FastLinearToSrgb(b_lin);
}

inline uint8_t ClampLimitedY(float v) {
  return static_cast<uint8_t>(std::clamp(v, 16.0f, 235.0f) + 0.5f);
}

inline uint8_t ClampLimitedC(float v) {
  return static_cast<uint8_t>(std::clamp(v, 16.0f, 240.0f) + 0.5f);
}

inline uint8_t Downshift10To8Rounded(uint16_t sample) {
  const uint32_t clamped =
      sample > 1023u ? 1023u : static_cast<uint32_t>(sample);
  const uint32_t rounded = (clamped + 2u) >> 2;
  return static_cast<uint8_t>(rounded > 255u ? 255u : rounded);
}

}  // namespace hdr_math

// Convert MSB-aligned 10-bit P010 / P016 planes to standard 8-bit BT.601
// limited-range packed NV12. When color.IsHdr() is true, performs BT.2020 +
// PQ/HLG EOTF -> BT.2390 soft-shoulder tone-mapping -> BT.709 -> sRGB so
// CPU/SDR fallback paths never look washed-out or clipped.
inline bool ConvertP010ToSdrBt601Nv12(const uint16_t* y_plane,
                                      size_t y_stride_bytes,
                                      const uint16_t* uv_plane,
                                      size_t uv_stride_bytes, int width,
                                      int height, const VideoColorInfo& color,
                                      uint8_t* dst_nv12) {
  if (!y_plane || !uv_plane || !dst_nv12 || width <= 0 || height <= 0 ||
      ((width | height) & 1) ||
      y_stride_bytes < static_cast<size_t>(width) * 2u ||
      uv_stride_bytes < static_cast<size_t>(width) * 2u) {
    return false;
  }

  const auto* y_bytes = reinterpret_cast<const uint8_t*>(y_plane);
  const auto* uv_bytes = reinterpret_cast<const uint8_t*>(uv_plane);
  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv = dst_nv12 + static_cast<size_t>(width) * static_cast<size_t>(height);

  if (!color.IsHdr()) {
    for (int row = 0; row < height; ++row) {
      const auto* src_y =
          reinterpret_cast<const uint16_t*>(y_bytes + static_cast<size_t>(row) * y_stride_bytes);
      uint8_t* out_y = dst_y + static_cast<size_t>(row) * static_cast<size_t>(width);
      for (int col = 0; col < width; ++col) {
        out_y[col] = static_cast<uint8_t>(src_y[col] >> 8);
      }
    }
    for (int row = 0; row < height / 2; ++row) {
      const auto* src_uv =
          reinterpret_cast<const uint16_t*>(uv_bytes + static_cast<size_t>(row) * uv_stride_bytes);
      uint8_t* out_uv = dst_uv + static_cast<size_t>(row) * static_cast<size_t>(width);
      for (int col = 0; col < width; ++col) {
        out_uv[col] = static_cast<uint8_t>(src_uv[col] >> 8);
      }
    }
    color.ToSdrColor().Normalize(dst_nv12, width, height);
    return true;
  }

  const bool full = color.IsFullRange();
  const float y_off = full ? 0.0f : 64.0f;
  const float y_inv = full ? (1.0f / 1023.0f) : (1.0f / 876.0f);
  const float c_inv = full ? (1.0f / 1023.0f) : (1.0f / 896.0f);
  const float max_nits = hdr_math::EffectiveSourceMaxNits(color);

  for (int row = 0; row < height; row += 2) {
    const auto* y_row0 =
        reinterpret_cast<const uint16_t*>(y_bytes + static_cast<size_t>(row) * y_stride_bytes);
    const auto* y_row1 =
        reinterpret_cast<const uint16_t*>(y_bytes + static_cast<size_t>(row + 1) * y_stride_bytes);
    const auto* uv_row = reinterpret_cast<const uint16_t*>(
        uv_bytes + static_cast<size_t>(row / 2) * uv_stride_bytes);
    uint8_t* out_y0 = dst_y + static_cast<size_t>(row) * static_cast<size_t>(width);
    uint8_t* out_y1 = dst_y + static_cast<size_t>(row + 1) * static_cast<size_t>(width);
    uint8_t* out_uv = dst_uv + static_cast<size_t>(row / 2) * static_cast<size_t>(width);

    for (int col = 0; col < width; col += 2) {
      const float cb = (static_cast<float>(uv_row[col] >> 6) - 512.0f) * c_inv;
      const float cr = (static_cast<float>(uv_row[col + 1] >> 6) - 512.0f) * c_inv;

      float r_sum = 0.0f, g_sum = 0.0f, b_sum = 0.0f;
      const uint16_t ys[4] = {y_row0[col], y_row0[col + 1], y_row1[col], y_row1[col + 1]};
      uint8_t* out_ys[4] = {&out_y0[col], &out_y0[col + 1], &out_y1[col], &out_y1[col + 1]};
      for (int k = 0; k < 4; ++k) {
        const float y_norm = (static_cast<float>(ys[k] >> 6) - y_off) * y_inv;
        float r = 0.0f, g = 0.0f, b = 0.0f;
        hdr_math::HdrYcbcrToSrgb(y_norm, cb, cr, color, max_nits, &r, &g, &b);
        r_sum += r;
        g_sum += g;
        b_sum += b;
        // BT.601 limited-range luma from sRGB [0,1]
        *out_ys[k] = hdr_math::ClampLimitedY(16.0f + 219.0f * (0.299f * r + 0.587f * g + 0.114f * b));
      }
      const float r_avg = r_sum * 0.25f;
      const float g_avg = g_sum * 0.25f;
      const float b_avg = b_sum * 0.25f;
      const float cb_out = -0.168736f * r_avg - 0.331264f * g_avg + 0.5f * b_avg;
      const float cr_out = 0.5f * r_avg - 0.418688f * g_avg - 0.081312f * b_avg;
      out_uv[col] = hdr_math::ClampLimitedC(128.0f + 224.0f * cb_out);
      out_uv[col + 1] = hdr_math::ClampLimitedC(128.0f + 224.0f * cr_out);
    }
  }
  return true;
}

// Convert LSB-aligned 10-bit planar I420 (values in [0, 1023], e.g. dav1d 10-bit)
// to standard 8-bit BT.601 limited-range packed NV12 with BT.2390 PQ tone-mapping
// when color.IsHdr() is true.
inline bool ConvertI420_10BitToSdrBt601Nv12(const uint16_t* y_plane,
                                            size_t y_stride_bytes,
                                            const uint16_t* u_plane,
                                            size_t u_stride_bytes,
                                            const uint16_t* v_plane,
                                            size_t v_stride_bytes, int width,
                                            int height,
                                            const VideoColorInfo& color,
                                            uint8_t* dst_nv12) {
  if (!y_plane || !u_plane || !v_plane || !dst_nv12 || width <= 0 || height <= 0 ||
      ((width | height) & 1) ||
      y_stride_bytes < static_cast<size_t>(width) * 2u ||
      u_stride_bytes < static_cast<size_t>(width) ||
      v_stride_bytes < static_cast<size_t>(width)) {
    return false;
  }

  const auto* y_bytes = reinterpret_cast<const uint8_t*>(y_plane);
  const auto* u_bytes = reinterpret_cast<const uint8_t*>(u_plane);
  const auto* v_bytes = reinterpret_cast<const uint8_t*>(v_plane);
  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv = dst_nv12 + static_cast<size_t>(width) * static_cast<size_t>(height);

  if (!color.IsHdr()) {
    for (int row = 0; row < height; ++row) {
      const auto* src_y =
          reinterpret_cast<const uint16_t*>(y_bytes + static_cast<size_t>(row) * y_stride_bytes);
      uint8_t* out_y = dst_y + static_cast<size_t>(row) * static_cast<size_t>(width);
      for (int col = 0; col < width; ++col) {
        out_y[col] = hdr_math::Downshift10To8Rounded(src_y[col]);
      }
    }
    for (int row = 0; row < height / 2; ++row) {
      const auto* src_u =
          reinterpret_cast<const uint16_t*>(u_bytes + static_cast<size_t>(row) * u_stride_bytes);
      const auto* src_v =
          reinterpret_cast<const uint16_t*>(v_bytes + static_cast<size_t>(row) * v_stride_bytes);
      uint8_t* out_uv = dst_uv + static_cast<size_t>(row) * static_cast<size_t>(width);
      for (int col = 0; col < width / 2; ++col) {
        out_uv[col * 2] = hdr_math::Downshift10To8Rounded(src_u[col]);
        out_uv[col * 2 + 1] = hdr_math::Downshift10To8Rounded(src_v[col]);
      }
    }
    color.ToSdrColor().Normalize(dst_nv12, width, height);
    return true;
  }

  const bool full = color.IsFullRange();
  const float y_off = full ? 0.0f : 64.0f;
  const float y_inv = full ? (1.0f / 1023.0f) : (1.0f / 876.0f);
  const float c_inv = full ? (1.0f / 1023.0f) : (1.0f / 896.0f);
  const float max_nits = hdr_math::EffectiveSourceMaxNits(color);

  for (int row = 0; row < height; row += 2) {
    const auto* y_row0 =
        reinterpret_cast<const uint16_t*>(y_bytes + static_cast<size_t>(row) * y_stride_bytes);
    const auto* y_row1 =
        reinterpret_cast<const uint16_t*>(y_bytes + static_cast<size_t>(row + 1) * y_stride_bytes);
    const auto* u_row = reinterpret_cast<const uint16_t*>(
        u_bytes + static_cast<size_t>(row / 2) * u_stride_bytes);
    const auto* v_row = reinterpret_cast<const uint16_t*>(
        v_bytes + static_cast<size_t>(row / 2) * v_stride_bytes);
    uint8_t* out_y0 = dst_y + static_cast<size_t>(row) * static_cast<size_t>(width);
    uint8_t* out_y1 = dst_y + static_cast<size_t>(row + 1) * static_cast<size_t>(width);
    uint8_t* out_uv = dst_uv + static_cast<size_t>(row / 2) * static_cast<size_t>(width);

    for (int col = 0; col < width; col += 2) {
      const float cb = (static_cast<float>(u_row[col / 2] & 0x3FFu) - 512.0f) * c_inv;
      const float cr = (static_cast<float>(v_row[col / 2] & 0x3FFu) - 512.0f) * c_inv;

      float r_sum = 0.0f, g_sum = 0.0f, b_sum = 0.0f;
      const uint16_t ys[4] = {
          static_cast<uint16_t>(y_row0[col] & 0x3FFu),
          static_cast<uint16_t>(y_row0[col + 1] & 0x3FFu),
          static_cast<uint16_t>(y_row1[col] & 0x3FFu),
          static_cast<uint16_t>(y_row1[col + 1] & 0x3FFu)};
      uint8_t* out_ys[4] = {&out_y0[col], &out_y0[col + 1], &out_y1[col], &out_y1[col + 1]};
      for (int k = 0; k < 4; ++k) {
        const float y_norm = (static_cast<float>(ys[k]) - y_off) * y_inv;
        float r = 0.0f, g = 0.0f, b = 0.0f;
        hdr_math::HdrYcbcrToSrgb(y_norm, cb, cr, color, max_nits, &r, &g, &b);
        r_sum += r;
        g_sum += g;
        b_sum += b;
        *out_ys[k] = hdr_math::ClampLimitedY(16.0f + 219.0f * (0.299f * r + 0.587f * g + 0.114f * b));
      }
      const float r_avg = r_sum * 0.25f;
      const float g_avg = g_sum * 0.25f;
      const float b_avg = b_sum * 0.25f;
      const float cb_out = -0.168736f * r_avg - 0.331264f * g_avg + 0.5f * b_avg;
      const float cr_out = 0.5f * r_avg - 0.418688f * g_avg - 0.081312f * b_avg;
      out_uv[col] = hdr_math::ClampLimitedC(128.0f + 224.0f * cb_out);
      out_uv[col + 1] = hdr_math::ClampLimitedC(128.0f + 224.0f * cr_out);
    }
  }
  return true;
}

// Reset an HDR/10-bit VideoColorInfo back to 8-bit SDR when 10-bit hardware
// encoding falls back to 8-bit NV12 so BT.2020 + PQ metadata is never leaked
// into an 8-bit SDR encoder session.
inline void ResetHdrColorToSdr(VideoColorInfo& color) {
  if (color.IsHdr() || color.IsBt2020() || color.Is10Bit()) {
    color.matrix = color.IsBt2020()
                       ? static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt601)
                       : color.matrix;
    color.transfer = static_cast<MiniRtcColorTransfer>(MiniRtcColorTransferSdr);
    color.bit_depth = static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth8);
    color.hdr_metadata = {0, 0, 0, 0, false};
  }
}

// Convert an 8-bit SDR NV12 frame (BT.601/BT.709, Limited/Full) into an
// MSB-aligned 10-bit P010 frame mapped to ITU-R BT.2020 + SMPTE ST 2084 PQ
// at ITU-R BT.2408 203-nit SDR reference white. Prevents extreme overexposure
// and color shifts when an active HDR10 encoder receives transient 8-bit SDR
// fallback frames (CPU cursor composition, WGC fallback, privacy screen, etc.).
inline bool ConvertSdrNv12ToHdr10P010(const uint8_t* y_plane,
                                      size_t y_stride_bytes,
                                      const uint8_t* uv_plane,
                                      size_t uv_stride_bytes, int width,
                                      int height, const SdrColor& src_sdr,
                                      bool dst_full_range, uint16_t* dst_y,
                                      size_t dst_y_stride_bytes,
                                      uint16_t* dst_uv,
                                      size_t dst_uv_stride_bytes) {
  if (!y_plane || !uv_plane || !dst_y || !dst_uv || width <= 0 || height <= 0 ||
      ((width | height) & 1) ||
      y_stride_bytes < static_cast<size_t>(width) ||
      uv_stride_bytes < static_cast<size_t>(width) ||
      dst_y_stride_bytes < static_cast<size_t>(width) * 2u ||
      dst_uv_stride_bytes < static_cast<size_t>(width) * 2u) {
    return false;
  }

  const float src_y_off = src_sdr.full_range ? 0.0f : 16.0f;
  const float src_y_inv = src_sdr.full_range ? (1.0f / 255.0f) : (1.0f / 219.0f);
  const float src_c_inv = src_sdr.full_range ? (1.0f / 255.0f) : (1.0f / 224.0f);

  const float dst_y_off = dst_full_range ? 0.0f : 64.0f;
  const float dst_y_scale = dst_full_range ? 1023.0f : 876.0f;
  const float dst_y_lo = dst_full_range ? 0.0f : 64.0f;
  const float dst_y_hi = dst_full_range ? 1023.0f : 940.0f;
  const float dst_c_scale = dst_full_range ? 1023.0f : 896.0f;
  const float dst_c_lo = dst_full_range ? 0.0f : 64.0f;
  const float dst_c_hi = dst_full_range ? 1023.0f : 960.0f;

  auto* dst_y_bytes = reinterpret_cast<uint8_t*>(dst_y);
  auto* dst_uv_bytes = reinterpret_cast<uint8_t*>(dst_uv);

  for (int row = 0; row < height; row += 2) {
    const uint8_t* y_row0 = y_plane + static_cast<size_t>(row) * y_stride_bytes;
    const uint8_t* y_row1 =
        y_plane + static_cast<size_t>(row + 1) * y_stride_bytes;
    const uint8_t* uv_row =
        uv_plane + static_cast<size_t>(row / 2) * uv_stride_bytes;
    auto* out_y0 = reinterpret_cast<uint16_t*>(
        dst_y_bytes + static_cast<size_t>(row) * dst_y_stride_bytes);
    auto* out_y1 = reinterpret_cast<uint16_t*>(
        dst_y_bytes + static_cast<size_t>(row + 1) * dst_y_stride_bytes);
    auto* out_uv = reinterpret_cast<uint16_t*>(
        dst_uv_bytes + static_cast<size_t>(row / 2) * dst_uv_stride_bytes);

    for (int col = 0; col < width; col += 2) {
      const float cb = (static_cast<float>(uv_row[col]) - 128.0f) * src_c_inv;
      const float cr =
          (static_cast<float>(uv_row[col + 1]) - 128.0f) * src_c_inv;
      const float r_c = src_sdr.bt709 ? (1.5748f * cr) : (1.402f * cr);
      const float g_c = src_sdr.bt709
                            ? (-0.1873243f * cb - 0.4681243f * cr)
                            : (-0.3441363f * cb - 0.7141363f * cr);
      const float b_c = src_sdr.bt709 ? (1.8556f * cb) : (1.772f * cb);

      const uint8_t ys[4] = {y_row0[col], y_row0[col + 1], y_row1[col],
                             y_row1[col + 1]};
      uint16_t* out_ys[4] = {&out_y0[col], &out_y0[col + 1], &out_y1[col],
                             &out_y1[col + 1]};

      float pq_r_sum = 0.0f;
      float pq_g_sum = 0.0f;
      float pq_b_sum = 0.0f;
      for (int k = 0; k < 4; ++k) {
        const float y_norm =
            (static_cast<float>(ys[k]) - src_y_off) * src_y_inv;
        const float r_lin = hdr_math::FastSrgbToLinear(y_norm + r_c);
        const float g_lin = hdr_math::FastSrgbToLinear(y_norm + g_c);
        const float b_lin = hdr_math::FastSrgbToLinear(y_norm + b_c);
        float r2020 = 0.0f, g2020 = 0.0f, b2020 = 0.0f;
        hdr_math::Bt709ToBt2020Linear(r_lin, g_lin, b_lin, &r2020, &g2020,
                                      &b2020);
        const float pq_r = hdr_math::FastSdrLinearToPq203Nits(r2020);
        const float pq_g = hdr_math::FastSdrLinearToPq203Nits(g2020);
        const float pq_b = hdr_math::FastSdrLinearToPq203Nits(b2020);
        pq_r_sum += pq_r;
        pq_g_sum += pq_g;
        pq_b_sum += pq_b;
        // BT.2020 NCL luma: Y' = 0.2627*R' + 0.6780*G' + 0.0593*B'
        const float y2020 = 0.2627f * pq_r + 0.6780f * pq_g + 0.0593f * pq_b;
        *out_ys[k] = hdr_math::PackP010Sample10Bit(
            dst_y_off + dst_y_scale * y2020, dst_y_lo, dst_y_hi);
      }

      const float pq_r_avg = pq_r_sum * 0.25f;
      const float pq_g_avg = pq_g_sum * 0.25f;
      const float pq_b_avg = pq_b_sum * 0.25f;
      const float y2020_avg =
          0.2627f * pq_r_avg + 0.6780f * pq_g_avg + 0.0593f * pq_b_avg;
      // BT.2020 NCL chroma: Cb = (B'-Y')/1.8814, Cr = (R'-Y')/1.4746
      const float cb2020 = (pq_b_avg - y2020_avg) / 1.8814f;
      const float cr2020 = (pq_r_avg - y2020_avg) / 1.4746f;
      out_uv[col] = hdr_math::PackP010Sample10Bit(512.0f + dst_c_scale * cb2020,
                                                  dst_c_lo, dst_c_hi);
      out_uv[col + 1] = hdr_math::PackP010Sample10Bit(
          512.0f + dst_c_scale * cr2020, dst_c_lo, dst_c_hi);
    }
  }
  return true;
}

// Pack 8-bit 3-planar YUV 4:4:4 into DXGI_FORMAT_AYUV (little-endian word
// 0xAAYYUUVV -> byte order V, U, Y, 255).
inline bool PackPlanarYuv444ToAyuv(const uint8_t* y_plane, size_t y_stride,
                                   const uint8_t* u_plane, size_t u_stride,
                                   const uint8_t* v_plane, size_t v_stride,
                                   uint32_t width, uint32_t height,
                                   uint8_t* dst_ayuv, size_t dst_stride) {
  if (!y_plane || !u_plane || !v_plane || !dst_ayuv || width == 0u ||
      height == 0u || y_stride < width || u_stride < width ||
      v_stride < width || dst_stride < static_cast<size_t>(width) * 4u) {
    return false;
  }
  for (uint32_t row = 0u; row < height; ++row) {
    const uint8_t* yr = y_plane + static_cast<size_t>(row) * y_stride;
    const uint8_t* ur = u_plane + static_cast<size_t>(row) * u_stride;
    const uint8_t* vr = v_plane + static_cast<size_t>(row) * v_stride;
    uint8_t* dst = dst_ayuv + static_cast<size_t>(row) * dst_stride;
    for (uint32_t col = 0u; col < width; ++col) {
      dst[col * 4u + 0u] = vr[col];
      dst[col * 4u + 1u] = ur[col];
      dst[col * 4u + 2u] = yr[col];
      dst[col * 4u + 3u] = 0xFFu;
    }
  }
  return true;
}

// Pack MSB-aligned 16-bit 3-planar YUV 4:4:4 (e.g. NVDEC YUV444_16Bit) into
// 8-bit DXGI_FORMAT_AYUV (byte order V, U, Y, 255).
inline bool PackPlanarYuv444_16ToAyuv(const uint16_t* y_plane,
                                      size_t y_stride_bytes,
                                      const uint16_t* u_plane,
                                      size_t u_stride_bytes,
                                      const uint16_t* v_plane,
                                      size_t v_stride_bytes, uint32_t width,
                                      uint32_t height, uint8_t* dst_ayuv,
                                      size_t dst_stride) {
  if (!y_plane || !u_plane || !v_plane || !dst_ayuv || width == 0u ||
      height == 0u || y_stride_bytes < static_cast<size_t>(width) * 2u ||
      u_stride_bytes < static_cast<size_t>(width) * 2u ||
      v_stride_bytes < static_cast<size_t>(width) * 2u ||
      dst_stride < static_cast<size_t>(width) * 4u) {
    return false;
  }
  const auto* yb = reinterpret_cast<const uint8_t*>(y_plane);
  const auto* ub = reinterpret_cast<const uint8_t*>(u_plane);
  const auto* vb = reinterpret_cast<const uint8_t*>(v_plane);
  for (uint32_t row = 0u; row < height; ++row) {
    const auto* yr = reinterpret_cast<const uint16_t*>(
        yb + static_cast<size_t>(row) * y_stride_bytes);
    const auto* ur = reinterpret_cast<const uint16_t*>(
        ub + static_cast<size_t>(row) * u_stride_bytes);
    const auto* vr = reinterpret_cast<const uint16_t*>(
        vb + static_cast<size_t>(row) * v_stride_bytes);
    uint8_t* dst = dst_ayuv + static_cast<size_t>(row) * dst_stride;
    for (uint32_t col = 0u; col < width; ++col) {
      dst[col * 4u + 0u] = static_cast<uint8_t>(vr[col] >> 8);
      dst[col * 4u + 1u] = static_cast<uint8_t>(ur[col] >> 8);
      dst[col * 4u + 2u] = static_cast<uint8_t>(yr[col] >> 8);
      dst[col * 4u + 3u] = 0xFFu;
    }
  }
  return true;
}

// Downsample 8-bit 3-planar YUV 4:4:4 to standard BT.601 limited-range NV12.
inline bool ConvertPlanarYuv444ToSdrBt601Nv12(
    const uint8_t* y_plane, size_t y_stride, const uint8_t* u_plane,
    size_t u_stride, const uint8_t* v_plane, size_t v_stride, int width,
    int height, const VideoColorInfo& color, uint8_t* dst_nv12) {
  if (!y_plane || !u_plane || !v_plane || !dst_nv12 || width <= 0 ||
      height <= 0 || ((width | height) & 1) ||
      y_stride < static_cast<size_t>(width) ||
      u_stride < static_cast<size_t>(width) ||
      v_stride < static_cast<size_t>(width)) {
    return false;
  }
  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv =
      dst_nv12 + static_cast<size_t>(width) * static_cast<size_t>(height);
  for (int row = 0; row < height; ++row) {
    const uint8_t* yr = y_plane + static_cast<size_t>(row) * y_stride;
    uint8_t* out_y = dst_y + static_cast<size_t>(row) * static_cast<size_t>(width);
    std::copy_n(yr, width, out_y);
  }
  for (int row = 0; row < height; row += 2) {
    const uint8_t* u0 = u_plane + static_cast<size_t>(row) * u_stride;
    const uint8_t* u1 = u_plane + static_cast<size_t>(row + 1) * u_stride;
    const uint8_t* v0 = v_plane + static_cast<size_t>(row) * v_stride;
    const uint8_t* v1 = v_plane + static_cast<size_t>(row + 1) * v_stride;
    uint8_t* out_uv =
        dst_uv + static_cast<size_t>(row / 2) * static_cast<size_t>(width);
    for (int col = 0; col < width; col += 2) {
      const uint32_t u_avg = (uint32_t(u0[col]) + uint32_t(u0[col + 1]) +
                              uint32_t(u1[col]) + uint32_t(u1[col + 1]) + 2u) >>
                             2;
      const uint32_t v_avg = (uint32_t(v0[col]) + uint32_t(v0[col + 1]) +
                              uint32_t(v1[col]) + uint32_t(v1[col + 1]) + 2u) >>
                             2;
      out_uv[col] = static_cast<uint8_t>(u_avg);
      out_uv[col + 1] = static_cast<uint8_t>(v_avg);
    }
  }
  color.ToSdrColor().Normalize(dst_nv12, width, height);
  return true;
}

// Downsample packed DXGI_FORMAT_AYUV (byte order V, U, Y, A) to standard
// BT.601 limited-range NV12 for CPU/OpenGL fallback paths.
inline bool ConvertAyuvToSdrBt601Nv12(const uint8_t* ayuv,
                                      size_t ayuv_stride_bytes, int width,
                                      int height, const VideoColorInfo& color,
                                      uint8_t* dst_nv12) {
  if (!ayuv || !dst_nv12 || width <= 0 || height <= 0 ||
      ((width | height) & 1) ||
      ayuv_stride_bytes < static_cast<size_t>(width) * 4u) {
    return false;
  }
  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv =
      dst_nv12 + static_cast<size_t>(width) * static_cast<size_t>(height);
  for (int row = 0; row < height; row += 2) {
    const uint8_t* r0 = ayuv + static_cast<size_t>(row) * ayuv_stride_bytes;
    const uint8_t* r1 = ayuv + static_cast<size_t>(row + 1) * ayuv_stride_bytes;
    uint8_t* y0 = dst_y + static_cast<size_t>(row) * static_cast<size_t>(width);
    uint8_t* y1 =
        dst_y + static_cast<size_t>(row + 1) * static_cast<size_t>(width);
    uint8_t* uv =
        dst_uv + static_cast<size_t>(row / 2) * static_cast<size_t>(width);
    for (int col = 0; col < width; col += 2) {
      const size_t o0 = static_cast<size_t>(col) * 4u;
      const size_t o1 = static_cast<size_t>(col + 1) * 4u;
      y0[col] = r0[o0 + 2u];
      y0[col + 1] = r0[o1 + 2u];
      y1[col] = r1[o0 + 2u];
      y1[col + 1] = r1[o1 + 2u];
      const uint32_t u_avg = (uint32_t(r0[o0 + 1u]) + uint32_t(r0[o1 + 1u]) +
                              uint32_t(r1[o0 + 1u]) + uint32_t(r1[o1 + 1u]) +
                              2u) >>
                             2;
      const uint32_t v_avg = (uint32_t(r0[o0 + 0u]) + uint32_t(r0[o1 + 0u]) +
                              uint32_t(r1[o0 + 0u]) + uint32_t(r1[o1 + 0u]) +
                              2u) >>
                             2;
      uv[col] = static_cast<uint8_t>(u_avg);
      uv[col + 1] = static_cast<uint8_t>(v_avg);
    }
  }
  color.ToSdrColor().Normalize(dst_nv12, width, height);
  return true;
}

}  // namespace minirtc

#endif
