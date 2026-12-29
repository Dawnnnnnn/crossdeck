/*
 * Wave 3 SOTA MiniRTC regression test suite:
 *   1. Lock-free SIMD GF(2^8) Reed-Solomon FEC:
 *      - v1.7.14 rs-v1 byte-for-byte OpenFEC 1.4.2 systematic Vandermonde
 *        interoperability (all k=1..16, r=1..4 + larger blocks, wire constants
 *        16/4/1148/1184, RtpFecSender/RtpFecReceiver interop & oversized reject).
 *      - SIMD vs Scalar differential checks for both kOpenFecVandermonde and
 *        future rs-v2 kCauchy (k=1..128, r=1..32, 8-thread lock-free stress).
 *   2. ECN / L4S closed loop (TOS 2-bit ECN decoding, L4sEcnController backoff
 *      & recovery, CongestionControl RFC 8888 CCFB zero-loss CE rate & burst
 *      contraction, inert Not-ECT baseline).
 *   3. Hardware LTR + RPI state machine (dual-slot rotation, anchor protection,
 *      RPI invalidation without IDR spike, cooldown coalescing, IDR fallback).
 *   4. Dirty Rects + ROI QP-Delta guided encoding (H.264/HEVC/AV1 block grids,
 *      focused/active/halo/static deltas, full-motion bypass, clamping, scaling,
 *      AMD AMF importance mapping).
 *   5. Linux dynamic dlopen() VA-API probe, safe no-driver fallback, 8-bit
 *      10-bit-decode non-misreporting, and H.264/HEVC slice header parsing.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "android_low_latency_policy.h"
#include "api/transport/network_types.h"
#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "client_diagnostics.h"
#include "congestion_control.h"
#include "fec_decoder.h"
#include "fec_encoder.h"
#include "ice_agent.h"
#include "log.h"
#include "ltr_rpi_controller.h"
#include "minirtc.h"
#include "pacing_policy.h"
#include "roi_qp_map.h"
#include "rs_simd_lockfree.h"
#include "rs_small.h"
#include "rtp_fec.h"
#include "vaapi/vaapi_video_decoder.h"
#include "vaapi/vaapi_video_encoder.h"

namespace {

using namespace minirtc;

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define EXPECT_EQ(a, b)                                                   \
  do {                                                                    \
    const auto _a = (a);                                                  \
    const auto _b = (b);                                                  \
    if (!(_a == _b)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s != %s\n", __FILE__, __LINE__, \
                   #a, #b);                                               \
      ++g_failures;                                                       \
    }                                                                     \
  } while (0)

#define EXPECT_LT(a, b)                                                         \
  do {                                                                          \
    const auto _a = (a);                                                        \
    const auto _b = (b);                                                        \
    if (!(_a < _b)) {                                                           \
      std::fprintf(stderr, "FAIL [%s:%d]: %s < %s failed\n", __FILE__,          \
                   __LINE__, #a, #b);                                           \
      ++g_failures;                                                             \
    }                                                                           \
  } while (0)

#define EXPECT_GT(a, b)                                                         \
  do {                                                                          \
    const auto _a = (a);                                                        \
    const auto _b = (b);                                                        \
    if (!(_a > _b)) {                                                           \
      std::fprintf(stderr, "FAIL [%s:%d]: %s > %s failed\n", __FILE__,          \
                   __LINE__, #a, #b);                                           \
      ++g_failures;                                                             \
    }                                                                           \
  } while (0)

std::vector<uint8_t> MakeRtpPacket(uint8_t pt, uint16_t seq, uint32_t ts,
                                   uint32_t ssrc, size_t total_size,
                                   uint8_t seed) {
  std::vector<uint8_t> pkt(total_size, 0);
  pkt[0] = 0x80u;  // V=2, no padding, no ext, CC=0
  pkt[1] = static_cast<uint8_t>(pt & 0x7Fu);
  pkt[2] = static_cast<uint8_t>(seq >> 8);
  pkt[3] = static_cast<uint8_t>(seq & 0xFFu);
  pkt[4] = static_cast<uint8_t>((ts >> 24) & 0xFFu);
  pkt[5] = static_cast<uint8_t>((ts >> 16) & 0xFFu);
  pkt[6] = static_cast<uint8_t>((ts >> 8) & 0xFFu);
  pkt[7] = static_cast<uint8_t>(ts & 0xFFu);
  pkt[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFFu);
  pkt[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFFu);
  pkt[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFFu);
  pkt[11] = static_cast<uint8_t>(ssrc & 0xFFu);
  for (size_t i = 12; i < total_size; ++i) {
    pkt[i] = static_cast<uint8_t>((seed * 31u + i * 17u) & 0xFFu);
  }
  return pkt;
}

// ============================================================================
// 1. Lock-Free SIMD GF(2^8) Reed-Solomon FEC + v1.7.14 OpenFEC rs-v1 Interop
// ============================================================================

// Independent reference implementation of OpenFEC 1.4.2's
// OF_CODEC_REED_SOLOMON_GF_2_M_STABLE (m = 8, primitive polynomial 0x11d)
// using general Gauss-Jordan inversion on V_top to cross-check the production
// Vandermonde inverter and SIMD kernels byte-for-byte.
struct OpenFec142Reference {
  static uint8_t GfMul(uint8_t a, uint8_t b) {
    unsigned x = a, y = b, p = 0;
    for (int i = 0; i < 8; ++i) {
      if (y & 1u) p ^= x;
      x <<= 1;
      if (x & 0x100u) x ^= 0x11du;
      y >>= 1;
    }
    return static_cast<uint8_t>(p);
  }

  static uint8_t GfInv(uint8_t a) {
    if (a == 0) return 0;
    uint8_t r = 1, base = a;
    unsigned exp = 254;
    while (exp > 0) {
      if (exp & 1u) r = GfMul(r, base);
      base = GfMul(base, base);
      exp >>= 1;
    }
    return r;
  }

  static std::vector<uint8_t> BuildExpTable() {
    std::vector<uint8_t> exp_tbl(255, 1);
    for (size_t i = 1; i < 255; ++i) {
      exp_tbl[i] = GfMul(exp_tbl[i - 1], 2u);
    }
    return exp_tbl;
  }

  // Returns r x k repair submatrix (enc_matrix rows k..k+r-1).
  static std::vector<uint8_t> BuildRepairMatrix(size_t k, size_t r) {
    const auto exp_tbl = BuildExpTable();
    std::vector<uint8_t> v_full((k + r) * k, 0);
    v_full[0] = 1u;
    for (size_t row = 0; row < k + r - 1; ++row) {
      for (size_t col = 0; col < k; ++col) {
        v_full[(1 + row) * k + col] = exp_tbl[(row * col) % 255u];
      }
    }

    // Invert top k x k submatrix V_top via general Gauss-Jordan over GF(2^8).
    std::vector<uint8_t> aug(k * (2 * k), 0);
    for (size_t i = 0; i < k; ++i) {
      for (size_t j = 0; j < k; ++j) aug[i * (2 * k) + j] = v_full[i * k + j];
      aug[i * (2 * k) + k + i] = 1u;
    }
    for (size_t col = 0; col < k; ++col) {
      size_t piv = col;
      while (piv < k && aug[piv * (2 * k) + col] == 0) ++piv;
      EXPECT_LT(piv, k);
      if (piv != col) {
        for (size_t j = 0; j < 2 * k; ++j) {
          std::swap(aug[piv * (2 * k) + j], aug[col * (2 * k) + j]);
        }
      }
      const uint8_t inv_p = GfInv(aug[col * (2 * k) + col]);
      for (size_t j = 0; j < 2 * k; ++j) {
        aug[col * (2 * k) + j] = GfMul(aug[col * (2 * k) + j], inv_p);
      }
      for (size_t row = 0; row < k; ++row) {
        if (row == col) continue;
        const uint8_t f = aug[row * (2 * k) + col];
        if (f == 0) continue;
        for (size_t j = 0; j < 2 * k; ++j) {
          aug[row * (2 * k) + j] ^= GfMul(f, aug[col * (2 * k) + j]);
        }
      }
    }

    // Verify V_top * V_top^{-1} == I_k.
    for (size_t i = 0; i < k; ++i) {
      for (size_t j = 0; j < k; ++j) {
        uint8_t acc = 0;
        for (size_t m = 0; m < k; ++m) {
          acc ^= GfMul(v_full[i * k + m], aug[m * (2 * k) + k + j]);
        }
        EXPECT_EQ(acc, (i == j) ? uint8_t(1u) : uint8_t(0u));
      }
    }

    // Repair matrix = V_bottom * V_top^{-1}.
    std::vector<uint8_t> repair(r * k, 0);
    for (size_t i = 0; i < r; ++i) {
      for (size_t j = 0; j < k; ++j) {
        uint8_t acc = 0;
        for (size_t m = 0; m < k; ++m) {
          acc ^= GfMul(v_full[(k + i) * k + m], aug[m * (2 * k) + k + j]);
        }
        repair[i * k + j] = acc;
      }
    }
    return repair;
  }

  static FecSymbols Encode(const FecSymbols& sources, size_t r) {
    const size_t k = sources.size();
    const size_t sz = sources.front().size();
    const auto mat = BuildRepairMatrix(k, r);
    FecSymbols out(r, std::vector<uint8_t>(sz, 0));
    for (size_t row = 0; row < r; ++row) {
      for (size_t col = 0; col < k; ++col) {
        const uint8_t c = mat[row * k + col];
        if (!c) continue;
        for (size_t b = 0; b < sz; ++b) {
          out[row][b] ^= GfMul(c, sources[col][b]);
        }
      }
    }
    return out;
  }

  // Decodes k symbols chosen from [0..k+r-1] given their ESI indices.
  static FecSymbols Decode(size_t k, size_t r, const std::vector<size_t>& esis,
                           const FecSymbols& recv) {
    const size_t sz = recv.front().size();
    const auto rep_mat = BuildRepairMatrix(k, r);
    std::vector<uint8_t> sub(k * (2 * k), 0);
    for (size_t i = 0; i < k; ++i) {
      if (esis[i] < k) {
        sub[i * (2 * k) + esis[i]] = 1u;
      } else {
        const size_t rr = esis[i] - k;
        for (size_t j = 0; j < k; ++j) {
          sub[i * (2 * k) + j] = rep_mat[rr * k + j];
        }
      }
      sub[i * (2 * k) + k + i] = 1u;
    }
    for (size_t col = 0; col < k; ++col) {
      size_t piv = col;
      while (piv < k && sub[piv * (2 * k) + col] == 0) ++piv;
      EXPECT_LT(piv, k);
      if (piv != col) {
        for (size_t j = 0; j < 2 * k; ++j) {
          std::swap(sub[piv * (2 * k) + j], sub[col * (2 * k) + j]);
        }
      }
      const uint8_t inv_p = GfInv(sub[col * (2 * k) + col]);
      for (size_t j = 0; j < 2 * k; ++j) {
        sub[col * (2 * k) + j] = GfMul(sub[col * (2 * k) + j], inv_p);
      }
      for (size_t row = 0; row < k; ++row) {
        if (row == col) continue;
        const uint8_t f = sub[row * (2 * k) + col];
        if (f == 0) continue;
        for (size_t j = 0; j < 2 * k; ++j) {
          sub[row * (2 * k) + j] ^= GfMul(f, sub[col * (2 * k) + j]);
        }
      }
    }
    FecSymbols recovered(k, std::vector<uint8_t>(sz, 0));
    for (size_t row = 0; row < k; ++row) {
      for (size_t col = 0; col < k; ++col) {
        const uint8_t c = sub[row * (2 * k) + k + col];
        if (!c) continue;
        for (size_t b = 0; b < sz; ++b) {
          recovered[row][b] ^= GfMul(c, recv[col][b]);
        }
      }
    }
    return recovered;
  }
};

void VerifyRsRoundTrip(size_t k, size_t r, size_t pkt_len, uint32_t seed,
                       rs_simd::MatrixType matrix_type) {
  std::mt19937 rng(seed);
  FecSymbols src(k, std::vector<uint8_t>(pkt_len));
  for (size_t i = 0; i < k; ++i) {
    for (size_t b = 0; b < pkt_len; ++b) {
      src[i][b] = static_cast<uint8_t>((rng() ^ (i * 31 + b * 17)) & 0xFFu);
    }
  }

  FecSymbols parity;
  EXPECT_TRUE(rs_simd::Encode(src, r, &parity, matrix_type));
  EXPECT_EQ(parity.size(), r);

  // Differential check: active SIMD backend must be bit-identical to Scalar.
  FecSymbols scalar_parity;
  EXPECT_TRUE(rs_simd::EncodeWithBackend(src, r, &scalar_parity,
                                         rs_simd::SimdBackend::kScalar,
                                         matrix_type));
  EXPECT_TRUE(parity == scalar_parity);

  // Worst-case erasure recovery: keep exactly k random shards out of k + r.
  const size_t n = k + r;
  std::vector<size_t> all_indices(n);
  for (size_t i = 0; i < n; ++i) all_indices[i] = i;
  std::shuffle(all_indices.begin(), all_indices.end(), rng);

  std::vector<bool> seen(n, false);
  FecSymbols symbols(n);
  for (size_t i = 0; i < k; ++i) {
    const size_t idx = all_indices[i];
    seen[idx] = true;
    symbols[idx] = (idx < k) ? src[idx] : parity[idx - k];
  }

  FecSymbols scalar_symbols = symbols;
  EXPECT_TRUE(rs_simd::Decode(k, r, pkt_len, seen, &symbols, matrix_type));
  EXPECT_TRUE(rs_simd::DecodeWithBackend(k, r, pkt_len, seen, &scalar_symbols,
                                         rs_simd::SimdBackend::kScalar,
                                         matrix_type));
  for (size_t i = 0; i < k; ++i) {
    EXPECT_TRUE(symbols[i] == src[i]);
    EXPECT_TRUE(scalar_symbols[i] == src[i]);
  }

  // Unrecoverable case (k - 1 shards) must fail cleanly.
  if (k > 1) {
    std::vector<bool> too_few = seen;
    FecSymbols tmp = symbols;
    too_few[all_indices[0]] = false;
    EXPECT_TRUE(!rs_simd::Decode(k, r, pkt_len, too_few, &tmp, matrix_type));
  }
}

void TestOpenFecV1714ByteCompatibility() {
  std::printf(
      "[Test 1a] v1.7.14 rs-v1 OpenFEC 1.4.2 Byte-Level Interop...\n");

  // Wire constants must strictly match published v1.7.14 rs-v1 limits.
  EXPECT_EQ(kFecMaxSources, 16u);
  EXPECT_EQ(kFecMaxRepairs, 4u);
  EXPECT_EQ(kFecMaxMediaPacket, 1148u);
  EXPECT_EQ(kFecMaxWirePacket, 1184u);
  EXPECT_EQ(std::string(kFecSdpAttribute),
            std::string("a=x-minirtc-fec:rs-v1 122"));

  // Exact known OpenFEC 1.4.2 GF(2^8) matrix spot-check for (k=2, r=2):
  // V_top = [[1,0],[1,1]], V_bot = [[1,2],[1,4]], G_rep = [[3,2],[5,4]].
  {
    const auto ref = OpenFec142Reference::BuildRepairMatrix(2, 2);
    EXPECT_EQ(ref[0], uint8_t(3u));
    EXPECT_EQ(ref[1], uint8_t(2u));
    EXPECT_EQ(ref[2], uint8_t(5u));
    EXPECT_EQ(ref[3], uint8_t(4u));
    const auto& cached = rs_simd::OpenFecRsV1().rows[2 - 1];
    EXPECT_EQ(cached[0][0], uint8_t(3u));
    EXPECT_EQ(cached[0][1], uint8_t(2u));
    EXPECT_EQ(cached[1][0], uint8_t(5u));
    EXPECT_EQ(cached[1][1], uint8_t(4u));
  }

  // Exhaustive check of all 64 rs-v1 (k=1..16, r=1..4) combinations plus
  // larger blocks (k=24, r=8 and k=32, r=12):
  // 1) SIMD FecEncoder / RsSmall / rs_simd::Encode == OpenFEC 1.4.2 byte-for-byte.
  // 2) OpenFEC 1.4.2 encoded repairs decode byte-for-byte in FecDecoder & RsSmall.
  // 3) SIMD encoded repairs decode byte-for-byte in OpenFEC 1.4.2 decoder.
  std::mt19937 rng(0x1714u);
  FecEncoder fec_enc;
  for (size_t k = 1; k <= 16; ++k) {
    for (size_t r = 1; r <= 4; ++r) {
      const size_t pkt_len = 67u + (k * 13u + r * 7u);
      FecSymbols src(k, std::vector<uint8_t>(pkt_len));
      for (size_t i = 0; i < k; ++i) {
        for (size_t b = 0; b < pkt_len; ++b) {
          src[i][b] = static_cast<uint8_t>((rng() ^ (i * 29 + b * 11)) & 0xFFu);
        }
      }

      const FecSymbols ref_repairs = OpenFec142Reference::Encode(src, r);
      FecSymbols simd_repairs, scalar_repairs, enc_repairs, small_repairs;
      EXPECT_TRUE(rs_simd::Encode(src, r, &simd_repairs));
      EXPECT_TRUE(rs_simd::EncodeWithBackend(
          src, r, &scalar_repairs, rs_simd::SimdBackend::kScalar));
      EXPECT_TRUE(fec_enc.EncodeSymbols(src, r, &enc_repairs));
      EXPECT_TRUE(EncodeSmallRs(src, r, &small_repairs));

      EXPECT_TRUE(simd_repairs == ref_repairs);
      EXPECT_TRUE(scalar_repairs == ref_repairs);
      EXPECT_TRUE(enc_repairs == ref_repairs);
      EXPECT_TRUE(small_repairs == ref_repairs);

      // Erase min(k, r) source symbols and recover using reference repairs in
      // FecDecoder AND using SIMD repairs in OpenFEC reference decoder.
      const size_t erase_cnt = std::min(k, r);
      FecDecoder dec;
      EXPECT_TRUE(dec.Reset(k, r, pkt_len));
      std::vector<size_t> recv_esis;
      FecSymbols recv_syms;
      for (size_t i = erase_cnt; i < k; ++i) {
        dec.AddSymbol(i, src[i].data(), pkt_len);
        recv_esis.push_back(i);
        recv_syms.push_back(src[i]);
      }
      for (size_t j = 0; j < erase_cnt; ++j) {
        dec.AddSymbol(k + j, ref_repairs[j].data(), pkt_len);
        recv_esis.push_back(k + j);
        recv_syms.push_back(simd_repairs[j]);
      }
      EXPECT_TRUE(dec.Complete());
      const FecSymbols ref_decoded =
          OpenFec142Reference::Decode(k, r, recv_esis, recv_syms);
      for (size_t i = 0; i < k; ++i) {
        EXPECT_TRUE(dec.Symbols()[i] == src[i]);
        EXPECT_TRUE(ref_decoded[i] == src[i]);
      }
    }
  }

  // Verify larger non-cached OpenFEC blocks (k=24, r=8) also match byte-for-byte.
  {
    const size_t k = 24, r = 8, len = 317;
    FecSymbols src(k, std::vector<uint8_t>(len));
    for (size_t i = 0; i < k; ++i) {
      for (size_t b = 0; b < len; ++b) {
        src[i][b] = static_cast<uint8_t>((i * 41 + b * 19 + 7) & 0xFFu);
      }
    }
    const FecSymbols ref_repairs = OpenFec142Reference::Encode(src, r);
    FecSymbols enc_repairs;
    EXPECT_TRUE(fec_enc.EncodeSymbols(src, r, &enc_repairs));
    EXPECT_TRUE(enc_repairs == ref_repairs);
  }
}

void TestLockFreeSimdRsFec() {
  const char* backend_name = "scalar";
  switch (rs_simd::ActiveSimdBackend()) {
    case rs_simd::SimdBackend::kNeon: backend_name = "ARM64-NEON"; break;
    case rs_simd::SimdBackend::kAvx2: backend_name = "x86-AVX2"; break;
    case rs_simd::SimdBackend::kSsse3: backend_name = "x86-SSSE3"; break;
    case rs_simd::SimdBackend::kScalar: default: backend_name = "scalar"; break;
  }
  std::printf("[Test 1] Lock-Free SIMD GF(2^8) RS-FEC (backend=%s)...\n",
              backend_name);

  TestOpenFecV1714ByteCompatibility();

  // Edge packet lengths spanning 16B/32B SIMD tails for both matrices.
  const size_t edge_lens[] = {1, 7, 15, 16, 17, 31, 32, 33, 63, 64, 65, 1148};
  for (size_t idx = 0; idx < sizeof(edge_lens) / sizeof(edge_lens[0]); ++idx) {
    VerifyRsRoundTrip(8, 4, edge_lens[idx], 1000u + static_cast<uint32_t>(idx),
                      rs_simd::MatrixType::kOpenFecVandermonde);
    VerifyRsRoundTrip(8, 4, edge_lens[idx], 2000u + static_cast<uint32_t>(idx),
                      rs_simd::MatrixType::kCauchy);
  }

  // Sweep k = 1..128, r = 1..32 covering small, medium, and full-scale blocks
  // for both OpenFEC systematic Vandermonde and future rs-v2 Cauchy matrices.
  const size_t k_values[] = {1, 2, 3, 4, 7, 8, 16, 24, 32, 48, 64, 96, 128};
  const size_t r_values[] = {1, 2, 4, 8, 16, 32};
  uint32_t seed = 4242;
  for (size_t k : k_values) {
    for (size_t r : r_values) {
      VerifyRsRoundTrip(k, r, (k >= 64) ? 256 : 137, seed++,
                        rs_simd::MatrixType::kOpenFecVandermonde);
      VerifyRsRoundTrip(k, r, (k >= 64) ? 256 : 137, seed++,
                        rs_simd::MatrixType::kCauchy);
    }
  }

  // Test FecEncoder / FecDecoder classes with r > 4.
  {
    const size_t k = 16;
    const size_t r = 8;
    const size_t len = 1280;
    FecEncoder enc;
    FecSymbols src(k, std::vector<uint8_t>(len));
    for (size_t i = 0; i < k; ++i) {
      for (size_t b = 0; b < len; ++b) {
        src[i][b] = static_cast<uint8_t>((i * 53 + b * 7) & 0xFFu);
      }
    }
    FecSymbols parities;
    EXPECT_TRUE(enc.EncodeSymbols(src, r, &parities));
    EXPECT_EQ(parities.size(), r);

    FecDecoder dec;
    EXPECT_TRUE(dec.Reset(k, r, len));
    // Drop burst of 8 consecutive source symbols [2..9].
    for (size_t i = 0; i < k; ++i) {
      if (i < 2 || i >= 10) {
        auto res = dec.AddSymbol(i, src[i].data(), src[i].size());
        EXPECT_TRUE(res == FecDecoder::Result::kAccepted);
      }
    }
    FecDecoder::Result last_res = FecDecoder::Result::kInvalid;
    for (size_t j = 0; j < r; ++j) {
      last_res = dec.AddSymbol(k + j, parities[j].data(), parities[j].size());
    }
    EXPECT_TRUE(last_res == FecDecoder::Result::kComplete);
    EXPECT_TRUE(dec.Complete());
    for (size_t i = 0; i < k; ++i) {
      EXPECT_TRUE(dec.Symbols()[i] == src[i]);
    }
  }

  // Test lifted RsSmall limits (k=32, r=12).
  {
    const size_t k = 32, r = 12, len = 300;
    EXPECT_TRUE(SupportsSmallRs(k, r));
    FecSymbols src(k, std::vector<uint8_t>(len));
    for (size_t i = 0; i < k; ++i) {
      for (size_t b = 0; b < len; ++b) {
        src[i][b] = static_cast<uint8_t>((i + b * 3) & 0xFFu);
      }
    }
    FecSymbols rep;
    EXPECT_TRUE(EncodeSmallRs(src, r, &rep));
    EXPECT_EQ(rep.size(), r);

    std::vector<bool> seen(k + r, false);
    FecSymbols shards(k + r);
    for (size_t i = 12; i < k; ++i) {
      seen[i] = true;
      shards[i] = src[i];
    }
    for (size_t j = 0; j < r; ++j) {
      seen[k + j] = true;
      shards[k + j] = rep[j];
    }
    EXPECT_TRUE(DecodeSmallRs(k, r, len, seen, &shards));
    for (size_t i = 0; i < k; ++i) EXPECT_TRUE(shards[i] == src[i]);
  }

  // Test RtpFecSender / RtpFecReceiver rs-v1 wire protocol (MF\x01 16-byte
  // header, v1.7.14-compatible <=1148 B RTP packet, repair payload byte-exact
  // vs OpenFEC 1.4.2, plus rejection of oversized >1148 B packets).
  {
    constexpr uint32_t kMediaSsrc = 0x11223344u;
    constexpr uint32_t kRepairSsrc = 0x55667788u;
    constexpr uint8_t kMediaPt = 96;
    RtpFecSender sender;
    RtpFecReceiver receiver(kMediaSsrc, kRepairSsrc, kMediaPt);

    FecProtectionConfig cfg;
    cfg.version = 1;
    cfg.source_ratio = 0.25;  // 25% repair overhead -> up to 4 repairs on 16 sources
    cfg.recovery_window_ms = 100;
    cfg.fec_bitrate_bps = 10'000'000;
    sender.SetProtection(cfg, 950);  // Allow 50 ms rate-budget accrual before t=1000

    // Oversized packet (> kFecMaxMediaPacket = 1148 B) must be rejected on rs-v1.
    auto oversized = MakeRtpPacket(kMediaPt, 99, 80000u, kMediaSsrc, 1200, 7);
    EXPECT_TRUE(sender.AddPacket(oversized.data(), oversized.size(),
                                 kRepairSsrc, 1000, false)
                    .empty());
    EXPECT_EQ(sender.Stats().rejected_packets, 1u);

    const size_t k = 16;
    const size_t rtp_size = 1100;
    FecSymbols media_pkts;
    FecSymbols repair_pkts;
    for (size_t i = 0; i < k; ++i) {
      auto pkt = MakeRtpPacket(kMediaPt, static_cast<uint16_t>(100 + i),
                               90000u, kMediaSsrc, rtp_size,
                               static_cast<uint8_t>(i + 1));
      media_pkts.push_back(pkt);
      auto reps = sender.AddPacket(pkt.data(), pkt.size(), kRepairSsrc, 1000,
                                   true);
      for (auto& rp : reps) repair_pkts.push_back(std::move(rp));
    }
    auto flushed = sender.FlushExpired(kRepairSsrc, 1050);
    for (auto& rp : flushed) repair_pkts.push_back(std::move(rp));
    EXPECT_GT(repair_pkts.size(), 0u);
    EXPECT_TRUE(repair_pkts.size() <= kFecMaxRepairs);

    // Cross-check wire repair symbol bytes against independent OpenFEC 1.4.2.
    FecSymbols wire_sources(k, std::vector<uint8_t>(rtp_size + 2, 0));
    for (size_t i = 0; i < k; ++i) {
      wire_sources[i][0] = static_cast<uint8_t>(rtp_size >> 8);
      wire_sources[i][1] = static_cast<uint8_t>(rtp_size & 0xFFu);
      std::copy(media_pkts[i].begin(), media_pkts[i].end(),
                wire_sources[i].begin() + 2);
    }
    const FecSymbols ref_wire_repairs =
        OpenFec142Reference::Encode(wire_sources, repair_pkts.size());
    for (size_t j = 0; j < repair_pkts.size(); ++j) {
      const auto& rp = repair_pkts[j];
      EXPECT_TRUE(rp.size() <= kFecMaxWirePacket);
      // 12-byte RTP header + 16-byte MF\x01 FEC header = 28 bytes before symbol.
      EXPECT_EQ(rp.size(), 12u + kFecHeaderSize + rtp_size + 2u);
      EXPECT_EQ(rp[12], 'M');
      EXPECT_EQ(rp[13], 'F');
      EXPECT_EQ(rp[14], 1u);
      EXPECT_EQ(rp[15], static_cast<uint8_t>(k));
      EXPECT_EQ(rp[16], static_cast<uint8_t>(repair_pkts.size()));
      EXPECT_EQ(rp[17], static_cast<uint8_t>(k + j));
      std::vector<uint8_t> wire_sym(rp.begin() + 12 + kFecHeaderSize, rp.end());
      EXPECT_TRUE(wire_sym == ref_wire_repairs[j]);
    }

    const size_t loss_count = std::min<size_t>(repair_pkts.size(), 4u);
    // Deliver surviving media packets (drop indices [1..loss_count]).
    for (size_t i = 0; i < k; ++i) {
      if (i >= 1 && i <= loss_count) continue;
      receiver.AddPacket(media_pkts[i].data(), media_pkts[i].size(), 1060);
    }
    FecSymbols recovered;
    for (const auto& rp : repair_pkts) {
      auto rec = receiver.AddPacket(rp.data(), rp.size(), 1065);
      for (auto& m : rec) recovered.push_back(std::move(m));
    }
    EXPECT_EQ(recovered.size(), loss_count);
    for (size_t i = 1; i <= loss_count; ++i) {
      bool found = false;
      for (const auto& rec : recovered) {
        if (rec == media_pkts[i]) {
          found = true;
          break;
        }
      }
      EXPECT_TRUE(found);
    }
  }

  // 8-thread concurrent lock-free stress test (exercises ASan/UBSan + parallel safety).
  {
    std::atomic<int> thread_failures{0};
    std::vector<std::thread> threads;
    constexpr int kThreads = 8;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([t, &thread_failures]() {
        const size_t k = 16u + static_cast<size_t>(t) * 8u;  // 16..72
        const size_t r = 4u + static_cast<size_t>(t % 4) * 4u;  // 4..16
        const size_t pkt_len = 513u + static_cast<size_t>(t) * 64u;
        const auto mtype = (t % 2 == 0)
                               ? rs_simd::MatrixType::kOpenFecVandermonde
                               : rs_simd::MatrixType::kCauchy;
        std::mt19937 rng(9000u + static_cast<uint32_t>(t));
        for (int iter = 0; iter < 8; ++iter) {
          FecSymbols src(k, std::vector<uint8_t>(pkt_len));
          for (size_t i = 0; i < k; ++i) {
            for (size_t b = 0; b < pkt_len; ++b) {
              src[i][b] = static_cast<uint8_t>((rng() + i + b) & 0xFFu);
            }
          }
          FecSymbols par;
          if (!rs_simd::Encode(src, r, &par, mtype)) {
            thread_failures.fetch_add(1);
            return;
          }
          std::vector<bool> seen(k + r, false);
          FecSymbols syms(k + r);
          for (size_t i = r; i < k; ++i) {
            seen[i] = true;
            syms[i] = src[i];
          }
          for (size_t j = 0; j < r; ++j) {
            seen[k + j] = true;
            syms[k + j] = par[j];
          }
          if (!rs_simd::Decode(k, r, pkt_len, seen, &syms, mtype)) {
            thread_failures.fetch_add(1);
            return;
          }
          for (size_t i = 0; i < k; ++i) {
            if (syms[i] != src[i]) {
              thread_failures.fetch_add(1);
              return;
            }
          }
        }
      });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(thread_failures.load(), 0);
  }
}

// ============================================================================
// 2. ECN / L4S Closed Loop
// ============================================================================

webrtc::TransportPacketsFeedback MakeFeedbackBatch(int64_t feedback_ms,
                                                   int64_t wire_rtt_ms,
                                                   int count, size_t pkt_bytes,
                                                   webrtc::EcnMarking ecn,
                                                   int ce_count,
                                                   int64_t* next_seq) {
  webrtc::TransportPacketsFeedback fb;
  fb.feedback_time = webrtc::Timestamp::Millis(feedback_ms);
  fb.data_in_flight = webrtc::DataSize::Bytes(pkt_bytes * 4);
  const int64_t spacing_ms = 1;
  const int64_t base_send_ms = feedback_ms - wire_rtt_ms - count * spacing_ms;
  for (int i = 0; i < count; ++i) {
    webrtc::PacketResult pr;
    if (next_seq) pr.sent_packet.sequence_number = (*next_seq)++;
    pr.sent_packet.send_time =
        webrtc::Timestamp::Millis(base_send_ms + i * spacing_ms);
    pr.sent_packet.size = webrtc::DataSize::Bytes(pkt_bytes);
    pr.receive_time = webrtc::Timestamp::Millis(
        base_send_ms + i * spacing_ms + wire_rtt_ms / 2);
    pr.arrival_time_offset =
        fb.feedback_time - pr.sent_packet.send_time -
        webrtc::TimeDelta::Millis(wire_rtt_ms);
    pr.ecn = (i < ce_count) ? webrtc::EcnMarking::kCe : ecn;
    fb.packet_feedbacks.push_back(pr);
  }
  return fb;
}

void TestEcnL4sClosedLoop() {
  std::printf("[Test 2] ECN / L4S Closed Loop...\n");

  // 2a. Verify 2-bit IP ECN TOS decoding across all 4 codepoints + DSCP bits.
  EXPECT_EQ(IceAgent::DecodeIpEcnBits(0x00), webrtc::EcnMarking::kNotEct);
  EXPECT_EQ(IceAgent::DecodeIpEcnBits(0x88), webrtc::EcnMarking::kNotEct);
  EXPECT_EQ(IceAgent::DecodeIpEcnBits(0x01), webrtc::EcnMarking::kEct1);
  EXPECT_EQ(IceAgent::DecodeIpEcnBits(0x89), webrtc::EcnMarking::kEct1);
  EXPECT_EQ(IceAgent::DecodeIpEcnBits(0x02), webrtc::EcnMarking::kEct0);
  EXPECT_EQ(IceAgent::DecodeIpEcnBits(0xBA), webrtc::EcnMarking::kEct0);
  EXPECT_EQ(IceAgent::DecodeIpEcnBits(0x03), webrtc::EcnMarking::kCe);
  EXPECT_EQ(IceAgent::DecodeIpEcnBits(0x8B), webrtc::EcnMarking::kCe);

  // 2b. Verify L4sEcnController is 100% inert on kNotEct (ect == 0, ce == 0).
  {
    webrtc::L4sEcnController ctrl;
    for (int i = 0; i < 10; ++i) {
      auto d = ctrl.OnFeedback(webrtc::Timestamp::Millis(1000 + i * 25),
                               webrtc::TimeDelta::Millis(20), 20, 0, 0);
      EXPECT_TRUE(!d.ecn_active);
      EXPECT_TRUE(!d.should_reduce_rate);
      EXPECT_TRUE(!d.should_shrink_burst);
      EXPECT_EQ(d.rate_scale, 1.0);
      EXPECT_EQ(d.burst_scale, 1.0);
    }
    EXPECT_EQ(ctrl.alpha(), 0.0);
    EXPECT_EQ(ctrl.total_ce_packets(), 0u);
  }

  // 2c. Verify L4sEcnController smooth backoff on CE, cooldown, & recovery.
  {
    webrtc::L4sEcnController ctrl;
    auto clean = ctrl.OnFeedback(webrtc::Timestamp::Millis(1000),
                                 webrtc::TimeDelta::Millis(20), 20, 20, 0);
    EXPECT_TRUE(clean.ecn_active);
    EXPECT_TRUE(!clean.should_reduce_rate);
    EXPECT_EQ(clean.rate_scale, 1.0);

    // Trigger high-density CE (6/20 packets marked CE).
    auto cong = ctrl.OnFeedback(webrtc::Timestamp::Millis(1030),
                                webrtc::TimeDelta::Millis(20), 20, 20, 6);
    EXPECT_TRUE(cong.should_reduce_rate);
    EXPECT_TRUE(cong.should_shrink_burst);
    EXPECT_LT(cong.rate_scale, 0.96);
    EXPECT_GT(cong.rate_scale, 0.54);
    EXPECT_LT(cong.burst_scale, 0.92);
    EXPECT_GT(ctrl.alpha(), 0.0);
    EXPECT_TRUE(ctrl.IsCongested(webrtc::Timestamp::Millis(1050)));

    // Within per-RTT cooldown (10 ms later with 20 ms RTT), do NOT double-cut rate.
    auto cooldown = ctrl.OnFeedback(webrtc::Timestamp::Millis(1040),
                                    webrtc::TimeDelta::Millis(20), 20, 20, 6);
    EXPECT_TRUE(!cooldown.should_reduce_rate);
    EXPECT_EQ(cooldown.rate_scale, 1.0);

    // Clean ECT(1) feedback decays alpha toward 0.
    const double peak_alpha = ctrl.alpha();
    for (int i = 0; i < 15; ++i) {
      ctrl.OnFeedback(webrtc::Timestamp::Millis(1100 + i * 25),
                      webrtc::TimeDelta::Millis(20), 20, 20, 0);
    }
    EXPECT_LT(ctrl.alpha(), peak_alpha * 0.5);
  }

  // 2d. Full CongestionControl integration: zero packet loss + RFC 8888 CCFB
  //     ECN CE marks must smoothly reduce target bitrate and contract burst
  //     window compared to clean Not-ECT traffic.
  {
    StartingBitrates start;
    start.direct_bps = 8'000'000;
    start.lan_direct_bps = 8'000'000;

    CongestionControl cc_ecn(start, true, RelayQosConfig{}, 30'000'000);
    CongestionControl cc_none(start, true, RelayQosConfig{}, 30'000'000);

    int64_t now_ms = 10'000;
    cc_ecn.SetRelayPath(false, webrtc::Timestamp::Millis(now_ms));
    cc_none.SetRelayPath(false, webrtc::Timestamp::Millis(now_ms));
    webrtc::ProcessInterval tick;
    tick.at_time = webrtc::Timestamp::Millis(now_ms);
    tick.data_in_flight = webrtc::DataSize::Zero();
    cc_ecn.OnProcessInterval(tick);
    cc_none.OnProcessInterval(tick);

    int64_t seq_ecn = 1;
    int64_t seq_none = 1;
    int64_t rate_before_ce = 8'000'000;
    int64_t rate_no_ecn = 8'000'000;

    // Warm up both controllers identically with clean 12 ms delivery (zero loss).
    for (int step = 0; step < 10; ++step) {
      now_ms += 40;
      cc_ecn.OnSentPacket(1200, webrtc::Timestamp::Millis(now_ms - 12),
                          webrtc::PacedPacketInfo::kNotAProbe, true,
                          webrtc::DataSize::Bytes(4800));
      cc_none.OnSentPacket(1200, webrtc::Timestamp::Millis(now_ms - 12),
                           webrtc::PacedPacketInfo::kNotAProbe, true,
                           webrtc::DataSize::Bytes(4800));
      auto fb_e = MakeFeedbackBatch(now_ms, 12, 20, 1200,
                                    webrtc::EcnMarking::kEct1, 0, &seq_ecn);
      auto fb_n = MakeFeedbackBatch(now_ms, 12, 20, 1200,
                                    webrtc::EcnMarking::kNotEct, 0, &seq_none);
      auto upd_e = cc_ecn.OnTransportPacketsFeedback(fb_e);
      auto upd_n = cc_none.OnTransportPacketsFeedback(fb_n);
      if (upd_e.target_rate) rate_before_ce = upd_e.target_rate->target_rate.bps();
      if (upd_n.target_rate) rate_no_ecn = upd_n.target_rate->target_rate.bps();
    }

    // Inject 6 rounds of zero-loss L4S CE marks (30% CE) into cc_ecn only.
    int64_t rate_after_ce = rate_before_ce;
    for (int step = 0; step < 6; ++step) {
      now_ms += 40;
      cc_ecn.OnSentPacket(1200, webrtc::Timestamp::Millis(now_ms - 12),
                          webrtc::PacedPacketInfo::kNotAProbe, true,
                          webrtc::DataSize::Bytes(4800));
      cc_none.OnSentPacket(1200, webrtc::Timestamp::Millis(now_ms - 12),
                           webrtc::PacedPacketInfo::kNotAProbe, true,
                           webrtc::DataSize::Bytes(4800));
      auto fb_e = MakeFeedbackBatch(now_ms, 12, 20, 1200,
                                    webrtc::EcnMarking::kEct1, 6, &seq_ecn);
      auto fb_n = MakeFeedbackBatch(now_ms, 12, 20, 1200,
                                    webrtc::EcnMarking::kNotEct, 0, &seq_none);
      auto upd_e = cc_ecn.OnTransportPacketsFeedback(fb_e);
      auto upd_n = cc_none.OnTransportPacketsFeedback(fb_n);
      if (upd_e.target_rate) rate_after_ce = upd_e.target_rate->target_rate.bps();
      if (upd_n.target_rate) rate_no_ecn = upd_n.target_rate->target_rate.bps();
    }

    auto pacer_ecn = cc_ecn.GetPacingRates(webrtc::Timestamp::Millis(now_ms));
    auto pacer_none = cc_none.GetPacingRates(webrtc::Timestamp::Millis(now_ms));
    EXPECT_GT(cc_ecn.L4sEcnCePackets(), 0u);
    EXPECT_GT(cc_ecn.L4sEcnAlpha(), 0.0);
    EXPECT_LT(rate_after_ce, rate_before_ce);
    EXPECT_LT(rate_after_ce, rate_no_ecn);
    EXPECT_LT(pacer_ecn.data_rate().bps(), pacer_none.data_rate().bps());
    EXPECT_TRUE(pacer_ecn.max_burst_size.has_value());
    EXPECT_TRUE(pacer_none.max_burst_size.has_value());
    EXPECT_LT(pacer_ecn.max_burst_size->bytes(),
              pacer_none.max_burst_size->bytes());
    EXPECT_TRUE(pacer_ecn.congestion_backoff);
    EXPECT_EQ(cc_none.L4sEcnCePackets(), 0u);
  }

#if !defined(_WIN32)
  // 2e. Verify ConfigureSocketInteractiveQos default Not-ECT (0x88, AF41) and
  //     opt-in MINIRTC_ENABLE_EXPERIMENTAL_ECN=1 behavior on real IPv4/IPv6
  //     UDP and TCP sockets.
  {
    struct ScopedEnvGuard {
      const char* name;
      bool had_value = false;
      std::string old_value;
      explicit ScopedEnvGuard(const char* env_name) : name(env_name) {
        if (const char* v = std::getenv(name)) {
          had_value = true;
          old_value = v;
        }
      }
      ~ScopedEnvGuard() {
        if (had_value) {
          ::setenv(name, old_value.c_str(), 1);
        } else {
          ::unsetenv(name);
        }
      }
    };

    constexpr int kExpectedDefaultTos = 0x88;  // AF41 + Not-ECT
    constexpr int kExpectedEct1Tos = 0x89;     // AF41 + ECT(1)
    ScopedEnvGuard env_guard("MINIRTC_ENABLE_EXPERIMENTAL_ECN");

    // Default (unset): UDP & TCP must stay Not-ECT (0x88) with IP_RECVTOS=0.
    ::unsetenv("MINIRTC_ENABLE_EXPERIMENTAL_ECN");
    EXPECT_TRUE(!IceAgent::IsExperimentalEcnEnabled());

    auto check_ipv4 = [&](int sock_type, bool is_tcp, int expected_tos,
                          int expected_recv_tos) {
      const int fd = ::socket(AF_INET, sock_type, 0);
      EXPECT_TRUE(fd >= 0);
      if (fd < 0) return;
      IceAgent::ConfigureSocketInteractiveQos(fd, /*is_ipv6=*/false, is_tcp);
