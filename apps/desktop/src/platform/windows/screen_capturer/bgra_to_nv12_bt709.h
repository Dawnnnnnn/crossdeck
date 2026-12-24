/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _BGRA_TO_NV12_BT709_H_
#define _BGRA_TO_NV12_BT709_H_

#include <cstddef>
#include <cstdint>

#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define CROSSDESK_BGRA_NV12_HAS_SSE2 1
#else
#define CROSSDESK_BGRA_NV12_HAS_SSE2 0
#endif

namespace crossdesk {
namespace bgra_to_nv12_detail {

inline uint8_t ClampU8(int value) {
  if (value <= 0) return 0u;
  if (value >= 255) return 255u;
  return static_cast<uint8_t>(value);
}

// Fixed-point BT.709 Full Range coefficients (scale = 32768 for Y, 8192 per
// pixel over a 2x2 centered block for UV, shift >> 15).
// Matches dxgi_nv12_frames.cpp LumaBt709Full / ChromaBt709Full:
//   Y =  0.2126*R + 0.7152*G + 0.0722*B           (sum = 32768, exact gray)
//   U = -0.114572106*R - 0.385427894*G + 0.5*B + 128  (sum = 0, exact 128)
//   V =  0.5*R - 0.454152908*G - 0.045847092*B + 128  (sum = 0, exact 128)
inline constexpr int kYCoeffB = 2366;
inline constexpr int kYCoeffG = 23436;
inline constexpr int kYCoeffR = 6966;
inline constexpr int kYRound = 16384;

inline constexpr int kUCoeffB = 4096;
inline constexpr int kUCoeffG = -3157;
inline constexpr int kUCoeffR = -939;

inline constexpr int kVCoeffB = -376;
inline constexpr int kVCoeffG = -3720;
inline constexpr int kVCoeffR = 4096;

// Adding (128 << 15) + 16384 keeps the pre-shift chroma accumulator strictly
// positive across the entire [0, 255] RGB cube, guaranteeing identical results
// between scalar right shift and SIMD _mm_srai_epi32 with zero UB.
inline constexpr int kUvBiasAndRound = (128 << 15) + 16384;

inline void ConvertPairScalar(const uint8_t* row0, const uint8_t* row1,
                              uint8_t* y_row0, uint8_t* y_row1,
                              uint8_t* uv_row, int start_x, int width) {
  for (int x = start_x; x < width; x += 2) {
    const uint8_t* p00 = row0 + static_cast<ptrdiff_t>(x) * 4;
    const uint8_t* p01 = p00 + 4;
    const uint8_t* p10 = row1 + static_cast<ptrdiff_t>(x) * 4;
    const uint8_t* p11 = p10 + 4;

    y_row0[x] = ClampU8((p00[0] * kYCoeffB + p00[1] * kYCoeffG +
                         p00[2] * kYCoeffR + kYRound) >>
                        15);
    y_row0[x + 1] = ClampU8((p01[0] * kYCoeffB + p01[1] * kYCoeffG +
                             p01[2] * kYCoeffR + kYRound) >>
                            15);
    y_row1[x] = ClampU8((p10[0] * kYCoeffB + p10[1] * kYCoeffG +
                         p10[2] * kYCoeffR + kYRound) >>
                        15);
    y_row1[x + 1] = ClampU8((p11[0] * kYCoeffB + p11[1] * kYCoeffG +
                             p11[2] * kYCoeffR + kYRound) >>
                            15);

    const int b_sum = static_cast<int>(p00[0]) + p01[0] + p10[0] + p11[0];
    const int g_sum = static_cast<int>(p00[1]) + p01[1] + p10[1] + p11[1];
    const int r_sum = static_cast<int>(p00[2]) + p01[2] + p10[2] + p11[2];

    const int u_acc =
        b_sum * kUCoeffB + g_sum * kUCoeffG + r_sum * kUCoeffR + kUvBiasAndRound;
    const int v_acc =
        b_sum * kVCoeffB + g_sum * kVCoeffG + r_sum * kVCoeffR + kUvBiasAndRound;

    uv_row[x] = ClampU8(u_acc >> 15);
    uv_row[x + 1] = ClampU8(v_acc >> 15);
  }
}

#if CROSSDESK_BGRA_NV12_HAS_SSE2
inline __m128i Compute4DotShifted(__m128i p01, __m128i p23, __m128i coeff,
                                  __m128i bias) {
  const __m128i m01 = _mm_madd_epi16(p01, coeff);
  const __m128i m23 = _mm_madd_epi16(p23, coeff);
  const __m128 f01 = _mm_castsi128_ps(m01);
  const __m128 f23 = _mm_castsi128_ps(m23);
  const __m128i even = _mm_castps_si128(_mm_shuffle_ps(f01, f23, 0x88));
  const __m128i odd = _mm_castps_si128(_mm_shuffle_ps(f01, f23, 0xDD));
  return _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(even, odd), bias), 15);
}

