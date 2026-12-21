#include <cassert>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>

#include "rendering/video_latency.h"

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

}  // namespace

int main() {
  TestSmoothStreamDoesNotTriggerJitterLog();
  TestJitterDetectionBreakdownAndCooldown();
  TestTooFewSamplesAndEstimatedFallback();
  TestLatencyBreakdownSnapshotAndWindow();
  std::cout << "video_latency_jitter_test: PASS\n";
  return 0;
}