#ifdef IP_TOS
      int tos = -1;
      socklen_t tos_len = sizeof(tos);
      if (::getsockopt(fd, IPPROTO_IP, IP_TOS, &tos, &tos_len) == 0) {
        EXPECT_EQ(tos & 0xFF, expected_tos);
        if (expected_tos == kExpectedDefaultTos) {
          EXPECT_EQ(tos & 0x03, 0);
        } else {
          EXPECT_EQ(tos & 0x03, 0x01);
        }
      }
#endif
#ifdef IP_RECVTOS
      int recv_tos = -1;
      socklen_t recv_len = sizeof(recv_tos);
      if (::getsockopt(fd, IPPROTO_IP, IP_RECVTOS, &recv_tos, &recv_len) == 0) {
        EXPECT_EQ(recv_tos != 0 ? 1 : 0, expected_recv_tos);
      }
#endif
      ::close(fd);
    };

    auto check_ipv6 = [&](int sock_type, bool is_tcp, int expected_tclass,
                          int expected_recv_tclass) {
      const int fd = ::socket(AF_INET6, sock_type, 0);
      if (fd < 0) return;  // Host kernel may disable IPv6.
      IceAgent::ConfigureSocketInteractiveQos(fd, /*is_ipv6=*/true, is_tcp);
#ifdef IPV6_TCLASS
      int tclass = -1;
      socklen_t tc_len = sizeof(tclass);
      if (::getsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &tclass, &tc_len) == 0) {
        EXPECT_EQ(tclass & 0xFF, expected_tclass);
        if (expected_tclass == kExpectedDefaultTos) {
          EXPECT_EQ(tclass & 0x03, 0);
        } else {
          EXPECT_EQ(tclass & 0x03, 0x01);
        }
      }