inline int ConvertRowPairSse2(const uint8_t* row0, const uint8_t* row1,
                              uint8_t* y_row0, uint8_t* y_row1,
                              uint8_t* uv_row, int width) {
  const __m128i zero = _mm_setzero_si128();
  const __m128i k_y = _mm_setr_epi16(
      static_cast<short>(kYCoeffB), static_cast<short>(kYCoeffG),
      static_cast<short>(kYCoeffR), 0, static_cast<short>(kYCoeffB),
      static_cast<short>(kYCoeffG), static_cast<short>(kYCoeffR), 0);
  const __m128i k_u = _mm_setr_epi16(
      static_cast<short>(kUCoeffB), static_cast<short>(kUCoeffG),
      static_cast<short>(kUCoeffR), 0, static_cast<short>(kUCoeffB),
      static_cast<short>(kUCoeffG), static_cast<short>(kUCoeffR), 0);
  const __m128i k_v = _mm_setr_epi16(
      static_cast<short>(kVCoeffB), static_cast<short>(kVCoeffG),
      static_cast<short>(kVCoeffR), 0, static_cast<short>(kVCoeffB),
      static_cast<short>(kVCoeffG), static_cast<short>(kVCoeffR), 0);
  const __m128i y_round = _mm_set1_epi32(kYRound);
  const __m128i uv_bias = _mm_set1_epi32(kUvBiasAndRound);

  int x = 0;
  for (; x + 8 <= width; x += 8) {
    const ptrdiff_t offset = static_cast<ptrdiff_t>(x) * 4;
    const __m128i top_lo =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(row0 + offset));
    const __m128i top_hi =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(row0 + offset + 16));
    const __m128i bot_lo =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(row1 + offset));
    const __m128i bot_hi =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(row1 + offset + 16));

    const __m128i t01 = _mm_unpacklo_epi8(top_lo, zero);
    const __m128i t23 = _mm_unpackhi_epi8(top_lo, zero);
    const __m128i t45 = _mm_unpacklo_epi8(top_hi, zero);
    const __m128i t67 = _mm_unpackhi_epi8(top_hi, zero);

    const __m128i b01 = _mm_unpacklo_epi8(bot_lo, zero);
    const __m128i b23 = _mm_unpackhi_epi8(bot_lo, zero);
    const __m128i b45 = _mm_unpacklo_epi8(bot_hi, zero);
    const __m128i b67 = _mm_unpackhi_epi8(bot_hi, zero);

    const __m128i ty03 = Compute4DotShifted(t01, t23, k_y, y_round);
    const __m128i ty47 = Compute4DotShifted(t45, t67, k_y, y_round);
    const __m128i ty8 = _mm_packus_epi16(_mm_packs_epi32(ty03, ty47), zero);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(y_row0 + x), ty8);

    const __m128i by03 = Compute4DotShifted(b01, b23, k_y, y_round);
    const __m128i by47 = Compute4DotShifted(b45, b67, k_y, y_round);
    const __m128i by8 = _mm_packus_epi16(_mm_packs_epi32(by03, by47), zero);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(y_row1 + x), by8);

    const __m128i s01 = _mm_add_epi16(t01, b01);
    const __m128i s23 = _mm_add_epi16(t23, b23);
    const __m128i s45 = _mm_add_epi16(t45, b45);
    const __m128i s67 = _mm_add_epi16(t67, b67);

    const __m128i blk0 = _mm_add_epi16(s01, _mm_srli_si128(s01, 8));
    const __m128i blk1 = _mm_add_epi16(s23, _mm_srli_si128(s23, 8));
    const __m128i blk2 = _mm_add_epi16(s45, _mm_srli_si128(s45, 8));
    const __m128i blk3 = _mm_add_epi16(s67, _mm_srli_si128(s67, 8));

    const __m128i blk01 = _mm_unpacklo_epi64(blk0, blk1);
    const __m128i blk23 = _mm_unpacklo_epi64(blk2, blk3);

    const __m128i u4 = Compute4DotShifted(blk01, blk23, k_u, uv_bias);
    const __m128i v4 = Compute4DotShifted(blk01, blk23, k_v, uv_bias);

    const __m128i uv01 = _mm_unpacklo_epi32(u4, v4);
    const __m128i uv23 = _mm_unpackhi_epi32(u4, v4);
    const __m128i uv8 = _mm_packus_epi16(_mm_packs_epi32(uv01, uv23), zero);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(uv_row + x), uv8);
  }
  return x;
}
#endif

}  // namespace bgra_to_nv12_detail

