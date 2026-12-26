// c++ -std=c++17 -pthread -Isrc/statistics tests/io_statistics_bitrate_test.cpp src/statistics/io_statistics.cpp -o bitrate-test
#include "io_statistics.h"
#include "../src/transport/route_quality_monitor.h"

#include <array>
#include <chrono>
#include <cmath>
#include <future>
#include <iostream>
#include <limits>

namespace {
using Stats = minirtc::IOStatistics;
using Rates = std::array<uint32_t, 8>;

bool CheckIntervals(void (*add_bytes)(Stats&), const Rates& expected) {
  std::array<Rates, 2> intervals{};
  std::promise<void> complete;
  auto done = complete.get_future();
  size_t count = 0;
  Stats stats([&](const Stats::NetTrafficStats& report) {
    if (count == intervals.size()) return;
    intervals[count++] = {
        report.video_inbound_stats.bitrate, report.video_outbound_stats.bitrate,
        report.audio_inbound_stats.bitrate, report.audio_outbound_stats.bitrate,
        report.data_inbound_stats.bitrate, report.data_outbound_stats.bitrate,
        report.total_inbound_stats.bitrate, report.total_outbound_stats.bitrate};
    if (count == intervals.size()) complete.set_value();
  });
  add_bytes(stats);
  stats.Start();
  const bool received = done.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
  stats.Stop();
  if (!received) {
    std::cerr << "Timed out waiting for two statistics reports\n";
    return false;
  }
  bool ok = true;
  for (size_t i = 0; i < expected.size(); ++i) {
    if (intervals[0][i] != expected[i] || intervals[1][i] != 0) {
      std::cerr << "Rate " << i << ": expected " << expected[i] << " then 0, got "
                << intervals[0][i] << " then " << intervals[1][i] << '\n';
      ok = false;
    }
  }
  return ok;
}
}  // namespace

