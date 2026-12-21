#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <vector>

#include "audio_jitter_buffer.h"
#include "features/devices/peer_audio_stream.h"

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

bool Near(float a, float b, float eps = 1e-4f) {
  return std::fabs(a - b) <= eps;
}

bool TestPeerAudioStreamConstants() {
  using Stream = crossdesk::PeerAudioStream;
  bool ok = true;
  ok &= Expect(Stream::kBytesPerMs == 96, "48 kHz mono S16 must be 96 bytes/ms");
  ok &= Expect(Stream::kPrebufferMs == 20, "prebuffer must be reduced to 20 ms");
  ok &= Expect(Stream::kNormalRecoverMs < Stream::kMildCatchupEnterMs,
               "normal recovery threshold must stay below mild catch-up entry");
  ok &= Expect(Stream::kMildCatchupEnterMs < Stream::kFastCatchupExitMs,
               "mild catch-up entry must stay below fast catch-up exit");
  ok &= Expect(Stream::kFastCatchupExitMs < Stream::kFastCatchupEnterMs,
               "fast catch-up exit must provide hysteresis below fast entry");
  ok &= Expect(Stream::kMaxQueuedMs == 140, "backlog cap must be tightened to 140 ms");
  ok &= Expect(Stream::kResetRetainMs == 20, "backlog reset retain must match 20 ms prebuffer");
  return ok;
}

bool TestPeerAudioStreamHysteresis() {
  using Stream = crossdesk::PeerAudioStream;
  constexpr int kBpm = Stream::kBytesPerMs;
  bool ok = true;

  // Priming always enforces 1.0x regardless of queue depth.
  ok &= Expect(Near(Stream::ComputeFrequencyRatio(true, 100 * kBpm, Stream::kFastCatchupRatio),
                    Stream::kNormalRatio),
               "priming must reset frequency ratio to 1.0x");

  // Steady-state 0..37 ms stays locked at 1.0x (no pitch wobble on +/-10 ms jitter).
  for (int ms : {0, 10, 20, 22, 30, 37}) {
    ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, ms * kBpm, Stream::kNormalRatio),
                      Stream::kNormalRatio),
                 "steady-state queue below mild threshold must remain 1.0x");
  }

  // Old 50-100 ms dead zone is eliminated: >= 38 ms enters mild 1.02x catch-up.
  float ratio = Stream::ComputeFrequencyRatio(false, 38 * kBpm, Stream::kNormalRatio);
  ok &= Expect(Near(ratio, Stream::kMildCatchupRatio),
               "38 ms backlog must enter mild catch-up");
  ratio = Stream::ComputeFrequencyRatio(false, 55 * kBpm, Stream::kNormalRatio);
  ok &= Expect(Near(ratio, Stream::kMildCatchupRatio),
               "55 ms backlog must enter mild catch-up (no dead zone)");

  // Hysteresis holds mild catch-up down to 23 ms and exits cleanly at <= 22 ms.
  ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, 35 * kBpm, Stream::kMildCatchupRatio),
                    Stream::kMildCatchupRatio),
               "mild catch-up must hold at 35 ms");
  ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, 23 * kBpm, Stream::kMildCatchupRatio),
                    Stream::kMildCatchupRatio),
               "mild catch-up must hold at 23 ms");
  ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, 22 * kBpm, Stream::kMildCatchupRatio),
                    Stream::kNormalRatio),
               "mild catch-up must exit to 1.0x at 22 ms");

  // >= 70 ms enters fast 1.04x catch-up, holds down to 49 ms, steps down at 48 ms.
  ratio = Stream::ComputeFrequencyRatio(false, 70 * kBpm, Stream::kMildCatchupRatio);
  ok &= Expect(Near(ratio, Stream::kFastCatchupRatio),
               "70 ms backlog must enter fast catch-up");
  ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, 55 * kBpm, Stream::kFastCatchupRatio),
                    Stream::kFastCatchupRatio),
               "fast catch-up must hold at 55 ms");
  ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, 49 * kBpm, Stream::kFastCatchupRatio),
                    Stream::kFastCatchupRatio),
               "fast catch-up must hold at 49 ms");
  ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, 48 * kBpm, Stream::kFastCatchupRatio),
                    Stream::kMildCatchupRatio),
               "fast catch-up must step down to mild at 48 ms");
  ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, 20 * kBpm, Stream::kFastCatchupRatio),
                    Stream::kNormalRatio),
               "fast catch-up must immediately recover to 1.0x if queue drops to 20 ms");
  return ok;
}

