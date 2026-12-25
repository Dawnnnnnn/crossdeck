/*
 * Lock-free SIMD GF(2^8) Reed-Solomon FEC engine.
 *
 * Pure C++17, zero mutexes, zero global mutable state, zero external library
 * dependencies. Uses primitive polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11d)
 * and supports two MDS generator matrices:
 *  - kOpenFecVandermonde (default): exact byte-for-byte compatible systematic
 *    Vandermonde matrix matching OpenFEC 1.4.2 GF(2^8) (v1.7.14 rs-v1 wire
 *    protocol), with a precomputed lock-free cache for k <= 16, r <= 4.
 *  - kCauchy: row-0-normalized Cauchy matrix reserved for future negotiated
 *    rs-v2 profiles.
 *  - x86/x86_64 dispatches at runtime via CPUID to AVX2 (32B/iter pshufb) or
 *    SSSE3 (16B/iter pshufb) without requiring global -mavx2/-mssse3 flags.
 *  - ARM64 uses NEON vqtbl1q_u8 (32B unrolled / 16B vectors).
 *  - All other architectures use an 8-byte batched strict-aliasing-safe scalar
 *    lookup path.
 */

#ifndef _RS_SIMD_LOCKFREE_H_
#define _RS_SIMD_LOCKFREE_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define MINIRTC_RS_HAS_NEON 1
#else
#define MINIRTC_RS_HAS_NEON 0
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
    defined(_M_IX86)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#endif
#define MINIRTC_RS_HAS_X86 1
#else
#define MINIRTC_RS_HAS_X86 0
#endif

namespace minirtc {
namespace rs_simd {

constexpr size_t kMaxFastSources = 128;
constexpr size_t kMaxFastRepairs = 64;
constexpr size_t kMaxFieldSymbols = 255;
constexpr size_t kRsV1MaxSources = 16;
constexpr size_t kRsV1MaxRepairs = 4;

enum class MatrixType : uint8_t {
  kOpenFecVandermonde = 0,
  kCauchy = 1,
};

enum class SimdBackend : uint8_t {
  kScalar = 0,
  kSsse3 = 1,
  kAvx2 = 2,
  kNeon = 3,
};

struct alignas(32) Gf256Tables {
  std::array<std::array<uint8_t, 256>, 256> mul{};
  std::array<uint8_t, 256> inv{};
  std::array<uint8_t, 256> exp{};
  alignas(32) std::array<std::array<uint8_t, 16>, 256> low{};
  alignas(32) std::array<std::array<uint8_t, 16>, 256> high{};

