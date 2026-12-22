/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DXGI_NV12_FRAMES_H_
#define _DXGI_NV12_FRAMES_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace crossdesk {
namespace dxgi_color {

// ITU-R BT.709 Full Range (0-255) coefficients matching the HLSL shaders.
inline constexpr float kBt709Kr = 0.2126f;
inline constexpr float kBt709Kg = 0.7152f;
inline constexpr float kBt709Kb = 0.0722f;
inline constexpr float kBt709CbR = -0.114572106f;
inline constexpr float kBt709CbG = -0.385427894f;
inline constexpr float kBt709CbB = 0.5f;
inline constexpr float kBt709CrR = 0.5f;
inline constexpr float kBt709CrG = -0.454152908f;
inline constexpr float kBt709CrB = -0.045847092f;

// Windows scRGB & SMPTE ST 2084 (PQ) / ITU-R BT.2020 constants.
inline constexpr float kScRgbReferenceWhiteNits = 80.0f;
inline constexpr float kPqMaxNits = 10000.0f;
inline constexpr float kScRgbToPqScale = kScRgbReferenceWhiteNits / kPqMaxNits;
inline constexpr float kDefaultSdrWhiteNits = 200.0f;

inline constexpr float kPqM1 = 0.1593017578125f;
inline constexpr float kPqM2 = 78.84375f;
inline constexpr float kPqC1 = 0.8359375f;
inline constexpr float kPqC2 = 18.8515625f;
inline constexpr float kPqC3 = 18.6875f;

// ITU-R BT.2020 non-constant luminance (NCL) Y'CbCr coefficients.
inline constexpr float kBt2020Kr = 0.2627f;
inline constexpr float kBt2020Kg = 0.6780f;
inline constexpr float kBt2020Kb = 0.0593f;
inline constexpr float kBt2020CbR = -0.1396300627f;
inline constexpr float kBt2020CbG = -0.3603699373f;
inline constexpr float kBt2020CbB = 0.5f;
inline constexpr float kBt2020CrR = 0.5f;
inline constexpr float kBt2020CrG = -0.4597857046f;
inline constexpr float kBt2020CrB = -0.0402142954f;
inline constexpr float kBt2020InvRFromCr = 1.4746f;
inline constexpr float kBt2020InvGFromCb = -0.1645531268f;
inline constexpr float kBt2020InvGFromCr = -0.5713531268f;
inline constexpr float kBt2020InvBFromCb = 1.8814f;

inline uint8_t ClampByte(int v) {
  return static_cast<uint8_t>((std::max)(0, (std::min)(255, v)));
}

inline uint8_t ClampLimitedY(int v) {
  return static_cast<uint8_t>((std::max)(16, (std::min)(235, v)));
}

inline uint8_t ClampLimitedUv(int v) {
  return static_cast<uint8_t>((std::max)(16, (std::min)(240, v)));
}

inline uint8_t FloatToUnorm8(float v) {
  const float clamped = (std::max)(0.0f, (std::min)(1.0f, v));
  return static_cast<uint8_t>(clamped * 255.0f + 0.5f);
}

inline void RgbToBt709FullYuv8(uint8_t r8, uint8_t g8, uint8_t b8, uint8_t* y,
                                uint8_t* u, uint8_t* v) {
  const float r = static_cast<float>(r8) / 255.0f;
  const float g = static_cast<float>(g8) / 255.0f;
  const float b = static_cast<float>(b8) / 255.0f;
  const float yf = kBt709Kr * r + kBt709Kg * g + kBt709Kb * b;
  const float uf = kBt709CbR * r + kBt709CbG * g + kBt709CbB * b +
                   (128.0f / 255.0f);
  const float vf = kBt709CrR * r + kBt709CrG * g + kBt709CrB * b +
                   (128.0f / 255.0f);
  if (y) *y = FloatToUnorm8(yf);
  if (u) *u = FloatToUnorm8(uf);
  if (v) *v = FloatToUnorm8(vf);
}

// Little-endian DXGI_FORMAT_AYUV / NV_ENC_BUFFER_FORMAT_AYUV layout:
// Byte 0 (bits 0..7) = V, Byte 1 = U, Byte 2 = Y, Byte 3 (bits 24..31) = A.
// Matches writing float4(V, U, Y, 1.0) to a DXGI_FORMAT_R8G8B8A8_UNORM RTV.
inline uint32_t PackAyuvPixel(uint8_t y, uint8_t u, uint8_t v,
                              uint8_t a = 255) {
  return static_cast<uint32_t>(v) | (static_cast<uint32_t>(u) << 8) |
         (static_cast<uint32_t>(y) << 16) | (static_cast<uint32_t>(a) << 24);
}

inline void UnpackAyuvPixel(uint32_t pixel, uint8_t* y, uint8_t* u, uint8_t* v,
                            uint8_t* a = nullptr) {
  if (v) *v = static_cast<uint8_t>(pixel & 0xFFu);
  if (u) *u = static_cast<uint8_t>((pixel >> 8) & 0xFFu);
  if (y) *y = static_cast<uint8_t>((pixel >> 16) & 0xFFu);
  if (a) *a = static_cast<uint8_t>((pixel >> 24) & 0xFFu);
}

// Direct 14-bit fixed-point conversion from BT.709 Full Range (0-255) to
// BT.601 Limited Range (Y: 16-235, UV: 16-240), matching libyuv::ARGBToNV12.
// Positive biases keep numerators strictly non-negative before shifting.
inline uint8_t Bt709FullToBt601LimitedY(int y709, int u709, int v709) {
  const int du = u709 - 128;
  const int dv = v709 - 128;
  const int y_scaled =
      ((14071 * y709 + 1429 * du + 2759 * dv + (64 << 14) + 8192) >> 14) - 64;
  return ClampLimitedY(16 + y_scaled);
}

inline void Bt709FullToBt601LimitedUv(int u709, int v709, uint8_t* u601,
                                      uint8_t* v601) {
  const int du = u709 - 128;
  const int dv = v709 - 128;
  const int u_val = (14246 * du - 1593 * dv + (128 << 14) + 8192) >> 14;
  const int v_val = (-1043 * du + 14153 * dv + (128 << 14) + 8192) >> 14;
  *u601 = ClampLimitedUv(u_val);
  *v601 = ClampLimitedUv(v_val);
}

inline bool ConvertBt709FullNv12ToBt601LimitedNv12(
    const uint8_t* src_y, size_t src_y_pitch, const uint8_t* src_uv,
    size_t src_uv_pitch, uint8_t* dst_nv12, size_t dst_size, uint32_t width,
    uint32_t height) {
  if (!src_y || !src_uv || !dst_nv12 || width == 0 || height == 0 ||
      ((width | height) & 1u) != 0) {
    return false;
  }
  const size_t w = width;
  const size_t h = height;
  if (src_y_pitch < w || src_uv_pitch < w) return false;
  const size_t pixels = w * h;
  if (dst_size < pixels + pixels / 2) return false;

  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv = dst_nv12 + pixels;
  for (size_t row = 0; row < h; row += 2) {
    const uint8_t* sy0 = src_y + row * src_y_pitch;
    const uint8_t* sy1 = src_y + (row + 1) * src_y_pitch;
    const uint8_t* suv = src_uv + (row / 2) * src_uv_pitch;
    uint8_t* dy0 = dst_y + row * w;
    uint8_t* dy1 = dst_y + (row + 1) * w;
    uint8_t* duv = dst_uv + (row / 2) * w;
    for (size_t col = 0; col < w; col += 2) {
      const int u709 = suv[col];
      const int v709 = suv[col + 1];
      dy0[col] = Bt709FullToBt601LimitedY(sy0[col], u709, v709);
      dy0[col + 1] = Bt709FullToBt601LimitedY(sy0[col + 1], u709, v709);
      dy1[col] = Bt709FullToBt601LimitedY(sy1[col], u709, v709);
      dy1[col + 1] = Bt709FullToBt601LimitedY(sy1[col + 1], u709, v709);
      Bt709FullToBt601LimitedUv(u709, v709, &duv[col], &duv[col + 1]);
    }
  }
  return true;
}

inline bool ConvertBt709FullAyuvToBt601LimitedNv12(
    const uint8_t* src_ayuv, size_t src_pitch, uint8_t* dst_nv12,
    size_t dst_size, uint32_t width, uint32_t height) {
  if (!src_ayuv || !dst_nv12 || width == 0 || height == 0 ||
      ((width | height) & 1u) != 0) {
    return false;
  }
  const size_t w = width;
  const size_t h = height;
  if (src_pitch < w * 4) return false;
  const size_t pixels = w * h;
  if (dst_size < pixels + pixels / 2) return false;

  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv = dst_nv12 + pixels;
  for (size_t row = 0; row < h; row += 2) {
    const uint8_t* s0 = src_ayuv + row * src_pitch;
    const uint8_t* s1 = src_ayuv + (row + 1) * src_pitch;
    uint8_t* dy0 = dst_y + row * w;
    uint8_t* dy1 = dst_y + (row + 1) * w;
    uint8_t* duv = dst_uv + (row / 2) * w;
    for (size_t col = 0; col < w; col += 2) {
      const uint8_t* p00 = s0 + col * 4;
      const uint8_t* p10 = p00 + 4;
      const uint8_t* p01 = s1 + col * 4;
      const uint8_t* p11 = p01 + 4;
      // Packed AYUV byte order: [0]=V, [1]=U, [2]=Y, [3]=A.
      dy0[col] = Bt709FullToBt601LimitedY(p00[2], p00[1], p00[0]);
      dy0[col + 1] = Bt709FullToBt601LimitedY(p10[2], p10[1], p10[0]);
      dy1[col] = Bt709FullToBt601LimitedY(p01[2], p01[1], p01[0]);
      dy1[col + 1] = Bt709FullToBt601LimitedY(p11[2], p11[1], p11[0]);
      const int u_avg = (p00[1] + p10[1] + p01[1] + p11[1] + 2) >> 2;
      const int v_avg = (p00[0] + p10[0] + p01[0] + p11[0] + 2) >> 2;
      Bt709FullToBt601LimitedUv(u_avg, v_avg, &duv[col], &duv[col + 1]);
    }
  }
  return true;
}

inline float SanitizeScRgbFloat(float channel) {
  if (std::isnan(channel)) return 0.0f;
  if (std::isinf(channel)) return channel > 0.0f ? 125.0f : 0.0f;
  return channel;
}

// ITU-R BT.2087 linear BT.709 (sRGB/scRGB) -> linear BT.2020 (D65 white).
inline void Bt709LinearToBt2020Linear(float r709, float g709, float b709,
                                      float* r2020, float* g2020,
                                      float* b2020) {
  const float r = 0.6274039f * r709 + 0.3292830f * g709 + 0.0433131f * b709;
  const float g = 0.0690973f * r709 + 0.9195404f * g709 + 0.0113623f * b709;
  const float b = 0.0163914f * r709 + 0.0880133f * g709 + 0.8955953f * b709;
  if (r2020) *r2020 = r;
  if (g2020) *g2020 = g;
  if (b2020) *b2020 = b;
}

// Inverse linear BT.2020 -> linear BT.709 (D65 white).
inline void Bt2020LinearToBt709Linear(float r2020, float g2020, float b2020,
                                      float* r709, float* g709, float* b709) {
  const float r = 1.6604910f * r2020 - 0.5876411f * g2020 - 0.0728499f * b2020;
  const float g = -0.1245505f * r2020 + 1.1328999f * g2020 - 0.0083494f * b2020;
  const float b = -0.0181508f * r2020 - 0.1005789f * g2020 + 1.1187297f * b2020;
  if (r709) *r709 = r;
  if (g709) *g709 = g;
  if (b709) *b709 = b;
}

inline void CompressNegativeRgb(float* r, float* g, float* b, float kr,
                                float kg, float kb) {
  const float lowest = (std::min)(*r, (std::min)(*g, *b));
  if (lowest >= -1e-5f) {
    *r = (std::max)(0.0f, *r);
    *g = (std::max)(0.0f, *g);
    *b = (std::max)(0.0f, *b);
    return;
  }
  const float lum = kr * (*r) + kg * (*g) + kb * (*b);
  if (lum <= 0.0f) {
    *r = *g = *b = 0.0f;
    return;
  }
  const float scale = lum / (lum - lowest);
  *r = (std::max)(0.0f, (*r - lowest) * scale);
  *g = (std::max)(0.0f, (*g - lowest) * scale);
  *b = (std::max)(0.0f, (*b - lowest) * scale);
}

// SMPTE ST 2084 PQ OETF: normalized linear light [0, 1] (1.0 == 10000 nits) -> [0, 1].
inline float LinearToPqSt2084(float linear_0_1) {
  const float y = (std::clamp)(linear_0_1, 0.0f, 1.0f);
  if (y <= 1e-12f) return 0.0f;
  const float ym1 = std::pow(y, kPqM1);
  const float num = kPqC1 + kPqC2 * ym1;
  const float den = 1.0f + kPqC3 * ym1;
  return (std::clamp)(std::pow((std::clamp)(num / den, 0.0f, 1.0f), kPqM2),
                      0.0f, 1.0f);
}

// SMPTE ST 2084 PQ EOTF: PQ signal [0, 1] -> normalized linear light [0, 1] (1.0 == 10000 nits).
inline float PqSt2084ToLinear(float pq_0_1) {
  const float e = (std::clamp)(pq_0_1, 0.0f, 1.0f);
  if (e <= 0.0f) return 0.0f;
  const float p = std::pow(e, 1.0f / kPqM2);
  const float num = (std::max)(p - kPqC1, 0.0f);
  const float den = (std::max)(kPqC2 - kPqC3 * p, 1e-6f);
  return (std::clamp)(std::pow(num / den, 1.0f / kPqM1), 0.0f, 1.0f);
}

// Convert linear scRGB (1.0 == 80 nits) to BT.2020 PQ RGB [0, 1].
// Preserves wide-gamut negative scRGB channels until after BT.709->BT.2020.
inline void ScRgbToPqBt2020Rgb(float r_scrgb, float g_scrgb, float b_scrgb,
                               float scrgb_to_pq_scale, float* r_pq,
                               float* g_pq, float* b_pq) {
  const float sr = SanitizeScRgbFloat(r_scrgb);
  const float sg = SanitizeScRgbFloat(g_scrgb);
  const float sb = SanitizeScRgbFloat(b_scrgb);
  float r2020 = 0.0f, g2020 = 0.0f, b2020 = 0.0f;
  Bt709LinearToBt2020Linear(sr, sg, sb, &r2020, &g2020, &b2020);
  CompressNegativeRgb(&r2020, &g2020, &b2020, kBt2020Kr, kBt2020Kg, kBt2020Kb);
  const float scale = (std::isfinite(scrgb_to_pq_scale) &&
                       scrgb_to_pq_scale > 0.0f)
                          ? scrgb_to_pq_scale
                          : kScRgbToPqScale;
  if (r_pq) *r_pq = LinearToPqSt2084(r2020 * scale);
  if (g_pq) *g_pq = LinearToPqSt2084(g2020 * scale);
  if (b_pq) *b_pq = LinearToPqSt2084(b2020 * scale);
}

// Pack a 10-bit code [0, 1023] into MSB-aligned DXGI_FORMAT_P010 16-bit word
// (bits 15..6 = 10-bit value, bits 5..0 = 0).
inline uint16_t PackP010Code10(int code10) {
  const int clamped = (std::clamp)(code10, 0, 1023);
  return static_cast<uint16_t>(clamped << 6);
}

inline uint16_t UnpackP010Code10(uint16_t p010_word) {
  return static_cast<uint16_t>((p010_word >> 6) & 0x3FFu);
}

// Mirrors HLSL QuantizeP010(code10) rendered to DXGI_FORMAT_R16_UNORM RTV:
// floor(clamp(code10, 0, 1023) + 0.5) * 64.0 / 65535.0 -> round(x * 65535.0).
inline uint16_t QuantizeP010Unorm16(float code10) {
  const float c = std::floor((std::clamp)(code10, 0.0f, 1023.0f) + 0.5f);
  const float norm = (c * 64.0f) / 65535.0f;
  const int word = static_cast<int>(std::floor(
      (std::clamp)(norm, 0.0f, 1.0f) * 65535.0f + 0.5f));
  return static_cast<uint16_t>((std::clamp)(word, 0, 65535));
}

inline void PqBt2020RgbToP010Yuv(float r_pq, float g_pq, float b_pq,
                                 bool full_range, uint16_t* y16, uint16_t* u16,
                                 uint16_t* v16) {
  const float r = (std::clamp)(r_pq, 0.0f, 1.0f);
  const float g = (std::clamp)(g_pq, 0.0f, 1.0f);
  const float b = (std::clamp)(b_pq, 0.0f, 1.0f);
  const float y = kBt2020Kr * r + kBt2020Kg * g + kBt2020Kb * b;
  const float cb = kBt2020CbR * r + kBt2020CbG * g + kBt2020CbB * b;
  const float cr = kBt2020CrR * r + kBt2020CrG * g + kBt2020CrB * b;
  const float y10 = full_range ? (1023.0f * y) : (64.0f + 876.0f * y);
  const float u10 = full_range ? (512.0f + 1022.0f * cb) : (512.0f + 896.0f * cb);
  const float v10 = full_range ? (512.0f + 1022.0f * cr) : (512.0f + 896.0f * cr);
  if (y16) *y16 = QuantizeP010Unorm16(y10);
  if (u16) *u16 = QuantizeP010Unorm16(u10);
  if (v16) *v16 = QuantizeP010Unorm16(v10);
}

inline uint16_t ReadLe16(const uint8_t* ptr) {
  return static_cast<uint16_t>(static_cast<uint16_t>(ptr[0]) |
                               (static_cast<uint16_t>(ptr[1]) << 8));
}

inline float LookupPqEotfNits(float pq_0_1) {
  static constexpr size_t kLutSize = 1024;
  static const std::array<float, kLutSize + 1> kTable = []() {
    std::array<float, kLutSize + 1> table{};
    for (size_t i = 0; i <= kLutSize; ++i) {
      const float x = static_cast<float>(i) / static_cast<float>(kLutSize);
      table[i] = PqSt2084ToLinear(x) * kPqMaxNits;
    }
    return table;
  }();
  const float clamped = (std::clamp)(pq_0_1, 0.0f, 1.0f);
  const float pos = clamped * static_cast<float>(kLutSize);
  const size_t idx = static_cast<size_t>(pos);
  if (idx >= kLutSize) return kTable[kLutSize];
  const float frac = pos - static_cast<float>(idx);
  return kTable[idx] + (kTable[idx + 1] - kTable[idx]) * frac;
}

inline float LookupLinearToSrgb(float linear_0_1) {
  static constexpr size_t kLutSize = 1024;
  static const std::array<float, kLutSize + 1> kTable = []() {
    std::array<float, kLutSize + 1> table{};
    for (size_t i = 0; i <= kLutSize; ++i) {
      const float x = static_cast<float>(i) / static_cast<float>(kLutSize);
      table[i] = (x < 0.0031308f)
                     ? (12.92f * x)
                     : (1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f);
    }
    return table;
  }();
  const float clamped = (std::clamp)(linear_0_1, 0.0f, 1.0f);
  if (clamped < 0.0031308f) return 12.92f * clamped;
  const float pos = clamped * static_cast<float>(kLutSize);
  const size_t idx = static_cast<size_t>(pos);
  if (idx >= kLutSize) return kTable[kLutSize];
  const float frac = pos - static_cast<float>(idx);
  return kTable[idx] + (kTable[idx + 1] - kTable[idx]) * frac;
}

// Tone-map a 10-bit BT.2020 PQ P010 frame down to 8-bit BT.601 Limited NV12
// matching HdrToneMapper's SDR reference white and soft-shoulder highlight roll-off.
// Used by copy_to_nv12 CPU fallback (thumbnails, web preview, software encoders)
// so HDR frames never look washed out or clipped on SDR consumers.
inline bool ConvertBt2020PqP010ToBt601LimitedNv12(
    const uint8_t* src_y, size_t src_y_pitch, const uint8_t* src_uv,
    size_t src_uv_pitch, uint8_t* dst_nv12, size_t dst_size, uint32_t width,
    uint32_t height, bool full_range, float sdr_white_nits = kDefaultSdrWhiteNits) {
  if (!src_y || !src_uv || !dst_nv12 || width == 0 || height == 0 ||
      ((width | height) & 1u) != 0) {
    return false;
  }
  const size_t w = width;
  const size_t h = height;
  if (src_y_pitch < w * 2 || src_uv_pitch < w * 2) return false;
  const size_t pixels = w * h;
  if (dst_size < pixels + pixels / 2) return false;

  const float ref_white =
      (std::isfinite(sdr_white_nits) && sdr_white_nits >= 40.0f)
          ? sdr_white_nits
          : kDefaultSdrWhiteNits;
  const float inv_white = 1.0f / ref_white;
  const float inv_y_scale = full_range ? (1.0f / 1023.0f) : (1.0f / 876.0f);
  const float y_offset = full_range ? 0.0f : 64.0f;
  const float inv_c_scale = full_range ? (1.0f / 1022.0f) : (1.0f / 896.0f);

  uint8_t* dst_y = dst_nv12;
  uint8_t* dst_uv = dst_nv12 + pixels;

  const auto tone_map_pixel = [inv_white, inv_y_scale, y_offset](
                                  uint16_t y16, float cb, float cr, float* sr,
                                  float* sg, float* sb) -> uint8_t {
    const float y10 = static_cast<float>(UnpackP010Code10(y16));
    const float y = (std::clamp)((y10 - y_offset) * inv_y_scale, 0.0f, 1.0f);
    const float r_pq = (std::clamp)(y + kBt2020InvRFromCr * cr, 0.0f, 1.0f);
    const float g_pq = (std::clamp)(
        y + kBt2020InvGFromCb * cb + kBt2020InvGFromCr * cr, 0.0f, 1.0f);
    const float b_pq = (std::clamp)(y + kBt2020InvBFromCb * cb, 0.0f, 1.0f);

    const float r2020_nits = LookupPqEotfNits(r_pq);
    const float g2020_nits = LookupPqEotfNits(g_pq);
    const float b2020_nits = LookupPqEotfNits(b_pq);

    float r709 = 0.0f, g709 = 0.0f, b709 = 0.0f;
    Bt2020LinearToBt709Linear(r2020_nits, g2020_nits, b2020_nits, &r709, &g709,
                              &b709);
    CompressNegativeRgb(&r709, &g709, &b709, kBt709Kr, kBt709Kg, kBt709Kb);
    r709 *= inv_white;
    g709 *= inv_white;
    b709 *= inv_white;

    static constexpr float kKnee = 0.8f;
    static constexpr float kRoom = 1.0f - kKnee;
    const float peak = (std::max)(r709, (std::max)(g709, b709));
    if (peak > kKnee) {
      const float excess = peak - kKnee;
      const float scale = (kKnee + kRoom * (excess / (kRoom + excess))) / peak;
      r709 *= scale;
      g709 *= scale;
      b709 *= scale;
    }

    const float r_srgb = LookupLinearToSrgb(r709);
    const float g_srgb = LookupLinearToSrgb(g709);
    const float b_srgb = LookupLinearToSrgb(b709);
    *sr += r_srgb;
    *sg += g_srgb;
    *sb += b_srgb;
    const int y601 = static_cast<int>(
        65.481f * r_srgb + 128.553f * g_srgb + 24.966f * b_srgb + 16.5f);
    return ClampLimitedY(y601);
  };

  for (size_t row = 0; row < h; row += 2) {
    const uint8_t* sy0 = src_y + row * src_y_pitch;
    const uint8_t* sy1 = src_y + (row + 1) * src_y_pitch;
    const uint8_t* suv = src_uv + (row / 2) * src_uv_pitch;
    uint8_t* dy0 = dst_y + row * w;
    uint8_t* dy1 = dst_y + (row + 1) * w;
    uint8_t* duv = dst_uv + (row / 2) * w;
    for (size_t col = 0; col < w; col += 2) {
      const float u10 = static_cast<float>(
          UnpackP010Code10(ReadLe16(suv + col * 2)));
      const float v10 = static_cast<float>(
          UnpackP010Code10(ReadLe16(suv + (col + 1) * 2)));
      const float cb = (std::clamp)((u10 - 512.0f) * inv_c_scale, -0.5f, 0.5f);
      const float cr = (std::clamp)((v10 - 512.0f) * inv_c_scale, -0.5f, 0.5f);

      float sr = 0.0f, sg = 0.0f, sb = 0.0f;
      dy0[col] =
          tone_map_pixel(ReadLe16(sy0 + col * 2), cb, cr, &sr, &sg, &sb);
      dy0[col + 1] =
          tone_map_pixel(ReadLe16(sy0 + (col + 1) * 2), cb, cr, &sr, &sg, &sb);
      dy1[col] =
          tone_map_pixel(ReadLe16(sy1 + col * 2), cb, cr, &sr, &sg, &sb);
      dy1[col + 1] =
          tone_map_pixel(ReadLe16(sy1 + (col + 1) * 2), cb, cr, &sr, &sg, &sb);

      sr *= 0.25f;
      sg *= 0.25f;
      sb *= 0.25f;
      const int u601 = static_cast<int>(
          -37.797f * sr - 74.203f * sg + 112.0f * sb + 128.5f);
      const int v601 = static_cast<int>(
          112.0f * sr - 93.786f * sg - 18.214f * sb + 128.5f);
      duv[col] = ClampLimitedUv(u601);
      duv[col + 1] = ClampLimitedUv(v601);
    }
  }
  return true;
}

}  // namespace dxgi_color
}  // namespace crossdesk

