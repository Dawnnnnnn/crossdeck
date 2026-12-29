#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "audio_jitter_buffer.h"
#include "features/devices/mac_audio_unit_output.h"
#include "features/devices/peer_audio_stream.h"
#include "runtime/video_decode_hot_path.h"
#include "../src/platform/windows/speaker_capturer/wasapi_pcm_converter.h"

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
  ok &= Expect(Stream::kChannels == 2, "system audio playback must be 2ch stereo");
  ok &= Expect(Stream::kSampleFrameBytes == 4, "stereo S16 frame must be 4 bytes");
  ok &= Expect(Stream::kBytesPerMs == 192, "48 kHz stereo S16 must be 192 bytes/ms");
  ok &= Expect(Stream::kFrameBytes == 1920, "10 ms 48 kHz stereo S16 frame must be 1920 bytes");
  ok &= Expect(Stream::kMinPrebufferMs == 11, "adaptive prebuffer floor must be 11 ms");
  ok &= Expect(Stream::kInitialPrebufferMs == 11, "adaptive prebuffer must start at 11 ms");
  ok &= Expect(Stream::kHealthyPrebufferMs == 11, "healthy prebuffer target must be 11 ms");
  ok &= Expect(Stream::kMaxPrebufferMs == 30, "adaptive prebuffer max ceiling must be 30 ms");
  ok &= Expect(Stream::kNormalRecoverMs < Stream::kMildCatchupEnterMs,
               "normal recovery threshold must stay below mild catch-up entry");
  ok &= Expect(Stream::kMildCatchupEnterMs < Stream::kFastCatchupExitMs,
               "mild catch-up entry must stay below fast catch-up exit");
  ok &= Expect(Stream::kFastCatchupExitMs < Stream::kFastCatchupEnterMs,
               "fast catch-up exit must provide hysteresis below fast entry");
  ok &= Expect(Stream::kMaxQueuedMs == 70, "backlog cap must be tightened to 70 ms");
  ok &= Expect(Stream::kAvSyncMaxTargetQueueMs == 20,
               "A/V sync relaxed audio target cap must be 20 ms");
  ok &= Expect(std::fabs(Stream::kAvSyncExtremeBehindMs - 50.0) < 1e-6,
               "A/V sync extreme behind fast-cut threshold must be 50 ms");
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

  // Parameterized 11 ms clean-LAN queue policy:
  // steady 0..24 ms stays 1.0x; >= 25 ms enters mild 1.02x; <= 14 ms exits to 1.0x;
  // >= 55 ms enters fast 1.04x; <= 37 ms steps back to mild.
  for (int ms : {0, 11, 14, 20, 24}) {
    ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, ms * kBpm,
                                                         Stream::kNormalRatio, 11),
                      Stream::kNormalRatio),
                 "11 ms target steady-state must stay locked at 1.0x");
  }
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 25 * kBpm,
                                                       Stream::kNormalRatio, 11),
                    Stream::kMildCatchupRatio),
               "11 ms target must enter mild catch-up at 25 ms");
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 15 * kBpm,
                                                       Stream::kMildCatchupRatio, 11),
                    Stream::kMildCatchupRatio),
               "11 ms target must hold mild catch-up at 15 ms");
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 14 * kBpm,
                                                       Stream::kMildCatchupRatio, 11),
                    Stream::kNormalRatio),
               "11 ms target must recover to 1.0x at 14 ms");
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 55 * kBpm,
                                                       Stream::kMildCatchupRatio, 11),
                    Stream::kFastCatchupRatio),
               "11 ms target must enter fast catch-up at 55 ms");
  ok &= Expect(Near(Stream::ComputeQueueFrequencyRatio(false, 37 * kBpm,
                                                       Stream::kFastCatchupRatio, 11),
                    Stream::kMildCatchupRatio),
               "11 ms target must step down from fast catch-up at 37 ms");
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

  // Clean LAN 11 ms target: 40 ms jitter spike must converge back to <= 14 ms within 1.5 s.
  queued_ms = 40.0;
  ratio = Stream::kNormalRatio;
  int lan_converged_ms = -1;
  for (int t_ms = 0; t_ms < 2500; t_ms += 10) {
    const int queued_bytes = static_cast<int>(queued_ms * Stream::kBytesPerMs);
    ratio = Stream::ComputeQueueFrequencyRatio(false, queued_bytes, ratio, 11);
    queued_ms = std::max(0.0, queued_ms + 10.0 - 10.0 * ratio);
    if (lan_converged_ms < 0 && Near(ratio, Stream::kNormalRatio) &&
        queued_bytes <= 14 * Stream::kBytesPerMs) {
      lan_converged_ms = t_ms;
    }
  }
  ok &= Expect(lan_converged_ms > 0 && lan_converged_ms <= 1500,
               "11 ms LAN target must drain 40 ms spike back to <=14 ms within 1.5 s");
  return ok;
}

bool TestPeerAudioStreamBacklogAndFadeIn() {
  using Stream = crossdesk::PeerAudioStream;
  constexpr int kBpm = Stream::kBytesPerMs;
  bool ok = true;

  ok &= Expect(!Stream::ExceedsBacklogLimit(60 * kBpm, 0, 10 * kBpm),
               "70 ms exact total must not trigger backlog reset");
  ok &= Expect(Stream::ExceedsBacklogLimit(61 * kBpm, 0, 10 * kBpm),
               "71 ms total must trigger backlog reset");
  ok &= Expect(Stream::ExceedsBacklogLimit(55 * kBpm, 10 * kBpm, 10 * kBpm),
               "pending bytes must be accounted in 70 ms backlog cap");

  ok &= Expect(Stream::BacklogRetainBytes(10 * kBpm) == 10 * kBpm,
               "10 ms packet after reset must be retained in full at 20 ms default");
  ok &= Expect(Stream::BacklogRetainBytes(20 * kBpm, 11) == 11 * kBpm,
               "20 ms packet with 11 ms retain must trim to 11 ms");
  ok &= Expect(Stream::BacklogRetainBytes(80 * kBpm) == 20 * kBpm,
               "oversized burst after reset must trim down to 20 ms");
  ok &= Expect(Stream::BacklogRetainBytes(80 * kBpm, 11) % Stream::kSampleFrameBytes == 0,
               "retained byte count must stay stereo S16 frame-aligned");

  // Default 2ch stereo fade-in ramp must start smoothly near zero on both L/R
  // channels and leave tail untouched without overflow.
  constexpr size_t kStereoFrames = 200;
  std::vector<int16_t> samples(kStereoFrames * Stream::kChannels,
                               std::numeric_limits<int16_t>::max());
  Stream::ApplyLinearFadeIn(samples.data(), samples.size());
  ok &= Expect(samples[0] > 0 && samples[0] < 1000 && samples[1] == samples[0],
               "first stereo frame of fade-in must ramp near zero equally on L/R");
  for (size_t f = 1; f < Stream::kFadeInSamples; ++f) {
    const size_t idx = f * Stream::kChannels;
    ok &= Expect(samples[idx] >= samples[idx - Stream::kChannels] &&
                     samples[idx + 1] == samples[idx],
                 "stereo fade-in ramp must be monotonic and symmetric on L/R");
  }
  const size_t last_ramp = (Stream::kFadeInSamples - 1) * Stream::kChannels;
  const size_t first_tail = Stream::kFadeInSamples * Stream::kChannels;
  ok &= Expect(samples[last_ramp] == std::numeric_limits<int16_t>::max() &&
                   samples[last_ramp + 1] == std::numeric_limits<int16_t>::max(),
               "end of stereo fade-in ramp must reach full scale on L/R");
  ok &= Expect(samples[first_tail] == std::numeric_limits<int16_t>::max() &&
                   samples[first_tail + 1] == std::numeric_limits<int16_t>::max(),
               "stereo samples after ramp must be untouched");

  // Negative extreme check (INT16_MIN must not overflow int32_t math).
  std::vector<int16_t> neg(Stream::kFadeInSamples * Stream::kChannels,
                           std::numeric_limits<int16_t>::min());
  Stream::ApplyLinearFadeIn(neg.data(), neg.size());
  ok &= Expect(neg[0] < 0 && neg[0] > -1000 && neg[1] == neg[0],
               "negative extreme stereo fade-in must start near zero");
  ok &= Expect(neg[neg.size() - 2] == std::numeric_limits<int16_t>::min() &&
                   neg.back() == std::numeric_limits<int16_t>::min(),
               "negative extreme stereo fade-in must reach INT16_MIN at ramp end");

  // Explicit 1ch mono fade-in fallback must remain intact.
  std::vector<int16_t> mono(200, std::numeric_limits<int16_t>::max());
  Stream::ApplyLinearFadeIn(mono.data(), mono.size(), 1);
  ok &= Expect(mono[0] > 0 && mono[0] < 1000 &&
                   mono[Stream::kFadeInSamples - 1] == std::numeric_limits<int16_t>::max() &&
                   mono[Stream::kFadeInSamples] == std::numeric_limits<int16_t>::max(),
               "explicit 1ch mono fade-in fallback must ramp across kFadeInSamples");

  // Stereo-to-mono downmix helper must average L/R cleanly without int16 overflow.
  const std::vector<int16_t> stereo_mix = {
      std::numeric_limits<int16_t>::max(), std::numeric_limits<int16_t>::max(),
      std::numeric_limits<int16_t>::min(), std::numeric_limits<int16_t>::min(),
      20000, -10000,
      10000, -10000};
  std::vector<int16_t> mono_out(4, 0);
  ok &= Expect(Stream::DownmixStereoToMono(stereo_mix.data(), 4, mono_out.data()) == 4 &&
                   mono_out[0] == std::numeric_limits<int16_t>::max() &&
                   mono_out[1] == std::numeric_limits<int16_t>::min() &&
                   mono_out[2] == 5000 && mono_out[3] == 0,
               "DownmixStereoToMono must average L/R accurately without overflow");
  return ok;
}