// Pure scalar reference path (exposed for bit-exact unit testing against SSE2).
inline int ConvertBgraToNv12Bt709FullScalar(const uint8_t* src_bgra,
                                            int src_stride_bgra,
                                            uint8_t* dst_y, int dst_stride_y,
                                            uint8_t* dst_uv, int dst_stride_uv,
                                            int width, int height) {
  if (!src_bgra || !dst_y || !dst_uv || width <= 0 || height <= 0 ||
      ((width | height) & 1) != 0 || src_stride_bgra < width * 4 ||
      dst_stride_y < width || dst_stride_uv < width) {
    return -1;
  }
  for (int y = 0; y < height; y += 2) {
    const uint8_t* row0 =
        src_bgra + static_cast<ptrdiff_t>(y) * src_stride_bgra;
    const uint8_t* row1 = row0 + src_stride_bgra;
    uint8_t* y_row0 = dst_y + static_cast<ptrdiff_t>(y) * dst_stride_y;
    uint8_t* y_row1 = y_row0 + dst_stride_y;
    uint8_t* uv_row = dst_uv + static_cast<ptrdiff_t>(y / 2) * dst_stride_uv;
    bgra_to_nv12_detail::ConvertPairScalar(row0, row1, y_row0, y_row1, uv_row,
                                           0, width);
  }
  return 0;
}

// Converts little-endian BGRA (DXGI_FORMAT_B8G8R8A8_UNORM / GDI 32bpp DIB) to
// packed BT.709 Full Range NV12 with centered 2x2 chroma averaging, matching
// DxgiNv12Frames so CPU fallback frames never trigger encoder colorimetry
// reconfiguration storms.
inline int ConvertBgraToNv12Bt709Full(const uint8_t* src_bgra,
                                      int src_stride_bgra, uint8_t* dst_y,
                                      int dst_stride_y, uint8_t* dst_uv,
                                      int dst_stride_uv, int width,
                                      int height) {
  if (!src_bgra || !dst_y || !dst_uv || width <= 0 || height <= 0 ||
      ((width | height) & 1) != 0 || src_stride_bgra < width * 4 ||
      dst_stride_y < width || dst_stride_uv < width) {
    return -1;
  }
  for (int y = 0; y < height; y += 2) {
    const uint8_t* row0 =
        src_bgra + static_cast<ptrdiff_t>(y) * src_stride_bgra;
    const uint8_t* row1 = row0 + src_stride_bgra;
    uint8_t* y_row0 = dst_y + static_cast<ptrdiff_t>(y) * dst_stride_y;
    uint8_t* y_row1 = y_row0 + dst_stride_y;
    uint8_t* uv_row = dst_uv + static_cast<ptrdiff_t>(y / 2) * dst_stride_uv;
    int done = 0;
#if CROSSDESK_BGRA_NV12_HAS_SSE2
    done = bgra_to_nv12_detail::ConvertRowPairSse2(row0, row1, y_row0, y_row1,
                                                   uv_row, width);
#endif
    if (done < width) {
      bgra_to_nv12_detail::ConvertPairScalar(row0, row1, y_row0, y_row1, uv_row,
                                             done, width);
    }
  }
  return 0;
}

}  // namespace crossdesk

#endif  // _BGRA_TO_NV12_BT709_H_