int main() {
  const bool rates_ok = CheckIntervals([](Stats& stats) {
    stats.UpdateVideoInboundBytes(2'375'000);  // Reported 19 Mbps stream.
    stats.UpdateVideoOutboundBytes(2'500'000);
    stats.UpdateAudioInboundBytes(536'870);   // Either side of 2^32 / 8000.
    stats.UpdateAudioOutboundBytes(536'871);
    stats.UpdateDataInboundBytes(750'000);
    stats.UpdateDataOutboundBytes(1'250'000);
  }, {19'000'000, 20'000'000, 4'294'960, 4'294'968,
      6'000'000, 10'000'000, 29'294'960, 34'294'968});

  constexpr uint32_t max_rate = std::numeric_limits<uint32_t>::max();
  const bool limits_ok = CheckIntervals([](Stats& stats) {
    stats.UpdateVideoInboundBytes(300'000'000);
    stats.UpdateAudioInboundBytes(300'000'000);  // Only the total exceeds 32 bits.
    stats.UpdateVideoOutboundBytes(std::numeric_limits<uint32_t>::max());
    stats.UpdateVideoOutboundBytes(1);         // More than 32 bits of interval bytes.
    stats.UpdateAudioOutboundBytes(536'870'911);
    stats.UpdateDataOutboundBytes(536'870'912);
  }, {2'400'000'000u, max_rate, 2'400'000'000u, 4'294'967'288u, 0, max_rate,
      max_rate, max_rate});

  // MED-11: Multi-SSRC sequence isolation, idle zero-loss (no -1 underflow),
  // and accurate loss reporting on real gaps.
  auto check_loss = []() -> bool {
    std::array<Stats::NetTrafficStats, 2> reports{};
    std::promise<void> done_promise;
    auto done = done_promise.get_future();
    size_t idx = 0;
    Stats stats([&](const Stats::NetTrafficStats& report) {
      if (idx >= reports.size()) return;
      reports[idx++] = report;
      if (idx == reports.size()) done_promise.set_value();
    });
    // Interleave 3 independent video SSRCs (including 16-bit wrap), 2 audio
    // SSRCs, and 2 data SSRCs with zero actual loss.
    for (uint16_t i = 0; i < 20; ++i) {
      stats.UpdateVideoPacketLossCount(static_cast<uint16_t>(100 + i), 0x1111);
      stats.UpdateVideoPacketLossCount(static_cast<uint16_t>(5000 + i), 0x2222);
      stats.UpdateVideoPacketLossCount(static_cast<uint16_t>(65530 + i), 0x3333);
      stats.UpdateAudioPacketLossCount(static_cast<uint16_t>(200 + i), 0x4444);
      stats.UpdateAudioPacketLossCount(static_cast<uint16_t>(9000 + i), 0x5555);
      stats.UpdateDataPacketLossCount(static_cast<uint16_t>(10 + i), 0x6666);
      stats.UpdateDataPacketLossCount(static_cast<uint16_t>(30000 + i), 0x7777);
    }
    stats.Start();
    const bool got =
        done.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    stats.Stop();
    if (!got) {
      std::cerr << "Timed out waiting for multi-SSRC loss reports\n";
      return false;
    }
    // Interval 0 (lossless interleaved multi-SSRC) & Interval 1 (idle): both 0.
    for (size_t k = 0; k < 2; ++k) {
      if (reports[k].video_inbound_stats.loss_rate != 0.0f ||
          reports[k].audio_inbound_stats.loss_rate != 0.0f ||
          reports[k].data_inbound_stats.loss_rate != 0.0f ||
          reports[k].total_inbound_stats.loss_rate != 0.0f) {
        std::cerr << "Unexpected non-zero loss on interval " << k
                  << ": video=" << reports[k].video_inbound_stats.loss_rate
                  << " audio=" << reports[k].audio_inbound_stats.loss_rate
                  << " data=" << reports[k].data_inbound_stats.loss_rate
                  << " total=" << reports[k].total_inbound_stats.loss_rate
                  << '\n';
        return false;
      }
    }

    // Genuine gap: seq 1, 3, 5, 7, 9, 11 => 6 received, 5 lost / 11 expected.
    Stats::NetTrafficStats gap_report{};
    std::promise<void> gap_done;
    auto gap_future = gap_done.get_future();
    bool recorded = false;
    Stats gap_stats([&](const Stats::NetTrafficStats& report) {
      if (recorded) return;
      gap_report = report;
      recorded = true;
      gap_done.set_value();
    });
    for (uint16_t s = 1; s <= 11; s += 2) {
      gap_stats.UpdateVideoPacketLossCount(s, 0xAAAA);
    }
    gap_stats.Start();
    const bool got_gap =
        gap_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    gap_stats.Stop();
    if (!got_gap) {
      std::cerr << "Timed out waiting for gap loss report\n";
      return false;
    }
    const float lr = gap_report.video_inbound_stats.loss_rate;
    if (lr < 0.40f || lr > 0.50f) {
      std::cerr << "Expected ~0.4545 loss_rate on real gap, got " << lr << '\n';
      return false;
    }
    return true;
  };

  // Issue #9 glue regression: verify IceTransport RouteQualitySample delta
  // construction, SEC-P1-01 authenticated RTCP/SRTCP/DataAck gating, and
  // counter reset underflow protection without requiring extra link objects.
  auto check_route_sample_glue = []() -> bool {
    using minirtc::BuildRouteQualitySample;
    using minirtc::RouteQualitySample;
    using minirtc::ShouldCountVerifiedDataAckPacket;
    using minirtc::ShouldCountVerifiedRtcpControlPacket;

    // 1. SEC-P1-01 authentication gates: unauthenticated / decrypt-failed /
    //    malformed RTCP or DataAck packets MUST NEVER increment control rx.
    if (ShouldCountVerifiedRtcpControlPacket(
            /*enable_srtp=*/true, /*srtp_active=*/false,
            /*srtcp_enabled=*/true, /*srtcp_decrypt_ok=*/true,
            /*parse_rtcp_ok=*/true)) {
      std::cerr << "Pre-DTLS RTCP must not be counted\n";
      return false;
    }
    if (ShouldCountVerifiedRtcpControlPacket(
            /*enable_srtp=*/true, /*srtp_active=*/true,
            /*srtcp_enabled=*/true, /*srtcp_decrypt_ok=*/false,
            /*parse_rtcp_ok=*/true)) {
      std::cerr << "SRTCP decrypt failure must not be counted\n";
      return false;
    }
    if (ShouldCountVerifiedRtcpControlPacket(
            /*enable_srtp=*/true, /*srtp_active=*/true,
            /*srtcp_enabled=*/true, /*srtcp_decrypt_ok=*/true,
            /*parse_rtcp_ok=*/false)) {
      std::cerr << "Malformed RTCP must not be counted\n";
      return false;
    }
    if (!ShouldCountVerifiedRtcpControlPacket(
            /*enable_srtp=*/true, /*srtp_active=*/true,
            /*srtcp_enabled=*/true, /*srtcp_decrypt_ok=*/true,
            /*parse_rtcp_ok=*/true)) {
      std::cerr << "Authenticated valid SRTCP must be counted\n";
      return false;
    }
    if (!ShouldCountVerifiedRtcpControlPacket(
            /*enable_srtp=*/true, /*srtp_active=*/true,
            /*srtcp_enabled=*/false, /*srtcp_decrypt_ok=*/true,
            /*parse_rtcp_ok=*/true)) {
      std::cerr << "Post-DTLS legacy RTCP must be counted\n";
      return false;
    }
    if (ShouldCountVerifiedDataAckPacket(
            /*enable_srtp=*/true, /*srtp_active=*/false,
            /*audio_data_srtp_enabled=*/true, /*srtp_decrypt_ok=*/true) ||
        ShouldCountVerifiedDataAckPacket(
            /*enable_srtp=*/true, /*srtp_active=*/true,
            /*audio_data_srtp_enabled=*/true, /*srtp_decrypt_ok=*/false) ||
        ShouldCountVerifiedDataAckPacket(
            /*enable_srtp=*/true, /*srtp_active=*/true,
            /*audio_data_srtp_enabled=*/false, /*srtp_decrypt_ok=*/false) ||
        !ShouldCountVerifiedDataAckPacket(
            /*enable_srtp=*/true, /*srtp_active=*/true,
            /*audio_data_srtp_enabled=*/true, /*srtp_decrypt_ok=*/true)) {
      std::cerr << "SEC-P1-01 DataAck authentication gate mismatch\n";
      return false;
    }

    // 2. Asymmetric remote-desktop glue using real IOStatistics counters:
    //    only outbound RTP + verified inbound SRTCP (zero inbound RTP)
    //    produces packets_rx == 0, packets_tx > 0, control_packets_rx > 0,
    //    while forged/decrypt-failed SRTCP leaves control_packets_rx == 0.
    Stats::NetTrafficStats tx_only_report{};
    std::promise<void> tx_only_done;
    auto tx_only_future = tx_only_done.get_future();
    bool got_tx_only = false;
    Stats tx_only_stats([&](const Stats::NetTrafficStats& report) {
      if (got_tx_only) return;
      tx_only_report = report;
      got_tx_only = true;
      tx_only_done.set_value();
    });
    for (int i = 0; i < 60; ++i) {
      tx_only_stats.IncrementVideoOutboundRtpPacketCount();
    }
    tx_only_stats.Start();
    const bool ok_tx_only =
        tx_only_future.wait_for(std::chrono::seconds(10)) ==
        std::future_status::ready;
    tx_only_stats.Stop();
    if (!ok_tx_only) {
      std::cerr << "Timed out waiting for tx-only IOStatistics report\n";
      return false;
    }

    uint32_t prev_rx = 0;
    uint32_t prev_tx = 0;
    uint64_t prev_ctrl = 0;
    uint64_t verified_ctrl_counter = 0;

    // Authenticated SRTCP increments counter; decrypt-failed SRTCP does not.
    if (ShouldCountVerifiedRtcpControlPacket(true, true, true, true, true)) {
      ++verified_ctrl_counter;
    }
    if (ShouldCountVerifiedRtcpControlPacket(true, true, true, false, true)) {
      ++verified_ctrl_counter;
    }
    const RouteQualitySample s1 = BuildRouteQualitySample(
        16000, -1.0, tx_only_report.video_inbound_stats.loss_rate,
        tx_only_report.total_inbound_stats.loss_rate,
        tx_only_report.total_inbound_stats.rtp_packet_count,
        tx_only_report.total_outbound_stats.rtp_packet_count,
        verified_ctrl_counter, prev_rx, prev_tx, prev_ctrl);
    if (s1.packets_rx != 0 || s1.packets_tx != 60 ||
        s1.control_packets_rx != 1) {
      std::cerr << "Asymmetric IOStatistics glue delta mismatch\n";
      return false;
    }

    // Spoofed/decrypt-failed SRTCP flood during blackhole yields ctrl delta=0.
    for (int forged = 0; forged < 50; ++forged) {
      if (ShouldCountVerifiedRtcpControlPacket(true, true, true, false, true)) {
        ++verified_ctrl_counter;
      }
    }
    const RouteQualitySample s2 = BuildRouteQualitySample(
        17000, -1.0, 0.0f, 0.0f, /*cur_rx=*/0, /*cur_tx=*/120,
        verified_ctrl_counter, prev_rx, prev_tx, prev_ctrl);
    if (s2.packets_rx != 0 || s2.packets_tx != 60 ||
        s2.control_packets_rx != 0) {
      std::cerr << "Spoofed SRTCP polluted control_packets_rx\n";
      return false;
    }

    // 3. Counter reset / rebuild must not underflow unsigned deltas, and
    //    out-of-range or NaN loss/RTT values must be sanitized cleanly.
    const RouteQualitySample after_reset = BuildRouteQualitySample(
        30000, std::numeric_limits<double>::quiet_NaN(), 0.0f,
        std::numeric_limits<float>::quiet_NaN(), /*cur_rx=*/0, /*cur_tx=*/12,
        /*cur_ctrl=*/0, prev_rx, prev_tx, prev_ctrl);
    if (after_reset.packets_rx != 0 || after_reset.packets_tx != 12 ||
        after_reset.control_packets_rx != 0 || after_reset.rtt_ms != -1.0 ||
        after_reset.loss_rate != 0.0) {
      std::cerr << "Reset delta underflow or NaN sanitization failed\n";
      return false;
    }
    const RouteQualitySample next_after_reset = BuildRouteQualitySample(
        31000, 18.5, 1.5f, 0.1f, /*cur_rx=*/3, /*cur_tx=*/72, /*cur_ctrl=*/3,
        prev_rx, prev_tx, prev_ctrl);
    if (next_after_reset.packets_rx != 3 ||
        next_after_reset.packets_tx != 60 ||
        next_after_reset.control_packets_rx != 3 ||
        std::fabs(next_after_reset.loss_rate - 1.0) > 1e-9 ||
        std::fabs(next_after_reset.rtt_ms - 18.5) > 1e-9) {
      std::cerr << "Post-reset incremental delta mismatch\n";
      return false;
    }
    return true;
  };

  // Pure video-only outbound accounting regression: video RTP sends MUST
  // advance video/total outbound packet counts and bitrates so blackhole
  // detection sees packets_tx > 0 even when no audio/data packets are sent.
  auto check_video_only_outbound_accounting = []() -> bool {
    Stats::NetTrafficStats video_report{};
    std::promise<void> video_done;
    auto video_future = video_done.get_future();
    bool recorded = false;
    Stats stats([&](const Stats::NetTrafficStats& report) {
      if (recorded) return;
      video_report = report;
      recorded = true;
      video_done.set_value();
    });
    for (int i = 0; i < 45; ++i) {
      stats.IncrementVideoOutboundRtpPacketCount();
      stats.UpdateVideoOutboundBytes(1200);
    }
    stats.Start();
    const bool got =
        video_future.wait_for(std::chrono::seconds(10)) ==
        std::future_status::ready;
    stats.Stop();
    if (!got) {
      std::cerr << "Timed out waiting for video-only outbound report\n";
      return false;
    }
    if (video_report.video_outbound_stats.rtp_packet_count != 45 ||
        video_report.total_outbound_stats.rtp_packet_count != 45 ||
        video_report.video_outbound_stats.bitrate != 432'000 ||
        video_report.total_outbound_stats.bitrate != 432'000) {
      std::cerr << "Video-only outbound stats mismatch: v_pkts="
                << video_report.video_outbound_stats.rtp_packet_count
                << " t_pkts="
                << video_report.total_outbound_stats.rtp_packet_count
                << " v_br=" << video_report.video_outbound_stats.bitrate
                << " t_br=" << video_report.total_outbound_stats.bitrate
                << '\n';
      return false;
    }
    uint32_t prev_rx = 0;
    uint32_t prev_tx = 0;
    uint64_t prev_ctrl = 0;
    const auto s = minirtc::BuildRouteQualitySample(
        10000, -1.0, 0.0f, 0.0f,
        video_report.total_inbound_stats.rtp_packet_count,
        video_report.total_outbound_stats.rtp_packet_count, 0, prev_rx, prev_tx,
        prev_ctrl);
    if (s.packets_rx != 0 || s.packets_tx != 45) {
      std::cerr << "Video-only BuildRouteQualitySample mismatch: rx="
                << s.packets_rx << " tx=" << s.packets_tx << '\n';
      return false;
    }
    return true;
  };

  return rates_ok && limits_ok && check_loss() && check_route_sample_glue() &&
                 check_video_only_outbound_accounting()
             ? 0
             : 1;
}