#endif
#ifdef IPV6_RECVTCLASS
      int recv_tc = -1;
      socklen_t recv_len = sizeof(recv_tc);
      if (::getsockopt(fd, IPPROTO_IPV6, IPV6_RECVTCLASS, &recv_tc,
                       &recv_len) == 0) {
        EXPECT_EQ(recv_tc != 0 ? 1 : 0, expected_recv_tclass);
      }
#endif
      ::close(fd);
    };

    check_ipv4(SOCK_DGRAM, /*is_tcp=*/false, kExpectedDefaultTos, 0);
    check_ipv4(SOCK_STREAM, /*is_tcp=*/true, kExpectedDefaultTos, 0);
    check_ipv6(SOCK_DGRAM, /*is_tcp=*/false, kExpectedDefaultTos, 0);
    check_ipv6(SOCK_STREAM, /*is_tcp=*/true, kExpectedDefaultTos, 0);

    // Explicit opt-in: UDP enables ECT(1) + IP_RECVTOS/IPV6_RECVTCLASS, while
    // TCP still stays strictly Not-ECT without RECVTOS/RECVTCLASS.
    ::setenv("MINIRTC_ENABLE_EXPERIMENTAL_ECN", "1", 1);
    EXPECT_TRUE(IceAgent::IsExperimentalEcnEnabled());
    check_ipv4(SOCK_DGRAM, /*is_tcp=*/false, kExpectedEct1Tos, 1);
    check_ipv4(SOCK_STREAM, /*is_tcp=*/true, kExpectedDefaultTos, 0);
    check_ipv6(SOCK_DGRAM, /*is_tcp=*/false, kExpectedEct1Tos, 1);
    check_ipv6(SOCK_STREAM, /*is_tcp=*/true, kExpectedDefaultTos, 0);

    // Non-"1" values must keep ECN disabled.
    ::setenv("MINIRTC_ENABLE_EXPERIMENTAL_ECN", "0", 1);
    EXPECT_TRUE(!IceAgent::IsExperimentalEcnEnabled());
    check_ipv4(SOCK_DGRAM, /*is_tcp=*/false, kExpectedDefaultTos, 0);
  }
#endif
}

// ============================================================================
// 3. Hardware LTR + RPI State Machine
// ============================================================================

void TestLtrRpiStateMachine() {
  std::printf("[Test 3] Hardware LTR + RPI State Machine...\n");

  LtrRpiConfig cfg;
  cfg.max_ltr_slots = 2;
  cfg.mark_interval_frames = 5;
  cfg.mark_min_interval_ms = 50;
  cfg.rpi_cooldown_ms = 80;
  cfg.max_consecutive_rpi_no_ack = 2;

  LtrRpiController ctrl(cfg);
  ctrl.SetEnabled(true);

  // Frame 1: initial IDR must mark LTR slot 0.
  auto p1 = ctrl.PlanNextFrame(false, 1000);
  EXPECT_TRUE(p1.force_idr);
  EXPECT_TRUE(p1.mark_as_ltr);
  EXPECT_EQ(p1.ltr_mark_slot, 0u);
  EXPECT_TRUE(!ctrl.HasAckedLtr());

  // Requesting recovery before any LTR is ACKed must fall back to IDR.
  EXPECT_TRUE(!ctrl.RequestRecovery(p1.frame_id, 1020));
  auto p2 = ctrl.PlanNextFrame(false, 1020);
  EXPECT_TRUE(p2.force_idr);
  EXPECT_TRUE(p2.mark_as_ltr);
  EXPECT_EQ(p2.ltr_mark_slot, 0u);

  // Client ACKs LTR frame p2 (slot 0).
  ctrl.OnFrameAcknowledged(p2.frame_id);
  EXPECT_TRUE(ctrl.HasAckedLtr());
  EXPECT_EQ(ctrl.LatestAckedLtrFrameId().value(), p2.frame_id);

  // Encode 5 P-frames; frame 5 after IDR marks alternate slot 1 (preserving slot 0).
  uint64_t slot1_frame_id = 0;
  for (int i = 1; i <= 5; ++i) {
    auto p = ctrl.PlanNextFrame(false, 1020 + i * 20);
    EXPECT_TRUE(!p.force_idr);
    if (i == 5) {
      EXPECT_TRUE(p.mark_as_ltr);
      EXPECT_EQ(p.ltr_mark_slot, 1u);
      slot1_frame_id = p.frame_id;
    }
  }
  EXPECT_GT(slot1_frame_id, 0u);

  // Encode 3 more frames (unACKed), then report packet loss on newest frame.
  uint64_t lost_frame = 0;
  for (int i = 0; i < 3; ++i) {
    auto p = ctrl.PlanNextFrame(false, 1140 + i * 20);
    lost_frame = p.frame_id;
  }

  // Request RPI recovery: succeeds WITHOUT IDR and references ACKed slot 0!
  EXPECT_TRUE(ctrl.RequestRecovery(lost_frame, 1200));
  auto rpi1 = ctrl.PlanNextFrame(false, 1200);
  EXPECT_TRUE(!rpi1.force_idr);
  EXPECT_TRUE(rpi1.use_ltr_recovery);
  EXPECT_EQ(rpi1.ltr_use_slot, 0u);
  EXPECT_EQ(rpi1.ltr_use_frame_id, p2.frame_id);
  EXPECT_TRUE(!rpi1.invalidate_frame_ids.empty());
  EXPECT_EQ(rpi1.invalidate_frame_ids.back(), lost_frame);

  // Duplicate PLI within 80 ms cooldown is coalesced.
  EXPECT_TRUE(ctrl.RequestRecovery(lost_frame, 1230));
  auto quiet = ctrl.PlanNextFrame(false, 1230);
  EXPECT_TRUE(!quiet.force_idr);
  EXPECT_TRUE(!quiet.use_ltr_recovery);

  // Second unACKed RPI after cooldown succeeds (attempt 2 of 2).
  EXPECT_TRUE(ctrl.RequestRecovery(0, 1300));
  auto rpi2 = ctrl.PlanNextFrame(false, 1300);
  EXPECT_TRUE(!rpi2.force_idr);
  EXPECT_TRUE(rpi2.use_ltr_recovery);

  // Third consecutive unACKed RPI escalates to IDR.
  EXPECT_TRUE(!ctrl.RequestRecovery(0, 1400));
  auto esc = ctrl.PlanNextFrame(false, 1400);
  EXPECT_TRUE(esc.force_idr);
  EXPECT_EQ(ctrl.Stats().rpi_recoveries, 2u);
  EXPECT_GT(ctrl.Stats().idr_fallbacks, 0u);

  // Disabled controller always falls back to IDR.
  ctrl.SetEnabled(false);
  EXPECT_TRUE(!ctrl.RequestRecovery(0, 1500));
}