bool TestAdaptivePrebufferUpAndDown() {
  using Ctrl = crossdesk::PeerAudioStream::AdaptivePrebufferController;
  bool ok = true;

  Ctrl ctrl;
  ok &= Expect(ctrl.TargetMs() == 11, "initial adaptive prebuffer must be 11 ms");

  // Clean LAN: steady 10 ms frames with zero underrun must hold 11 ms indefinitely.
  int64_t now_us = 1'000'000;
  for (int i = 0; i < 200; ++i) {
    ctrl.ObservePacket(now_us, false);
    now_us += 10'000;
  }
  ok &= Expect(ctrl.TargetMs() == 11, "healthy LAN must keep prebuffer at 11 ms");

  // Idle silence gap (> 80 ms) followed by drain event must NOT inflate prebuffer.
  now_us += 250'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 11,
               "silence-gap drain must not be treated as active underrun");

  // Active-stream confirmed underrun steps 11 -> 14 -> 20 -> 30 ms with cooldown.
  now_us += 10'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 14, "first active underrun must raise 11 ms -> 14 ms");

  // Rapid burst within 150 ms cooldown must not skip multiple tiers at once.
  now_us += 20'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 14, "underrun within cooldown must hold 14 ms");

  // After cooldown, consecutive active underruns step 14 -> 20 -> 30 ms and cap at 30 ms.
  for (int i = 0; i < 20; ++i) {
    now_us += 10'000;
    ctrl.ObservePacket(now_us, false);
  }
  now_us += 10'000;
  ctrl.ObservePacket(now_us, true);
  ok &= Expect(ctrl.TargetMs() == 20, "second active underrun must raise 14 ms -> 20 ms");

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

  // Sustained stability decays smoothly 30 -> 20 -> 14 -> 11 ms (8 s per step).
  const std::array<int, 3> expected_steps = {20, 14, 11};
  for (int expected : expected_steps) {
    for (int i = 0; i < 805; ++i) {
      now_us += 10'000;
      ctrl.ObservePacket(now_us, false);
    }
    ok &= Expect(ctrl.TargetMs() == expected,
                 "sustained stability must step down prebuffer tier smoothly");
  }

  // Single isolated jitter spike must not inflate, while repeated spikes step 11 -> 14 -> 20 ms
  // and never reach 30 ms without an actual underrun.
  now_us += 35'000;
  ctrl.ObservePacket(now_us, false);
  ok &= Expect(ctrl.TargetMs() == 11, "single jitter spike must not raise prebuffer");
  now_us += 35'000;
  ctrl.ObservePacket(now_us, false);
  now_us += 35'000;
  ctrl.ObservePacket(now_us, false);
  ok &= Expect(ctrl.TargetMs() == 14,
               "repeated active jitter spikes must gently raise 11 ms -> 14 ms");
  for (int burst = 0; burst < 6; ++burst) {
    now_us += 35'000;
    ctrl.ObservePacket(now_us, false);
  }
  ok &= Expect(ctrl.TargetMs() == 20,
               "persistent jitter spikes without underrun must cap at 20 ms");
  return ok;
}