#ifndef CROSSDESK_DXGI_COLOR_MATH_ONLY

#include <d3d11.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

#include "minirtc.h"
#include "d3d11_capture_feedback.h"

namespace crossdesk {

struct DxgiNv12Scaler;

class WmfCaptureDemand final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, minirtc::D3D11CaptureFeedback> {
 public:
  void STDMETHODCALLTYPE EncoderStarted() override { ++encoders_; retry_after_ = 0; }
  void STDMETHODCALLTYPE EncoderStopped() override { --encoders_; }
  void STDMETHODCALLTYPE RequestCpuFrames() override { retry_after_ = GetTickCount64() + 2000; }
  bool PrefersCpu() const { return !encoders_.load() && retry_after_.load() != 0; }
  bool TryNative();

 private:
  std::atomic<unsigned> encoders_{0};
  std::atomic<ULONGLONG> retry_after_{0};
};

class DxgiNv12Frame {
 public:
  ULONG AddRef() { return ++refs_; }
  ULONG Release();
  const MiniRtcNativeVideoFrame* Descriptor() const { return &frame_; }

 private:
  friend class DxgiNv12Frames;
  bool Init(ID3D11Device* device, ID3D11VideoDevice* video,
            ID3D11VideoProcessorEnumerator* enumerator, UINT width,
            UINT height, ID3D11Device* consumer_device,
            bool bt709_full_range);
  bool InitAyuv444(ID3D11Device* device, UINT width, UINT height,
                   ID3D11Device* consumer_device);
  bool InitP010(ID3D11Device* device, UINT width, UINT height,
                ID3D11Device* consumer_device, bool full_range,
                float sdr_white_nits, const MiniRtcHdrMetadata& hdr_metadata);
  static const MiniRtcNativeVideoFrame* Scale(void* owner, uint32_t width,
                                              uint32_t height);
  static int Readback(void* owner, uint8_t* destination, size_t size);