  Gf256Tables() {
    uint8_t e = 1u;
    for (unsigned i = 0; i < 255; ++i) {
      exp[i] = e;
      unsigned next = static_cast<unsigned>(e) << 1;
      if (next & 0x100u) next ^= 0x11du;
      e = static_cast<uint8_t>(next);
    }
    exp[255] = exp[0];

    for (unsigned a = 0; a < 256; ++a) {
      for (unsigned b = 0; b < 256; ++b) {
        unsigned x = a;
        unsigned y = b;
        unsigned product = 0;
        for (int bit = 0; bit < 8; ++bit) {
          if (y & 1u) product ^= x;
          x <<= 1;
          if (x & 0x100u) x ^= 0x11du;
          y >>= 1;
        }
        mul[a][b] = static_cast<uint8_t>(product);
        if (product == 1u) inv[a] = static_cast<uint8_t>(b);
      }
      for (unsigned nibble = 0; nibble < 16; ++nibble) {
        low[a][nibble] = mul[a][nibble];
        high[a][nibble] = mul[a][nibble << 4];
      }
    }
  }
};

inline const Gf256Tables& Gf() {
  static const Gf256Tables tables;
  return tables;
}

// Computes the exact r x k systematic Vandermonde repair submatrix produced by
// OpenFEC 1.4.2 OF_CODEC_REED_SOLOMON_GF_2_M_STABLE (m = 8, poly 0x11d).
inline bool BuildOpenFecRepairMatrix(size_t k, size_t r, uint8_t* out_rows,
                                     const Gf256Tables& gf) {
  if (!out_rows || k == 0 || r == 0 || k > kMaxFieldSymbols ||
      r > kMaxFieldSymbols - k) {
    return false;
  }
  if (k == 1) {
    for (size_t row = 0; row < r; ++row) out_rows[row] = 1u;
    return true;
  }

  // Evaluation points p[0..k-1] of the top k x k Vandermonde block:
  // row 0 = [1, 0, ..., 0] (p[0] = 0);
  // row i (1 <= i < k) = [exp(0), exp(i-1), exp(2*(i-1)), ...] (p[i] = exp[i-1]).
  std::array<uint8_t, kMaxFieldSymbols> p{};
  std::array<uint8_t, kMaxFieldSymbols> c{};
  std::array<uint8_t, kMaxFieldSymbols> b{};
  p[0] = 0u;
  for (size_t i = 1; i < k; ++i) {
    p[i] = gf.exp[i - 1];
  }

  c[k - 1] = p[0];
  for (size_t i = 1; i < k; ++i) {
    const uint8_t p_i = p[i];
    for (size_t j = k - i; j < k - 1; ++j) {
      c[j] ^= gf.mul[p_i][c[j + 1]];
    }
    c[k - 1] ^= p_i;
  }

  constexpr size_t kStackMaxK = 32;
  std::array<uint8_t, kStackMaxK * kStackMaxK> stack_vinv{};
  std::vector<uint8_t> heap_vinv;
  uint8_t* v_inv = stack_vinv.data();
  if (k > kStackMaxK) {
    heap_vinv.assign(k * k, 0u);
    v_inv = heap_vinv.data();
  }

  for (size_t row = 0; row < k; ++row) {
    const uint8_t xx = p[row];
    uint8_t t = 1u;
    b[k - 1] = 1u;
    for (size_t i = k - 1; i-- > 0;) {
      b[i] = c[i + 1] ^ gf.mul[xx][b[i + 1]];
      t = gf.mul[xx][t] ^ b[i];
    }
    const uint8_t inv_t = gf.inv[t];
    for (size_t col = 0; col < k; ++col) {
      v_inv[col * k + row] = gf.mul[inv_t][b[col]];
    }
  }

  std::array<uint8_t, kMaxFieldSymbols> v_bot{};
  for (size_t row = 0; row < r; ++row) {
    const size_t v_row = k - 1 + row;
    for (size_t m = 0; m < k; ++m) {
      v_bot[m] = gf.exp[(v_row * m) % 255u];
    }
    uint8_t* dst = out_rows + row * k;
    for (size_t col = 0; col < k; ++col) {
      uint8_t acc = 0u;
      for (size_t m = 0; m < k; ++m) {
        acc ^= gf.mul[v_bot[m]][v_inv[m * k + col]];
      }
      dst[col] = acc;
    }
  }
  return true;
}

struct OpenFecRsV1Tables {
  std::array<std::array<std::array<uint8_t, kRsV1MaxSources>, kRsV1MaxRepairs>,
             kRsV1MaxSources>
      rows{};

