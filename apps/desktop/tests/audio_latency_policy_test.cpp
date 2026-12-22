#include <atomic>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <thread>
#include <vector>

#include "audio_jitter_buffer.h"
#include "features/devices/mac_audio_unit_output.h"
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
  ok &= Expect(Stream::kInitialPrebufferMs == 6, "adaptive prebuffer must start at 6 ms");
  ok &= Expect(Stream::kHealthyPrebufferMs == 8, "healthy prebuffer ceiling must be 8 ms");
  ok &= Expect(Stream::kMaxPrebufferMs == 30, "adaptive prebuffer max ceiling must be 30 ms");
  ok &= Expect(Stream::kNormalRecoverMs < Stream::kMildCatchupEnterMs,
               "normal recovery threshold must stay below mild catch-up entry");
  ok &= Expect(Stream::kMildCatchupEnterMs < Stream::kFastCatchupExitMs,
               "mild catch-up entry must stay below fast catch-up exit");
  ok &= Expect(Stream::kFastCatchupExitMs < Stream::kFastCatchupEnterMs,
               "fast catch-up exit must provide hysteresis below fast entry");
  ok &= Expect(Stream::kMaxQueuedMs == 140, "backlog cap must be tightened to 140 ms");
  ok &= Expect(Stream::kAvSyncMaxTargetQueueMs == 55,
               "A/V sync relaxed audio target cap must be 55 ms");
  ok &= Expect(Stream::kAvSyncMinSlowRatio >= 0.984f &&
                   Stream::kAvSyncMaxFastRatio <= 1.036f,
               "A/V sync ratio range must stay within 0.985x-1.035x");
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

  // Steady-state 0..37 ms stays locked at 1.0x for legacy 20 ms target.
  for (int ms : {0, 10, 20, 22, 30, 37}) {
    ok &= Expect(Near(Stream::ComputeFrequencyRatio(false, ms * kBpm, Stream::kNormalRatio),
                      Stream::kNormalRatio),
                 "steady-state queue below mild threshold must remain 1.0x");
  }

  // >= 38 ms enters mild 1.02x catch-up.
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

  // Parameterized 6 ms clean-LAN queue policy:
  // steady 0..19 ms stays 1.0x; >= 20 ms enters mild 1.02x; <= 9 ms exits to 1.0x;
  // >= 50 ms enters fast 1.04x; <= 32 ms steps back to mild.
  for (int ms : {0, 6, 9, 14, 19}) {
    ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, ms * kBpm,
                                                         Stream::kNormalRatio, 6),
                      Stream::kNormalRatio),
                 "6 ms target steady-state must stay locked at 1.0x");
  }
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 20 * kBpm,
                                                       Stream::kNormalRatio, 6),
                    Stream::kMildCatchupRatio),
               "6 ms target must enter mild catch-up at 20 ms");
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 10 * kBpm,
                                                       Stream::kMildCatchupRatio, 6),
                    Stream::kMildCatchupRatio),
               "6 ms target must hold mild catch-up at 10 ms");
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 9 * kBpm,
                                                       Stream::kMildCatchupRatio, 6),
                    Stream::kNormalRatio),
               "6 ms target must recover to 1.0x at 9 ms");
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 50 * kBpm,
                                                       Stream::kMildCatchupRatio, 6),
                    Stream::kFastCatchupRatio),
               "6 ms target must enter fast catch-up at 50 ms");
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 32 * kBpm,
                                                       Stream::kFastCatchupRatio, 6),
                    Stream::kMildCatchupRatio),
               "6 ms target must step down from fast catch-up at 32 ms");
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

  // Clean LAN 6 ms target: 35 ms jitter spike must converge back to <= 9 ms within 1.5 s.
  queued_ms = 35.0;
  ratio = Stream::kNormalRatio;
  int lan_converged_ms = -1;
  for (int t_ms = 0; t_ms < 2500; t_ms += 10) {
    const int queued_bytes = static_cast<int>(queued_ms * Stream::kBytesPerMs);
    ratio = Stream::ComputeQueueFrequencyRatio(false, queued_bytes, ratio, 6);
    queued_ms = std::max(0.0, queued_ms + 10.0 - 10.0 * ratio);
    if (lan_converged_ms < 0 && Near(ratio, Stream::kNormalRatio) &&
        queued_bytes <= 9 * Stream::kBytesPerMs) {
      lan_converged_ms = t_ms;
    }
  }
  ok &= Expect(lan_converged_ms > 0 && lan_converged_ms <= 1500,
               "6 ms LAN target must drain 35 ms spike back to <=9 ms within 1.5 s");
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
               "10 ms packet after reset must be retained in full at 20 ms default");
  ok &= Expect(Stream::BacklogRetainBytes(10 * kBpm, 6) == 6 * kBpm,
               "10 ms packet with 6 ms retain must trim to 6 ms");
  ok &= Expect(Stream::BacklogRetainBytes(80 * kBpm) == 20 * kBpm,
               "oversized burst after reset must trim down to 20 ms");
  ok &= Expect(Stream::BacklogRetainBytes(80 * kBpm, 6) % static_cast<int>(sizeof(int16_t)) == 0,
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

bool TestAdaptivePrebufferUpAndDown() {
  using Ctrl = crossdesk::PeerAudioStream::AdaptivePrebufferController;
  bool ok = true;

  Ctrl ctrl;
  ok &= Expect(ctrl.TargetMs() == 6, "initial adaptive prebuffer must be 6 ms");

  // Clean LAN: steady 10 ms frames with zero underrun must hold 6 ms indefinitely.
  int64_t now_us = 1'000'000;
  for (int i = 0; i < 200; ++i) {
    ctrl.ObservePacket(now_us, false);
    now_us += 10'000;
  }
  ok &= Expect(ctrl.TargetMs() == 6, "healthy LAN must keep prebuffer at 6 ms");

  // Idle silence gap (> 80 ms) followed by drain event must NOT inflate prebuffer.
  now_us += 250'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 6,
               "silence-gap drain must not be treated as active underrun");

  // Active-stream confirmed underrun steps 6 -> 12 -> 20 -> 30 ms with cooldown.
  now_us += 10'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 12, "first active underrun must raise 6 ms -> 12 ms");

  // Rapid burst within 150 ms cooldown must not skip multiple tiers at once.
  now_us += 20'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 12, "underrun within cooldown must hold 12 ms");

  // After cooldown, consecutive active underruns step 12 -> 20 -> 30 ms and cap at 30 ms.
  for (int i = 0; i < 20; ++i) {
    now_us += 10'000;
    ctrl.ObservePacket(now_us, false);
  }
  now_us += 10'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 20, "second active underrun must raise 12 ms -> 20 ms");

  for (int i = 0; i < 20; ++i) {
    now_us += 10'000;
    ctrl.ObservePacket(now_us, false);
  }
  now_us += 10'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 30, "third active underrun must raise 20 ms -> 30 ms");

  for (int i = 0; i < 20; ++i) {
    now_us += 10'000;
    ctrl.ObservePacket(now_us, false);
  }
  now_us += 10'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 30, "adaptive prebuffer must cap at 30 ms");

  // Sustained stability decays smoothly 30 -> 20 -> 12 -> 8 -> 6 ms (8 s per step).
  const std::array<int, 4> expected_steps = {20, 12, 8, 6};
  for (int expected : expected_steps) {
    for (int i = 0; i < 805; ++i) {
      now_us += 10'000;
      ctrl.ObservePacket(now_us, false);
    }
    ok &= Expect(ctrl.TargetMs() == expected,
                 "sustained stability must step down prebuffer tier smoothly");
  }

  // Single isolated jitter spike must not inflate, while repeated spikes step 6 -> 8 ms.
  now_us += 35'000;
  ctrl.ObservePacket(now_us, false);
  ok &= Expect(ctrl.TargetMs() == 6, "single jitter spike must not raise prebuffer");
  now_us += 35'000;
  ctrl.ObservePacket(now_us, false);
  now_us += 35'000;
  ctrl.ObservePacket(now_us, false);
  ok &= Expect(ctrl.TargetMs() == 8,
               "repeated active jitter spikes must gently raise 6 ms -> 8 ms");
  return ok;
}