  std::atomic<ULONG> refs_{1};
  MiniRtcNativeVideoFrame frame_{};
  bool is_ayuv444_ = false;
  bool is_p010_ = false;
  bool p010_full_range_ = false;
  bool bt709_full_range_ = false;
  float hdr_sdr_white_nits_ = dxgi_color::kDefaultSdrWhiteNits;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_, staging_;
  Microsoft::WRL::ComPtr<IDXGIKeyedMutex> key_, output_key_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> output_;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> y_target_, uv_target_, ayuv_target_;
  std::mutex readback_mutex_;
  Microsoft::WRL::ComPtr<minirtc::D3D11CaptureFeedback> feedback_;
  std::shared_ptr<std::atomic_uint> readback_failures_;
  std::shared_ptr<DxgiNv12Scaler> scaler_;
};

class DxgiNv12Frames {
 public:
  explicit DxgiNv12Frames(ID3D11Device* device, ID3D11Device* consumer = nullptr,
                          std::shared_ptr<std::atomic_uint> readback_failures =
                              std::make_shared<std::atomic_uint>(0),
                          bool prefer_bt709_full_range = true,
                          bool prefer_ayuv444 = false)
      : readback_failures_(std::move(readback_failures)),
        device_(device),
        consumer_device_(consumer),
        prefer_bt709_full_range_(prefer_bt709_full_range),
        prefer_ayuv444_(prefer_ayuv444) {}
  static std::unique_ptr<DxgiNv12Frames> CreateForCapture(
      ID3D11Device* device, UINT vendor_id,
      Microsoft::WRL::ComPtr<WmfCaptureDemand>& demand,
      ID3D11Device* consumer = nullptr, bool prefer_ayuv444 = false);
  void SetPreferAyuv444(bool enabled);
  bool PreferAyuv444() const { return prefer_ayuv444_; }
  bool IsAyuv444Active() const {
    return prefer_ayuv444_ && !ayuv_disabled_ && ayuv_shader_ != nullptr;
  }
  bool IsP010Disabled() const { return p010_disabled_; }
  bool HasP010Resources() const {
    return p010_vertex_shader_ != nullptr || hdr_source_ != nullptr ||
           std::any_of(p010_slots_.begin(), p010_slots_.end(),
                       [](const auto& slot) { return slot != nullptr; });
  }
  bool HasAvailableP010Output() const;
  void ReleaseP010Resources();
  bool HasAvailableOutput() const;
  bool HasPersistentReadbackFailure() const;
  Microsoft::WRL::ComPtr<DxgiNv12Frame> Convert(ID3D11Texture2D* desktop);
  Microsoft::WRL::ComPtr<DxgiNv12Frame> ConvertP010(
      ID3D11Texture2D* fp16_desktop, float sdr_white_scale,
      const MiniRtcHdrMetadata& hdr_metadata);
  ID3D11Texture2D* CleanDesktop() const { return source_.Get(); }