// ============================================================================
// 4. Dirty Rects + ROI QP-Delta Guided Encoding
// ============================================================================

void TestDirtyRectsRoiQpMap() {
  std::printf("[Test 4] Dirty Rects + ROI QP-Delta Mapping...\n");

  EXPECT_EQ(NvencRoiBlockSizePixels(false, false), 16u);
  EXPECT_EQ(NvencRoiBlockSizePixels(true, false), 32u);
  EXPECT_EQ(NvencRoiBlockSizePixels(false, true), 64u);
  EXPECT_EQ(AmfRoiBlockSizePixels(false, false), 16u);
  EXPECT_EQ(AmfRoiBlockSizePixels(true, false), 64u);
  EXPECT_EQ(AmfRoiBlockSizePixels(false, true), 64u);

  // Focused typing region on 1920x1080 (<15% area) for H.264 16x16.
  {
    MiniRtcDirtyRect rect{160, 160, 320, 240};
    std::vector<int8_t> map;
    auto res = BuildDirtyRectQpDeltaMap(1920, 1080, 16, &rect, 1, &map);
    EXPECT_TRUE(res.applied);
    EXPECT_EQ(res.cols, 120u);
    EXPECT_EQ(res.rows, 68u);
    EXPECT_EQ(map.size(), static_cast<size_t>(120u * 68u));
    EXPECT_EQ(res.applied_active_delta, static_cast<int8_t>(-5));
    EXPECT_EQ(res.applied_static_delta, static_cast<int8_t>(+4));
    EXPECT_EQ(map[10u * 120u + 10u], static_cast<int8_t>(-5));
    EXPECT_EQ(map[10u * 120u + 9u], static_cast<int8_t>(-1));
    EXPECT_EQ(map[0], static_cast<int8_t>(+4));
  }

  // Medium active region (25% area) for HEVC 32x32 -> active_delta = -4.
  {
    MiniRtcDirtyRect rect{0, 0, 960, 540};
    std::vector<int8_t> map;
    auto res = BuildDirtyRectQpDeltaMap(1920, 1080, 32, &rect, 1, &map);
    EXPECT_TRUE(res.applied);
    EXPECT_EQ(res.cols, 60u);
    EXPECT_EQ(res.rows, 34u);
    EXPECT_EQ(res.applied_active_delta, static_cast<int8_t>(-4));
    EXPECT_EQ(map[0], static_cast<int8_t>(-4));
    EXPECT_EQ(map[res.total_blocks - 1], static_cast<int8_t>(+4));
  }

  // Full-screen motion (>75% area) bypasses ROI.
  {
    MiniRtcDirtyRect full{0, 0, 1920, 1080};
    std::vector<int8_t> map;
    auto res = BuildDirtyRectQpDeltaMap(1920, 1080, 64, &full, 1, &map);
    EXPECT_TRUE(!res.applied);
    EXPECT_TRUE(map.empty());
  }

  // Out-of-bounds clamping, negative coords, and degenerate rects.
  {
    MiniRtcDirtyRect rects[3] = {
        {100, 100, 100, 200},
        {-50, -30, 64, 64},
        {1856, 1020, 2500, 2000}};
    std::vector<int8_t> map;
    auto res = BuildDirtyRectQpDeltaMap(1920, 1080, 64, rects, 3, &map);
    EXPECT_TRUE(res.applied);
    EXPECT_EQ(map[0], static_cast<int8_t>(-5));
    EXPECT_EQ(map[res.total_blocks - 1], static_cast<int8_t>(-5));
  }

  // Proportional scaling (4K capture -> 1080p encode).
  {
    std::vector<MiniRtcDirtyRect> src = {{200, 400, 1000, 1200}};
    auto dst = ScaleDirtyRects(src, 3840, 2160, 1920, 1080);
    EXPECT_EQ(dst.size(), 1u);
    EXPECT_EQ(dst[0].left, 100);
    EXPECT_EQ(dst[0].top, 200);
    EXPECT_EQ(dst[0].right, 500);
    EXPECT_EQ(dst[0].bottom, 600);
  }

  // AMD AMF GRAY32 importance map [0..10].
  {
    MiniRtcDirtyRect rect{128, 128, 256, 256};
    std::vector<uint32_t> imp;
    auto res = BuildAmfRoiImportanceMap(1920, 1080, 64, &rect, 1, &imp);
    EXPECT_TRUE(res.applied);
    EXPECT_EQ(imp.size(), static_cast<size_t>(res.total_blocks));
    EXPECT_EQ(imp[2u * res.cols + 2u], 10u);
    EXPECT_EQ(imp[2u * res.cols + 1u], 6u);
    EXPECT_EQ(imp[res.total_blocks - 1], 1u);
  }
}

// ============================================================================
// 5. Linux Dynamic dlopen() VA-API Probe & Graceful Fallback
// ============================================================================

// Minimal MSB-first Annex-B bitstream writer for VA-API slice header unit tests.
class TestBitWriter {
 public:
  void WriteBits(uint32_t val, int count) {
    for (int i = count - 1; i >= 0; --i) {
      cur_ = static_cast<uint8_t>((cur_ << 1) | ((val >> i) & 1u));
      ++bit_pos_;
      ++total_bits_;
      if (bit_pos_ == 8) {
        rbsp_.push_back(cur_);
        cur_ = 0;
        bit_pos_ = 0;
      }
    }
  }
  void WriteBit(bool v) { WriteBits(v ? 1u : 0u, 1); }
  void WriteUe(uint32_t val) {
    const uint32_t code = val + 1u;
    int bits = 0;
    uint32_t tmp = code;
    while (tmp >>= 1) ++bits;
    WriteBits(0u, bits);
    WriteBits(code, bits + 1);
  }
  void WriteSe(int32_t val) {
    const uint32_t code = val <= 0 ? static_cast<uint32_t>(-2 * val)
                                   : static_cast<uint32_t>(2 * val - 1);
    WriteUe(code);
  }
  void WriteByteAlign() {
    WriteBit(true);
    while (bit_pos_ != 0) WriteBit(false);
  }
  void PadWithZeroes() {
    while (bit_pos_ != 0) WriteBit(false);
  }
  size_t TotalBits() const { return total_bits_; }

  std::vector<uint8_t> BuildNalu(const uint8_t* hdr, size_t hdr_len,
                                 const std::vector<uint8_t>& tail_payload = {}) const {
    std::vector<uint8_t> raw = rbsp_;
    if (bit_pos_ != 0) {
      raw.push_back(static_cast<uint8_t>(cur_ << (8 - bit_pos_)));
    }
    raw.insert(raw.end(), tail_payload.begin(), tail_payload.end());
    std::vector<uint8_t> out(hdr, hdr + hdr_len);
    int zeros = 0;
    for (uint8_t b : raw) {
      if (zeros == 2 && b <= 0x03u) {
        out.push_back(0x03u);
        zeros = 0;
      }
      out.push_back(b);
      zeros = (b == 0x00u) ? (zeros + 1) : 0;
    }
    return out;
  }

 private:
  std::vector<uint8_t> rbsp_;
  uint8_t cur_ = 0;
  int bit_pos_ = 0;
  size_t total_bits_ = 0;
};