bool TestSpscAudioRingBufferAndResampler() {
  using Ring = crossdesk::SpscAudioRingBuffer;
  constexpr size_t kCh = static_cast<size_t>(Ring::kChannels);
  bool ok = true;

  ok &= Expect(Ring::kChannels == 2, "SpscAudioRingBuffer must store 2ch stereo frames");

  // 1. Priming gate, wrap-around, and bit-exact 1.0x stereo pass-through.
  {
    Ring ring;
    ring.Reset(/*min_start_samples=*/288);  // 6 ms stereo frames.

    constexpr size_t kInFrames = 192;
    std::vector<int16_t> in1(kInFrames * kCh);
    for (size_t i = 0; i < kInFrames; ++i) {
      in1[i * kCh] = static_cast<int16_t>(100 + i);
      in1[i * kCh + 1] = static_cast<int16_t>(-100 - static_cast<int>(i));
    }
    ok &= Expect(ring.Write(in1.data(), kInFrames) == kInFrames, "write 192 stereo frames");

    // Below 288-frame threshold: first render returns silence, zero underruns.
    std::vector<int16_t> out(128 * kCh, 777);
    ok &= Expect(ring.Render(out.data(), 128) == 0,
                 "below prebuffer threshold must output silence");
    ok &= Expect(ring.UnderrunEvents() == 0, "priming silence must not count as underrun");
    for (int16_t v : out) ok &= Expect(v == 0, "priming buffer must be zeroed");

    // Second render crosses priming wait deadline (128 + 192 >= 288) -> releases short sound!
    std::vector<int16_t> out2(kInFrames * kCh, 0);
    const size_t rendered = ring.Render(out2.data(), kInFrames);
    ok &= Expect(rendered == kInFrames, "isolated short sound must release after priming deadline");
    for (size_t i = 0; i < in1.size(); ++i) {
      ok &= Expect(out2[i] == in1[i], "1.0x unity stereo pass-through must be bit-exact");
    }

    // Wrap around full kCapacity (16384 frames) multiple times at unity 1.0x.
    ring.Reset(288);
    int16_t seq = 1;
    constexpr size_t kChunkFrames = 480;
    std::vector<int16_t> chunk(kChunkFrames * kCh);
    std::vector<int16_t> pull(kChunkFrames * kCh);
    for (int iter = 0; iter < 80; ++iter) {
      for (size_t i = 0; i < kChunkFrames; ++i) {
        const int16_t val = static_cast<int16_t>((seq++) & 0x3FFF);
        chunk[i * kCh] = val;
        chunk[i * kCh + 1] = static_cast<int16_t>(-val);
      }
      ok &= Expect(ring.Write(chunk.data(), kChunkFrames) == kChunkFrames,
                   "wrap-around stereo write must succeed");
      const size_t got = ring.Render(pull.data(), kChunkFrames);
      ok &= Expect(got == kChunkFrames, "wrap-around render must produce full stereo frame");
      for (size_t i = 0; i < pull.size(); ++i) {
        ok &= Expect(pull[i] == chunk[i], "wrap-around 1.0x stereo samples must match");
      }
    }
    ok &= Expect(ring.UnderrunEvents() == 0, "steady wrap-around must have 0 underruns");
  }

  // 2. Linear-interpolation resampler accuracy at 1.035x (speed-up) and 0.985x (slow-down)
  //    with distinct L/R channels.
  {
    Ring ring;
    ring.Reset(288);
    constexpr size_t kRampFrames = 2000;
    std::vector<int16_t> ramp(kRampFrames * kCh);
    for (size_t i = 0; i < kRampFrames; ++i) {
      ramp[i * kCh] = static_cast<int16_t>(i * 10);
      ramp[i * kCh + 1] = static_cast<int16_t>(-static_cast<int>(i) * 10);
    }
    ring.Write(ramp.data(), kRampFrames);
    ring.SetPlaybackRatio(1.035f);

    std::vector<int16_t> out(1000 * kCh, 0);
    const size_t n = ring.Render(out.data(), 1000);
    ok &= Expect(n == 1000, "1.035x render must produce 1000 stereo frames");
    const size_t consumed = kRampFrames - ring.QueuedSamples();
    ok &= Expect(consumed == 1034 || consumed == 1035,
                 "1.035x must consume ~1035 input stereo frames for 1000 output");
    // Frame 100 -> input position 103.5 -> L=~1035, R=~-1035.
    ok &= Expect(std::abs(out[100 * kCh] - 1035) <= 1 &&
                     std::abs(out[100 * kCh + 1] + 1035) <= 1,
                 "1.035x stereo linear interpolation at frame 100 must be ~(+1035, -1035)");

    // Slow-down 0.985x check.
    ring.Reset(288);
    ring.Write(ramp.data(), kRampFrames);
    ring.SetPlaybackRatio(0.985f);
    std::fill(out.begin(), out.end(), 0);
    ok &= Expect(ring.Render(out.data(), 1000) == 1000,
                 "0.985x render must produce 1000 stereo frames");
    const size_t consumed_slow = kRampFrames - ring.QueuedSamples();
    ok &= Expect(consumed_slow == 984 || consumed_slow == 985,
                 "0.985x must consume ~985 input stereo frames for 1000 output");
    // Frame 200 -> input position 197.0 -> L=~1970, R=~-1970.
    ok &= Expect(std::abs(out[200 * kCh] - 1970) <= 1 &&
                     std::abs(out[200 * kCh + 1] + 1970) <= 1,
                 "0.985x stereo linear interpolation at frame 200 must be ~(+1970, -1970)");
  }

  // 3. End-of-buffer boundary with 1.035x ratio + extreme INT16 values (no unsigned underflow).
  {
    Ring ring;
    ring.Reset(48);
    constexpr size_t kExtremeFrames = 100;
    std::vector<int16_t> extreme(kExtremeFrames * kCh);
    for (size_t i = 0; i < kExtremeFrames; ++i) {
      extreme[i * kCh] = (i % 2 == 0) ? std::numeric_limits<int16_t>::max()
                                      : std::numeric_limits<int16_t>::min();
      extreme[i * kCh + 1] = (i % 2 == 0) ? std::numeric_limits<int16_t>::min()
                                          : std::numeric_limits<int16_t>::max();
    }
    ring.Write(extreme.data(), kExtremeFrames);
    ring.SetPlaybackRatio(1.035f);
    std::vector<int16_t> out(256 * kCh, 123);
    const size_t rendered = ring.Render(out.data(), 256);
    ok &= Expect(rendered > 0 && rendered < 256,
                 "draining 100 stereo frames into 256-frame output must detect partial underrun");
    ok &= Expect(ring.QueuedSamples() == 0, "queued frames must be 0 after full drain");
    ok &= Expect(ring.UnderrunEvents() == 1, "drain past end must emit exactly 1 underrun");
    for (size_t i = rendered * kCh; i < out.size(); ++i) {
      ok &= Expect(out[i] == 0, "underrun stereo tail must be zero-filled");
    }

    // Recovery after underrun must apply a smooth 2 ms linear fade-in on both L/R channels.
    std::vector<int16_t> loud(480 * kCh);
    for (size_t i = 0; i < 480; ++i) {
      loud[i * kCh] = 20000;
      loud[i * kCh + 1] = -20000;
    }
    ring.Write(loud.data(), 480);
    ring.SetPlaybackRatio(1.0f);
    std::vector<int16_t> rec(200 * kCh, 0);
    ok &= Expect(ring.Render(rec.data(), 200) == 200, "recovery stereo render must succeed");
    ok &= Expect(rec[0] > 0 && rec[0] < 500 && rec[1] < 0 && rec[1] > -500,
                 "underrun recovery must fade in L/R from near zero");
    ok &= Expect(rec[(Ring::kFadeInSamples - 1) * kCh] == 20000 &&
                     rec[(Ring::kFadeInSamples - 1) * kCh + 1] == -20000,
                 "underrun recovery must reach full stereo amplitude after 2 ms");
  }

  // 4. Lock-free RequestTrimToLatest must jump read cursor and apply 2 ms fade-in.
  {
    Ring ring;
    ring.Reset(288);
    std::vector<int16_t> old_audio(4800 * kCh, 1000);  // 100 ms old stereo audio.
    std::vector<int16_t> new_audio(480 * kCh);         // 10 ms newest stereo audio.
    for (size_t i = 0; i < 480; ++i) {
      new_audio[i * kCh] = 24000;
      new_audio[i * kCh + 1] = -24000;
    }
    ring.Write(old_audio.data(), 4800);
    ring.Write(new_audio.data(), 480);
    ring.RequestTrimToLatest(480);  // Keep only the newest 10 ms.
    ok &= Expect(ring.QueuedSamples() == 480,
                 "QueuedSamples must reflect pending lock-free trim immediately");

    std::vector<int16_t> out(200 * kCh, 0);
    ok &= Expect(ring.Render(out.data(), 200) == 200,
                 "post-trim stereo render must play newest audio");
    ok &= Expect(out[0] > 0 && out[0] < 500 && out[1] < 0 && out[1] > -500,
                 "post-trim first stereo frame must apply 2 ms fade-in");
    for (size_t i = 1; i < Ring::kFadeInSamples; ++i) {
      ok &= Expect(out[i * kCh] >= out[(i - 1) * kCh] &&
                       out[i * kCh + 1] <= out[(i - 1) * kCh + 1],
                   "post-trim stereo fade-in must be monotonic on L/R");
    }
    ok &= Expect(out[(Ring::kFadeInSamples - 1) * kCh] == 24000 &&
                     out[(Ring::kFadeInSamples - 1) * kCh + 1] == -24000 &&
                     out[Ring::kFadeInSamples * kCh] == 24000 &&
                     out[Ring::kFadeInSamples * kCh + 1] == -24000,
                 "post-trim audio must play newest (+24000, -24000) PCM after fade-in");
  }

  // 5. Concurrent SPSC stress test under ASan/UBSan.
  {
    Ring ring;
    ring.Reset(288);
    std::atomic<bool> done{false};
    std::atomic<uint64_t> rendered_total{0};

    std::thread consumer([&]() {
      constexpr size_t kRenderFrames = 192;
      std::vector<int16_t> buf(kRenderFrames * kCh);
      while (!done.load(std::memory_order_acquire)) {
        rendered_total.fetch_add(ring.Render(buf.data(), kRenderFrames),
                                 std::memory_order_relaxed);
        std::this_thread::yield();
      }
      rendered_total.fetch_add(ring.Render(buf.data(), kRenderFrames),
                               std::memory_order_relaxed);
    });

    constexpr size_t kPushFrames = 480;
    std::vector<int16_t> frame(kPushFrames * kCh, 1234);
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
      if (ring.FreeSpaceForWrite() >= kPushFrames) {
        ring.Write(frame.data(), kPushFrames);
      }
      std::this_thread::yield();
    }
    done.store(true, std::memory_order_release);
    consumer.join();
    ok &= Expect(rendered_total.load() > 0,
                 "concurrent SPSC stress test must render stereo frames cleanly");
  }

  // 6. Mono output fallback (output_channels == 1) downmixes stereo frames safely.
  {
    Ring ring;
    ring.Reset(48);
    constexpr size_t kFrames = 64;
    std::vector<int16_t> stereo_in(kFrames * kCh);
    for (size_t i = 0; i < kFrames; ++i) {
      stereo_in[i * kCh] = 20000;
      stereo_in[i * kCh + 1] = 10000;
    }
    ring.Write(stereo_in.data(), kFrames);
    std::vector<int16_t> mono_out(kFrames, 0);
    ok &= Expect(ring.Render(mono_out.data(), kFrames, /*output_channels=*/1) == kFrames,
                 "mono fallback render must output exact frame count");
    for (size_t i = 0; i < kFrames; ++i) {
      ok &= Expect(mono_out[i] == 15000,
                   "mono fallback render must average stereo L/R cleanly");
    }
  }

  return ok;
}