bool TestPeerAudioStreamConvergenceSimulation() {
  using Stream = crossdesk::PeerAudioStream;
  bool ok = true;

  // Simulate 10 ms producer frames with an initial 85 ms backlog spike.
  double queued_ms = 85.0;
  float ratio = Stream::kNormalRatio;
  int transitions = 0;
  int converged_at_ms = -1;
  bool saw_fast = false;
  bool saw_mild = false;
  for (int t_ms = 0; t_ms < 4000; t_ms += 10) {
    const int queued_bytes = static_cast<int>(queued_ms * Stream::kBytesPerMs);
    const float next_ratio = Stream::ComputeFrequencyRatio(false, queued_bytes, ratio);
    if (!Near(next_ratio, ratio)) {
      ++transitions;
      ratio = next_ratio;
    }
    if (Near(ratio, Stream::kFastCatchupRatio)) saw_fast = true;
    if (Near(ratio, Stream::kMildCatchupRatio)) saw_mild = true;
    // Producer adds 10 ms, consumer drains 10 * ratio ms per step.
    queued_ms = std::max(0.0, queued_ms + 10.0 - 10.0 * ratio);
    if (converged_at_ms < 0 && Near(ratio, Stream::kNormalRatio) &&
        queued_bytes <= Stream::kNormalRecoverMs * Stream::kBytesPerMs) {
      converged_at_ms = t_ms;
    }
  }
  ok &= Expect(saw_fast && saw_mild, "85 ms spike must traverse both fast and mild tiers");
  ok &= Expect(transitions == 3, "monotonic drain should have exactly 3 transitions (1.0->1.04->1.02->1.0)");
  ok &= Expect(converged_at_ms > 0 && converged_at_ms <= 2500,
               "85 ms backlog must converge back to <=22 ms within 2.5 s");

  // Mild 50 ms jitter spike must drain in <= 2.0 s.
  queued_ms = 50.0;
  ratio = Stream::kNormalRatio;
  int mild_converged_ms = -1;
  for (int t_ms = 0; t_ms < 3000; t_ms += 10) {
    const int queued_bytes = static_cast<int>(queued_ms * Stream::kBytesPerMs);
    ratio = Stream::ComputeFrequencyRatio(false, queued_bytes, ratio);
    queued_ms = std::max(0.0, queued_ms + 10.0 - 10.0 * ratio);
    if (mild_converged_ms < 0 && Near(ratio, Stream::kNormalRatio) &&
        queued_bytes <= Stream::kNormalRecoverMs * Stream::kBytesPerMs) {
      mild_converged_ms = t_ms;
    }
  }
  ok &= Expect(mild_converged_ms > 0 && mild_converged_ms <= 1600,
               "50 ms backlog must converge within 1.6 s");
  return ok;
}

bool TestPeerAudioStreamBacklogAndFadeIn() {
  using Stream = crossdesk::PeerAudioStream;
  constexpr int kBpm = Stream::kBytesPerMs;
  bool ok = true;

  ok &= Expect(!Stream::ExceedsBacklogLimit(130 * kBpm, 0, 10 * kBpm),
               "140 ms exact total must not trigger backlog reset");
  ok &= Expect(Stream::ExceedsBacklogLimit(131 * kBpm, 0, 10 * kBpm),
               "141 ms total must trigger backlog reset");
  ok &= Expect(Stream::ExceedsBacklogLimit(125 * kBpm, 10 * kBpm, 10 * kBpm),
               "pending bytes must be accounted in backlog cap");

  ok &= Expect(Stream::BacklogRetainBytes(10 * kBpm) == 10 * kBpm,
               "10 ms packet after reset must be retained in full");
  ok &= Expect(Stream::BacklogRetainBytes(80 * kBpm) == 20 * kBpm,
               "oversized burst after reset must trim down to 20 ms");
  ok &= Expect(Stream::BacklogRetainBytes(80 * kBpm) % static_cast<int>(sizeof(int16_t)) == 0,
               "retained byte count must stay S16-aligned");

  // Fade-in ramp must start smoothly near zero and leave tail untouched without overflow.
  std::vector<int16_t> samples(200, std::numeric_limits<int16_t>::max());
  Stream::ApplyLinearFadeIn(samples.data(), samples.size());
  ok &= Expect(samples[0] > 0 && samples[0] < 1000,
               "first sample of fade-in must ramp near zero");
  for (size_t i = 1; i < Stream::kFadeInSamples; ++i) {
    ok &= Expect(samples[i] >= samples[i - 1], "fade-in ramp must be monotonic");
  }
  ok &= Expect(samples[Stream::kFadeInSamples - 1] == std::numeric_limits<int16_t>::max(),
               "end of fade-in ramp must reach full scale");
  ok &= Expect(samples[Stream::kFadeInSamples] == std::numeric_limits<int16_t>::max(),
               "samples after ramp must be untouched");

  // Negative extreme check (INT16_MIN must not overflow int32_t math).
  std::vector<int16_t> neg(Stream::kFadeInSamples, std::numeric_limits<int16_t>::min());
  Stream::ApplyLinearFadeIn(neg.data(), neg.size());
  ok &= Expect(neg[0] < 0 && neg[0] > -1000,
               "negative extreme fade-in must start near zero");
  ok &= Expect(neg.back() == std::numeric_limits<int16_t>::min(),
               "negative extreme fade-in must reach INT16_MIN at ramp end");
  return ok;
}