 private:
  friend class DxgiNv12Frame;
  friend struct DxgiNv12Scaler;
  Microsoft::WRL::ComPtr<DxgiNv12Frame> Convert(ID3D11Texture2D* texture,
                                                const D3D11_TEXTURE2D_DESC& desc,
                                                UINT width, UINT height);
  Microsoft::WRL::ComPtr<DxgiNv12Frame> ConvertAyuv(
      ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& desc, UINT width,
      UINT height);
  bool EnsureContext();
  bool Init(const D3D11_TEXTURE2D_DESC& desc, UINT width, UINT height);
  bool InitBgraShaders();
  bool InitP010Shaders();
  bool EnsureCopyFallback(const D3D11_TEXTURE2D_DESC& desc);
  bool EnsureHdrCopyFallback(const D3D11_TEXTURE2D_DESC& desc);
  void DrawNv12(const DxgiNv12Frame& slot, ID3D11ShaderResourceView* bgra_view);
  void DrawAyuv(const DxgiNv12Frame& slot, ID3D11ShaderResourceView* bgra_view);
  void DrawP010(const DxgiNv12Frame& slot, ID3D11ShaderResourceView* hdr_view);
  HRESULT ProcessFrame(ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& desc,
                       const DxgiNv12Frame& slot);
  HRESULT ProcessAyuvFrame(ID3D11Texture2D* texture,
                           const D3D11_TEXTURE2D_DESC& desc,
                           const DxgiNv12Frame& slot);
  HRESULT ProcessP010Frame(ID3D11Texture2D* texture,
                           const D3D11_TEXTURE2D_DESC& desc,
                           const DxgiNv12Frame& slot);
  // Scaled and retained textures report to the capture pool that produced them.
  std::shared_ptr<std::atomic_uint> readback_failures_;
  std::shared_ptr<DxgiNv12Scaler> scaler_;
  UINT source_width_ = 0, source_height_ = 0;
  UINT p010_width_ = 0, p010_height_ = 0;
  Microsoft::WRL::ComPtr<ID3D11Device> device_, consumer_device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> source_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> hdr_source_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> input_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> bgra_view_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> hdr_view_;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> y_shader_, uv_shader_, ayuv_shader_;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> p010_vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> p010_y_shader_, p010_uv_shader_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> p010_constants_;
  std::array<Microsoft::WRL::ComPtr<DxgiNv12Frame>, 3> slots_;
  std::array<Microsoft::WRL::ComPtr<DxgiNv12Frame>, 3> ayuv_slots_;
  std::array<Microsoft::WRL::ComPtr<DxgiNv12Frame>, 3> p010_slots_;
  bool sdr_initialized_ = false;
  bool prefer_bt709_full_range_ = true;
  bool prefer_ayuv444_ = false;
  bool p010_full_range_ = false;
  bool ayuv_disabled_ = false;
  bool ayuv_logged_ = false;
  bool p010_disabled_ = false;
  bool p010_logged_ = false;
  bool direct_input_supported_ = true;
  bool direct_input_logged_ = false;
  bool direct_hdr_input_supported_ = true;
  bool disabled_ = false;
};

}  // namespace crossdesk
#endif  // CROSSDESK_DXGI_COLOR_MATH_ONLY
#endif