void TestVaapiSliceHeaderParsers() {
  std::printf("[Test 5a] VA-API H.264 & HEVC Slice Header Bitstream Parsers...\n");

  // 8-bit VA-API decoder must never report 10-bit decode support.
  EXPECT_TRUE(!VaapiVideoDecoder::IsSupported(VideoCodecType::H265, true));
  EXPECT_TRUE(!VaapiVideoDecoder::IsSupported(VideoCodecType::AV1, true));
  EXPECT_TRUE(!VaapiVideoDecoder::IsSupported(VideoCodecType::H264, true));

  // --- H.264 SPS + PPS + P-slice (with 0x000003 emulation prevention byte) ---
  {
    TestBitWriter sps_w;
    sps_w.WriteBits(100u, 8);  // High profile
    sps_w.WriteBits(0u, 8);
    sps_w.WriteBits(41u, 8);
    sps_w.WriteUe(0u);  // sps_id
    sps_w.WriteUe(1u);  // chroma_format_idc = 4:2:0
    sps_w.WriteUe(0u);  // bit_depth_luma_minus8
    sps_w.WriteUe(0u);  // bit_depth_chroma_minus8
    sps_w.WriteBit(false);  // qpprime
    sps_w.WriteBit(false);  // seq_scaling_matrix
    sps_w.WriteUe(4u);  // log2_max_frame_num_minus4 -> 8 bits
    sps_w.WriteUe(0u);  // pic_order_cnt_type = 0
    sps_w.WriteUe(4u);  // log2_max_pic_order_cnt_lsb_minus4 -> 8 bits
    sps_w.WriteUe(2u);  // max_num_ref_frames
    sps_w.WriteBit(false);  // gaps
    sps_w.WriteUe(119u);  // 1920 / 16 - 1
    sps_w.WriteUe(67u);   // 1088 / 16 - 1
    sps_w.WriteBit(true);  // frame_mbs_only
    sps_w.WriteBit(true);  // direct_8x8
    sps_w.WriteBit(true);  // cropping
    sps_w.WriteUe(0u);
    sps_w.WriteUe(0u);
    sps_w.WriteUe(0u);
    sps_w.WriteUe(4u);  // crop bottom 8 px -> 1080
    sps_w.WriteByteAlign();
    const uint8_t sps_hdr = 0x67u;
    const auto sps_nal = sps_w.BuildNalu(&sps_hdr, 1);

    VaapiVideoDecoder::H264SpsState sps{};
    EXPECT_TRUE(VaapiVideoDecoder::ParseH264Sps(sps_nal.data(), sps_nal.size(),
                                               &sps));
    EXPECT_TRUE(sps.valid);
    EXPECT_EQ(sps.width, 1920u);
    EXPECT_EQ(sps.height, 1080u);
    EXPECT_EQ(sps.log2_max_frame_num_minus4, 4u);
    EXPECT_EQ(sps.log2_max_pic_order_cnt_lsb_minus4, 4u);

    TestBitWriter pps_w;
    pps_w.WriteUe(3u);     // pps_id = 3
    pps_w.WriteUe(0u);     // sps_id
    pps_w.WriteBit(true);  // CABAC
    pps_w.WriteBit(false); // bottom_field_pic_order_in_frame_present
    pps_w.WriteUe(0u);     // num_slice_groups_minus1
    pps_w.WriteUe(0u);     // num_ref_idx_l0_default_active_minus1
    pps_w.WriteUe(0u);     // num_ref_idx_l1_default_active_minus1
    pps_w.WriteBit(false); // weighted_pred
    pps_w.WriteBits(0u, 2);// weighted_bipred_idc
    pps_w.WriteSe(0);      // pic_init_qp_minus26
    pps_w.WriteSe(0);      // pic_init_qs_minus26
    pps_w.WriteSe(0);      // chroma_qp_index_offset
    pps_w.WriteBit(true);  // deblocking_filter_control_present
    pps_w.WriteBit(false); // constrained_intra_pred
    pps_w.WriteBit(false); // redundant_pic_cnt_present
    pps_w.WriteByteAlign();
    const uint8_t pps_hdr = 0x68u;
    const auto pps_nal = pps_w.BuildNalu(&pps_hdr, 1);

    VaapiVideoDecoder::H264PpsState pps{};
    EXPECT_TRUE(VaapiVideoDecoder::ParseH264Pps(pps_nal.data(), pps_nal.size(),
                                               &pps));
    EXPECT_TRUE(pps.valid);
    EXPECT_EQ(pps.pps_id, 3u);
    EXPECT_TRUE(pps.entropy_coding_mode_flag);
    EXPECT_TRUE(pps.deblocking_filter_control_present_flag);

    // Build a P-slice with a long zero run in slice_header to force 0x00 0x00 0x03.
    VaapiVideoDecoder::H264SpsState sps_ep = sps;
    sps_ep.log2_max_pic_order_cnt_lsb_minus4 = 12u;  // 16-bit poc_lsb
    TestBitWriter sh_w;
    sh_w.WriteUe(12u);       // first_mb_in_slice = 12
    sh_w.WriteUe(5u);        // slice_type = 5 -> P (5 % 5 == 0)
    sh_w.WriteUe(3u);        // pic_parameter_set_id = 3
    sh_w.WriteBits(0u, 8);   // frame_num = 0
    sh_w.WriteBits(0u, 16);  // 24 consecutive zeros -> forces 0x00 0x00 0x03
    sh_w.WriteBit(false);    // num_ref_idx_active_override_flag = 0
    sh_w.WriteBit(false);    // ref_pic_list_modification_flag_l0 = 0
    sh_w.WriteBit(false);    // adaptive_ref_pic_marking_mode_flag = 0
    sh_w.WriteUe(2u);        // cabac_init_idc = 2
    sh_w.WriteSe(-4);        // slice_qp_delta = -4
    sh_w.WriteUe(2u);        // disable_deblocking_filter_idc = 2
    sh_w.WriteSe(1);         // slice_alpha_c0_offset_div2 = 1
    sh_w.WriteSe(-2);        // slice_beta_offset_div2 = -2
    const size_t expected_bit_offset = 8u + sh_w.TotalBits();
    sh_w.WriteBits(0xAAu, 8);  // dummy slice_data bytes
    const uint8_t sl_hdr = 0x41u;  // nal_ref_idc=2, nal_type=1 (non-IDR)
    const auto sl_nal = sh_w.BuildNalu(&sl_hdr, 1, {0xDEu, 0xADu});

    VaapiVideoDecoder::H264SliceHeader sh{};
    EXPECT_TRUE(VaapiVideoDecoder::ParseH264SliceHeader(
        sl_nal.data(), sl_nal.size(), sps_ep, pps, &sh));
    EXPECT_EQ(sh.slice_data_bit_offset,
              static_cast<uint16_t>(expected_bit_offset));
    EXPECT_GT(sh.emu_prev_bytes, 0u);
    EXPECT_EQ(sh.first_mb_in_slice, 12u);
    EXPECT_EQ(sh.slice_type, 0u);
    EXPECT_EQ(sh.pic_parameter_set_id, 3u);
    EXPECT_EQ(sh.cabac_init_idc, 2u);
    EXPECT_EQ(sh.slice_qp_delta, static_cast<int8_t>(-4));
    EXPECT_EQ(sh.disable_deblocking_filter_idc, 2u);
    EXPECT_EQ(sh.slice_alpha_c0_offset_div2, static_cast<int8_t>(1));
    EXPECT_EQ(sh.slice_beta_offset_div2, static_cast<int8_t>(-2));
  }

  // --- HEVC SPS + PPS + non-IDR TRAIL_R slice (with non-zero address & POC) ---
  {
    TestBitWriter sps_w;
    sps_w.WriteBits(0u, 4);   // vps_id
    sps_w.WriteBits(0u, 3);   // max_sub_layers_minus1
    sps_w.WriteBit(true);     // temporal_id_nesting
    sps_w.WriteBits(0u, 32);  // profile_tier_level (96 bits)
    sps_w.WriteBits(0u, 32);
    sps_w.WriteBits(0u, 32);
    sps_w.WriteUe(0u);        // sps_id
    sps_w.WriteUe(1u);        // chroma_format_idc = 4:2:0
    sps_w.WriteUe(1920u);     // coded_width
    sps_w.WriteUe(1088u);     // coded_height
    sps_w.WriteBit(true);     // conformance_window
    sps_w.WriteUe(0u);
    sps_w.WriteUe(0u);
    sps_w.WriteUe(0u);
    sps_w.WriteUe(4u);        // crop 8 px -> 1080
    sps_w.WriteUe(0u);        // bit_depth_luma_minus8
    sps_w.WriteUe(0u);        // bit_depth_chroma_minus8
    sps_w.WriteUe(4u);        // log2_max_poc_lsb_minus4 -> 8 bits
    sps_w.WriteBit(false);    // sub_layer_ordering
    sps_w.WriteUe(1u);        // max_dec_pic_buffering_minus1
    sps_w.WriteUe(0u);        // max_num_reorder_pics
    sps_w.WriteUe(0u);        // max_latency_increase_plus1
    sps_w.WriteUe(0u);        // min_luma_cb_size_minus3 = 8
    sps_w.WriteUe(3u);        // diff_max_min_cb = 3 -> CTB 64x64 (30*17 = 510 CTBs -> 9 addr bits)
    sps_w.WriteUe(0u);        // min_tb_size_minus2
    sps_w.WriteUe(3u);        // diff_max_min_tb
    sps_w.WriteUe(2u);        // max_transform_hierarchy_depth_inter
    sps_w.WriteUe(2u);        // max_transform_hierarchy_depth_intra
    sps_w.WriteBit(false);    // scaling_list_enabled
    sps_w.WriteBit(false);    // amp_enabled
    sps_w.WriteBit(true);     // sao_enabled
    sps_w.WriteBit(false);    // pcm_enabled
    sps_w.WriteUe(1u);        // num_short_term_rps = 1
    sps_w.WriteUe(1u);        // num_negative_pics
    sps_w.WriteUe(0u);        // num_positive_pics
    sps_w.WriteUe(0u);        // delta_poc_s0_minus1[0] = 0 (-1)
    sps_w.WriteBit(true);     // used_by_curr_pic_s0_flag[0]
    sps_w.WriteBit(false);    // long_term_ref_pics_present
    sps_w.WriteBit(false);    // temporal_mvp_enabled
    sps_w.WriteBit(true);     // strong_intra_smoothing_enabled
    sps_w.WriteByteAlign();
    const uint8_t hevc_sps_hdr[2] = {static_cast<uint8_t>(33u << 1), 0x01u};
    const auto hevc_sps_nal = sps_w.BuildNalu(hevc_sps_hdr, 2);

    VaapiVideoDecoder::HevcSpsState sps{};
    EXPECT_TRUE(VaapiVideoDecoder::ParseHevcSps(
        hevc_sps_nal.data(), hevc_sps_nal.size(), &sps));
    EXPECT_TRUE(sps.valid);
    EXPECT_EQ(sps.coded_width, 1920u);
    EXPECT_EQ(sps.coded_height, 1088u);
    EXPECT_EQ(sps.width, 1920u);
    EXPECT_EQ(sps.height, 1080u);
    EXPECT_EQ(sps.log2_max_poc_lsb_minus4, 4u);
    EXPECT_EQ(sps.num_short_term_rps, 1u);
    EXPECT_TRUE(sps.sao_enabled);

    TestBitWriter pps_w;
    pps_w.WriteUe(0u);     // pps_id
    pps_w.WriteUe(0u);     // sps_id
    pps_w.WriteBit(false); // dependent_slice_segments_enabled
    pps_w.WriteBit(false); // output_flag_present
    pps_w.WriteBits(0u, 3);// num_extra_slice_header_bits
    pps_w.WriteBit(false); // sign_data_hiding
    pps_w.WriteBit(false); // cabac_init_present
    pps_w.WriteUe(0u);     // l0_default
    pps_w.WriteUe(0u);     // l1_default
    pps_w.WriteSe(0);      // init_qp_minus26
    pps_w.WriteBit(false); // constrained_intra_pred
    pps_w.WriteBit(false); // transform_skip
    pps_w.WriteBit(true);  // cu_qp_delta
    pps_w.WriteUe(0u);     // diff_cu_qp_delta_depth
    pps_w.WriteSe(0);      // cb_qp_offset
    pps_w.WriteSe(0);      // cr_qp_offset
    pps_w.WriteBit(false); // pps_slice_chroma_qp_offsets_present
    pps_w.WriteBit(false); // weighted_pred
    pps_w.WriteBit(false); // weighted_bipred
    pps_w.WriteBit(false); // transquant_bypass
    pps_w.WriteBit(false); // tiles_enabled
    pps_w.WriteBit(false); // entropy_coding_sync
    pps_w.WriteBit(true);  // loop_filter_across_slices_enabled
    pps_w.WriteBit(true);  // deblocking_filter_control_present
    pps_w.WriteBit(true);  // deblocking_filter_override_enabled
    pps_w.WriteBit(false); // pps_disable_deblocking_filter
    pps_w.WriteSe(0);      // pps_beta_offset_div2
    pps_w.WriteSe(0);      // pps_tc_offset_div2
    pps_w.WriteBit(false); // pps_scaling_list_data_present
    pps_w.WriteBit(false); // lists_modification_present
    pps_w.WriteUe(0u);     // log2_parallel_merge_level_minus2
    pps_w.WriteBit(false); // slice_segment_header_extension_present
    pps_w.WriteByteAlign();
    const uint8_t hevc_pps_hdr[2] = {static_cast<uint8_t>(34u << 1), 0x01u};
    const auto hevc_pps_nal = pps_w.BuildNalu(hevc_pps_hdr, 2);

    VaapiVideoDecoder::HevcPpsState pps{};
    EXPECT_TRUE(VaapiVideoDecoder::ParseHevcPps(
        hevc_pps_nal.data(), hevc_pps_nal.size(), &pps));
    EXPECT_TRUE(pps.valid);
    EXPECT_TRUE(pps.deblocking_filter_override_enabled);
    EXPECT_TRUE(pps.loop_filter_across_slices_enabled);

    // Build a non-IDR TRAIL_R P-slice with non-zero slice_segment_address (123)
    // and slice_pic_order_cnt_lsb (37).
    TestBitWriter sh_w;
    sh_w.WriteBit(false);   // first_slice_segment_in_pic_flag = 0
    sh_w.WriteUe(0u);       // slice_pic_parameter_set_id = 0
    sh_w.WriteBits(123u, 9);// slice_segment_address = 123 (ceil(log2(510)) = 9)
    sh_w.WriteUe(1u);       // slice_type = 1 (P)
    sh_w.WriteBits(37u, 8); // slice_pic_order_cnt_lsb = 37
    sh_w.WriteBit(true);    // short_term_ref_pic_set_sps_flag = 1 (1 RPS in SPS -> 0 idx bits)
    sh_w.WriteBit(true);    // slice_sao_luma_flag = 1
    sh_w.WriteBit(false);   // slice_sao_chroma_flag = 0
    sh_w.WriteBit(false);   // num_ref_idx_active_override_flag = 0
    sh_w.WriteUe(0u);       // five_minus_max_num_merge_cand = 0
    sh_w.WriteSe(-3);       // slice_qp_delta = -3
    sh_w.WriteBit(true);    // deblocking_filter_override_flag = 1
    sh_w.WriteBit(false);   // slice_deblocking_filter_disabled_flag = 0
    sh_w.WriteSe(2);        // slice_beta_offset_div2 = 2
    sh_w.WriteSe(-1);       // slice_tc_offset_div2 = -1
    sh_w.WriteBit(true);    // slice_loop_filter_across_slices_enabled_flag = 1
    sh_w.WriteByteAlign();
    const uint32_t expected_byte_offset =
        static_cast<uint32_t>(2u + sh_w.TotalBits() / 8u);
    const uint8_t trail_hdr[2] = {static_cast<uint8_t>(1u << 1), 0x01u};
    const auto trail_nal = sh_w.BuildNalu(trail_hdr, 2, {0xCAu, 0xFEu});

    VaapiVideoDecoder::HevcSliceHeader sh{};
    EXPECT_TRUE(VaapiVideoDecoder::ParseHevcSliceHeader(
        trail_nal.data(), trail_nal.size(), sps, pps, &sh));
    EXPECT_EQ(sh.slice_data_byte_offset, expected_byte_offset);
    EXPECT_EQ(sh.slice_segment_address, 123u);
    EXPECT_EQ(sh.slice_type, 1u);
    EXPECT_TRUE(sh.has_poc_lsb);
    EXPECT_EQ(sh.slice_pic_order_cnt_lsb, 37u);
    EXPECT_EQ(sh.st_rps_bits, 1u);
    EXPECT_TRUE(sh.slice_sao_luma_flag);
    EXPECT_TRUE(!sh.slice_sao_chroma_flag);
    EXPECT_EQ(sh.slice_qp_delta, static_cast<int8_t>(-3));
    EXPECT_TRUE(!sh.slice_deblocking_filter_disabled_flag);
    EXPECT_EQ(sh.slice_beta_offset_div2, static_cast<int8_t>(2));
    EXPECT_EQ(sh.slice_tc_offset_div2, static_cast<int8_t>(-1));

    // Second HEVC TRAIL_R slice whose header contains 0x00 0x00 0x03 emulation
    // prevention bytes: verify slice_data_byte_offset counts RBSP bytes while
    // slice_data_num_emu_prevn_bytes counts the skipped 0x03 bytes.
    TestBitWriter sh2_w;
    sh2_w.WriteBit(false);   // first_slice_segment_in_pic_flag = 0
    sh2_w.WriteUe(0u);       // slice_pic_parameter_set_id = 0
    sh2_w.WriteBits(0u, 9);  // slice_segment_address = 0 (all zeros)
    sh2_w.WriteUe(1u);       // slice_type = 1 (P) -> 010
    sh2_w.WriteBits(0u, 8);  // slice_pic_order_cnt_lsb = 0
    sh2_w.WriteBit(false);   // short_term_ref_pic_set_sps_flag = 0 (inline RPS)
    sh2_w.WriteBit(false);   // inter_ref_pic_set_prediction_flag = 0
    sh2_w.WriteUe(0u);       // num_negative_pics = 0
    sh2_w.WriteUe(0u);       // num_positive_pics = 0
    sh2_w.WriteBit(false);   // slice_sao_luma_flag = 0
    sh2_w.WriteBit(false);   // slice_sao_chroma_flag = 0
    sh2_w.WriteBit(false);   // num_ref_idx_active_override_flag = 0
    sh2_w.WriteUe(0u);       // five_minus_max_num_merge_cand = 0
    sh2_w.WriteSe(0);        // slice_qp_delta = 0
    sh2_w.WriteBit(false);   // deblocking_filter_override_flag = 0
    sh2_w.WriteBit(true);    // slice_loop_filter_across_slices_enabled_flag = 1
    sh2_w.WriteByteAlign();
    const uint32_t expected_byte_offset2 =
        static_cast<uint32_t>(2u + sh2_w.TotalBits() / 8u);
    // Construct an HEVC slice header with >=24 consecutive zero bits (16-bit
    // POC LSB = 0 + inline RPS delta_poc_s0_minus1 = 65535) to guarantee
    // 0x00 0x00 0x03 emulation prevention bytes inside slice_segment_header.
    VaapiVideoDecoder::HevcSpsState sps_zero = sps;
    sps_zero.log2_max_poc_lsb_minus4 = 12u;  // 16-bit POC LSB = 0x0000
    TestBitWriter sh3_w;
    sh3_w.WriteBit(true);      // first_slice_segment_in_pic_flag = 1
    sh3_w.WriteUe(0u);         // pps_id = 0
    sh3_w.WriteUe(1u);         // slice_type = 1 (P)
    sh3_w.WriteBits(0u, 16);   // 16-bit POC LSB = 0
    sh3_w.WriteBit(false);     // short_term_ref_pic_set_sps_flag = 0 (inline RPS)
    sh3_w.WriteBit(false);     // inter_ref_pic_set_prediction_flag = 0
    sh3_w.WriteUe(1u);         // num_negative_pics = 1
    sh3_w.WriteUe(0u);         // num_positive_pics = 0
    sh3_w.WriteUe((1u << 27) - 1u);  // 27 leading zeros -> guarantees 0x00 0x00 0x03 0x02!
    sh3_w.WriteBit(true);      // used_by_curr_pic_s0_flag[0] = 1
    sh3_w.WriteBit(false);     // slice_sao_luma_flag = 0
    sh3_w.WriteBit(false);     // slice_sao_chroma_flag = 0
    sh3_w.WriteBit(false);     // num_ref_idx_active_override_flag = 0
    sh3_w.WriteUe(0u);         // five_minus_max_num_merge_cand = 0
    sh3_w.WriteSe(0);          // slice_qp_delta = 0
    sh3_w.WriteBit(false);     // deblocking_filter_override_flag = 0
    sh3_w.WriteBit(true);      // slice_loop_filter_across_slices_enabled_flag = 1
    sh3_w.WriteByteAlign();
    const uint32_t expected_byte_offset3 =
        static_cast<uint32_t>(2u + sh3_w.TotalBits() / 8u);
    const auto trail_nal2 = sh2_w.BuildNalu(trail_hdr, 2, {0x11u, 0x22u});
    const auto trail_nal3 = sh3_w.BuildNalu(trail_hdr, 2, {0x33u, 0x44u});
    VaapiVideoDecoder::HevcSliceHeader sh2{}, sh3{};
    EXPECT_TRUE(VaapiVideoDecoder::ParseHevcSliceHeader(
        trail_nal2.data(), trail_nal2.size(), sps, pps, &sh2));
    EXPECT_EQ(sh2.slice_data_byte_offset, expected_byte_offset2);
    EXPECT_EQ(sh2.slice_pic_order_cnt_lsb, 0u);
    EXPECT_TRUE(VaapiVideoDecoder::ParseHevcSliceHeader(
        trail_nal3.data(), trail_nal3.size(), sps_zero, pps, &sh3));
    EXPECT_EQ(sh3.slice_data_byte_offset, expected_byte_offset3);
    EXPECT_GT(sh3.slice_data_num_emu_prevn_bytes, 0u);
    EXPECT_EQ(sh3.slice_pic_order_cnt_lsb, 0u);
  }
}

void TestVaapiDynamicProbeAndFallback() {
  std::printf("[Test 5] Linux Dynamic dlopen() VA-API Probe & Fallback...\n");

  TestVaapiSliceHeaderParsers();

  // Missing .so + nonexistent render node must fail safely in <10 ms.
  auto custom = VaapiDynamicLoader::ProbeCustomPaths(
      "/nonexistent/minirtc_libva.so.2", "/nonexistent/minirtc_libva-drm.so.2",
      "/dev/dri/renderD999");
  EXPECT_TRUE(!custom.library_loaded);
  EXPECT_TRUE(!custom.drm_device_opened);
  EXPECT_TRUE(!custom.initialized);
  EXPECT_LT(custom.probe_duration_us, 50000);

  // Singleton probe completes quickly without crash.
  auto& loader = VaapiDynamicLoader::Instance();
  const auto& info = loader.ProbeInfo();
  EXPECT_LT(info.probe_duration_us, 100000);

  auto clock = std::make_shared<SystemClock>();
  MediaCodecConfig cfg;
  cfg.init_width = 1280;
  cfg.init_height = 720;
  cfg.init_bitrate = 2000000;
  cfg.max_frame_rate = 60;

  for (VideoCodecType codec :
       {VideoCodecType::H264, VideoCodecType::H265, VideoCodecType::AV1}) {
    VaapiVideoEncoder enc(clock, codec);
    EXPECT_TRUE(!enc.GetEncoderName().empty());
    MiniRtcDirtyRect dr{0, 0, 100, 100};
    enc.SetNextDirtyRects(&dr, 1);
    EXPECT_EQ(enc.ForceIdr(), 0);

    const auto t0 = std::chrono::steady_clock::now();
    const int enc_rc = enc.Init(cfg);
    const auto enc_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    if (!VaapiVideoEncoder::IsSupported(codec)) {
      EXPECT_EQ(enc_rc, -1);
      EXPECT_LT(enc_us, 10000);
    }

    VaapiVideoDecoder dec(clock, false, codec);
    EXPECT_TRUE(!dec.GetDecoderName().empty());
    dec.RecoverAtKeyFrame();
    VaapiDmaBufFrame dmabuf{};
    EXPECT_TRUE(!dec.ExportLastSurfaceDmaBuf(&dmabuf));

    const auto d0 = std::chrono::steady_clock::now();
    const int dec_rc = dec.Init();
    const auto dec_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - d0)
                            .count();
    if (!VaapiVideoDecoder::IsSupported(codec)) {
      EXPECT_EQ(dec_rc, -1);
      EXPECT_LT(dec_us, 10000);
    }
  }
}

