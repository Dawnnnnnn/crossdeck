#include <cassert>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <memory>
#include <string>

#include "rendering/video_latency.h"
#include "runtime/video_decode_hot_path.h"

using namespace crossdesk;
using namespace std::chrono_literals;

namespace {

void TestSmoothStreamDoesNotTriggerJitterLog() {
  auto stats = std::make_shared<VideoLatencyStats>();
  const auto base = VideoLatencyFrame::Clock::now();
  stats->SetFrameGapTrackingEnabled(true, 0, base);

  for (int i = 0; i < 10; ++i) {
    const auto recv = base + std::chrono::milliseconds(i * 16);
    // 10 ms network/encode + 8..14 ms local render = 18..24 ms e2e (spread 6 ms).
    const int64_t now_us = 10'000'000 + i * 16'000;
    const uint64_t cap_us = static_cast<uint64_t>(now_us - 10'000);
    auto frame = stats->Frame(cap_us, now_us, recv);
    frame.MarkPresented(recv + std::chrono::milliseconds(8 + (i % 7)));
  }

  auto snap = stats->TakeDiagnostics(base + 5s);
  assert(snap.has_value());
  assert(!snap->jitter_log_due);
  assert(!snap->latency.estimated);
  assert(snap->latency.samples == 10);
  assert(snap->latency.Spread() < 10.0);
  assert(snap->latency.spikes_ge_80ms == 0);
}

void TestJitterDetectionBreakdownAndCooldown() {
  auto stats = std::make_shared<VideoLatencyStats>();
  const auto base = VideoLatencyFrame::Clock::now();
  stats->SetFrameGapTrackingEnabled(true, 0, base);

  auto record_e2e = [&](std::chrono::milliseconds offset, int capture_to_recv_ms,
                        int recv_to_present_ms) {
    const auto recv = base + offset;
    const int64_t now_us = 20'000'000 + offset.count() * 1000;
    const uint64_t cap_us =
        static_cast<uint64_t>(now_us - capture_to_recv_ms * 1000);
    auto frame = stats->Frame(cap_us, now_us, recv);
    const auto presented = recv + std::chrono::milliseconds(recv_to_present_ms);
    frame.MarkPresented(presented);
    // Redrawing the same frame must not double-count in the window summary.
    frame.MarkPresented(presented + 16ms);
  };

  // Window 1 (0..5s): latency jumps 18 ms -> 92 ms -> 20 ms (spread 74 ms, max 92 ms).
  record_e2e(100ms, 10, 8);   // 18 ms e2e, 8 ms recv->present
  record_e2e(200ms, 80, 12);  // 92 ms e2e, 12 ms recv->present
  record_e2e(300ms, 12, 8);   // 20 ms e2e, 8 ms recv->present

  auto w1 = stats->TakeDiagnostics(base + 5s);
  assert(w1.has_value());
  assert(w1->jitter_log_due);
  assert(w1->latency.samples == 3);
  assert(std::abs(w1->latency.min_ms - 18.0) < 0.5);
  assert(std::abs(w1->latency.max_ms - 92.0) < 0.5);
  assert(std::abs(w1->latency.Spread() - 74.0) < 0.5);
  assert(w1->latency.spikes_ge_80ms == 1);
  assert(std::abs(w1->latency.recv_to_present_max_ms - 12.0) < 0.5);

  // Window 2 (5..10s): still jittering, but inside 10s cooldown -> suppressed.
  record_e2e(5100ms, 15, 5);
  record_e2e(5200ms, 130, 10);
  record_e2e(5300ms, 15, 5);
  auto w2 = stats->TakeDiagnostics(base + 10s);
  assert(w2.has_value());
  assert(!w2->jitter_log_due);
  assert(w2->latency.max_ms >= 139.0);

  // Window 3 (10..15s): >= 10s since last info log -> allowed again.
  record_e2e(10100ms, 115, 10);  // 125 ms (>= 120 ms absolute threshold)
  record_e2e(10200ms, 112, 10);  // 122 ms
  record_e2e(10300ms, 110, 10);  // 120 ms
  auto w3 = stats->TakeDiagnostics(base + 15s);
  assert(w3.has_value());
  assert(w3->jitter_log_due);
}

void TestTooFewSamplesAndEstimatedFallback() {
  auto stats = std::make_shared<VideoLatencyStats>();
  const auto base = VideoLatencyFrame::Clock::now();
  stats->SetFrameGapTrackingEnabled(true, 0, base);

  // Fewer than 3 samples never trigger jitter alerts (avoids startup noise).
  for (int i = 0; i < 2; ++i) {
    const auto recv = base + std::chrono::milliseconds(100 + i * 50);
    const int64_t now_us = 30'000'000 + i * 50'000;
    auto frame = stats->Frame(static_cast<uint64_t>(now_us - 150'000), now_us, recv);
    frame.MarkEstimated(recv + 10ms);
  }
  auto sparse = stats->TakeDiagnostics(base + 5s);
  assert(sparse.has_value());
  assert(sparse->latency.estimated);
  assert(sparse->latency.samples == 2);
  assert(!sparse->jitter_log_due);

  // Estimated fallback still fires once >= 3 samples show real jitter.
  for (int i = 0; i < 3; ++i) {
    const auto recv = base + 5s + std::chrono::milliseconds(100 + i * 50);
    const int64_t now_us = 40'000'000 + i * 50'000;
    const int cap_delay = (i == 1) ? 140'000 : 15'000;
    auto frame =
        stats->Frame(static_cast<uint64_t>(now_us - cap_delay), now_us, recv);
    frame.MarkEstimated(recv + 5ms);
  }
  auto est = stats->TakeDiagnostics(base + 10s);
  assert(est.has_value());
  assert(est->latency.estimated);
  assert(est->latency.samples == 3);
  assert(est->jitter_log_due);
}

void TestLatencyBreakdownSnapshotAndWindow() {
  auto stats = std::make_shared<VideoLatencyStats>();
  const auto base = VideoLatencyFrame::Clock::now();

  // Verify Snapshot breakdown works even when 5s gap tracking is disabled.
  {
    const auto recv = base + 50ms;
    const int64_t now_us = 50'000'000;
    // 11 ms processing (capture->recv), 2 ms recv->commit, 14 ms commit->present
    // => 16 ms recv->present, 27 ms total e2e.
    auto frame = stats->Frame(static_cast<uint64_t>(now_us - 11'000), now_us, recv);
    frame.MarkStage(VideoFrameStage::committed, recv + 2ms);
    // Estimate first (GPU completed 3 ms after recv), then real present upgrade.
    frame.MarkEstimated(recv + 3ms);
    auto est_snap = stats->Get(recv + 4ms);
    assert(est_snap.has_value());
    assert(est_snap->estimated);
    assert(est_snap->HasPresentBreakdown());
    assert(est_snap->HasCommitToPresentBreakdown());
    assert(std::abs(est_snap->TotalE2eMs() - 14.0) < 0.5);
    assert(std::abs(est_snap->ProcessingMs() - 11.0) < 0.5);
    assert(std::abs(est_snap->PresentMs() - 3.0) < 0.5);
    assert(std::abs(est_snap->CommitToPresentMs() - 1.0) < 0.5);

    frame.MarkPresented(recv + 16ms);
    auto pres_snap = stats->Get(recv + 17ms);
    assert(pres_snap.has_value());
    assert(!pres_snap->estimated);
    assert(pres_snap->samples == 1);
    assert(std::abs(pres_snap->TotalE2eMs() - 27.0) < 0.5);
    assert(std::abs(pres_snap->ProcessingMs() - 11.0) < 0.5);
    assert(std::abs(pres_snap->PresentMs() - 16.0) < 0.5);
    assert(std::abs(pres_snap->CommitToPresentMs() - 14.0) < 0.5);
  }

  // Verify 5s LatencyWindow breakdown (processing, recv->present, commit->present).
  stats->SetFrameGapTrackingEnabled(true, 0, base + 100ms);
  const auto add_frame = [&](std::chrono::milliseconds offset, int proc_ms,
                             int r2c_ms, int c2p_ms) {
    const auto recv = base + offset;
    const int64_t now_us = 60'000'000 + offset.count() * 1000;
    auto frame = stats->Frame(static_cast<uint64_t>(now_us - proc_ms * 1000),
                              now_us, recv);
    frame.MarkStage(VideoFrameStage::committed,
                    recv + std::chrono::milliseconds(r2c_ms));
    frame.MarkPresented(recv + std::chrono::milliseconds(r2c_ms + c2p_ms));
  };

  add_frame(200ms, 10, 2, 12);  // total 24, proc 10, r2p 14, c2p 12
  add_frame(220ms, 14, 2, 6);   // total 22, proc 14, r2p 8,  c2p 6
  auto snap = stats->Get(base + 250ms);
  assert(snap.has_value());
  assert(!snap->estimated);
  // Rolling window includes the 27ms frame from 50ms + 24ms + 22ms (within 1s).
  assert(snap->samples == 3);
  assert(std::abs(snap->TotalE2eMs() - (27.0 + 24.0 + 22.0) / 3.0) < 0.5);
  assert(std::abs(snap->ProcessingMs() - (11.0 + 10.0 + 14.0) / 3.0) < 0.5);
  assert(std::abs(snap->PresentMs() - (16.0 + 14.0 + 8.0) / 3.0) < 0.5);
  assert(std::abs(snap->CommitToPresentMs() - (14.0 + 12.0 + 6.0) / 3.0) < 0.5);

  auto diag = stats->TakeDiagnostics(base + 5s);
  assert(diag.has_value());
  assert(diag->latency.samples == 2);
  assert(std::abs(diag->latency.Average() - 23.0) < 0.5);
  assert(std::abs(diag->latency.ProcessingAverage() - 12.0) < 0.5);
  assert(std::abs(diag->latency.processing_max_ms - 14.0) < 0.5);
  assert(std::abs(diag->latency.RecvToPresentAverage() - 11.0) < 0.5);
  assert(std::abs(diag->latency.CommitToPresentAverage() - 9.0) < 0.5);
  assert(std::abs(diag->latency.commit_to_present_max_ms - 12.0) < 0.5);
}

void TestMedianResilienceToSingleFrameSpike() {
  auto stats = std::make_shared<VideoLatencyStats>();
  const auto base = VideoLatencyFrame::Clock::now();

  // 59 smooth frames at 17 ms (13 ms processing + 4 ms present) plus 1 WAN
  // retransmission spike at 480 ms (470 ms processing + 10 ms present).
  for (int i = 0; i < 60; ++i) {
    const auto recv = base + std::chrono::milliseconds(i * 15);
    const int64_t now_us = 100'000'000 + i * 15'000;
    const bool spike = (i == 37);
    const int proc_ms = spike ? 470 : 13;
    const int present_ms = spike ? 10 : 4;
    auto frame = stats->Frame(
        static_cast<uint64_t>(now_us - proc_ms * 1000), now_us, recv);
    frame.MarkPresented(recv + std::chrono::milliseconds(present_ms));
  }

  auto snap = stats->Get(base + 920ms);
  assert(snap.has_value());
  assert(!snap->estimated);
  assert(snap->samples == 60);
  assert(snap->HasPresentBreakdown());

  // Arithmetic mean jumps to (59 * 17 + 480) / 60 ~= 24.72 ms.
  assert(std::abs(snap->average_ms - ((59.0 * 17.0 + 480.0) / 60.0)) < 0.2);
  assert(snap->average_ms > 24.5);

  // Exact P50 stays locked at 17 ms (13 + 4).
  assert(std::abs(snap->median_ms - 17.0) < 0.1);
  assert(std::abs(snap->MedianE2eMs() - 17.0) < 0.1);
  assert(std::abs(snap->processing_median_ms - 13.0) < 0.1);
  assert(std::abs(snap->ProcessingMedianMs() - 13.0) < 0.1);
  assert(std::abs(snap->recv_to_present_median_ms - 4.0) < 0.1);
  assert(std::abs(snap->PresentMedianMs() - 4.0) < 0.1);

  assert(FormatVideoLatencyText(*snap, false) == "17 ms (13+4)");
  assert(FormatVideoLatencyText(*snap, true) == "17 ms (13+4 · Direct)");
}

void TestMedianEdgeCasesAndPresentedPrecedence() {
  // Single sample.
  {
    auto stats = std::make_shared<VideoLatencyStats>();
    const auto base = VideoLatencyFrame::Clock::now();
    const int64_t now_us = 200'000'000;
    auto f = stats->Frame(static_cast<uint64_t>(now_us - 12'000), now_us, base);
    f.MarkPresented(base + 5ms);
    auto snap = stats->Get(base + 10ms);
    assert(snap.has_value());
    assert(snap->samples == 1);
    assert(std::abs(snap->MedianE2eMs() - 17.0) < 0.1);
    assert(std::abs(snap->ProcessingMedianMs() - 12.0) < 0.1);
    assert(std::abs(snap->PresentMedianMs() - 5.0) < 0.1);
  }

  // Even sample count exact midpoint average (unordered insertion).
  {
    auto stats = std::make_shared<VideoLatencyStats>();
    const auto base = VideoLatencyFrame::Clock::now();
    const int proc_vals[4] = {20, 10, 30, 14};
    const int pres_vals[4] = {12, 2, 8, 4};
    for (int i = 0; i < 4; ++i) {
      const auto recv = base + std::chrono::milliseconds(i * 20);
      const int64_t now_us = 210'000'000 + i * 20'000;
      auto f = stats->Frame(
          static_cast<uint64_t>(now_us - proc_vals[i] * 1000), now_us, recv);
      f.MarkPresented(recv + std::chrono::milliseconds(pres_vals[i]));
    }
    auto snap = stats->Get(base + 100ms);
    assert(snap.has_value());
    assert(snap->samples == 4);
    // E2E sorted: {12, 18, 32, 38} -> median = (18 + 32) / 2 = 25.0
    // Proc sorted: {10, 14, 20, 30} -> median = (14 + 20) / 2 = 17.0
    // Present sorted: {2, 4, 8, 12} -> median = (4 + 8) / 2 = 6.0
    assert(std::abs(snap->MedianE2eMs() - 25.0) < 0.1);
    assert(std::abs(snap->ProcessingMedianMs() - 17.0) < 0.1);
    assert(std::abs(snap->PresentMedianMs() - 6.0) < 0.1);
  }

  // Presented samples must take precedence over estimated samples in median too.
  {
    auto stats = std::make_shared<VideoLatencyStats>();
    const auto base = VideoLatencyFrame::Clock::now();
    for (int i = 0; i < 3; ++i) {
      const auto recv = base + std::chrono::milliseconds(i * 20);
      const int64_t now_us = 220'000'000 + i * 20'000;
      auto f = stats->Frame(
          static_cast<uint64_t>(now_us - 40'000), now_us, recv);
      f.MarkEstimated(recv + 10ms);  // 50 ms estimated
    }
    auto est_only = stats->Get(base + 70ms);
    assert(est_only.has_value());
    assert(est_only->estimated);
    assert(std::abs(est_only->MedianE2eMs() - 50.0) < 0.1);
    assert(std::abs(est_only->ProcessingMedianMs() - 40.0) < 0.1);
    assert(std::abs(est_only->PresentMedianMs() - 10.0) < 0.1);

    // Add 2 real presented frames at 15 ms and 19 ms -> presented median = 17 ms.
    for (int i = 0; i < 2; ++i) {
      const auto recv = base + std::chrono::milliseconds(80 + i * 20);
      const int64_t now_us = 230'000'000 + i * 20'000;
      const int proc = (i == 0) ? 11 : 15;
      auto f = stats->Frame(
          static_cast<uint64_t>(now_us - proc * 1000), now_us, recv);
      f.MarkPresented(recv + 4ms);
    }
    auto pres = stats->Get(base + 120ms);
    assert(pres.has_value());
    assert(!pres->estimated);
    assert(pres->samples == 2);
    assert(std::abs(pres->MedianE2eMs() - 17.0) < 0.1);
    assert(std::abs(pres->ProcessingMedianMs() - 13.0) < 0.1);
    assert(std::abs(pres->PresentMedianMs() - 4.0) < 0.1);
  }
}

void TestFormatVideoLatencyText() {
  VideoLatencyStats::Snapshot no_breakdown{};
  no_breakdown.median_ms = 16.6;
  no_breakdown.samples = 10;
  no_breakdown.recv_to_present_samples = 0;
  assert(!no_breakdown.HasPresentBreakdown());
  assert(FormatVideoLatencyText(no_breakdown, false) == "17 ms");
  assert(FormatVideoLatencyText(no_breakdown, true) == "17 ms · Direct");

  VideoLatencyStats::Snapshot with_breakdown{};
  with_breakdown.median_ms = 17.2;
  with_breakdown.processing_median_ms = 13.4;
  with_breakdown.recv_to_present_median_ms = 3.8;
  with_breakdown.samples = 10;
  with_breakdown.recv_to_present_samples = 10;
  assert(with_breakdown.HasPresentBreakdown());
  assert(FormatVideoLatencyText(with_breakdown, false) == "17 ms (13+4)");
  assert(FormatVideoLatencyText(with_breakdown, true) == "17 ms (13+4 · Direct)");

  // Negative / NaN values clamp cleanly to 0 without negative zeros.
  VideoLatencyStats::Snapshot edge{};
  edge.median_ms = -2.5;
  edge.processing_median_ms = std::numeric_limits<double>::quiet_NaN();
  edge.recv_to_present_median_ms = -0.1;
  edge.samples = 1;
  edge.recv_to_present_samples = 1;
  assert(FormatVideoLatencyText(edge, false) == "0 ms (0+0)");
  assert(FormatVideoLatencyText(edge, true) == "0 ms (0+0 · Direct)");
}

void TestAvSyncLatencyCacheAndGalleryThrottle() {
  struct CountingStats {
    std::shared_ptr<VideoLatencyStats> inner =
        std::make_shared<VideoLatencyStats>();
    int get_calls = 0;

    std::optional<VideoLatencyStats::Snapshot> Get(
        VideoLatencyFrame::Clock::time_point now) {
      ++get_calls;
      return inner->Get(now);
    }
  };

  CountingStats stats;
  const auto base = VideoLatencyFrame::Clock::now();
  const int64_t now_us = 300'000'000;
  // Seed initial presented frame: 12 ms proc + 4 ms present = 16 ms e2e.
  {
    auto f = stats.inner->Frame(static_cast<uint64_t>(now_us - 12'000),
                                now_us, base);
    f.MarkPresented(base + 4ms);
  }

  VideoAvSyncLatencyCache cache(150ms);
  const auto s0 = cache.Get(stats, base + 10ms);
  assert(stats.get_calls == 1);
  assert(s0.has_value());
  assert(std::abs(s0->MedianE2eMs() - 16.0) < 0.1);
  assert(std::abs(s0->PresentMedianMs() - 4.0) < 0.1);

  // Add frames with higher latency inside the 150ms cache window; Get() must
  // serve the cached P50 without locking/sorting on every frame.
  for (int i = 1; i <= 8; ++i) {
    const auto t = base + std::chrono::milliseconds(10 + i * 16);
    const int64_t ts = now_us + i * 16'000;
    auto f = stats.inner->Frame(static_cast<uint64_t>(ts - 22'000), ts, t);
    f.MarkPresented(t + 6ms);
    const auto cached = cache.Get(stats, t);
    assert(stats.get_calls == 1);
    assert(cached.has_value());
    assert(std::abs(cached->MedianE2eMs() - 16.0) < 0.1);
  }

  // At >= 150 ms after initial refresh, cache refreshes and picks up new P50.
  const auto refreshed = cache.Get(stats, base + 160ms);
  assert(stats.get_calls == 2);
  assert(refreshed.has_value());
  assert(std::abs(refreshed->MedianE2eMs() - 28.0) < 0.1);
  assert(std::abs(refreshed->PresentMedianMs() - 6.0) < 0.1);

  // ComputeAvSyncVideoTiming uses cached median when available and falls back
  // cleanly to bounded raw capture timestamps when empty.
  const auto av_med = ComputeAvSyncVideoTiming(
      static_cast<uint64_t>(now_us - 12'000), now_us, refreshed);
  assert(av_med.valid);
  assert(av_med.present_us == now_us + 6'000);
  assert(av_med.effective_captured_us == av_med.present_us - 28'000);

  const auto av_raw = ComputeAvSyncVideoTiming(
      static_cast<uint64_t>(now_us - 15'000), now_us, std::nullopt);
  assert(av_raw.valid);
  assert(av_raw.present_us == now_us);
  assert(av_raw.effective_captured_us == now_us - 15'000);

  // Reset forces immediate refresh on next frame.
  cache.Reset();
  const auto after_reset = cache.Get(stats, base + 165ms);
  assert(stats.get_calls == 3);
  assert(after_reset.has_value());

  // GalleryPreviewThrottle: unthrottled when wall-only, throttled at 150 ms
  // when main stream window is open, immediate on first frame and after reset.
  GalleryPreviewThrottle throttle(150ms);
  assert(throttle.ShouldConvert(/*stream_window_open=*/true, base));
  throttle.MarkConverted(base);
  assert(!throttle.ShouldConvert(/*stream_window_open=*/true, base + 16ms));
  assert(!throttle.ShouldConvert(/*stream_window_open=*/true, base + 149ms));
  assert(throttle.ShouldConvert(/*stream_window_open=*/false, base + 16ms));
  assert(throttle.ShouldConvert(/*stream_window_open=*/true, base + 150ms));
  throttle.MarkConverted(base + 150ms);
  assert(!throttle.ShouldConvert(/*stream_window_open=*/true, base + 200ms));
  throttle.Reset();
  assert(throttle.ShouldConvert(/*stream_window_open=*/true, base + 200ms));
}

}  // namespace

int main() {
  TestSmoothStreamDoesNotTriggerJitterLog();
  TestJitterDetectionBreakdownAndCooldown();
  TestTooFewSamplesAndEstimatedFallback();
  TestLatencyBreakdownSnapshotAndWindow();
  TestMedianResilienceToSingleFrameSpike();
  TestMedianEdgeCasesAndPresentedPrecedence();
  TestFormatVideoLatencyText();
  TestAvSyncLatencyCacheAndGalleryThrottle();
  std::cout << "video_latency_jitter_test: PASS\n";
  return 0;
}