  OpenFecRsV1Tables() {
    const auto& gf = Gf();
    std::array<uint8_t, kRsV1MaxRepairs * kRsV1MaxSources> buf{};
    for (size_t k = 1; k <= kRsV1MaxSources; ++k) {
      BuildOpenFecRepairMatrix(k, kRsV1MaxRepairs, buf.data(), gf);
      for (size_t row = 0; row < kRsV1MaxRepairs; ++row) {
        for (size_t col = 0; col < k; ++col) {
          rows[k - 1][row][col] = buf[row * k + col];
        }
      }
    }
  }
};

inline const OpenFecRsV1Tables& OpenFecRsV1() {
  static const OpenFecRsV1Tables tables;
  return tables;
}

inline uint8_t CauchyCoeff(size_t k, size_t row, size_t col,
                           const Gf256Tables& gf) {
  if (row == 0) return 1u;
  // Row-0-normalized Cauchy matrix over GF(2^8):
  // y_j = j (0 <= j < k), x_i = k + i (0 <= i < r), k + r <= 255.
  // G[i][j] = (x_0 ^ y_j) / (x_i ^ y_j), so G[0][j] == 1 and every square
  // submatrix is non-singular (MDS).
  const uint8_t num = static_cast<uint8_t>(k ^ col);
  const uint8_t den = static_cast<uint8_t>((k + row) ^ col);
  return gf.mul[num][gf.inv[den]];
}

#if MINIRTC_RS_HAS_X86 && !defined(MINIRTC_FEC_FORCE_SCALAR)
inline SimdBackend DetectX86Backend() {
  auto cpuid_call = [](int leaf, int subleaf, uint32_t out[4]) {
#if defined(_MSC_VER)
    int regs[4] = {0, 0, 0, 0};
    __cpuidex(regs, leaf, subleaf);
    for (int i = 0; i < 4; ++i) out[i] = static_cast<uint32_t>(regs[i]);
#elif defined(__GNUC__) || defined(__clang__)
    __cpuid_count(static_cast<unsigned>(leaf), static_cast<unsigned>(subleaf),
                  out[0], out[1], out[2], out[3]);
#else
    (void)leaf;
    (void)subleaf;
    out[0] = out[1] = out[2] = out[3] = 0;
#endif
  };

  uint32_t info[4] = {0, 0, 0, 0};
  cpuid_call(0, 0, info);
  const uint32_t max_leaf = info[0];
  if (max_leaf < 1) return SimdBackend::kScalar;

  cpuid_call(1, 0, info);
  const bool has_ssse3 = (info[2] & (1u << 9)) != 0;
  const bool has_osxsave = (info[2] & (1u << 27)) != 0;
  const bool has_avx = (info[2] & (1u << 28)) != 0;
  if (!has_ssse3) return SimdBackend::kScalar;

  if (has_osxsave && has_avx && max_leaf >= 7) {
    uint64_t xcr0 = 0;
#if defined(_MSC_VER)
    xcr0 = _xgetbv(0);
#elif defined(__GNUC__) || defined(__clang__)
    uint32_t eax = 0;
    uint32_t edx = 0;
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    xcr0 = (static_cast<uint64_t>(edx) << 32) | eax;
#endif
    if ((xcr0 & 0x6u) == 0x6u) {
      uint32_t ext[4] = {0, 0, 0, 0};
      cpuid_call(7, 0, ext);
      if ((ext[1] & (1u << 5)) != 0) {
        return SimdBackend::kAvx2;
      }
    }
  }
  return SimdBackend::kSsse3;
}
#endif

inline SimdBackend ActiveSimdBackend() {
#if defined(MINIRTC_FEC_FORCE_SCALAR)
  return SimdBackend::kScalar;
#elif MINIRTC_RS_HAS_NEON
  return SimdBackend::kNeon;
#elif MINIRTC_RS_HAS_X86
  static const SimdBackend detected = DetectX86Backend();
  return detected;
#else
  return SimdBackend::kScalar;
#endif
}

inline void XorScalar(uint8_t* dst, const uint8_t* src, size_t size) {
  size_t i = 0;
  for (; i + 8 <= size; i += 8) {
    uint64_t a = 0;
    uint64_t b = 0;
    std::memcpy(&a, dst + i, sizeof(a));
    std::memcpy(&b, src + i, sizeof(b));
    a ^= b;
    std::memcpy(dst + i, &a, sizeof(a));
  }
  for (; i < size; ++i) dst[i] ^= src[i];
}

inline void MulAddScalar(uint8_t* dst, const uint8_t* src, size_t size,
                         uint8_t coeff, const Gf256Tables& gf) {
  if (coeff == 0) return;
  if (coeff == 1) {
    XorScalar(dst, src, size);
    return;
  }
  const auto& table = gf.mul[coeff];
  size_t i = 0;
  for (; i + 8 <= size; i += 8) {
    const uint8_t products[8] = {
        table[src[i]],     table[src[i + 1]], table[src[i + 2]],
        table[src[i + 3]], table[src[i + 4]], table[src[i + 5]],
        table[src[i + 6]], table[src[i + 7]]};
    uint64_t v = 0;
    uint64_t p = 0;
    std::memcpy(&v, dst + i, sizeof(v));
    std::memcpy(&p, products, sizeof(p));
    v ^= p;
    std::memcpy(dst + i, &v, sizeof(v));
  }
  for (; i < size; ++i) dst[i] ^= table[src[i]];
}

inline void ScaleScalar(uint8_t* dst, size_t size, uint8_t coeff,
                        const Gf256Tables& gf) {
  if (coeff == 1) return;
  if (coeff == 0) {
    std::memset(dst, 0, size);
    return;
  }
  const auto& table = gf.mul[coeff];
  size_t i = 0;
  for (; i + 8 <= size; i += 8) {
    const uint8_t products[8] = {
        table[dst[i]],     table[dst[i + 1]], table[dst[i + 2]],
        table[dst[i + 3]], table[dst[i + 4]], table[dst[i + 5]],
        table[dst[i + 6]], table[dst[i + 7]]};
    std::memcpy(dst + i, products, sizeof(products));
  }
  for (; i < size; ++i) dst[i] = table[dst[i]];
}

#if MINIRTC_RS_HAS_NEON
inline void MulAddNeon(uint8_t* dst, const uint8_t* src, size_t size,
                       uint8_t coeff, const Gf256Tables& gf) {
  if (coeff == 0) return;
  size_t i = 0;
  if (coeff == 1) {
    for (; i + 32 <= size; i += 32) {
      vst1q_u8(dst + i, veorq_u8(vld1q_u8(dst + i), vld1q_u8(src + i)));
      vst1q_u8(dst + i + 16,
               veorq_u8(vld1q_u8(dst + i + 16), vld1q_u8(src + i + 16)));
    }
    for (; i + 16 <= size; i += 16) {
      vst1q_u8(dst + i, veorq_u8(vld1q_u8(dst + i), vld1q_u8(src + i)));
    }
    if (i < size) XorScalar(dst + i, src + i, size - i);
    return;
  }
  const uint8x16_t low = vld1q_u8(gf.low[coeff].data());
  const uint8x16_t high = vld1q_u8(gf.high[coeff].data());
  const uint8x16_t mask = vdupq_n_u8(0x0fu);
  for (; i + 32 <= size; i += 32) {
    const uint8x16_t v0 = vld1q_u8(src + i);
    const uint8x16_t v1 = vld1q_u8(src + i + 16);
    const uint8x16_t p0 = veorq_u8(vqtbl1q_u8(low, vandq_u8(v0, mask)),
                                   vqtbl1q_u8(high, vshrq_n_u8(v0, 4)));
    const uint8x16_t p1 = veorq_u8(vqtbl1q_u8(low, vandq_u8(v1, mask)),
                                   vqtbl1q_u8(high, vshrq_n_u8(v1, 4)));
    vst1q_u8(dst + i, veorq_u8(vld1q_u8(dst + i), p0));
    vst1q_u8(dst + i + 16, veorq_u8(vld1q_u8(dst + i + 16), p1));
  }
  for (; i + 16 <= size; i += 16) {
    const uint8x16_t v = vld1q_u8(src + i);
    const uint8x16_t p = veorq_u8(vqtbl1q_u8(low, vandq_u8(v, mask)),
                                  vqtbl1q_u8(high, vshrq_n_u8(v, 4)));
    vst1q_u8(dst + i, veorq_u8(vld1q_u8(dst + i), p));
  }
  if (i < size) MulAddScalar(dst + i, src + i, size - i, coeff, gf);
}

inline void ScaleNeon(uint8_t* dst, size_t size, uint8_t coeff,
                      const Gf256Tables& gf) {
  if (coeff == 1) return;
  if (coeff == 0) {
    std::memset(dst, 0, size);
    return;
  }
  size_t i = 0;
  const uint8x16_t low = vld1q_u8(gf.low[coeff].data());
  const uint8x16_t high = vld1q_u8(gf.high[coeff].data());
  const uint8x16_t mask = vdupq_n_u8(0x0fu);
  for (; i + 32 <= size; i += 32) {
    const uint8x16_t v0 = vld1q_u8(dst + i);
    const uint8x16_t v1 = vld1q_u8(dst + i + 16);
    vst1q_u8(dst + i, veorq_u8(vqtbl1q_u8(low, vandq_u8(v0, mask)),
                               vqtbl1q_u8(high, vshrq_n_u8(v0, 4))));
    vst1q_u8(dst + i + 16, veorq_u8(vqtbl1q_u8(low, vandq_u8(v1, mask)),
                                    vqtbl1q_u8(high, vshrq_n_u8(v1, 4))));
  }
  for (; i + 16 <= size; i += 16) {
    const uint8x16_t v = vld1q_u8(dst + i);
    vst1q_u8(dst + i, veorq_u8(vqtbl1q_u8(low, vandq_u8(v, mask)),
                               vqtbl1q_u8(high, vshrq_n_u8(v, 4))));
  }
  if (i < size) ScaleScalar(dst + i, size - i, coeff, gf);
}
#endif

#if MINIRTC_RS_HAS_X86
#if defined(__GNUC__) || defined(__clang__)
#define MINIRTC_RS_TARGET_SSSE3 __attribute__((target("ssse3")))
#define MINIRTC_RS_TARGET_AVX2 __attribute__((target("avx2")))
#else
#define MINIRTC_RS_TARGET_SSSE3
#define MINIRTC_RS_TARGET_AVX2
#endif

MINIRTC_RS_TARGET_SSSE3
inline void MulAddSsse3(uint8_t* dst, const uint8_t* src, size_t size,
                        uint8_t coeff, const Gf256Tables& gf) {
  if (coeff == 0) return;
  size_t i = 0;
  if (coeff == 1) {
    for (; i + 16 <= size; i += 16) {
      const __m128i d =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst + i));
      const __m128i s =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_xor_si128(d, s));
    }
    if (i < size) XorScalar(dst + i, src + i, size - i);
    return;
  }
  const __m128i low = _mm_load_si128(
      reinterpret_cast<const __m128i*>(gf.low[coeff].data()));
  const __m128i high = _mm_load_si128(
      reinterpret_cast<const __m128i*>(gf.high[coeff].data()));
  const __m128i mask = _mm_set1_epi8(0x0f);
  for (; i + 16 <= size; i += 16) {
    const __m128i v =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
    const __m128i lo = _mm_and_si128(v, mask);
    const __m128i hi = _mm_and_si128(_mm_srli_epi16(v, 4), mask);
    const __m128i p =
        _mm_xor_si128(_mm_shuffle_epi8(low, lo), _mm_shuffle_epi8(high, hi));
    const __m128i d =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst + i));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_xor_si128(d, p));
  }
  if (i < size) MulAddScalar(dst + i, src + i, size - i, coeff, gf);
}