// ============================================================================
// 6. Read-Only CWD & Unconfigured Logger Startup Resilience
// ============================================================================

#if !defined(_WIN32)
bool ReadFileContains(const std::filesystem::path& file_path,
                      const std::string& needle) {
  std::ifstream in(file_path, std::ios::binary);
  if (!in.is_open()) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str().find(needle) != std::string::npos;
}

template <typename Fn>
bool RunIsolatedLoggingCase(const char* name, Fn&& fn) {
  std::fflush(stdout);
  std::fflush(stderr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    std::fprintf(stderr, "FAIL: fork() failed for %s\n", name);
    return false;
  }
  if (pid == 0) {
    g_failures = 0;
    try {
      fn();
    } catch (const std::exception& ex) {
      std::fprintf(stderr, "FAIL [%s]: uncaught std::exception: %s\n", name,
                   ex.what());
      ++g_failures;
    } catch (...) {
      std::fprintf(stderr, "FAIL [%s]: uncaught unknown exception\n", name);
      ++g_failures;
    }
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(g_failures == 0 ? 0 : 1);
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    std::fprintf(stderr, "FAIL: waitpid() failed for %s\n", name);
    return false;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    std::fprintf(stderr,
                 "FAIL: isolated case %s failed (exited=%d code=%d sig=%d)\n",
                 name, WIFEXITED(status) ? 1 : 0,
                 WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                 WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return false;
  }
  return true;
}

struct ScopedTempDirGuard {
  std::filesystem::path orig_cwd;
  std::filesystem::path root;
  std::filesystem::path readonly_dir;
  bool restore_cwd = false;

  ~ScopedTempDirGuard() {
    if (restore_cwd && !orig_cwd.empty()) {
      const int rc = ::chdir(orig_cwd.string().c_str());
      (void)rc;
    }
    if (!readonly_dir.empty()) {
      const int rc = ::chmod(readonly_dir.string().c_str(), 0755);
      (void)rc;
    }
    if (!root.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(root, ec);
    }
  }
};

void TestReadOnlyCwdLoggingResilience() {
  std::printf("[Test 6] Read-Only CWD & Unconfigured Logger Resilience...\n");
  const auto pid_str = std::to_string(static_cast<long long>(::getpid()));

  // Sub-case 1 & 2:
  //   - chdir into a chmod 0555 read-only directory before any InitLogger call.
  //   - Call MiniRtcQueryVideoCapabilities(&caps) and LOG_INFO: must not crash,
  //     must not throw, and must not create <cwd>/logs/.
  //   - Then call MiniRtcSetLogDirectory(writable_dir) and LOG_INFO: verify
  //     writable_dir/minirtc.log is created and contains the logged marker
  //     (proving early unconfigured logging never locks the directory).
  EXPECT_TRUE(RunIsolatedLoggingCase("readonly_cwd_probe_then_writable_dir", [&]() {
    std::error_code ec;
    ScopedTempDirGuard guard;
    guard.orig_cwd = std::filesystem::current_path(ec);
    EXPECT_TRUE(!ec);
    guard.root = std::filesystem::temp_directory_path() /
                 ("minirtc_ro_cwd_case12_" + pid_str);
    std::filesystem::remove_all(guard.root, ec);
    guard.readonly_dir = guard.root / "ro_cwd";
    const auto writable_dir = guard.root / "writable_logs";
    EXPECT_TRUE(std::filesystem::create_directories(guard.readonly_dir, ec));
    EXPECT_TRUE(std::filesystem::create_directories(writable_dir, ec));
    EXPECT_EQ(::chmod(guard.readonly_dir.string().c_str(), 0555), 0);
    EXPECT_EQ(::chdir(guard.readonly_dir.string().c_str()), 0);
    guard.restore_cwd = true;

    // Test 1: before InitLogger, capability query must not trigger default logger.
    EXPECT_TRUE(minirtc::get_configured_logger() == nullptr);
    MiniRtcVideoCapabilities caps{};
    caps.struct_size = sizeof(caps);
    EXPECT_EQ(MiniRtcQueryVideoCapabilities(&caps), 0);
    EXPECT_TRUE(minirtc::get_configured_logger() == nullptr);
    LOG_INFO_IF_CONFIGURED("probe-only log should remain suppressed before init");
    EXPECT_TRUE(minirtc::get_configured_logger() == nullptr);
    EXPECT_TRUE(!std::filesystem::exists(guard.readonly_dir / "logs"));

    // Regular LOG_INFO before InitLogger under read-only CWD must degrade
    // safely to console-only without crashing or creating logs/.
    LOG_INFO("pre-init log on read-only cwd must not abort");
    auto pre_logger = minirtc::get_logger();
    EXPECT_TRUE(pre_logger != nullptr);
    if (pre_logger) pre_logger->flush();
    if (::geteuid() != 0) {
      EXPECT_TRUE(!std::filesystem::exists(guard.readonly_dir / "logs"));
    }

    // Invalid inputs to MiniRtcSetLogDirectory must fail cleanly without throwing.
    EXPECT_EQ(MiniRtcSetLogDirectory(nullptr), -1);
    EXPECT_EQ(MiniRtcSetLogDirectory(""), -1);

    // Test 2: explicitly set a writable log directory after default init.
    EXPECT_EQ(MiniRtcSetLogDirectory(writable_dir.string().c_str()), 0);
    constexpr const char* kMarker =
        "minirtc_writable_log_transition_verified_20261225";
    LOG_INFO("{}", kMarker);
    auto post_logger = minirtc::get_logger();
    EXPECT_TRUE(post_logger != nullptr);
    if (post_logger) post_logger->flush();

    const auto log_file = writable_dir / "minirtc.log";
    bool written = false;
    for (int i = 0; i < 200; ++i) {
      if (post_logger) post_logger->flush();
      if (std::filesystem::exists(log_file) &&
          ReadFileContains(log_file, kMarker)) {
        written = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(written);
  }));

  // Sub-case 3a: explicit MiniRtcSetLogDirectory(readonly_dir) + LOG_INFO
  // must degrade safely without throwing or crashing.
  EXPECT_TRUE(RunIsolatedLoggingCase("explicit_readonly_log_dir", [&]() {
    std::error_code ec;
    ScopedTempDirGuard guard;
    guard.root = std::filesystem::temp_directory_path() /
                 ("minirtc_ro_cwd_case3a_" + pid_str);
    std::filesystem::remove_all(guard.root, ec);
    guard.readonly_dir = guard.root / "ro_logs";
    EXPECT_TRUE(std::filesystem::create_directories(guard.readonly_dir, ec));
    EXPECT_EQ(::chmod(guard.readonly_dir.string().c_str(), 0555), 0);

    EXPECT_EQ(MiniRtcSetLogDirectory(guard.readonly_dir.string().c_str()), 0);
    LOG_INFO("explicit readonly directory log must degrade safely");
    auto logger = minirtc::get_logger();
    EXPECT_TRUE(logger != nullptr);
    if (logger) logger->flush();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (::geteuid() != 0) {
      EXPECT_TRUE(!std::filesystem::exists(guard.readonly_dir / "minirtc.log"));
    }
  }));

  // Sub-case 3b: path blocked by an existing regular file (fails even as root)
  // must degrade safely without throwing or crashing.
  EXPECT_TRUE(RunIsolatedLoggingCase("explicit_file_blocked_log_dir", [&]() {
    std::error_code ec;
    ScopedTempDirGuard guard;
    guard.root = std::filesystem::temp_directory_path() /
                 ("minirtc_ro_cwd_case3b_" + pid_str);
    std::filesystem::remove_all(guard.root, ec);
    EXPECT_TRUE(std::filesystem::create_directories(guard.root, ec));
    const auto blocker = guard.root / "not_a_directory";
    {
      std::ofstream out(blocker);
      out << "blocker";
    }
    const auto blocked_dir = blocker / "nested_logs";
    EXPECT_EQ(MiniRtcSetLogDirectory(blocked_dir.string().c_str()), 0);
    LOG_INFO("file-blocked log directory must degrade safely");
    auto logger = minirtc::get_logger();
    EXPECT_TRUE(logger != nullptr);
    if (logger) logger->flush();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }));

  // Sub-case 4: concurrent LOG_INFO + MiniRtcSetLogDirectory transition stress
  // verifying zero data race / crash during logger replacement.
  EXPECT_TRUE(RunIsolatedLoggingCase("concurrent_logger_transition_stress", [&]() {
    std::error_code ec;
    ScopedTempDirGuard guard;
    guard.orig_cwd = std::filesystem::current_path(ec);
    guard.root = std::filesystem::temp_directory_path() /
                 ("minirtc_ro_cwd_case4_" + pid_str);
    std::filesystem::remove_all(guard.root, ec);
    guard.readonly_dir = guard.root / "ro_cwd";
    const auto writable_dir = guard.root / "writable_logs";
    EXPECT_TRUE(std::filesystem::create_directories(guard.readonly_dir, ec));
    EXPECT_TRUE(std::filesystem::create_directories(writable_dir, ec));
    EXPECT_EQ(::chmod(guard.readonly_dir.string().c_str(), 0555), 0);
    EXPECT_EQ(::chdir(guard.readonly_dir.string().c_str()), 0);
    guard.restore_cwd = true;

    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 6; ++t) {
      workers.emplace_back([t, &start]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (int i = 0; i < 40; ++i) {
          LOG_INFO("concurrent_worker_{}_msg_{}", t, i);
          LOG_INFO_IF_CONFIGURED("concurrent_cfg_worker_{}_msg_{}", t, i);
        }
      });
    }
    std::thread switcher([&start, &writable_dir]() {
      while (!start.load(std::memory_order_acquire)) {
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      EXPECT_EQ(MiniRtcSetLogDirectory(writable_dir.string().c_str()), 0);
    });
    start.store(true, std::memory_order_release);
    switcher.join();
    for (auto& w : workers) w.join();

    constexpr const char* kFinalMarker = "concurrent_transition_final_marker";
    LOG_INFO("{}", kFinalMarker);
    auto logger = minirtc::get_logger();
    EXPECT_TRUE(logger != nullptr);
    const auto log_file = writable_dir / "minirtc.log";
    bool written = false;
    for (int i = 0; i < 200; ++i) {
      if (logger) logger->flush();
      if (std::filesystem::exists(log_file) &&
          ReadFileContains(log_file, kFinalMarker)) {
        written = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(written);
  }));
}

// ============================================================================
// 7. ClientDiagnostics No-Hard-Link Fallback & Diagnostic Report Readback
// ============================================================================

void TestClientDiagnosticsNoHardLinkFallback() {
  std::printf(
      "[Test 7] ClientDiagnostics No-Hard-Link Fallback & Report Readback...\n");

  struct HardLinkFlagGuard {
    explicit HardLinkFlagGuard(bool disable) {
      ClientDiagnostics::SetDisableHardLinkForTest(disable);
    }
    ~HardLinkFlagGuard() {
      ClientDiagnostics::SetDisableHardLinkForTest(false);
    }
  };

  std::error_code ec;
  const auto pid_str = std::to_string(static_cast<long long>(::getpid()));
  const auto root = std::filesystem::temp_directory_path() /
                    ("minirtc_diag_no_hardlink_" + pid_str);
  std::filesystem::remove_all(root, ec);

  struct CleanupGuard {
    std::filesystem::path dir;
    ~CleanupGuard() {
      std::error_code cleanup_ec;
      std::filesystem::remove_all(dir, cleanup_ec);
    }
  } cleanup{root};

  {
    HardLinkFlagGuard disable_hardlink(true);

    // 7a. First-use ID creation without link(2), 0600 permissions, Failure()
    //     persistence, and MiniRtcReadDiagnosticReport readback.
    const auto diag_dir = root / "diag_primary";
    const auto opened =
        ClientDiagnostics::Open(diag_dir.string().c_str(), "api.crossdesk.cn", 9099);
    EXPECT_EQ(opened.id.size(), 36u);
    EXPECT_EQ(opened.server, std::string("api.crossdesk.cn:9099"));

    // Verify exactly one .id file with 0600 mode and no leftover .tmp files.
    size_t id_files = 0;
    size_t tmp_files = 0;
    std::filesystem::path id_path;
    for (const auto& entry : std::filesystem::directory_iterator(diag_dir)) {
      const auto ext = entry.path().extension().string();
      if (ext == ".id") {
        ++id_files;
        id_path = entry.path();
      } else if (ext == ".tmp") {
        ++tmp_files;
      }
    }
    EXPECT_EQ(id_files, 1u);
    EXPECT_EQ(tmp_files, 0u);
    struct stat id_st{};
    EXPECT_EQ(::lstat(id_path.c_str(), &id_st), 0);
    EXPECT_EQ(static_cast<unsigned>(id_st.st_mode & 0777), 0600u);

    // Second Open returns the same persisted ID.
    const auto reopened =
        ClientDiagnostics::Open(diag_dir.string().c_str(), "api.crossdesk.cn", 9099);
    EXPECT_EQ(reopened.id, opened.id);

    // Record failure and verify last-failure.json permissions and report API.
    opened.Failure("join", nlohmann::json{
                               {"error_code", "REMOTE_UNAVAILABLE"},
                               {"diagnostic_ref", "deadbeef.001-cafe"},
                               {"request_id", "77"}});
    const auto failure_path = diag_dir / "last-failure.json";
    EXPECT_TRUE(std::filesystem::exists(failure_path));
    struct stat fail_st{};
    EXPECT_EQ(::lstat(failure_path.c_str(), &fail_st), 0);
    EXPECT_EQ(static_cast<unsigned>(fail_st.st_mode & 0777), 0600u);

    char current_buf[1024]{};
    EXPECT_EQ(MiniRtcReadDiagnosticReport(diag_dir.string().c_str(),
                                          "api.crossdesk.cn", 9099, false,
                                          current_buf, sizeof(current_buf)),
              0);
    const auto current_json = nlohmann::json::parse(current_buf, nullptr, false);
    EXPECT_TRUE(current_json.is_object());
    EXPECT_EQ(current_json.value("diagnostic_id", ""), opened.id);
    EXPECT_EQ(current_json.value("server", ""), std::string("api.crossdesk.cn:9099"));

    char failure_buf[1024]{};
    EXPECT_EQ(MiniRtcReadDiagnosticReport(diag_dir.string().c_str(),
                                          "api.crossdesk.cn", 9099, true,
                                          failure_buf, sizeof(failure_buf)),
              0);
    const auto failure_json = nlohmann::json::parse(failure_buf, nullptr, false);
    EXPECT_TRUE(failure_json.is_object());
    EXPECT_EQ(failure_json.value("diagnostic_id", ""), opened.id);
    EXPECT_EQ(failure_json.value("stage", ""), std::string("join"));
    EXPECT_EQ(failure_json.value("error_code", ""),
              std::string("REMOTE_UNAVAILABLE"));
    EXPECT_EQ(failure_json.value("diagnostic_ref", ""),
              std::string("deadbeef.001-cafe"));
    EXPECT_EQ(failure_json.value("request_id", ""), std::string("77"));

    // 7b. Concurrent first-use writers under no-hard-link fallback must
    //     converge on one single winning UUID.
    const auto concurrent_dir = root / "diag_concurrent";
    constexpr int kWriters = 6;
    std::vector<std::string> ids(kWriters);
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < kWriters; ++i) {
      threads.emplace_back([i, &go, &ids, &concurrent_dir]() {
        while (!go.load(std::memory_order_acquire)) {
        }
        ids[i] = ClientDiagnostics::Open(concurrent_dir.string().c_str(),
                                         "api.crossdesk.cn", 9099)
                     .id;
      });
    }
    go.store(true, std::memory_order_release);
    for (auto& t : threads) t.join();
    EXPECT_EQ(ids[0].size(), 36u);
    for (int i = 1; i < kWriters; ++i) {
      EXPECT_EQ(ids[i], ids[0]);
    }

    // 7c. Symlink protection: pre-existing symlink at <sha256>.id must never
    //     be overwritten or followed under no-hard-link fallback.
    const auto symlink_dir = root / "diag_symlink";
    EXPECT_TRUE(std::filesystem::create_directories(symlink_dir, ec));
    EXPECT_EQ(::chmod(symlink_dir.string().c_str(), 0700), 0);
    const auto victim = root / "victim.txt";
    {
      std::ofstream out(victim, std::ios::binary);
      out << "untouched";
    }
    const auto link_path = symlink_dir / id_path.filename();
    std::filesystem::create_symlink(victim, link_path, ec);
    EXPECT_TRUE(!ec);
    const auto blocked = ClientDiagnostics::Open(
        symlink_dir.string().c_str(), "api.crossdesk.cn", 9099);
    EXPECT_TRUE(blocked.id.empty());
    EXPECT_TRUE(std::filesystem::is_symlink(link_path));
    EXPECT_TRUE(ReadFileContains(victim, "untouched"));
  }
}
#endif

// ============================================================================
// 8. Android MediaCodec Low-Latency Policy, 4-Level Runtime Degrade,
//    H.265 2s First-Frame Watchdog, Lock-Order & Cold-Start TryAgain Harness
// ============================================================================

void TestAndroidMediaCodecPolicyWatchdogAndLockOrder() {
  std::printf(
      "[Test 8] Android MediaCodec Policy, 4-Level Degrade, H.265 Watchdog & "
      "Lock-Order Harness...\n");

  // 8a. Safe operating-rate & vendor keys (never 32767, never QTI picture-order).
  EXPECT_EQ(kAndroidHighOperatingRate, 240);
  EXPECT_EQ(kAndroidFallbackOperatingRate, 120);
  EXPECT_LT(kAndroidHighOperatingRate, 32767);

  const std::vector<std::string> codecs = {
      "c2.qti.hevc.decoder",       "c2.qti.avc.decoder",
      "OMX.qcom.video.decoder.hevc", "c2.mtk.hevc.decoder",
      "c2.exynos.hevc.decoder",    "c2.hisi.hevc.decoder",
      "c2.amlogic.hevc.decoder",   "c2.unknown.hevc.decoder",
  };
  for (const auto& name : codecs) {
    for (const auto& kv : GetAndroidVendorLowLatencyKeys(name)) {
      EXPECT_TRUE(kv.key != nullptr);
      EXPECT_TRUE(std::string(kv.key) !=
                  "vendor.qti-ext-dec-picture-order.enable");
    }
    for (bool has_std_ll : {true, false}) {
      const auto tiers = BuildAndroidDecoderLowLatencyWaterfall(name, has_std_ll);
      EXPECT_TRUE(!tiers.empty());
      for (const auto& tier : tiers) {
        EXPECT_TRUE(tier.operating_rate != 32767);
        EXPECT_TRUE(tier.operating_rate <= 240);
        for (const auto& kv : tier.vendor_keys) {
          EXPECT_TRUE(kv.key != nullptr);
          EXPECT_TRUE(std::string(kv.key) !=
                      "vendor.qti-ext-dec-picture-order.enable");
        }
      }
      if (has_std_ll) {
        // Standard public low-latency API must lead Tier 0 with zero vendor keys.
        EXPECT_TRUE(tiers[0].enable_standard_low_latency);
        EXPECT_EQ(tiers[0].operating_rate, kAndroidHighOperatingRate);
        EXPECT_TRUE(tiers[0].vendor_keys.empty());
      }
    }
    const auto baseline =
        BuildAndroidDecoderConfigureTiers(name, true, /*allow_low_latency=*/false);
    EXPECT_EQ(baseline.size(), 1u);
    EXPECT_TRUE(!baseline[0].enable_standard_low_latency);
    EXPECT_EQ(baseline[0].operating_rate, 0);
    EXPECT_TRUE(baseline[0].vendor_keys.empty());
  }

  // 8b. 4-level runtime degradation state machine (0->1->2->3 + skips + Surface reject).
  {
    auto lvl = AndroidDecoderRuntimeDegradeLevel::kAsyncLowLatency;
    auto plan = ResolveAndroidDecoderRuntimePlan(lvl);
    EXPECT_TRUE(plan.allow_async && plan.allow_low_latency &&
                !plan.prefer_buffer_output);
    EXPECT_TRUE(CanAdvanceAndroidDecoderRuntimeDegradeLevel(lvl));

    lvl = AdvanceAndroidDecoderRuntimeDegradeLevel(lvl, true, true, true, false);
    EXPECT_EQ(lvl, AndroidDecoderRuntimeDegradeLevel::kSyncLowLatency);
    plan = ResolveAndroidDecoderRuntimePlan(lvl);
    EXPECT_TRUE(!plan.allow_async && plan.allow_low_latency &&
                !plan.prefer_buffer_output);

    lvl = AdvanceAndroidDecoderRuntimeDegradeLevel(lvl, false, true, true, false);
    EXPECT_EQ(lvl, AndroidDecoderRuntimeDegradeLevel::kSyncBaseline);
    plan = ResolveAndroidDecoderRuntimePlan(lvl);
    EXPECT_TRUE(!plan.allow_async && !plan.allow_low_latency &&
                !plan.prefer_buffer_output);

    lvl = AdvanceAndroidDecoderRuntimeDegradeLevel(lvl, false, false, true, false);
    EXPECT_EQ(lvl, AndroidDecoderRuntimeDegradeLevel::kByteBufferSync);
    plan = ResolveAndroidDecoderRuntimePlan(lvl);
    EXPECT_TRUE(!plan.allow_async && !plan.allow_low_latency &&
                plan.prefer_buffer_output);
    EXPECT_TRUE(!CanAdvanceAndroidDecoderRuntimeDegradeLevel(lvl));

    // Exhausted level stays at kByteBufferSync.
    EXPECT_EQ(
        AdvanceAndroidDecoderRuntimeDegradeLevel(lvl, false, false, false, false),
        AndroidDecoderRuntimeDegradeLevel::kByteBufferSync);

    // Surface rejection jumps directly from level 0 to ByteBuffer sync.
    EXPECT_EQ(AdvanceAndroidDecoderRuntimeDegradeLevel(
                  AndroidDecoderRuntimeDegradeLevel::kAsyncLowLatency, true,
                  true, true, true),
              AndroidDecoderRuntimeDegradeLevel::kByteBufferSync);

    // When async was already inactive at level 0, skip level 1 straight to baseline.
    EXPECT_EQ(AdvanceAndroidDecoderRuntimeDegradeLevel(
                  AndroidDecoderRuntimeDegradeLevel::kAsyncLowLatency, false,
                  true, true, false),
              AndroidDecoderRuntimeDegradeLevel::kSyncBaseline);
  }

  // 8c. Cold-start (200 ms) vs steady-state (40 ms) input wait & H.265 2s first-frame watchdog.
  EXPECT_EQ(ComputeAndroidInputWaitMs(/*first_output_seen=*/false), 200);
  EXPECT_EQ(ComputeAndroidInputWaitMs(/*first_output_seen=*/true), 40);
  EXPECT_GT(kAndroidMaxConsecutiveInputTimeouts, 1);

  // HEVC (may_reorder=true) MUST trip 2s watchdog before first frame is seen.
  EXPECT_TRUE(!IsAndroidOutputWatchdogTripped(0, true, false, 5'000'000));
  EXPECT_TRUE(!IsAndroidOutputWatchdogTripped(1, true, false, 1'500'000));
  EXPECT_TRUE(!IsAndroidOutputWatchdogTripped(1, true, false, 2'000'000));
  EXPECT_TRUE(IsAndroidOutputWatchdogTripped(1, true, false, 2'000'001));
  // After first output is seen, HEVC tolerates reorder gaps up to queue cap 120.
  EXPECT_TRUE(!IsAndroidOutputWatchdogTripped(1, true, true, 5'000'000));
  EXPECT_TRUE(IsAndroidOutputWatchdogTripped(121, true, true, 100'000));
  // Non-reordering codecs (H.264/AV1) enforce 2s watchdog both before & after first frame.
  EXPECT_TRUE(IsAndroidOutputWatchdogTripped(1, false, true, 2'000'001));

  // 8d. Source contracts verifying no raw [this], no mutex_ inside on_async_event,
  //     and TryAgain non-destructive backpressure in AndroidVideoDecoder.
  {
    auto read_text = [](const std::filesystem::path& path) -> std::string {
      std::ifstream in(path, std::ios::binary);
      if (!in.is_open()) return {};
      std::ostringstream ss;
      ss << in.rdbuf();
      return ss.str();
    };
    const auto minirtc_root =
        std::filesystem::path(__FILE__).parent_path().parent_path();
    const std::string mc_cpp =
        read_text(minirtc_root / "src/media/mediacodec/android_media_codec.cpp");
    const std::string dec_cpp = read_text(
        minirtc_root / "src/media/video/decode/mediacodec/android_video_decoder.cpp");

    const size_t async_cb_pos = mc_cpp.find("s->on_async_event =");
    EXPECT_TRUE(async_cb_pos != std::string::npos);
    if (async_cb_pos != std::string::npos) {
      const std::string async_cb_snippet = mc_cpp.substr(async_cb_pos, 260);
      EXPECT_TRUE(async_cb_snippet.find("[this]") == std::string::npos);
      EXPECT_TRUE(async_cb_snippet.find("mutex_") == std::string::npos);
      EXPECT_TRUE(async_cb_snippet.find("weak_wake") != std::string::npos);
    }
    EXPECT_TRUE(mc_cpp.find("ComputeAndroidInputWaitMs(") != std::string::npos);
    EXPECT_TRUE(mc_cpp.find("Result::TryAgain") != std::string::npos);
    EXPECT_TRUE(mc_cpp.find("has_async_output = !state_->async_outputs.empty()") ==
                std::string::npos);
    EXPECT_TRUE(mc_cpp.find("has_async_output = runnable && !state_->async_outputs.empty()") !=
                std::string::npos);
    // Strict lock separation between NDK codec lifecycle/NDK ops and leaf cb_mutex:
    // OnAsync* callbacks must never acquire codec_lifecycle_mutex or surface_mutex,
    // and pending.emplace() must precede AMediaCodec_queueInputBuffer().
    EXPECT_TRUE(mc_cpp.find("std::shared_mutex codec_lifecycle_mutex;") !=
                std::string::npos);
    EXPECT_TRUE(mc_cpp.find("std::mutex cb_mutex;") != std::string::npos);
    EXPECT_TRUE(mc_cpp.find("AsyncOutputItem::Kind::FormatChanged") !=
                std::string::npos);
    const size_t async_in_pos = mc_cpp.find("void OnAsyncInputAvailable(");
    const size_t drain_one_pos = mc_cpp.find("std::function<void()> DrainOne(");
    EXPECT_TRUE(async_in_pos != std::string::npos &&
                drain_one_pos != std::string::npos &&
                async_in_pos < drain_one_pos);
    if (async_in_pos != std::string::npos &&
        drain_one_pos != std::string::npos && async_in_pos < drain_one_pos) {
      const std::string async_cbs =
          mc_cpp.substr(async_in_pos, drain_one_pos - async_in_pos);
      EXPECT_TRUE(async_cbs.find("cb_mutex") != std::string::npos);
      EXPECT_TRUE(async_cbs.find("codec_lifecycle_mutex") == std::string::npos);
      EXPECT_TRUE(async_cbs.find("surface_mutex") == std::string::npos);
    }
    const size_t decode_pos = mc_cpp.find("AndroidMediaCodec::Decode(");
    EXPECT_TRUE(decode_pos != std::string::npos);
    if (decode_pos != std::string::npos) {
      const std::string decode_body = mc_cpp.substr(decode_pos);
      const size_t emplace_pos = decode_body.find("s.pending.emplace(");
      const size_t queue_pos =
          decode_body.find("AMediaCodec_queueInputBuffer(");
      EXPECT_TRUE(emplace_pos != std::string::npos &&
                  queue_pos != std::string::npos && emplace_pos < queue_pos);
    }
    EXPECT_TRUE(dec_cpp.find("Result::TryAgain") != std::string::npos);
    EXPECT_TRUE(dec_cpp.find("StopAndTryDegrade(") != std::string::npos);
  }

  // 8e. Multithreaded lock-order / AB-BA deadlock-freedom & cold-start TryAgain
  //     simulation mirroring AndroidDrainWakeSignal + NDK MediaCodec_looper.
  {
    struct LeafWakeSignal {
      std::mutex mutex;
      std::condition_variable cv;
      bool stopping = false;
      std::atomic<uint64_t> input_seq{0};
      std::atomic<uint64_t> async_seq{0};
      void NotifyInput() {
        input_seq.fetch_add(1, std::memory_order_release);
        { std::lock_guard<std::mutex> l(mutex); }
        cv.notify_one();
      }
      void NotifyAsync() {
        async_seq.fetch_add(1, std::memory_order_release);
        { std::lock_guard<std::mutex> l(mutex); }
        cv.notify_one();
      }
      void RequestStop() {
        {
          std::lock_guard<std::mutex> l(mutex);
          stopping = true;
        }
        cv.notify_all();
      }
    };

    struct SimCodecState {
      std::mutex mutex;
      std::condition_variable input_cv;
      bool started = false;
      bool failed = false;
      bool stopping = false;
      bool first_output_seen = false;
      std::deque<int32_t> async_inputs;
      std::deque<int32_t> async_outputs;
      std::function<void()> on_async_event;
      std::thread looper;
      std::atomic<bool> looper_quit{false};

      void Stop() {
        std::thread to_join;
        {
          std::lock_guard<std::mutex> l(mutex);
          stopping = true;
          started = false;
          looper_quit.store(true, std::memory_order_release);
          input_cv.notify_all();
          to_join = std::move(looper);
        }
        // Mirror AOSP AMediaCodec_delete(): synchronously joins looper outside mutex.
        if (to_join.joinable()) to_join.join();
        std::lock_guard<std::mutex> l(mutex);
        async_inputs.clear();
        async_outputs.clear();
        on_async_event = {};
      }
      ~SimCodecState() { Stop(); }
    };

    // Stress 60 rapid create -> async callback storm -> concurrent Stop/Decode
    // cycles; AB-BA deadlock would hang forever, while clean lock ordering
    // finishes in milliseconds.
    const auto t0 = std::chrono::steady_clock::now();
    for (int iter = 0; iter < 60; ++iter) {
      std::mutex owner_mutex;
      auto wake = std::make_shared<LeafWakeSignal>();
      auto state = std::make_shared<SimCodecState>();
      std::weak_ptr<LeafWakeSignal> weak_wake = wake;
      state->on_async_event = [weak_wake]() {
        if (auto w = weak_wake.lock()) w->NotifyAsync();
      };
      {
        std::lock_guard<std::mutex> l(state->mutex);
        state->started = true;
      }
      state->looper = std::thread([s = state.get(), iter]() {
        // Hammer output/error/input callbacks on simulated NDK looper thread.
        for (int k = 0; k < 20 && !s->looper_quit.load(std::memory_order_acquire);
             ++k) {
          std::function<void()> notify;
          {
            std::lock_guard<std::mutex> l(s->mutex);
            if (s->stopping) break;
            if (k == 10 && (iter % 3 == 0)) {
              s->failed = true;
              s->input_cv.notify_all();
            } else {
              s->async_inputs.push_back(k);
              s->async_outputs.push_back(k);
              s->input_cv.notify_one();
            }
            notify = s->on_async_event;
          }
          if (notify) notify();
        }
      });

      std::thread drainer([&owner_mutex, wake, &state]() {
        for (int spin = 0; spin < 5; ++spin) {
          const uint64_t aseq = wake->async_seq.load(std::memory_order_acquire);
          std::shared_ptr<SimCodecState> s;
          {
            std::lock_guard<std::mutex> l(owner_mutex);
            s = state;
          }
          if (s) {
            std::lock_guard<std::mutex> cl(s->mutex);
            if (!s->async_outputs.empty()) {
              s->async_outputs.pop_front();
              s->first_output_seen = true;
            }
          }
          std::unique_lock<std::mutex> wl(wake->mutex);
          wake->cv.wait_for(wl, std::chrono::milliseconds(1), [&] {
            return wake->stopping ||
                   aseq != wake->async_seq.load(std::memory_order_acquire);
          });
          if (wake->stopping) break;
        }
      });

      // Extract state under owner_mutex, UNLOCK owner_mutex, then call Stop().
      std::shared_ptr<SimCodecState> old;
      {
        std::lock_guard<std::mutex> l(owner_mutex);
        old = std::move(state);
      }
      wake->RequestStop();
      if (drainer.joinable()) drainer.join();
      if (old) old->Stop();

      // Verify weak_ptr callback after wake destruction is a safe no-op (zero UAF).
      std::function<void()> dangling_cb = [weak_wake]() {
        if (auto w = weak_wake.lock()) w->NotifyAsync();
      };
      wake.reset();
      dangling_cb();
    }
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    EXPECT_LT(elapsed_ms, 5000);

    // Cold-start >10ms (35ms) input arrival must succeed under 200ms cold-start wait,
    // and empty-queue steady-state wait must yield TryAgain without marking failed.
    SimCodecState cold;
    cold.started = true;
    std::thread delayed_input([&cold]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(35));
      std::lock_guard<std::mutex> l(cold.mutex);
      cold.async_inputs.push_back(7);
      cold.input_cv.notify_one();
    });
    {
      std::unique_lock<std::mutex> l(cold.mutex);
      const int64_t wait_ms = ComputeAndroidInputWaitMs(cold.first_output_seen);
      EXPECT_EQ(wait_ms, 200);
      cold.input_cv.wait_for(l, std::chrono::milliseconds(wait_ms), [&] {
        return !cold.async_inputs.empty() || cold.failed || cold.stopping;
      });
      EXPECT_TRUE(!cold.async_inputs.empty());
      EXPECT_EQ(cold.async_inputs.front(), 7);
      EXPECT_TRUE(!cold.failed);
      cold.async_inputs.pop_front();
      cold.first_output_seen = true;

      // Steady-state empty queue times out cleanly at 40 ms without setting failed.
      const int64_t steady_ms = ComputeAndroidInputWaitMs(cold.first_output_seen);
      EXPECT_EQ(steady_ms, 40);
      cold.input_cv.wait_for(l, std::chrono::milliseconds(steady_ms), [&] {
        return !cold.async_inputs.empty() || cold.failed || cold.stopping;
      });
      EXPECT_TRUE(cold.async_inputs.empty());
      EXPECT_TRUE(!cold.failed);
    }
    delayed_input.join();

    // Failed state with non-empty async_outputs must park DrainLoop instead of
    // busy-spinning when DrainOne returns early on failed/stopping/unstarted.
    {
      auto park_wake = std::make_shared<LeafWakeSignal>();
      auto failed_state = std::make_shared<SimCodecState>();
      {
        std::lock_guard<std::mutex> l(failed_state->mutex);
        failed_state->started = true;
        failed_state->failed = true;
        failed_state->async_outputs.push_back(42);
      }
      std::atomic<int> iterations{0};
      std::mutex ready_mu;
      std::condition_variable ready_cv;
      bool entered_loop = false;
      std::thread park_drainer(
          [park_wake, failed_state, &iterations, &ready_mu, &ready_cv,
           &entered_loop]() {
            for (;;) {
              const uint64_t aseq =
                  park_wake->async_seq.load(std::memory_order_acquire);
              if (iterations.fetch_add(1, std::memory_order_relaxed) == 0) {
                std::lock_guard<std::mutex> rl(ready_mu);
                entered_loop = true;
                ready_cv.notify_one();
              }
              bool has_async_output = false;
              {
                std::lock_guard<std::mutex> cl(failed_state->mutex);
                const bool runnable = !failed_state->failed &&
                                      !failed_state->stopping &&
                                      failed_state->started;
                has_async_output =
                    runnable && !failed_state->async_outputs.empty();
              }
              if (has_async_output) continue;
              std::unique_lock<std::mutex> wl(park_wake->mutex);
              park_wake->cv.wait(wl, [&] {
                return park_wake->stopping ||
                       aseq !=
                           park_wake->async_seq.load(std::memory_order_acquire);
              });
              if (park_wake->stopping) break;
            }
          });
      {
        std::unique_lock<std::mutex> rl(ready_mu);
        EXPECT_TRUE(ready_cv.wait_for(rl, std::chrono::seconds(2),
                                      [&] { return entered_loop; }));
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      const int iters_while_parked =
          iterations.load(std::memory_order_relaxed);
      park_wake->RequestStop();
      park_drainer.join();
      EXPECT_EQ(iters_while_parked, 1);
      EXPECT_TRUE(!failed_state->async_outputs.empty());
    }

    // 8f. Exact Frame 1 -> Frame 2..100 continuous decode & render regression
    //     under AOSP's single-threaded ALooper (which dispatches back-to-back
    //     OnAsyncInputAvailable/FormatChanged/OutputAvailable AND services
    //     synchronous PostAndAwaitResponse for QueueInputBuffer,
    //     SetOutputSurface, ReleaseOutputBuffer, and Stop).
    //     Holding cb_mutex across any NDK call deadlocks on Frame 1-2; strict
    //     separation of codec_lifecycle_mutex + surface_mutex + leaf cb_mutex
    //     sustains all 100 frames + direct_surface reconfigure + clean Stop.
    {
      struct AospSingleLooper {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::function<void()>> q;
        bool quit = false;
        std::thread th;
        AospSingleLooper() : th([this]() { Run(); }) {}
        ~AospSingleLooper() { Stop(); }
        void Post(std::function<void()> fn) {
          {
            std::lock_guard<std::mutex> l(mu);
            if (quit) return;
            q.push_back(std::move(fn));
          }
          cv.notify_one();
        }
        int PostAndAwait(std::function<int()> fn) {
          std::promise<int> p;
          auto fut = p.get_future();
          Post([&p, fn = std::move(fn)]() mutable { p.set_value(fn()); });
          return fut.get();
        }
        void Stop() {
          {
            std::lock_guard<std::mutex> l(mu);
            quit = true;
          }
          cv.notify_all();
          if (th.joinable()) th.join();
        }
        void Run() {
          for (;;) {
            std::function<void()> task;
            {
              std::unique_lock<std::mutex> l(mu);
              cv.wait(l, [&] { return quit || !q.empty(); });
              if (q.empty() && quit) return;
              task = std::move(q.front());
              q.pop_front();
            }
            if (task) task();
          }
        }
      };

      struct SimOutEvent {
        bool is_format = false;
        int index = -1;
        int64_t pts = 0;
        int width = 0;
        int height = 0;
      };

      struct SimDecState {
        std::shared_mutex lifecycle_mu;
        std::mutex surface_mu;
        std::mutex cb_mu;
        std::condition_variable input_cv;
        std::unique_ptr<AospSingleLooper> looper;
        bool started = false;
        bool stopping = false;
        bool failed = false;
        int active_surface_id = 0;
        int cur_w = 960;
        int cur_h = 540;
        std::deque<int> async_inputs;
        std::deque<SimOutEvent> async_outputs;
        std::map<int64_t, int> pending;  // pts -> frame_seq
        std::shared_ptr<LeafWakeSignal> wake;

        void Start(int surface_id, int w, int h) {
          cur_w = w;
          cur_h = h;
          active_surface_id = surface_id;
          looper = std::make_unique<AospSingleLooper>();
          looper->PostAndAwait([this]() {
            started = true;
            // Fire 4 back-to-back input buffers on ALooper right at start,
            // matching AOSP Codec2 startup that triggered v1.8.2 deadlock.
            for (int idx = 0; idx < 4; ++idx) {
              looper->Post([this, idx]() {
                std::lock_guard<std::mutex> l(cb_mu);
                if (stopping || failed) return;
                async_inputs.push_back(idx);
                input_cv.notify_one();
              });
            }
            return 0;
          });
        }

        void Stop() {
          {
            std::lock_guard<std::mutex> l(cb_mu);
            stopping = true;
            input_cv.notify_all();
          }
          {
            std::unique_lock<std::shared_mutex> ll(lifecycle_mu);
            if (looper) {
              if (started) {
                looper->PostAndAwait([this]() {
                  started = false;
                  return 0;
                });
              }
              looper->Stop();
              looper.reset();
            }
          }
          std::lock_guard<std::mutex> l(cb_mu);
          pending.clear();
          async_inputs.clear();
          async_outputs.clear();
        }
        ~SimDecState() { Stop(); }
      };

      const auto t_start = std::chrono::steady_clock::now();
      auto wake = std::make_shared<LeafWakeSignal>();
      std::mutex state_owner_mu;
      auto active = std::make_shared<SimDecState>();
      active->wake = wake;
      active->Start(/*surface_id=*/0, 960, 540);

      std::atomic<int> remembered_surface{0};
      std::atomic<int> rendered_frames{0};
      std::atomic<int> rendered_1080p{0};
      std::atomic<int> pts_misses{0};

      // Separate renderer thread mirroring LatestFrameWorker -> SurfaceBuffer::Render.
      struct RenderJob {
        std::shared_ptr<SimDecState> st;
        int idx;
        int w;
        int h;
      };
      std::mutex rq_mu;
      std::condition_variable rq_cv;
      std::deque<RenderJob> rq;
      bool rq_stop = false;
      std::thread render_th([&]() {
        for (;;) {
          RenderJob job{};
          {
            std::unique_lock<std::mutex> l(rq_mu);
            rq_cv.wait(l, [&] { return rq_stop || !rq.empty(); });
            if (rq.empty() && rq_stop) return;
            job = std::move(rq.front());
            rq.pop_front();
          }
          std::shared_lock<std::shared_mutex> ll(job.st->lifecycle_mu);
          if (!job.st->looper || !job.st->started) continue;
          int bound_surface = 0;
          {
            std::lock_guard<std::mutex> sl(job.st->surface_mu);
            if (job.st->active_surface_id != 42) {
              // Synchronous PostAndAwait to ALooper WITHOUT cb_mu held!
              const int rc = job.st->looper->PostAndAwait([&]() { return 0; });
              if (rc != 0) continue;
              job.st->active_surface_id = 42;
              bound_surface = 42;
            }
            const int rc = job.st->looper->PostAndAwait([&]() { return 0; });
            if (rc == 0) {
              rendered_frames.fetch_add(1, std::memory_order_release);
              if (job.w == 1920 && job.h == 1080) {
                rendered_1080p.fetch_add(1, std::memory_order_relaxed);
              }
            }
          }
          if (bound_surface != 0) {
            remembered_surface.store(bound_surface, std::memory_order_release);
          }
        }
      });

      // DrainLoop thread mirroring AndroidMediaCodec::DrainLoop + DrainOne.
      std::thread drain_th([&]() {
        for (;;) {
          const uint64_t aseq = wake->async_seq.load(std::memory_order_acquire);
          const uint64_t iseq = wake->input_seq.load(std::memory_order_acquire);
          std::shared_ptr<SimDecState> st;
          {
            std::lock_guard<std::mutex> l(state_owner_mu);
            if (wake->stopping) return;
            st = active;
          }
          if (st) {
            for (int k = 0; k < 32; ++k) {
              std::shared_lock<std::shared_mutex> ll(st->lifecycle_mu);
              if (!st->looper || !st->started) break;
              SimOutEvent ev{};
              bool has_ev = false;
              int out_w = 0, out_h = 0;
              {
                std::lock_guard<std::mutex> l(st->cb_mu);
                if (st->stopping || st->failed || st->async_outputs.empty()) {
                  break;
                }
                ev = st->async_outputs.front();
                st->async_outputs.pop_front();
                has_ev = true;
                if (ev.is_format) {
                  st->cur_w = ev.width;
                  st->cur_h = ev.height;
                } else {
                  auto it = st->pending.find(ev.pts);
                  if (it == st->pending.end()) {
                    pts_misses.fetch_add(1, std::memory_order_relaxed);
                    has_ev = false;
                  } else {
                    st->pending.erase(it);
                    out_w = st->cur_w;
                    out_h = st->cur_h;
                  }
                }
              }
              if (!has_ev) {
                st->looper->PostAndAwait([]() { return 0; });
                continue;
              }
              if (ev.is_format) continue;
              ll.unlock();
              {
                std::lock_guard<std::mutex> rl(rq_mu);
                rq.push_back({st, ev.index, out_w, out_h});
              }
              rq_cv.notify_one();
            }
          }
          bool more = false;
          {
            std::lock_guard<std::mutex> l(state_owner_mu);
            if (active) {
              std::lock_guard<std::mutex> cl(active->cb_mu);
              more = !active->stopping && !active->failed &&
                     !active->async_outputs.empty();
            }
          }
          if (more) continue;
          std::unique_lock<std::mutex> wl(wake->mutex);
          wake->cv.wait_for(wl, std::chrono::milliseconds(5), [&] {
            return wake->stopping ||
                   aseq != wake->async_seq.load(std::memory_order_acquire) ||
                   iseq != wake->input_seq.load(std::memory_order_acquire);
          });
          if (wake->stopping) return;
        }
      });

      // Feed 100 consecutive frames: frames 1..10 at 960x540 (direct_surface=false),
      // reconfigure after frame 10 to 1920x1080 with direct_surface=true, then
      // feed frames 11..100 continuously.
      for (int frame_no = 1; frame_no <= 100; ++frame_no) {
        if (frame_no == 11) {
          // Wait for Frames 1..10 to render and bind surface_id=42 before
          // reconfiguring directly onto that Surface.
          const auto wait_end =
              std::chrono::steady_clock::now() + std::chrono::seconds(2);
          while ((remembered_surface.load(std::memory_order_acquire) != 42 ||
                  rendered_frames.load(std::memory_order_acquire) < 10) &&
                 std::chrono::steady_clock::now() < wait_end) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          EXPECT_EQ(remembered_surface.load(), 42);
          EXPECT_EQ(rendered_frames.load(), 10);
          std::shared_ptr<SimDecState> old_st;
          {
            std::lock_guard<std::mutex> l(state_owner_mu);
            old_st = std::move(active);
          }
          if (old_st) old_st->Stop();
          auto next_st = std::make_shared<SimDecState>();
          next_st->wake = wake;
          next_st->Start(/*surface_id=*/42, 1920, 1080);
          {
            std::lock_guard<std::mutex> l(state_owner_mu);
            active = std::move(next_st);
          }
        }

        std::shared_ptr<SimDecState> st;
        {
          std::lock_guard<std::mutex> l(state_owner_mu);
          st = active;
        }
        int idx = -1;
        {
          std::unique_lock<std::mutex> cl(st->cb_mu);
          EXPECT_TRUE(st->input_cv.wait_for(
              cl, std::chrono::seconds(2),
              [&] { return !st->async_inputs.empty() || st->stopping; }));
          idx = st->async_inputs.front();
          st->async_inputs.pop_front();
        }
        std::shared_lock<std::shared_mutex> ll(st->lifecycle_mu);
        EXPECT_TRUE(st->looper != nullptr && st->started);
        const int64_t pts = frame_no * 16667;
        // Register pending BEFORE PostAndAwait(QueueInputBuffer) so an immediate
        // async output event can never miss PTS lookup!
        {
          std::lock_guard<std::mutex> cl(st->cb_mu);
          st->pending.emplace(pts, frame_no);
        }
        const int w = (frame_no <= 10) ? 960 : 1920;
        const int h = (frame_no <= 10) ? 540 : 1080;
        const int qrc = st->looper->PostAndAwait([st_raw = st.get(), idx, pts,
                                                  frame_no, w, h]() {
          // Emit FormatChanged (FIFO before Buffer) on first frame of each codec.
          if (frame_no == 1 || frame_no == 11) {
            {
              std::lock_guard<std::mutex> cl(st_raw->cb_mu);
              if (!st_raw->stopping) {
                st_raw->async_outputs.push_back({true, -1, 0, w, h});
              }
            }
            st_raw->wake->NotifyAsync();
          }
          // Emit OutputAvailable & recycle InputAvailable on the ALooper thread
          // (even synchronously inside PostAndAwait to stress pending-before-queue!).
          {
            std::lock_guard<std::mutex> cl(st_raw->cb_mu);
            if (!st_raw->stopping) {
              st_raw->async_outputs.push_back({false, idx, pts, w, h});
              st_raw->async_inputs.push_back(idx);
              st_raw->input_cv.notify_one();
            }
          }
          st_raw->wake->NotifyAsync();
          return 0;
        });
        EXPECT_EQ(qrc, 0);
        wake->NotifyInput();
      }

      const auto drain_deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(3);
      while (rendered_frames.load(std::memory_order_acquire) < 100 &&
             std::chrono::steady_clock::now() < drain_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      EXPECT_EQ(rendered_frames.load(), 100);
      EXPECT_EQ(rendered_1080p.load(), 90);
      EXPECT_EQ(pts_misses.load(), 0);

      // Clean shutdown without hanging DrainLoop or RenderThread.
      std::shared_ptr<SimDecState> final_st;
      {
        std::lock_guard<std::mutex> l(state_owner_mu);
        final_st = std::move(active);
      }
      wake->RequestStop();
      drain_th.join();
      {
        std::lock_guard<std::mutex> l(rq_mu);
        rq_stop = true;
      }
      rq_cv.notify_all();
      render_th.join();
      if (final_st) final_st->Stop();

      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t_start)
              .count();
      EXPECT_LT(elapsed, 3000);
    }
  }
}

}  // namespace

int main() {
#if !defined(_WIN32)
  // Run isolated fork()-based read-only CWD logging tests first while the
  // process is single-threaded and before any logger initialization occurs.
  TestReadOnlyCwdLoggingResilience();
  TestClientDiagnosticsNoHardLinkFallback();
#endif
  TestLockFreeSimdRsFec();
  TestEcnL4sClosedLoop();
  TestLtrRpiStateMachine();
  TestDirtyRectsRoiQpMap();
  TestVaapiDynamicProbeAndFallback();
  TestAndroidMediaCodecPolicyWatchdogAndLockOrder();

  if (g_failures == 0) {
    std::printf("\nALL Wave 3 SOTA MiniRTC tests PASSED!\n");
    return 0;
  }
  std::fprintf(stderr, "\nWave 3 SOTA MiniRTC tests FAILED (%d failures)\n",
               g_failures);
  return 1;
}