bool TestAudioJitterBufferFastDecay() {
  minirtc::AudioJitterBuffer jb;
  const uint8_t payload[4] = {1, 2, 3, 4};
  bool ok = true;

  // Steady on-time packets have zero added buffering delay.
  int64_t now = 1'000'000;
  uint16_t seq = 100;
  uint32_t ts = 48000;
  for (int i = 0; i < 10; ++i) {
    jb.Insert(payload, sizeof(payload), seq, ts, now);
    int64_t delay = -1;
    auto pkt = jb.Pop(now, &delay);
    ok &= Expect(pkt.has_value() && !pkt->recovery && delay == 0,
                 "on-time packet must pop immediately with zero delay");
    ++seq;
    ts += 480;
    now += 10'000;
  }

  // Inject a single 50 ms arrival spike followed by steady 10 ms frames.
  now += 50'000;
  jb.Insert(payload, sizeof(payload), seq++, ts, now);
  ts += 480;
  int64_t delay = 0;
  auto spike_pkt = jb.Pop(now, &delay);
  ok &= Expect(spike_pkt.has_value(), "delayed packet after spike must pop immediately");

  // Next burst of 5 frames arrives compressed (1 ms apart), creating ~40 ms hold.
  for (int i = 0; i < 5; ++i) {
    now += 1'000;
    jb.Insert(payload, sizeof(payload), seq++, ts, now);
    ts += 480;
  }

  // Drive steady 10 ms clock and measure how quickly queueing delay drains back to 0.
  int64_t first_zero_hold_ms = -1;
  const int64_t start_drain_us = now;
  int64_t next_send_us = now + 10'000;
  for (int step = 0; step < 300; ++step) {
    now += 10'000;
    while (next_send_us <= now) {
      jb.Insert(payload, sizeof(payload), seq++, ts, next_send_us);
      ts += 480;
      next_send_us += 10'000;
    }
    while (true) {
      int64_t wait_us = 0;
      auto pkt = jb.Pop(now, &wait_us);
      if (!pkt) break;
      const int64_t hold_us = now - pkt->arrival_us;
      if (step >= 90 && hold_us <= 10'000 && first_zero_hold_ms < 0) {
        first_zero_hold_ms = (now - start_drain_us) / 1000;
      }
    }
  }
  ok &= Expect(first_zero_hold_ms > 0 && first_zero_hold_ms <= 2200,
               "burst jitter hold must decay back to <=10 ms within 2.2 s");
  return ok;
}