bool TestSpscAudioRingBufferAndResampler() {
  using Ring = crossdesk::SpscAudioRingBuffer;
  bool ok = true;

  // 1. Priming gate, wrap-around, and bit-exact 1.0x pass-through.
  {
    Ring ring;
    ring.Reset(/*min_start_samples=*/288);  // 6 ms.

    std::vector<int16_t> in1(192);
    for (size_t i = 0; i < in1.size(); ++i) in1[i] = static_cast<int16_t>(100 + i);
    ok &= Expect(ring.Write(in1.data(), in1.size()) == 192, "write 192 samples");

    // Below 288-sample threshold: first render returns silence, zero underruns.
    std::vector<int16_t> out(128, 777);
    ok &= Expect(ring.Render(out.data(), out.size()) == 0,
                 "below prebuffer threshold must output silence");
    ok &= Expect(ring.UnderrunEvents() == 0, "priming silence must not count as underrun");
    for (int16_t v : out) ok &= Expect(v == 0, "priming buffer must be zeroed");

    // Second render crosses priming wait deadline (128 + 192 >= 288) -> releases short sound!
    std::vector<int16_t> out2(192, 0);
    const size_t rendered = ring.Render(out2.data(), out2.size());
    ok &= Expect(rendered == 192, "isolated short sound must release after priming deadline");
    for (size_t i = 0; i < 192; ++i) {
      ok &= Expect(out2[i] == in1[i], "1.0x unity pass-through must be bit-exact");
    }

    // Wrap around full kCapacity (16384) multiple times at unity 1.0x.
    ring.Reset(288);
    int16_t seq = 1;
    std::vector<int16_t> chunk(480);
    std::vector<int16_t> pull(480);
    for (int iter = 0; iter < 80; ++iter) {
      for (size_t i = 0; i < chunk.size(); ++i) {
        chunk[i] = static_cast<int16_t>((seq++) & 0x3FFF);
      }
      ok &= Expect(ring.Write(chunk.data(), chunk.size()) == chunk.size(),
                   "wrap-around write must succeed");
      const size_t got = ring.Render(pull.data(), pull.size());
      ok &= Expect(got == pull.size(), "wrap-around render must produce full frame");
      for (size_t i = 0; i < pull.size(); ++i) {
        ok &= Expect(pull[i] == chunk[i], "wrap-around 1.0x samples must match");
      }
    }
    ok &= Expect(ring.UnderrunEvents() == 0, "steady wrap-around must have 0 underruns");
  }

  // 2. Linear-interpolation resampler accuracy at 1.035x (speed-up) and 0.985x (slow-down).
  {
    Ring ring;
    ring.Reset(288);
    // Ramp s[n] = n * 10 so exact linear interpolation is easy to check.
    std::vector<int16_t> ramp(2000);
    for (size_t i = 0; i < ramp.size(); ++i) {
      ramp[i] = static_cast<int16_t>(i * 10);
    }
    ring.Write(ramp.data(), ramp.size());
    ring.SetPlaybackRatio(1.035f);

    std::vector<int16_t> out(1000, 0);
    const size_t n = ring.Render(out.data(), out.size());
    ok &= Expect(n == 1000, "1.035x render must produce 1000 samples");
    const size_t consumed = 2000 - ring.QueuedSamples();
    ok &= Expect(consumed == 1034 || consumed == 1035,
                 "1.035x must consume ~1035 input samples for 1000 output");
    // Sample 100 should correspond to input position 100 * 1.035 = 103.5 -> value 1035.
    ok &= Expect(std::abs(out[100] - 1035) <= 1,
                 "1.035x linear interpolation at index 100 must be ~1035");

    // Slow-down 0.985x check.
    ring.Reset(288);
    ring.Write(ramp.data(), ramp.size());
    ring.SetPlaybackRatio(0.985f);
    std::fill(out.begin(), out.end(), 0);
    ok &= Expect(ring.Render(out.data(), out.size()) == 1000,
                 "0.985x render must produce 1000 samples");
    const size_t consumed_slow = 2000 - ring.QueuedSamples();
    ok &= Expect(consumed_slow == 984 || consumed_slow == 985,
                 "0.985x must consume ~985 input samples for 1000 output");
    // Sample 200 -> input position 197.0 -> value 1970.
    ok &= Expect(std::abs(out[200] - 1970) <= 1,
                 "0.985x linear interpolation at index 200 must be ~1970");
  }

  // 3. End-of-buffer boundary with 1.035x ratio + extreme INT16 values (no unsigned underflow).
  {
    Ring ring;
    ring.Reset(48);
    std::vector<int16_t> extreme(100);
    for (size_t i = 0; i < extreme.size(); ++i) {
      extreme[i] = (i % 2 == 0) ? std::numeric_limits<int16_t>::max()
                                : std::numeric_limits<int16_t>::min();
    }
    ring.Write(extreme.data(), extreme.size());
    ring.SetPlaybackRatio(1.035f);
    std::vector<int16_t> out(256, 123);
    const size_t rendered = ring.Render(out.data(), out.size());
    ok &= Expect(rendered > 0 && rendered < 256,
                 "draining 100 samples into 256-frame output must detect partial underrun");
    ok &= Expect(ring.QueuedSamples() == 0, "queued samples must be 0 after full drain");
    ok &= Expect(ring.UnderrunEvents() == 1, "drain past end must emit exactly 1 underrun");
    for (size_t i = rendered; i < out.size(); ++i) {
      ok &= Expect(out[i] == 0, "underrun tail must be zero-filled");
    }

    // Recovery after underrun must apply a smooth 2 ms linear fade-in.
    std::vector<int16_t> loud(480, 20000);
    ring.Write(loud.data(), loud.size());
    ring.SetPlaybackRatio(1.0f);
    std::vector<int16_t> rec(200, 0);
    ok &= Expect(ring.Render(rec.data(), rec.size()) == 200, "recovery render must succeed");
    ok &= Expect(rec[0] > 0 && rec[0] < 500, "underrun recovery must fade in from near zero");
    ok &= Expect(rec[Ring::kFadeInSamples - 1] == 20000,
                 "underrun recovery must reach full amplitude after 2 ms");
  }

  // 4. Lock-free RequestTrimToLatest must jump read cursor and apply 2 ms fade-in.
  {
    Ring ring;
    ring.Reset(288);
    std::vector<int16_t> old_audio(4800, 1000);   // 100 ms old audio.
    std::vector<int16_t> new_audio(480, 24000);   // 10 ms newest audio.
    ring.Write(old_audio.data(), old_audio.size());
    ring.Write(new_audio.data(), new_audio.size());
    ring.RequestTrimToLatest(480);  // Keep only the newest 10 ms.
    ok &= Expect(ring.QueuedSamples() == 480,
                 "QueuedSamples must reflect pending lock-free trim immediately");

    std::vector<int16_t> out(200, 0);
    ok &= Expect(ring.Render(out.data(), out.size()) == 200,
                 "post-trim render must play newest audio");
    ok &= Expect(out[0] > 0 && out[0] < 500,
                 "post-trim first sample must apply 2 ms fade-in");
    for (size_t i = 1; i < Ring::kFadeInSamples; ++i) {
      ok &= Expect(out[i] >= out[i - 1], "post-trim fade-in must be monotonic");
    }
    ok &= Expect(out[Ring::kFadeInSamples - 1] == 24000 &&
                     out[Ring::kFadeInSamples] == 24000,
                 "post-trim audio must play newest 24000 PCM after fade-in");
  }

  // 5. Concurrent SPSC stress test under ASan/UBSan.
  {
    Ring ring;
    ring.Reset(288);
    std::atomic<bool> done{false};
    std::atomic<uint64_t> rendered_total{0};

    std::thread consumer([&]() {
      std::vector<int16_t> buf(192);
      while (!done.load(std::memory_order_acquire)) {
        rendered_total.fetch_add(ring.Render(buf.data(), buf.size()),
                                 std::memory_order_relaxed);
        std::this_thread::yield();
      }
      rendered_total.fetch_add(ring.Render(buf.data(), buf.size()),
                               std::memory_order_relaxed);
    });

    std::vector<int16_t> frame(480, 1234);
    for (int i = 0; i < 600; ++i) {
      if (i % 50 == 25) {
        ring.SetPlaybackRatio(1.03f);
      } else if (i % 50 == 40) {
        ring.SetPlaybackRatio(0.988f);
      } else {
        ring.SetPlaybackRatio(1.0f);
      }
      if (ring.QueuedSamples() > 4800) {
        ring.RequestTrimToLatest(288);
      }
      if (ring.FreeSpaceForWrite() >= frame.size()) {
        ring.Write(frame.data(), frame.size());
      }
      std::this_thread::yield();
    }
    done.store(true, std::memory_order_release);
    consumer.join();
    ok &= Expect(rendered_total.load() > 0,
                 "concurrent SPSC stress test must render samples cleanly");
  }

  return ok;
}

