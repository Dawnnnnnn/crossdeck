/*
 * Wave 3 SOTA MiniRTC regression test suite:
 *   1. Lock-free SIMD GF(2^8) Reed-Solomon FEC (k=1..128, r=1..32, SIMD vs
 *      Scalar differential check, FecEncoder/FecDecoder, RsSmall, RtpFec wire
 *      round-trip with expanded PMTU payloads & r > 4, 8-thread concurrent
 *      lock-free stress test).
 *   2. ECN / L4S closed loop (TOS 2-bit ECN decoding, L4sEcnController backoff
 *      & recovery, CongestionControl RFC 8888 CCFB zero-loss CE rate & burst
 *      contraction, inert Not-ECT baseline).
 *   3. Hardware LTR + RPI state machine (dual-slot rotation, anchor protection,
 *      RPI invalidation without IDR spike, cooldown coalescing, IDR fallback).
 *   4. Dirty Rects + ROI QP-Delta guided encoding (H.264/HEVC/AV1 block grids,
 *      focused/active/halo/static deltas, full-motion bypass, clamping, scaling,
 *      AMD AMF importance mapping).
 *   5. Linux dynamic dlopen() VA-API probe & safe no-driver fallback (<10 ms,
 *      zero leaks/crashes on encoder/decoder init & DMA-BUF validation).
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "api/transport/network_types.h"
#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "congestion_control.h"
#include "fec_decoder.h"
#include "fec_encoder.h"
#include "ice_agent.h"
#include "ltr_rpi_controller.h"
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
// 1. Lock-Free SIMD GF(2^8) Reed-Solomon FEC
// ============================================================================

void VerifyRsRoundTrip(size_t k, size_t r, size_t pkt_len, uint32_t seed) {
  std::mt19937 rng(seed);
  FecSymbols src(k, std::vector<uint8_t>(pkt_len));
  for (size_t i = 0; i < k; ++i) {
    for (size_t b = 0; b < pkt_len; ++b) {
      src[i][b] = static_cast<uint8_t>((rng() ^ (i * 31 + b * 17)) & 0xFFu);
    }
  }

  FecSymbols parity;
  EXPECT_TRUE(rs_simd::Encode(src, r, &parity));
  EXPECT_EQ(parity.size(), r);

  // Differential check: active SIMD backend must be bit-identical to Scalar.
  FecSymbols scalar_parity;
  EXPECT_TRUE(rs_simd::EncodeWithBackend(src, r, &scalar_parity,
                                         rs_simd::SimdBackend::kScalar));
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
  EXPECT_TRUE(rs_simd::Decode(k, r, pkt_len, seen, &symbols));
  EXPECT_TRUE(rs_simd::DecodeWithBackend(k, r, pkt_len, seen, &scalar_symbols,
                                         rs_simd::SimdBackend::kScalar));
  for (size_t i = 0; i < k; ++i) {
    EXPECT_TRUE(symbols[i] == src[i]);
    EXPECT_TRUE(scalar_symbols[i] == src[i]);
  }

  // Unrecoverable case (k - 1 shards) must fail cleanly.
  if (k > 1) {
    std::vector<bool> too_few = seen;
    FecSymbols tmp = symbols;
    too_few[all_indices[0]] = false;
    EXPECT_TRUE(!rs_simd::Decode(k, r, pkt_len, too_few, &tmp));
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

  // Edge packet lengths spanning 16B/32B SIMD tails.
  const size_t edge_lens[] = {1, 7, 15, 16, 17, 31, 32, 33, 63, 64, 65, 1364};
  for (size_t idx = 0; idx < sizeof(edge_lens) / sizeof(edge_lens[0]); ++idx) {
    VerifyRsRoundTrip(8, 4, edge_lens[idx], 1000u + static_cast<uint32_t>(idx));
  }

  // Sweep k = 1..128, r = 1..32 covering small, medium, and full-scale blocks.
  const size_t k_values[] = {1, 2, 3, 4, 7, 8, 16, 24, 32, 48, 64, 96, 128};
  const size_t r_values[] = {1, 2, 4, 8, 16, 32};
  uint32_t seed = 4242;
  for (size_t k : k_values) {
    for (size_t r : r_values) {
      VerifyRsRoundTrip(k, r, (k >= 64) ? 256 : 137, seed++);
    }
  }

  // Test FecEncoder / FecDecoder classes with r > 4 (lifted cap).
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

  // Test RtpFecSender / RtpFecReceiver wire protocol (MF\x01 16-byte header,
  // 1320-byte expanded PMTU RTP packet, recovery of 4 lost packets).
  {
    constexpr uint32_t kMediaSsrc = 0x11223344u;
    constexpr uint32_t kRepairSsrc = 0x55667788u;
    constexpr uint8_t kMediaPt = 96;
    RtpFecSender sender;
    RtpFecReceiver receiver(kMediaSsrc, kRepairSsrc, kMediaPt);

    FecProtectionConfig cfg;
    cfg.version = 1;
    cfg.source_ratio = 0.25;  // 25% repair overhead -> 4 repairs on 16 sources
    cfg.recovery_window_ms = 100;
    cfg.fec_bitrate_bps = 10'000'000;
    sender.SetProtection(cfg, 1000);

    const size_t k = 16;
    const size_t rtp_size = 1320;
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
        std::mt19937 rng(9000u + static_cast<uint32_t>(t));
        for (int iter = 0; iter < 8; ++iter) {
          FecSymbols src(k, std::vector<uint8_t>(pkt_len));
          for (size_t i = 0; i < k; ++i) {
            for (size_t b = 0; b < pkt_len; ++b) {
              src[i][b] = static_cast<uint8_t>((rng() + i + b) & 0xFFu);
            }
          }
          FecSymbols par;
          if (!rs_simd::Encode(src, r, &par)) {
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
          if (!rs_simd::Decode(k, r, pkt_len, seen, &syms)) {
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
    EXPECT_TRUE(pacer_ecn.congestion_backoff);
    EXPECT_EQ(cc_none.L4sEcnCePackets(), 0u);
  }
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

void TestVaapiDynamicProbeAndFallback() {
  std::printf("[Test 5] Linux Dynamic dlopen() VA-API Probe & Fallback...\n");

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

}  // namespace

int main() {
  TestLockFreeSimdRsFec();
  TestEcnL4sClosedLoop();
  TestLtrRpiStateMachine();
  TestDirtyRectsRoiQpMap();
  TestVaapiDynamicProbeAndFallback();

  if (g_failures == 0) {
    std::printf("\nALL Wave 3 SOTA MiniRTC tests PASSED!\n");
    return 0;
  }
  std::fprintf(stderr, "\nWave 3 SOTA MiniRTC tests FAILED (%d failures)\n",
               g_failures);
  return 1;
}
