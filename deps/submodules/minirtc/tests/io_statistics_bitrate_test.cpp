// c++ -std=c++17 -pthread -Isrc/statistics tests/io_statistics_bitrate_test.cpp src/statistics/io_statistics.cpp -o bitrate-test
#include "io_statistics.h"

#include <array>
#include <chrono>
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

  return rates_ok && limits_ok && check_loss() ? 0 : 1;
}