bool TestAvSyncClosedLoop() {
  using Stream = crossdesk::PeerAudioStream;
  using Sync = Stream::AvSyncController;
  bool ok = true;

  // 1. Clean LAN aligned within deadband: video_age=18 ms, audio_age=20 ms (+2 ms).
  {
    Sync sync;
    Sync::Input in{};
    in.now_us = 10'000'000;
    in.audio_captured_us = in.now_us - 8'000;
    in.queued_us = 6'000;
    in.output_device_latency_us = 6'000;  // audio_age = 8 + 6 + 6 = 20 ms.
    in.video = {in.now_us - 14'000, in.now_us + 4'000, in.now_us};  // video_age = 18 ms.
    in.base_prebuffer_ms = 6;
    in.current_ratio = 1.0f;
    const auto d = sync.Evaluate(in);
    ok &= Expect(d.av_sync_active, "valid fresh RTCP SR timestamps must enable A/V sync");
    ok &= Expect(!d.request_fast_cut, "aligned LAN must not request fast cut");
    ok &= Expect(Near(d.frequency_ratio, 1.0f),
                 "aligned +2 ms behind must stay locked at 1.0x");
    ok &= Expect(d.target_queue_ms == 6, "aligned LAN target queue must remain 6 ms");
  }

  // 2. Audio lagging behind video (+25 ms): speeds up in [1.015x, 1.035x] and converges.
  {
    Sync sync;
    double queued_ms = 32.0;
    float ratio = 1.0f;
    const double video_age_ms = 18.0;
    const double audio_non_queue_ms = 11.0;  // network + encode + AudioUnit HW.
    int64_t now_us = 20'000'000;
    bool saw_speedup = false;
    int converged_step = -1;

    for (int step = 0; step < 300; ++step) {
      Sync::Input in{};
      in.now_us = now_us;
      in.audio_captured_us = now_us - static_cast<int64_t>(audio_non_queue_ms * 1000.0);
      in.queued_us = static_cast<int64_t>(queued_ms * 1000.0);
      in.output_device_latency_us = 0;
      in.video = {now_us - static_cast<int64_t>(video_age_ms * 1000.0), now_us, now_us};
      in.base_prebuffer_ms = 6;
      in.current_ratio = ratio;

      const auto d = sync.Evaluate(in);
      ok &= Expect(d.av_sync_active, "lagging simulation must remain active");
      if (d.frequency_ratio > 1.001f) {
        saw_speedup = true;
        ok &= Expect(d.frequency_ratio >= Stream::kAvSyncMildFastRatio - 1e-4f &&
                         d.frequency_ratio <= Stream::kAvSyncMaxFastRatio + 1e-4f,
                     "lagging A/V sync speed-up must stay within 1.015x-1.035x");
      }
      ratio = d.frequency_ratio;
      queued_ms = std::max(0.0, queued_ms + 10.0 - 10.0 * ratio);
      const double actual_behind_ms = (audio_non_queue_ms + queued_ms) - video_age_ms;
      if (converged_step < 0 && std::fabs(actual_behind_ms) <= 4.0 &&
          Near(ratio, 1.0f)) {
        converged_step = step;
      }
      now_us += 10'000;
    }
    ok &= Expect(saw_speedup, "audio lagging +25 ms must trigger smooth speed-up");
    ok &= Expect(converged_step > 0 && converged_step < 250,
                 "lagging audio must converge within +/-4 ms of video and return to 1.0x");
  }

  // 3. Audio lagging behind video when queue is already at floor (6 ms): must NOT starve.
  {
    Sync sync;
    Sync::Input in{};
    in.now_us = 30'000'000;
    in.audio_captured_us = in.now_us - 10'000;
    in.queued_us = 6'000;
    in.output_device_latency_us = 32'000;  // audio_age = 48 ms.
    in.video = {in.now_us - 20'000, in.now_us, in.now_us};  // video_age = 20 ms -> behind=+28 ms.
    in.base_prebuffer_ms = 6;
    in.current_ratio = 1.0f;
    const auto d = sync.Evaluate(in);
    ok &= Expect(d.av_sync_active && Near(d.frequency_ratio, 1.0f),
                 "must not speed up when queue is already at prebuffer floor");
  }

  // 4. Extreme audio lag (> 80 ms): fast-cut with cooldown, and no cut if queue lacks surplus.
  {
    Sync sync;
    int64_t now_us = 40'000'000;
    Sync::Input in{};
    in.now_us = now_us;
    in.audio_captured_us = now_us - 15'000;
    in.queued_us = 95'000;  // audio_age = 116 ms.
    in.output_device_latency_us = 6'000;
    in.video = {now_us - 20'000, now_us, now_us};  // video_age = 20 ms -> behind=+96 ms.
    in.base_prebuffer_ms = 6;
    in.current_ratio = 1.0f;

    const auto d1 = sync.Evaluate(in);
    ok &= Expect(d1.av_sync_active && d1.request_fast_cut && d1.retain_ms == 6,
                 "extreme >80 ms lag with queue surplus must request fast-cut to 6 ms");

    // Second check inside 500 ms cooldown must not trigger another immediate cut.
    in.now_us += 100'000;
    in.audio_captured_us = in.now_us - 15'000;
    in.video = {in.now_us - 20'000, in.now_us, in.now_us};
    const auto d2 = sync.Evaluate(in);
    ok &= Expect(!d2.request_fast_cut, "fast-cut must respect 500 ms cooldown");

    // High hardware latency (e.g. Bluetooth 110 ms) with tiny 6 ms queue: never cut!
    Sync bt_sync;
    Sync::Input bt{};
    bt.now_us = 50'000'000;
    bt.audio_captured_us = bt.now_us - 10'000;
    bt.queued_us = 6'000;
    bt.output_device_latency_us = 110'000;  // audio_age = 126 ms vs video 20 ms (+106 ms).
    bt.video = {bt.now_us - 20'000, bt.now_us, bt.now_us};
    bt.base_prebuffer_ms = 6;
    const auto d_bt = bt_sync.Evaluate(bt);
    ok &= Expect(!d_bt.request_fast_cut,
                 "extreme lag caused purely by HW latency (no queue surplus) must not fast-cut");
  }

  // 5. Audio leading video (-30 ms, WAN/software decode video): gentle slow-down
  //    in [0.985x, 0.992x], relaxed target up to 55 ms, settles inside +/-8 ms with 0 oscillation.
  {
    Sync sync;
    double queued_ms = 6.0;
    float ratio = 1.0f;
    const double video_age_ms = 52.0;
    const double audio_non_queue_ms = 16.0;  // Initial behind = (16+6)-52 = -30 ms.
    int64_t now_us = 60'000'000;
    bool saw_slowdown = false;
    int converged_step = -1;
    int post_converge_oscillations = 0;

    for (int step = 0; step < 500; ++step) {
      Sync::Input in{};
      in.now_us = now_us;
      in.audio_captured_us = now_us - static_cast<int64_t>(audio_non_queue_ms * 1000.0);
      in.queued_us = static_cast<int64_t>(queued_ms * 1000.0);
      in.output_device_latency_us = 0;
      in.video = {now_us - static_cast<int64_t>(video_age_ms * 1000.0), now_us, now_us};
      in.base_prebuffer_ms = 6;
      in.current_ratio = ratio;

      const auto d = sync.Evaluate(in);
      ok &= Expect(d.av_sync_active, "audio-leading simulation must remain active");
      ok &= Expect(d.target_queue_ms <= Stream::kAvSyncMaxTargetQueueMs,
                   "relaxed audio queue target must never exceed 55 ms");
      if (d.frequency_ratio < 0.999f) {
        saw_slowdown = true;
        ok &= Expect(d.frequency_ratio >= Stream::kAvSyncMinSlowRatio - 1e-4f &&
                         d.frequency_ratio <= Stream::kAvSyncMildSlowRatio + 1e-4f,
                     "audio-leading slow-down must stay within 0.985x-0.992x");
      }
      ratio = d.frequency_ratio;
      queued_ms = std::max(0.0, queued_ms + 10.0 - 10.0 * ratio);
      const double actual_behind_ms = (audio_non_queue_ms + queued_ms) - video_age_ms;
      if (converged_step < 0) {
        if (std::fabs(actual_behind_ms) <= 8.0 && Near(ratio, 1.0f)) {
          converged_step = step;
        }
      } else if (!Near(ratio, 1.0f)) {
        ++post_converge_oscillations;
      }
      now_us += 10'000;
    }
    ok &= Expect(saw_slowdown, "audio leading -30 ms must trigger gentle slow-down");
    ok &= Expect(converged_step > 0 && converged_step < 400,
                 "audio leading -30 ms must align within +/-8 ms of video");
    ok &= Expect(post_converge_oscillations == 0,
                 "once aligned inside deadband, audio must lock at 1.0x with zero oscillation");
  }

  // 6. Very high WAN video latency (120 ms): slow-down must stop at 55 ms queue cap.
  {
    Sync sync;
    Sync::Input in{};
    in.now_us = 70'000'000;
    in.audio_captured_us = in.now_us - 12'000;
    in.queued_us = 54'000;  // Already at 55 ms cap ceiling.
    in.output_device_latency_us = 6'000;
    in.video = {in.now_us - 120'000, in.now_us, in.now_us};
    in.base_prebuffer_ms = 6;
    in.current_ratio = 0.985f;
    const auto d = sync.Evaluate(in);
    ok &= Expect(d.av_sync_active && d.target_queue_ms == 55,
                 "high video latency target must cap at 55 ms");
    ok &= Expect(d.frequency_ratio >= 1.0f - 1e-4f,
                 "must stop slowing down once audio queue hits 55 ms cap");
  }

  // 7. Invalid / stale / out-of-range timestamps gracefully fall back to queue-only policy.
  {
    Sync sync;
    Sync::Input base{};
    base.now_us = 80'000'000;
    base.audio_captured_us = base.now_us - 10'000;
    base.queued_us = 25'000;  // Exceeds 6 ms + 14 ms -> queue fallback should output 1.02x.
    base.output_device_latency_us = 6'000;
    base.video = {base.now_us - 20'000, base.now_us, base.now_us};
    base.base_prebuffer_ms = 6;
    base.current_ratio = 1.0f;

    // Missing audio SR mapping.
    auto missing_audio = base;
    missing_audio.audio_captured_us = 0;
    auto d = sync.Evaluate(missing_audio);
    ok &= Expect(!d.av_sync_active && Near(d.frequency_ratio, Stream::kMildCatchupRatio),
                 "missing audio SR must fall back to low-latency queue policy");

    // Stale video (> 2 s old).
    auto stale_video = base;
    stale_video.video.observed_us = base.now_us - 2'100'000;
    d = sync.Evaluate(stale_video);
    ok &= Expect(!d.av_sync_active && Near(d.frequency_ratio, Stream::kMildCatchupRatio),
                 "stale video (>2 s) must fall back to low-latency queue policy");

    // Implausible age >= 500 ms.
    auto huge_age = base;
    huge_age.video = {base.now_us - 600'000, base.now_us, base.now_us};
    d = sync.Evaluate(huge_age);
    ok &= Expect(!d.av_sync_active && Near(d.frequency_ratio, Stream::kMildCatchupRatio),
                 "age >= 500 ms must fall back to low-latency queue policy");

    // Priming always enforces 1.0x even with valid A/V sync inputs.
    auto priming_in = base;
    priming_in.priming = true;
    d = sync.Evaluate(priming_in);
    ok &= Expect(d.av_sync_active && Near(d.frequency_ratio, 1.0f),
                 "priming must force 1.0x even while A/V sync is active");
  }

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

    now += 10'000;
    jb.Insert(p3, sizeof(p3), 3, 1440, now);
    auto waiting = jb.Pop(now, &delay);
    ok &= Expect(!waiting.has_value() && delay > 0,
                 "hole for seq 2 must wait briefly for reordering");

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

    now += 10'000;
    jb.Insert(p3, sizeof(p3), 12, 5760, now, /*red_distance=*/2);
    auto wait_red = jb.Pop(now, &delay);
    ok &= Expect(!wait_red.has_value() && delay >= 15'000,
                 "RED-active buffer must wait long enough for redundant recovery");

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
  ok &= TestAdaptivePrebufferUpAndDown();
  ok &= TestSpscAudioRingBufferAndResampler();
  ok &= TestAvSyncClosedLoop();
  ok &= TestAudioJitterBufferFastDecay();
  ok &= TestAudioJitterBufferReorderRedPlcAndAge();
  if (!ok) {
    std::cerr << "audio_latency_policy_test FAILED\n";
    return 1;
  }
  std::cout << "ALL audio_latency_policy_test checks passed.\n";
  return 0;
}