MINIRTC_RS_TARGET_SSSE3
inline void ScaleSsse3(uint8_t* dst, size_t size, uint8_t coeff,
                       const Gf256Tables& gf) {
  if (coeff == 1) return;
  if (coeff == 0) {
    std::memset(dst, 0, size);
    return;
  }
  size_t i = 0;
  const __m128i low = _mm_load_si128(
      reinterpret_cast<const __m128i*>(gf.low[coeff].data()));
  const __m128i high = _mm_load_si128(
      reinterpret_cast<const __m128i*>(gf.high[coeff].data()));
  const __m128i mask = _mm_set1_epi8(0x0f);
  for (; i + 16 <= size; i += 16) {
    const __m128i v =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst + i));
    const __m128i lo = _mm_and_si128(v, mask);
    const __m128i hi = _mm_and_si128(_mm_srli_epi16(v, 4), mask);
    const __m128i p =
        _mm_xor_si128(_mm_shuffle_epi8(low, lo), _mm_shuffle_epi8(high, hi));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), p);
  }
  if (i < size) ScaleScalar(dst + i, size - i, coeff, gf);
}

MINIRTC_RS_TARGET_AVX2
inline void MulAddAvx2(uint8_t* dst, const uint8_t* src, size_t size,
                       uint8_t coeff, const Gf256Tables& gf) {
  if (coeff == 0) return;
  size_t i = 0;
  if (coeff == 1) {
    for (; i + 32 <= size; i += 32) {
      const __m256i d =
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + i));
      const __m256i s =
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),
                          _mm256_xor_si256(d, s));
    }
    if (i < size) MulAddSsse3(dst + i, src + i, size - i, coeff, gf);
    return;
  }
  const __m256i low = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(gf.low[coeff].data())));
  const __m256i high = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(gf.high[coeff].data())));
  const __m256i mask = _mm256_set1_epi8(0x0f);
  for (; i + 32 <= size; i += 32) {
    const __m256i v =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
    const __m256i lo = _mm256_and_si256(v, mask);
    const __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), mask);
    const __m256i p = _mm256_xor_si256(_mm256_shuffle_epi8(low, lo),
                                       _mm256_shuffle_epi8(high, hi));
    const __m256i d =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + i));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),
                        _mm256_xor_si256(d, p));
  }
  if (i < size) MulAddSsse3(dst + i, src + i, size - i, coeff, gf);
}