bool TestAvSyncClosedLoop() {
  using Stream = crossdesk::PeerAudioStream;
  using Sync = Stream::AvSyncController;
  bool ok = true;

  // 1. Clean LAN aligned within deadband: video_age=23 ms, audio_age=25 ms (+2 ms).
  {
    Sync sync;
    Sync::Input in{};
    in.now_us = 10'000'000;
    in.audio_captured_us = in.now_us - 8'000;
    in.queued_us = 11'000;
    in.output_device_latency_us = 6'000;  // audio_age = 8 + 11 + 6 = 25 ms.
    in.video = {in.now_us - 19'000, in.now_us + 4'000, in.now_us};  // video_age = 23 ms.
    in.base_prebuffer_ms = 11;
    in.current_ratio = 1.0f;
    const auto d = sync.Evaluate(in);
    ok &= Expect(d.av_sync_active, "valid fresh RTCP SR timestamps must enable A/V sync");
    ok &= Expect(!d.request_fast_cut, "aligned LAN must not request fast cut");
    ok &= Expect(Near(d.frequency_ratio, 1.0f),
                 "aligned +2 ms behind must stay locked at 1.0x");
    ok &= Expect(d.target_queue_ms == 11, "aligned LAN target queue must remain 11 ms");
  }

  // 2. Audio lagging behind video (+25 ms): speeds up in [1.015x, 1.035x] and converges.
  {
    Sync sync;
    double queued_ms = 36.0;
    float ratio = 1.0f;
    const double video_age_ms = 22.0;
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
      in.base_prebuffer_ms = 11;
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

  // 3. Audio lagging behind video when queue is already at floor (11 ms): must NOT starve.
  {
    Sync sync;
    Sync::Input in{};
    in.now_us = 30'000'000;
    in.audio_captured_us = in.now_us - 10'000;
    in.queued_us = 11'000;
    in.output_device_latency_us = 32'000;  // audio_age = 53 ms.
    in.video = {in.now_us - 20'000, in.now_us, in.now_us};  // video_age = 20 ms -> behind=+33 ms.
    in.base_prebuffer_ms = 11;
    in.current_ratio = 1.0f;
    const auto d = sync.Evaluate(in);
    ok &= Expect(d.av_sync_active && Near(d.frequency_ratio, 1.0f),
                 "must not speed up when queue is already at 11 ms prebuffer floor");
  }

  // 4. Extreme audio lag (> 50 ms): fast-cut with cooldown, no cut <= 50 ms, no cut without surplus.
  {
    // 45 ms behind (<= 50 ms): smooth speed-up, must NOT fast-cut.
    Sync mild_sync;
    Sync::Input mild{};
    mild.now_us = 39'000'000;
    mild.audio_captured_us = mild.now_us - 15'000;
    mild.queued_us = 44'000;  // audio_age = 65 ms vs video 20 ms -> behind=+45 ms.
    mild.output_device_latency_us = 6'000;
    mild.video = {mild.now_us - 20'000, mild.now_us, mild.now_us};
    mild.base_prebuffer_ms = 11;
    mild.current_ratio = 1.0f;
    const auto d_mild = mild_sync.Evaluate(mild);
    ok &= Expect(d_mild.av_sync_active && !d_mild.request_fast_cut &&
                     d_mild.frequency_ratio > 1.01f,
                 "45 ms lag (<=50 ms) must use smooth speedup instead of fast-cut");

    // 58 ms behind (> 50 ms) with surplus (>= 11 + 15 = 26 ms): fast-cut back to 11 ms.
    Sync sync;
    int64_t now_us = 40'000'000;
    Sync::Input in{};
    in.now_us = now_us;
    in.audio_captured_us = now_us - 15'000;
    in.queued_us = 57'000;  // audio_age = 78 ms vs video 20 ms -> behind=+58 ms.
    in.output_device_latency_us = 6'000;
    in.video = {now_us - 20'000, now_us, now_us};
    in.base_prebuffer_ms = 11;
    in.current_ratio = 1.0f;

    const auto d1 = sync.Evaluate(in);
    ok &= Expect(d1.av_sync_active && d1.request_fast_cut && d1.retain_ms == 11,
                 "extreme >50 ms lag with queue surplus must request fast-cut to 11 ms");

    // Second check inside 500 ms cooldown must not trigger another immediate cut.
    in.now_us += 100'000;
    in.audio_captured_us = in.now_us - 15'000;
    in.video = {in.now_us - 20'000, in.now_us, in.now_us};
    const auto d2 = sync.Evaluate(in);
    ok &= Expect(!d2.request_fast_cut, "fast-cut must respect 500 ms cooldown");

    // High hardware latency (e.g. Bluetooth 90 ms) with tiny 11 ms queue: never cut!
    Sync bt_sync;
    Sync::Input bt{};
    bt.now_us = 50'000'000;
    bt.audio_captured_us = bt.now_us - 10'000;
    bt.queued_us = 11'000;
    bt.output_device_latency_us = 90'000;  // audio_age = 111 ms vs video 20 ms (+91 ms).
    bt.video = {bt.now_us - 20'000, bt.now_us, bt.now_us};
    bt.base_prebuffer_ms = 11;
    const auto d_bt = bt_sync.Evaluate(bt);
    ok &= Expect(!d_bt.request_fast_cut,
                 "extreme lag caused purely by HW latency (no queue surplus) must not fast-cut");
  }

  // 5. Audio leading video (-11 ms, within 20 ms cap): gentle slow-down in [0.985x, 0.992x],
  //    relaxed target capped at 20 ms, settles inside deadband with zero oscillation.
  {
    Sync sync;
    double queued_ms = 11.0;
    float ratio = 1.0f;
    const double video_age_ms = 35.0;
    const double audio_non_queue_ms = 13.0;  // Initial behind = (13+11)-35 = -11 ms, ideal queue = 22 -> capped 20.
    int64_t now_us = 60'000'000;
    bool saw_slowdown = false;
    int converged_step = -1;
    int post_converge_oscillations = 0;

    for (int step = 0; step < 300; ++step) {
      Sync::Input in{};
      in.now_us = now_us;
      in.audio_captured_us = now_us - static_cast<int64_t>(audio_non_queue_ms * 1000.0);
      in.queued_us = static_cast<int64_t>(queued_ms * 1000.0);
      in.output_device_latency_us = 0;
      in.video = {now_us - static_cast<int64_t>(video_age_ms * 1000.0), now_us, now_us};
      in.base_prebuffer_ms = 11;
      in.current_ratio = ratio;

      const auto d = sync.Evaluate(in);
      ok &= Expect(d.av_sync_active, "audio-leading simulation must remain active");
      ok &= Expect(d.target_queue_ms <= Stream::kAvSyncMaxTargetQueueMs,
                   "relaxed audio queue target must never exceed 20 ms");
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
    ok &= Expect(saw_slowdown, "audio leading -11 ms must trigger gentle slow-down");
    ok &= Expect(converged_step > 0 && converged_step < 200,
                 "audio leading -11 ms must align within +/-8 ms of video");
    ok &= Expect(post_converge_oscillations == 0,
                 "once aligned inside deadband, audio must lock at 1.0x with zero oscillation");
  }

  // 6. Very high video latency / jitter spike (120 ms): slow-down must stop at 20 ms queue cap,
  //    and base_prebuffer_ms=30 (> 20 ms cap) must clamp safely without UB.
  {
    Sync sync;
    Sync::Input in{};
    in.now_us = 70'000'000;
    in.audio_captured_us = in.now_us - 12'000;
    in.queued_us = 19'000;  // Already at 20 ms cap ceiling (>= 20 - 2).
    in.output_device_latency_us = 6'000;
    in.video = {in.now_us - 120'000, in.now_us, in.now_us};
    in.base_prebuffer_ms = 11;
    in.current_ratio = 0.985f;
    const auto d = sync.Evaluate(in);
    ok &= Expect(d.av_sync_active && d.target_queue_ms == 20,
                 "high video latency target must cap strictly at 20 ms");
    ok &= Expect(d.frequency_ratio >= 1.0f - 1e-4f,
                 "must stop slowing down once audio queue hits 20 ms cap");

    // Adaptive prebuffer at 30 ms (> 20 ms AvSync cap) must stay well-defined.
    Sync high_base_sync;
    Sync::Input hb = in;
    hb.base_prebuffer_ms = 30;
    hb.queued_us = 30'000;
    const auto d_hb = high_base_sync.Evaluate(hb);
    ok &= Expect(d_hb.av_sync_active && d_hb.target_queue_ms == 30 &&
                     d_hb.frequency_ratio >= 1.0f - 1e-4f,
                 "30 ms adaptive prebuffer must not UB or slow down above 20 ms cap");
  }

  // 7. Invalid / stale / out-of-range timestamps gracefully fall back to queue-only policy.
  {
    Sync sync;
    Sync::Input base{};
    base.now_us = 80'000'000;
    base.audio_captured_us = base.now_us - 10'000;
    base.queued_us = 26'000;  // Exceeds 11 ms + 14 ms -> queue fallback should output 1.02x.
    base.output_device_latency_us = 6'000;
    base.video = {base.now_us - 20'000, base.now_us, base.now_us};
    base.base_prebuffer_ms = 11;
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

  // 4. Stale packets older than max_age_us are discarded with reset=true.
  {
    minirtc::AudioJitterBuffer jb;
    int64_t now = 5'000'000;
    jb.Insert(p1, sizeof(p1), 30, 14400, now);
    jb.Insert(p2, sizeof(p2), 31, 14880, now + 40'000);
    int64_t delay = 0;
    auto out = jb.Pop(now + 130'000, &delay);
    ok &= Expect(out.has_value() && out->sequence == 31 && out->reset,
                 "stale packet older than max_age_us must be discarded and mark reset");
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

bool TestWasapiPcmConverter() {
  using crossdesk::ParseWasapiFormatHeader;
  using crossdesk::WasapiFormatDesc;
  using crossdesk::WasapiPcmConverter;
  using crossdesk::WasapiSampleFormat;
  bool ok = true;

  // 1. Format header parsing (PCM, IEEE_FLOAT, WAVE_FORMAT_EXTENSIBLE, invalid).
  {
    const auto f32_ext = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagExtensible, 2, 48000, 32, 8, 22, 32,
        crossdesk::kKsSubtypeIeeeFloatBytes.data());
    ok &= Expect(f32_ext.IsValid() &&
                     f32_ext.sample_format == WasapiSampleFormat::kFloat32,
                 "EXTENSIBLE IEEE_FLOAT 32-bit must parse validly");

    const auto pcm24_in_32 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagExtensible, 2, 48000, 32, 8, 22, 24,
        crossdesk::kKsSubtypePcmBytes.data());
    ok &= Expect(pcm24_in_32.IsValid() &&
                     pcm24_in_32.sample_format == WasapiSampleFormat::kPcm32,
                 "EXTENSIBLE 24-in-32 MSB-aligned PCM must parse as kPcm32");

    const auto pcm24_packed = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagPcm, 2, 48000, 24, 6, 0, 0, nullptr);
    ok &= Expect(pcm24_packed.IsValid() &&
                     pcm24_packed.sample_format == WasapiSampleFormat::kPcm24,
                 "packed 24-bit PCM must parse as kPcm24");

    const auto pcm16 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagPcm, 1, 48000, 16, 2, 0, 0, nullptr);
    ok &= Expect(pcm16.IsValid() &&
                     pcm16.sample_format == WasapiSampleFormat::kPcm16,
                 "16-bit PCM must parse as kPcm16");

    const auto bad_tag = ParseWasapiFormatHeader(
        0x0055, 2, 48000, 16, 4, 0, 0, nullptr);
    ok &= Expect(!bad_tag.IsValid(), "non-PCM/float tag must be rejected");

    const std::array<uint8_t, 16> bad_guid{};
    const auto bad_ext = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagExtensible, 2, 48000, 32, 8, 22, 32,
        bad_guid.data());
    ok &= Expect(!bad_ext.IsValid(), "unknown EXTENSIBLE subformat must be rejected");

    const auto bad_align = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagIeeeFloat, 2, 48000, 32, 4, 0, 0, nullptr);
    ok &= Expect(!bad_align.IsValid(), "undersized block_align must be rejected");
  }

  // 2. 48 kHz mono S16 zero-resampling bit-exact pass-through.
  {
    const auto desc = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagPcm, 1, 48000, 16, 2, 0, 0, nullptr);
    WasapiPcmConverter conv;
    ok &= Expect(conv.Configure(desc) && conv.IsDirect48k(),
                 "48 kHz S16 mono must use direct zero-resampling path");

    const std::vector<int16_t> input = {
        std::numeric_limits<int16_t>::min(), -12345, -1, 0, 1, 12345,
        std::numeric_limits<int16_t>::max()};
    std::vector<int16_t> out;
    const size_t n = conv.Convert(
        reinterpret_cast<const uint8_t*>(input.data()), input.size(), false, out);
    ok &= Expect(n == input.size() && out == input,
                 "48 kHz mono S16 pass-through must be bit-exact");

    // Silent flag must output exact zeros without reading data.
    const size_t ns = conv.Convert(nullptr, 480, true, out);
    ok &= Expect(ns == 480 && out.size() == 480, "silent 48 kHz chunk must emit 480 zeros");
    for (int16_t v : out) ok &= Expect(v == 0, "silent output sample must be 0");
  }

  // 3. 48 kHz multi-format & multi-channel downmix (float32 clamp/NaN, 5.1 S16, PCM24, PCM32).
  {
    // Stereo float32 with out-of-range clamp and NaN guard.
    const auto desc_f32 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagIeeeFloat, 2, 48000, 32, 8, 0, 0, nullptr);
    WasapiPcmConverter conv;
    ok &= Expect(conv.Configure(desc_f32), "configure 48 kHz stereo float32");
    const std::vector<float> f32 = {
        1.5f, 1.5f,                                        // clamp +1 -> 32767
        -1.5f, -1.5f,                                      // clamp -1 -> -32768
        1.0f, -0.5f,                                       // avg +0.25 -> 8192
        std::numeric_limits<float>::quiet_NaN(), 0.5f};    // NaN ignored -> avg 0.25 -> 8192
    std::vector<int16_t> out;
    ok &= Expect(conv.Convert(reinterpret_cast<const uint8_t*>(f32.data()), 4,
                              false, out) == 4,
                 "4 stereo float32 frames must yield 4 mono S16 samples");
    ok &= Expect(out[0] == 32767, "float32 > +1 must clamp to +32767");
    ok &= Expect(out[1] == -32768, "float32 < -1 must clamp to -32768");
    ok &= Expect(std::abs(out[2] - 8192) <= 1, "stereo float32 average downmix accuracy");
    ok &= Expect(std::abs(out[3] - 8192) <= 1, "NaN channel must not poison float32 downmix");

    // 5.1 (6-channel) quiet negative S16 must not corrupt sign.
    const auto desc_51 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagPcm, 6, 48000, 16, 12, 0, 0, nullptr);
    ok &= Expect(conv.Configure(desc_51), "configure 48 kHz 5.1 S16");
    const std::vector<int16_t> six_ch = {-100, -100, -100, -100, -100, -100,
                                         -32768, -32768, -32768, -32768, -32768, -32768};
    ok &= Expect(conv.Convert(reinterpret_cast<const uint8_t*>(six_ch.data()), 2,
                              false, out) == 2,
                 "5.1 S16 convert");
    ok &= Expect(out[0] == -100 && out[1] == -32768,
                 "5.1 negative S16 downmix must stay exact without sign bugs");

    // Packed 24-bit stereo PCM (3 bytes/sample little-endian signed).
    const auto desc_24 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagPcm, 2, 48000, 24, 6, 0, 0, nullptr);
    ok &= Expect(conv.Configure(desc_24), "configure 48 kHz stereo PCM24");
    auto encode24 = [](int32_t v, std::vector<uint8_t>& dst) {
      const uint32_t u = static_cast<uint32_t>(v);
      dst.push_back(static_cast<uint8_t>(u & 0xFFu));
      dst.push_back(static_cast<uint8_t>((u >> 8u) & 0xFFu));
      dst.push_back(static_cast<uint8_t>((u >> 16u) & 0xFFu));
    };
    std::vector<uint8_t> pcm24_bytes;
    encode24(0x7FFFFF, pcm24_bytes);    // +1.0
    encode24(0x7FFFFF, pcm24_bytes);    // +1.0
    encode24(-0x800000, pcm24_bytes);   // -1.0
    encode24(-0x800000, pcm24_bytes);   // -1.0
    encode24(-0x400000, pcm24_bytes);   // -0.5
    encode24(0x000000, pcm24_bytes);    //  0.0 -> avg -0.25 -> -8192
    ok &= Expect(conv.Convert(pcm24_bytes.data(), 3, false, out) == 3,
                 "packed PCM24 convert");
    ok &= Expect(out[0] == 32767 && out[1] == -32768 && std::abs(out[2] + 8192) <= 1,
                 "packed PCM24 sign-extension and downmix must be accurate");

    // 32-bit stereo PCM (including 24-in-32 MSB-aligned layout).
    const auto desc_32 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagExtensible, 2, 48000, 32, 8, 22, 24,
        crossdesk::kKsSubtypePcmBytes.data());
    ok &= Expect(conv.Configure(desc_32), "configure 48 kHz stereo PCM32");
    const std::vector<int32_t> pcm32 = {
        std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::max(),
        std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min(),
        static_cast<int32_t>(1 << 30), static_cast<int32_t>(1 << 30)};  // +0.5 -> +16384
    ok &= Expect(conv.Convert(reinterpret_cast<const uint8_t*>(pcm32.data()), 3,
                              false, out) == 3,
                 "PCM32 convert");
    ok &= Expect(out[0] == 32767 && out[1] == -32768 && std::abs(out[2] - 16384) <= 1,
                 "PCM32 downmix must be accurate");
  }

  // 4. 44.1 kHz -> 48 kHz phase-continuous linear interpolation & chunk-boundary continuity.
  {
    const auto desc_441 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagIeeeFloat, 2, 44100, 32, 8, 0, 0, nullptr);
    constexpr size_t kTotalFrames = 44100;  // 1.0 s @ 44.1 kHz.
    constexpr double kFreqHz = 440.0;
    constexpr double kPi = 3.14159265358979323846;
    std::vector<float> stereo(kTotalFrames * 2u);
    for (size_t i = 0; i < kTotalFrames; ++i) {
      const float v = static_cast<float>(
          0.5 * std::sin(2.0 * kPi * kFreqHz * static_cast<double>(i) / 44100.0));
      stereo[i * 2u] = v;
      stereo[i * 2u + 1u] = v;
    }

    WasapiPcmConverter whole;
    ok &= Expect(whole.Configure(desc_441) && !whole.IsDirect48k(),
                 "44.1 kHz must configure resampling path");
    std::vector<int16_t> out_whole;
    whole.Convert(reinterpret_cast<const uint8_t*>(stereo.data()), kTotalFrames,
                  false, out_whole);
    ok &= Expect(out_whole.size() >= 47998 && out_whole.size() <= 48000,
                 "1.0 s of 44.1 kHz audio must resample to ~48000 samples");

    // Feed the exact same signal in irregular chunk sizes (including 1-frame chunks).
    WasapiPcmConverter chunked;
    ok &= Expect(chunked.Configure(desc_441), "configure chunked 44.1 kHz");
    std::vector<int16_t> out_chunked;
    const std::array<size_t, 7> pattern = {1, 7, 13, 441, 100, 17, 512};
    size_t offset = 0;
    size_t p_idx = 0;
    while (offset < kTotalFrames) {
      const size_t take = std::min(pattern[p_idx % pattern.size()],
                                   kTotalFrames - offset);
      chunked.ConvertAndAppend(
          reinterpret_cast<const uint8_t*>(stereo.data() + offset * 2u),
          take, false, out_chunked);
      offset += take;
      ++p_idx;
    }
    ok &= Expect(out_chunked.size() == out_whole.size(),
                 "44.1->48 kHz chunked output length must match whole-buffer output");
    int max_diff = 0;
    for (size_t i = 0; i < std::min(out_whole.size(), out_chunked.size()); ++i) {
      max_diff = std::max(max_diff, std::abs(out_whole[i] - out_chunked[i]));
    }
    ok &= Expect(max_diff <= 1,
                 "44.1->48 kHz chunk-boundary resampling must stay phase-continuous (<=1 LSB)");

    // Spot-check analytical sine accuracy at 0.25 s (index 12000 @ 48 kHz).
    const double expected_s =
        0.5 * std::sin(2.0 * kPi * kFreqHz * (12000.0 / 48000.0)) * 32768.0;
    ok &= Expect(std::fabs(static_cast<double>(out_chunked[12000]) - expected_s) <= 40.0,
                 "44.1->48 kHz resampled 440 Hz sine must track exact phase/amplitude");
  }

  // 5. 96 kHz -> 48 kHz and 192 kHz -> 48 kHz downsampling with chunk-boundary continuity.
  {
    const auto desc_96 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagIeeeFloat, 2, 96000, 32, 8, 0, 0, nullptr);
    constexpr size_t kFrames96 = 1920;  // 20 ms @ 96 kHz -> 960 samples @ 48 kHz.
    std::vector<float> ramp96(kFrames96 * 2u);
    for (size_t i = 0; i < kFrames96; ++i) {
      const float v = static_cast<float>(static_cast<double>(i) / 4000.0);
      ramp96[i * 2u] = v;
      ramp96[i * 2u + 1u] = v;
    }
    WasapiPcmConverter whole96;
    WasapiPcmConverter chunk96;
    ok &= Expect(whole96.Configure(desc_96) && chunk96.Configure(desc_96),
                 "configure 96 kHz resampler");
    std::vector<int16_t> out_w96;
    std::vector<int16_t> out_c96;
    whole96.Convert(reinterpret_cast<const uint8_t*>(ramp96.data()), kFrames96,
                    false, out_w96);
    const std::array<size_t, 5> cuts = {1, 3, 5, 951, 960};
    size_t pos = 0;
    for (size_t c : cuts) {
      chunk96.ConvertAndAppend(
          reinterpret_cast<const uint8_t*>(ramp96.data() + pos * 2u),
          c, false, out_c96);
      pos += c;
    }
    ok &= Expect(out_w96.size() == 960 && out_c96 == out_w96,
                 "96->48 kHz chunked ramp must match whole-buffer 960 samples bit-for-bit");

    const auto desc_192 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagIeeeFloat, 1, 192000, 32, 4, 0, 0, nullptr);
    constexpr size_t kFrames192 = 1920;  // 10 ms @ 192 kHz -> 480 samples @ 48 kHz.
    std::vector<float> ramp192(kFrames192);
    for (size_t i = 0; i < kFrames192; ++i) {
      ramp192[i] = static_cast<float>(static_cast<double>(i) / 4000.0);
    }
    WasapiPcmConverter whole192;
    WasapiPcmConverter chunk192;
    ok &= Expect(whole192.Configure(desc_192) && chunk192.Configure(desc_192),
                 "configure 192 kHz resampler");
    std::vector<int16_t> out_w192;
    std::vector<int16_t> out_c192;
    whole192.Convert(reinterpret_cast<const uint8_t*>(ramp192.data()),
                     kFrames192, false, out_w192);
    const std::array<size_t, 5> cuts192 = {1, 2, 1, 7, 1909};
    pos = 0;
    for (size_t c : cuts192) {
      chunk192.ConvertAndAppend(
          reinterpret_cast<const uint8_t*>(ramp192.data() + pos),
          c, false, out_c192);
      pos += c;
    }
    ok &= Expect(out_w192.size() == 480 && out_c192 == out_w192,
                 "192->48 kHz chunked ramp must match whole-buffer 480 samples bit-for-bit");
  }

  // 6. 2ch stereo output mode: 48 kHz direct pass-through, mono->stereo duplication,
  //    5.1 surround downmix with L/R separation, and 44.1/96 kHz stereo resampling.
  {
    const auto desc_48_st = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagPcm, 2, 48000, 16, 4, 0, 0, nullptr);
    WasapiPcmConverter conv;
    ok &= Expect(!conv.Configure(desc_48_st, 0u) && !conv.Configure(desc_48_st, 3u),
                 "WASAPI converter must reject invalid output_channels outside {1, 2}");
    ok &= Expect(conv.Configure(desc_48_st, 2u) && conv.IsDirect48k() &&
                     conv.OutputChannels() == 2u,
                 "48 kHz stereo S16 must configure direct 2ch pass-through");
    const std::vector<int16_t> st_in = {12000, -12000, 32767, -32768, 0, 500};
    std::vector<int16_t> st_out;
    ok &= Expect(conv.Convert(reinterpret_cast<const uint8_t*>(st_in.data()), 3,
                              false, st_out) == st_in.size() &&
                     st_out == st_in,
                 "48 kHz stereo S16 direct pass-through must preserve L/R bit-for-bit");

    // 1ch mono input duplicated cleanly to both stereo channels.
    const auto desc_48_mono = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagPcm, 1, 48000, 16, 2, 0, 0, nullptr);
    ok &= Expect(conv.Configure(desc_48_mono, 2u), "configure 1ch->2ch duplication");
    const std::vector<int16_t> mono_in = {4321, -8765};
    ok &= Expect(conv.Convert(reinterpret_cast<const uint8_t*>(mono_in.data()), 2,
                              false, st_out) == 4 &&
                     st_out == std::vector<int16_t>{4321, 4321, -8765, -8765},
                 "1ch->2ch stereo mode must duplicate mono sample to both L and R");

    // 5.1 surround downmix preserves L/R separation and skips LFE.
    const auto desc_51 = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagIeeeFloat, 6, 48000, 32, 24, 0, 0, nullptr);
    ok &= Expect(conv.Configure(desc_51, 2u), "configure 5.1->2ch stereo downmix");
    const std::vector<float> surr = {
        1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,  // FL only + LFE (LFE ignored)
        0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f,  // FR only + LFE (LFE ignored)
    };
    ok &= Expect(conv.Convert(reinterpret_cast<const uint8_t*>(surr.data()), 2,
                              false, st_out) == 4 &&
                     st_out[0] > 10000 && st_out[1] == 0 &&
                     st_out[2] == 0 && st_out[3] > 10000,
                 "5.1->2ch stereo downmix must keep FL/FR separation and skip LFE");

    // 96->48 kHz 2ch stereo chunk-boundary resampling preserves opposite-sign L/R.
    const auto desc_96_st = ParseWasapiFormatHeader(
        crossdesk::kWaveFormatTagIeeeFloat, 2, 96000, 32, 8, 0, 0, nullptr);
    constexpr size_t kFrames96 = 1920;
    std::vector<float> ramp96(kFrames96 * 2u);
    for (size_t i = 0; i < kFrames96; ++i) {
      const float v = static_cast<float>(static_cast<double>(i) / 4000.0);
      ramp96[i * 2u] = v;
      ramp96[i * 2u + 1u] = -v;
    }
    WasapiPcmConverter w96;
    WasapiPcmConverter c96;
    ok &= Expect(w96.Configure(desc_96_st, 2u) && c96.Configure(desc_96_st, 2u),
                 "configure 96 kHz stereo resampler");
    std::vector<int16_t> out_w;
    std::vector<int16_t> out_c;
    w96.Convert(reinterpret_cast<const uint8_t*>(ramp96.data()), kFrames96,
                false, out_w);
    const std::array<size_t, 5> cuts = {1, 3, 5, 951, 960};
    size_t pos = 0;
    for (size_t c : cuts) {
      c96.ConvertAndAppend(
          reinterpret_cast<const uint8_t*>(ramp96.data() + pos * 2u),
          c, false, out_c);
      pos += c;
    }
    ok &= Expect(out_w.size() == 960 * 2u && out_c == out_w &&
                     out_w[100 * 2u] > 0 &&
                     std::abs(out_w[100 * 2u] + out_w[100 * 2u + 1u]) <= 1,
                 "96->48 kHz stereo chunked ramp must match whole-buffer bit-for-bit with L/R separation");
  }

  return ok;
}