bool TestAudioJitterBufferReorderRedPlcAndAge() {
  bool ok = true;
  const uint8_t p1[4] = {10, 11, 12, 13};
  const uint8_t p2[4] = {20, 21, 22, 23};
  const uint8_t p3[4] = {30, 31, 32, 33};

  // 1. Out-of-order recovery before reorder deadline.
  {
    minirtc::AudioJitterBuffer jb;
    int64_t now = 2'000'000;
    jb.Insert(p1, sizeof(p1), 1, 480, now);
    int64_t delay = 0;
    auto out1 = jb.Pop(now, &delay);
    ok &= Expect(out1.has_value() && out1->sequence == 1, "seq 1 must pop");

    // Seq 3 arrives first, creating a 1-packet hole for seq 2.
    now += 10'000;
    jb.Insert(p3, sizeof(p3), 3, 1440, now);
    auto waiting = jb.Pop(now, &delay);
    ok &= Expect(!waiting.has_value() && delay > 0,
                 "hole for seq 2 must wait briefly for reordering");

    // Seq 2 arrives 3 ms later, preempting PLC.
    now += 3'000;
    const bool preempt = jb.Insert(p2, sizeof(p2), 2, 960, now);
    ok &= Expect(preempt, "late arrival filling hole must preempt wait");
    auto out2 = jb.Pop(now, &delay);
    ok &= Expect(out2.has_value() && !out2->recovery && out2->sequence == 2,
                 "reordered seq 2 must play normally without PLC");
  }

  // 2. RED recovery waits for redundant copy and avoids PLC.
  {
    minirtc::AudioJitterBuffer jb;
    int64_t now = 3'000'000;
    jb.Insert(p1, sizeof(p1), 10, 4800, now, /*red_distance=*/2);
    int64_t delay = 0;
    auto out1 = jb.Pop(now, &delay);
    ok &= Expect(out1.has_value() && out1->sequence == 10, "seq 10 must pop");

    // Seq 12 arrives with RED distance 2; seq 11 missing.
    now += 10'000;
    jb.Insert(p3, sizeof(p3), 12, 5760, now, /*red_distance=*/2);
    auto wait_red = jb.Pop(now, &delay);
    ok &= Expect(!wait_red.has_value() && delay >= 15'000,
                 "RED-active buffer must wait long enough for redundant recovery");

    // Redundant copy of seq 11 arrives 12 ms later.
    now += 12'000;
    const bool preempt = jb.Insert(p2, sizeof(p2), 11, 5280, now, /*red_distance=*/2);
    ok &= Expect(preempt, "RED recovery packet must preempt wait");
    auto out2 = jb.Pop(now, &delay);
    ok &= Expect(out2.has_value() && !out2->recovery && out2->sequence == 11,
                 "RED-recovered seq 11 must pop without PLC");
  }

  // 3. Confirmed single-packet loss emits PLC packet with in-band FEC payload from successor.
  {
    minirtc::AudioJitterBuffer jb;
    int64_t now = 4'000'000;
    jb.Insert(p1, sizeof(p1), 20, 9600, now);
    int64_t delay = 0;
    ok &= Expect(jb.Pop(now, &delay).has_value(), "seq 20 must pop");

    now += 10'000;
    jb.Insert(p3, sizeof(p3), 22, 10560, now);
    auto hold = jb.Pop(now, &delay);
    ok &= Expect(!hold.has_value() && delay > 0, "missing seq 21 must wait");

    now += delay + 1000;
    auto plc = jb.Pop(now, &delay);
    ok &= Expect(plc.has_value() && plc->recovery && plc->sequence == 21 &&
                     plc->payload.size() == sizeof(p3),
                 "confirmed loss must emit recovery packet carrying successor FEC payload");
    auto next = jb.Pop(now + 10'000, &delay);
    ok &= Expect(next.has_value() && !next->recovery && next->sequence == 22,
                 "real successor seq 22 must follow PLC");
  }

  // 4. Stale packets older than kMaxAgeUs (120 ms) are discarded with reset=true.
  {
    minirtc::AudioJitterBuffer jb;
    int64_t now = 5'000'000;
    jb.Insert(p1, sizeof(p1), 30, 14400, now);
    jb.Insert(p2, sizeof(p2), 31, 14880, now + 10'000);
    // Advance clock 130 ms so seq 30 is > 120 ms old, while seq 31 (120 ms) survives.
    int64_t delay = 0;
    auto out = jb.Pop(now + 130'000, &delay);
    ok &= Expect(out.has_value() && out->sequence == 31 && out->reset,
                 "packet older than 120 ms must be discarded and mark reset");
  }

  // 5. Idle restart (> 1.5 s gap) resets sequence space cleanly.
  {
    minirtc::AudioJitterBuffer jb;
    int64_t now = 6'000'000;
    jb.Insert(p1, sizeof(p1), 500, 240000, now);
    int64_t delay = 0;
    ok &= Expect(jb.Pop(now, &delay).has_value(), "pre-idle packet must pop");

    now += 1'600'000;
    jb.Insert(p2, sizeof(p2), 1, 480, now);
    auto restarted = jb.Pop(now, &delay);
    ok &= Expect(restarted.has_value() && restarted->sequence == 1 && restarted->reset,
                 "idle restart must accept restarted sequence numbers");
  }

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestPeerAudioStreamConstants();
  ok &= TestPeerAudioStreamHysteresis();
  ok &= TestPeerAudioStreamConvergenceSimulation();
  ok &= TestPeerAudioStreamBacklogAndFadeIn();
  ok &= TestAudioJitterBufferFastDecay();
  ok &= TestAudioJitterBufferReorderRedPlcAndAge();
  if (!ok) {
    std::cerr << "audio_latency_policy_test FAILED\n";
    return 1;
  }
  std::cout << "ALL audio_latency_policy_test checks passed.\n";
  return 0;
}