MINIRTC_RS_TARGET_AVX2
inline void ScaleAvx2(uint8_t* dst, size_t size, uint8_t coeff,
                      const Gf256Tables& gf) {
  if (coeff == 1) return;
  if (coeff == 0) {
    std::memset(dst, 0, size);
    return;
  }
  size_t i = 0;
  const __m256i low = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(gf.low[coeff].data())));
  const __m256i high = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(gf.high[coeff].data())));
  const __m256i mask = _mm256_set1_epi8(0x0f);
  for (; i + 32 <= size; i += 32) {
    const __m256i v =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + i));
    const __m256i lo = _mm256_and_si256(v, mask);
    const __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), mask);
    const __m256i p = _mm256_xor_si256(_mm256_shuffle_epi8(low, lo),
                                       _mm256_shuffle_epi8(high, hi));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), p);
  }
  if (i < size) ScaleSsse3(dst + i, size - i, coeff, gf);
}
#endif

inline void MulAdd(uint8_t* dst, const uint8_t* src, size_t size, uint8_t coeff,
                   SimdBackend backend = ActiveSimdBackend()) {
  const auto& gf = Gf();
  switch (backend) {
#if MINIRTC_RS_HAS_NEON
    case SimdBackend::kNeon:
      MulAddNeon(dst, src, size, coeff, gf);
      return;
#endif
#if MINIRTC_RS_HAS_X86
    case SimdBackend::kAvx2:
      MulAddAvx2(dst, src, size, coeff, gf);
      return;
    case SimdBackend::kSsse3:
      MulAddSsse3(dst, src, size, coeff, gf);
      return;
#endif
    case SimdBackend::kScalar:
    default:
      MulAddScalar(dst, src, size, coeff, gf);
      return;
  }
}