bool TestDesktopStereoStreamNameContracts() {
  bool ok = true;
  auto read_text = [](const std::filesystem::path& path) -> std::string {
    std::ifstream in(path, std::ios::binary);
    if (!in.good()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  };
  auto strip_comments = [](const std::string& src) -> std::string {
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size();) {
      if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/') {
        while (i < src.size() && src[i] != '\n') ++i;
      } else if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*') {
        i += 2;
        while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) ++i;
        i = std::min(src.size(), i + 2);
      } else {
        out.push_back(src[i++]);
      }
    }
    return out;
  };
  auto trim = [](std::string s) -> std::string {
    auto is_ws = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
  };
  auto extract_set_channel_calls = [&](const std::string& raw) {
    const std::string src = strip_comments(raw);
    std::vector<std::pair<std::string, std::string>> calls;
    const std::string needle = "MiniRtcSetAudioOutputChannels(";
    size_t pos = 0;
    while ((pos = src.find(needle, pos)) != std::string::npos) {
      size_t start = pos + needle.size();
      int depth = 1;
      size_t end = start;
      while (end < src.size() && depth > 0) {
        if (src[end] == '(') ++depth;
        else if (src[end] == ')') --depth;
        ++end;
      }
      if (depth != 0) break;
      const std::string args_str = src.substr(start, end - start - 1);
      std::vector<std::string> parts;
      size_t seg_start = 0;
      int paren = 0;
      for (size_t i = 0; i <= args_str.size(); ++i) {
        if (i < args_str.size() && args_str[i] == '(') ++paren;
        else if (i < args_str.size() && args_str[i] == ')') --paren;
        else if (i == args_str.size() || (args_str[i] == ',' && paren == 0)) {
          parts.push_back(trim(args_str.substr(seg_start, i - seg_start)));
          seg_start = i + 1;
        }
      }
      if (parts.size() == 3) {
        calls.emplace_back(parts[1], parts[2]);
      }
      pos = end;
    }
    return calls;
  };

  const auto desktop_root =
      std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto repo_root = desktop_root.parent_path().parent_path();

  const std::string stream_names =
      read_text(repo_root / "libs/wire/include/stream_names.h");
  ok &= Expect(stream_names.find("kHostAudioStream[] = \"audio\"") !=
                   std::string::npos,
               "stream_names.h must define kHostAudioStream = \"audio\"");
  ok &= Expect(stream_names.find("kAudioStream[] = \"control_audio\"") !=
                   std::string::npos,
               "stream_names.h must preserve kAudioStream = \"control_audio\"");
  ok &= Expect(stream_names.find("kMicrophoneStream[] = \"microphone\"") !=
                   std::string::npos,
               "stream_names.h must preserve kMicrophoneStream = \"microphone\"");

  const std::string runtime_state =
      read_text(desktop_root / "src/gui/runtime/runtime_state.h");
  ok &= Expect(runtime_state.find("std::string audio_label_ = kHostAudioStream;") !=
                   std::string::npos,
               "runtime_state.h must bind host audio_label_ to kHostAudioStream");

  const std::string remote_session =
      read_text(desktop_root / "src/gui/runtime/remote_session.h");
  ok &= Expect(remote_session.find("std::string audio_label_ = kAudioStream;") !=
                   std::string::npos,
               "remote_session.h must keep viewer audio_label_ bound to kAudioStream");

  // Cloud ID viewer (connection_runtime.cpp): must set 2ch on BOTH kHostAudioStream
  // and kAudioStream (via props->audio_label_.c_str() or kAudioStream), never microphone.
  const auto conn_calls = extract_set_channel_calls(
      read_text(desktop_root / "src/gui/runtime/connection_runtime.cpp"));
  bool conn_host_2ch = false;
  bool conn_ctrl_2ch = false;
  bool conn_mic_2ch = false;
  for (const auto& [stream_arg, ch_arg] : conn_calls) {
    if (stream_arg == "kHostAudioStream" && ch_arg == "2") conn_host_2ch = true;
    if ((stream_arg == "kAudioStream" ||
         stream_arg == "props->audio_label_.c_str()") &&
        ch_arg == "2") {
      conn_ctrl_2ch = true;
    }
    if (stream_arg.find("kMicrophoneStream") != std::string::npos && ch_arg == "2") {
      conn_mic_2ch = true;
    }
  }
  ok &= Expect(conn_host_2ch,
               "connection_runtime.cpp must configure 2ch for kHostAudioStream");
  ok &= Expect(conn_ctrl_2ch,
               "connection_runtime.cpp must configure 2ch for kAudioStream/props->audio_label_");
  ok &= Expect(!conn_mic_2ch,
               "connection_runtime.cpp must never configure 2ch for kMicrophoneStream");

  // LAN peer (lan_runtime.cpp): must set 2ch on BOTH kHostAudioStream
  // (via audio_label_.c_str() or kHostAudioStream) and kAudioStream, never microphone.
  const auto lan_calls = extract_set_channel_calls(
      read_text(desktop_root / "src/gui/runtime/lan_runtime.cpp"));
  bool lan_host_2ch = false;
  bool lan_ctrl_2ch = false;
  bool lan_mic_2ch = false;
  for (const auto& [stream_arg, ch_arg] : lan_calls) {
    if ((stream_arg == "kHostAudioStream" ||
         stream_arg == "audio_label_.c_str()") &&
        ch_arg == "2") {
      lan_host_2ch = true;
    }
    if (stream_arg == "kAudioStream" && ch_arg == "2") lan_ctrl_2ch = true;
    if (stream_arg.find("kMicrophoneStream") != std::string::npos && ch_arg == "2") {
      lan_mic_2ch = true;
    }
  }
  ok &= Expect(lan_host_2ch,
               "lan_runtime.cpp must configure 2ch for kHostAudioStream/audio_label_");
  ok &= Expect(lan_ctrl_2ch,
               "lan_runtime.cpp must configure 2ch for kAudioStream");
  ok &= Expect(!lan_mic_2ch,
               "lan_runtime.cpp must never configure 2ch for kMicrophoneStream");

  return ok;
}