inline void Scale(uint8_t* dst, size_t size, uint8_t coeff,
                  SimdBackend backend = ActiveSimdBackend()) {
  const auto& gf = Gf();
  switch (backend) {
#if MINIRTC_RS_HAS_NEON
    case SimdBackend::kNeon:
      ScaleNeon(dst, size, coeff, gf);
      return;
#endif
#if MINIRTC_RS_HAS_X86
    case SimdBackend::kAvx2:
      ScaleAvx2(dst, size, coeff, gf);
      return;
    case SimdBackend::kSsse3:
      ScaleSsse3(dst, size, coeff, gf);
      return;
#endif
    case SimdBackend::kScalar:
    default:
      ScaleScalar(dst, size, coeff, gf);
      return;
  }
}

inline bool SupportsLockFreeRs(size_t k, size_t r) {
  return k > 0 && k <= kMaxFieldSymbols && r <= kMaxFieldSymbols - k;
}

inline bool EncodeWithBackend(
    const std::vector<std::vector<uint8_t>>& sources, size_t repair_count,
    std::vector<std::vector<uint8_t>>* repairs, SimdBackend backend,
    MatrixType matrix_type = MatrixType::kOpenFecVandermonde) {
  if (!repairs || repairs == &sources) return false;
  const size_t k = sources.size();
  if (!SupportsLockFreeRs(k, repair_count)) {
    repairs->clear();
    return false;
  }
  const size_t size = sources.front().size();
  if (size == 0) {
    repairs->clear();
    return false;
  }
  for (const auto& src : sources) {
    if (src.size() != size) {
      repairs->clear();
      return false;
    }
  }
  if (repair_count == 0) {
    repairs->clear();
    return true;
  }

  const auto& gf = Gf();
  const bool use_openfec = (matrix_type == MatrixType::kOpenFecVandermonde);
  const bool use_rsv1_cache =
      use_openfec && k <= kRsV1MaxSources && repair_count <= kRsV1MaxRepairs;
  std::array<uint8_t, 2048> stack_openfec{};
  std::vector<uint8_t> heap_openfec;
  const uint8_t* openfec_mat = nullptr;
  if (use_openfec && !use_rsv1_cache) {
    uint8_t* dst_mat = stack_openfec.data();
    if (repair_count * k > stack_openfec.size()) {
      heap_openfec.assign(repair_count * k, 0u);
      dst_mat = heap_openfec.data();
    }
    if (!BuildOpenFecRepairMatrix(k, repair_count, dst_mat, gf)) {
      repairs->clear();
      return false;
    }
    openfec_mat = dst_mat;
  }

  auto coeff_at = [&](size_t row, size_t col) -> uint8_t {
    if (!use_openfec) return CauchyCoeff(k, row, col, gf);
    if (use_rsv1_cache) return OpenFecRsV1().rows[k - 1][row][col];
    return openfec_mat[row * k + col];
  };

  repairs->resize(repair_count);
  for (size_t row = 0; row < repair_count; ++row) {
    auto& out = (*repairs)[row];
    out.resize(size);
    const uint8_t c0 = coeff_at(row, 0);
    if (c0 == 0u) {
      std::memset(out.data(), 0, size);
    } else {
      std::memcpy(out.data(), sources[0].data(), size);
      if (c0 != 1u) {
        Scale(out.data(), size, c0, backend);
      }
    }
    for (size_t col = 1; col < k; ++col) {
      const uint8_t c = coeff_at(row, col);
      if (c != 0u) {
        MulAdd(out.data(), sources[col].data(), size, c, backend);
      }
    }
  }
  return true;
}