bool TestDecodeHotPathAvSyncCacheAndGalleryThrottle() {
  bool ok = true;
  struct CountingStats {
    std::shared_ptr<crossdesk::VideoLatencyStats> inner =
        std::make_shared<crossdesk::VideoLatencyStats>();
    int calls = 0;
    std::optional<crossdesk::VideoLatencyStats::Snapshot> Get(
        crossdesk::VideoLatencyFrame::Clock::time_point now) {
      ++calls;
      return inner->Get(now);
    }
  };
  CountingStats stats;
  const auto base = crossdesk::VideoLatencyFrame::Clock::now();
  const int64_t now_us = 100'000'000;
  auto f = stats.inner->Frame(static_cast<uint64_t>(now_us - 11'000),
                              now_us, base);
  f.MarkPresented(base + std::chrono::milliseconds(4));

  crossdesk::VideoAvSyncLatencyCache cache;
  const auto s1 = cache.Get(stats, base + std::chrono::milliseconds(5));
  const auto s2 = cache.Get(stats, base + std::chrono::milliseconds(100));
  const auto s3 = cache.Get(stats, base + std::chrono::milliseconds(160));
  ok &= Expect(stats.calls == 2 && s1.has_value() && s2.has_value() &&
                   s3.has_value(),
               "AV-sync latency cache must reuse P50 within 150ms and refresh after");

  const auto timing = crossdesk::ComputeAvSyncVideoTiming(
      static_cast<uint64_t>(now_us - 11'000), now_us, s1);
  ok &= Expect(timing.valid && timing.present_us == now_us + 4'000 &&
                   timing.effective_captured_us == now_us - 11'000,
               "AV-sync timing math must preserve exact median present/e2e offsets");

  crossdesk::GalleryPreviewThrottle throttle;
  ok &= Expect(throttle.ShouldConvert(true, base),
               "Gallery preview must convert immediately on first frame");
  throttle.MarkConverted(base);
  ok &= Expect(!throttle.ShouldConvert(true, base + std::chrono::milliseconds(50)),
               "Gallery preview must throttle while stream window is open");
  ok &= Expect(throttle.ShouldConvert(false, base + std::chrono::milliseconds(50)),
               "Wall-only gallery preview must remain unthrottled");
  ok &= Expect(throttle.ShouldConvert(true, base + std::chrono::milliseconds(150)),
               "Gallery preview must resume once 150ms interval elapses");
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
  ok &= TestWasapiPcmConverter();
  ok &= TestDesktopStereoStreamNameContracts();
  ok &= TestDecodeHotPathAvSyncCacheAndGalleryThrottle();
  if (!ok) {
    std::cerr << "audio_latency_policy_test FAILED\n";
    return 1;
  }
  std::cout << "ALL audio_latency_policy_test checks passed.\n";
  return 0;
}