inline bool Encode(const std::vector<std::vector<uint8_t>>& sources,
                   size_t repair_count,
                   std::vector<std::vector<uint8_t>>* repairs,
                   MatrixType matrix_type = MatrixType::kOpenFecVandermonde) {
  return EncodeWithBackend(sources, repair_count, repairs, ActiveSimdBackend(),
                           matrix_type);
}

inline bool DecodeWithBackend(
    size_t k, size_t r, size_t size, const std::vector<bool>& seen,
    std::vector<std::vector<uint8_t>>* symbols, SimdBackend backend,
    MatrixType matrix_type = MatrixType::kOpenFecVandermonde) {
  if (!symbols || !SupportsLockFreeRs(k, r) || size == 0 ||
      seen.size() < k + r || symbols->size() < k + r) {
    return false;
  }

  // Stack-allocated index buffers up to kMaxFieldSymbols (zero heap allocs on
  // the index path). Solve only the m x m missing-source subsystem (m <= r).
  std::array<size_t, kMaxFieldSymbols> missing{};
  std::array<size_t, kMaxFieldSymbols> repair_ids{};
  size_t m = 0;
  for (size_t i = 0; i < k; ++i) {
    if (seen[i]) continue;
    if (m >= r) return false;
    missing[m++] = i;
  }
  if (m == 0) return true;

  size_t avail_repairs = 0;
  for (size_t i = 0; i < r && avail_repairs < m; ++i) {
    if (seen[k + i]) repair_ids[avail_repairs++] = i;
  }
  if (avail_repairs < m) return false;

  for (size_t i = 0; i < k + r; ++i) {
    if (seen[i] && (*symbols)[i].size() != size) return false;
  }
  for (size_t i = 0; i < m; ++i) {
    (*symbols)[missing[i]].resize(size);
  }

  const auto& gf = Gf();
  const bool use_openfec = (matrix_type == MatrixType::kOpenFecVandermonde);
  const bool use_rsv1_cache =
      use_openfec && k <= kRsV1MaxSources && r <= kRsV1MaxRepairs;
  std::array<uint8_t, 2048> stack_openfec{};
  std::vector<uint8_t> heap_openfec;
  const uint8_t* openfec_mat = nullptr;
  if (use_openfec && !use_rsv1_cache) {
    uint8_t* dst_mat = stack_openfec.data();
    if (r * k > stack_openfec.size()) {
      heap_openfec.assign(r * k, 0u);
      dst_mat = heap_openfec.data();
    }
    if (!BuildOpenFecRepairMatrix(k, r, dst_mat, gf)) {
      return false;
    }
    openfec_mat = dst_mat;
  }

  auto coeff_at = [&](size_t row, size_t col) -> uint8_t {
    if (!use_openfec) return CauchyCoeff(k, row, col, gf);
    if (use_rsv1_cache) return OpenFecRsV1().rows[k - 1][row][col];
    return openfec_mat[row * k + col];
  };

  // Build m x m reduced system A * X_missing = B, where
  // B[row] = repair[repair_ids[row]] ^ sum_{col in seen_sources} G[row][col] * src[col].
  // Store A as a flat stack/vector matrix. For typical m <= 64, avoid heap alloc.
  std::array<uint8_t, kMaxFastRepairs * kMaxFastRepairs> stack_matrix{};
  std::vector<uint8_t> heap_matrix;
  uint8_t* matrix = stack_matrix.data();
  if (m > kMaxFastRepairs) {
    heap_matrix.assign(m * m, 0);
    matrix = heap_matrix.data();
  }

  for (size_t row = 0; row < m; ++row) {
    const size_t repair_row = repair_ids[row];
    auto& rhs = (*symbols)[missing[row]];
    std::memcpy(rhs.data(), (*symbols)[k + repair_row].data(), size);
    for (size_t col = 0; col < k; ++col) {
      if (!seen[col]) continue;
      const uint8_t c = coeff_at(repair_row, col);
      if (c != 0u) {
        MulAdd(rhs.data(), (*symbols)[col].data(), size, c, backend);
      }
    }
    uint8_t* a_row = matrix + row * m;
    for (size_t col = 0; col < m; ++col) {
      a_row[col] = coeff_at(repair_row, missing[col]);
    }
  }

  // Gauss-Jordan elimination over GF(2^8). Both OpenFEC systematic Vandermonde
  // and Cauchy generator matrices are MDS, so every m x m submatrix is invertible.
  for (size_t col = 0; col < m; ++col) {
    size_t pivot = col;
    while (pivot < m && matrix[pivot * m + col] == 0) ++pivot;
    if (pivot == m) return false;
    if (pivot != col) {
      for (size_t j = col; j < m; ++j) {
        std::swap(matrix[pivot * m + j], matrix[col * m + j]);
      }
      std::swap((*symbols)[missing[pivot]], (*symbols)[missing[col]]);
    }

    const uint8_t diag = matrix[col * m + col];
    if (diag != 1u) {
      const uint8_t inv_diag = gf.inv[diag];
      uint8_t* p_row = matrix + col * m;
      for (size_t j = col; j < m; ++j) {
        p_row[j] = gf.mul[inv_diag][p_row[j]];
      }
      Scale((*symbols)[missing[col]].data(), size, inv_diag, backend);
    }

    const uint8_t* p_row = matrix + col * m;
    const uint8_t* p_sym = (*symbols)[missing[col]].data();
    for (size_t row = 0; row < m; ++row) {
      if (row == col) continue;
      uint8_t* r_row = matrix + row * m;
      const uint8_t factor = r_row[col];
      if (factor == 0) continue;
      r_row[col] = 0;
      for (size_t j = col + 1; j < m; ++j) {
        r_row[j] ^= gf.mul[factor][p_row[j]];
      }
      MulAdd((*symbols)[missing[row]].data(), p_sym, size, factor, backend);
    }
  }
  return true;
}

inline bool Decode(size_t k, size_t r, size_t size,
                   const std::vector<bool>& seen,
                   std::vector<std::vector<uint8_t>>* symbols,
                   MatrixType matrix_type = MatrixType::kOpenFecVandermonde) {
  return DecodeWithBackend(k, r, size, seen, symbols, ActiveSimdBackend(),
                           matrix_type);
}

}  // namespace rs_simd
}  // namespace minirtc

#endif
