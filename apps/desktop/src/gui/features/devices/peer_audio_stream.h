/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-07
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PEER_AUDIO_STREAM_H_
#define _PEER_AUDIO_STREAM_H_

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "features/devices/mac_audio_unit_output.h"

struct SDL_AudioStream;

namespace crossdesk {

// One bound stream per remote. Its address stays fixed for the SDL callback.
class PeerAudioStream {
 public:
  // Shared stereo 48 kHz 2ch S16 playback latency parameters (exposed for unit tests).
  static constexpr int kSampleRate = 48000;
  static constexpr int kChannels = 2;
  static constexpr int kSamplesPerMs = kSampleRate / 1000;
  static constexpr int kSampleFrameBytes =
      kChannels * static_cast<int>(sizeof(int16_t));
  static constexpr int kBytesPerMs = kSamplesPerMs * kSampleFrameBytes;
  static constexpr int kFrameBytes = 10 * kBytesPerMs;

  // Adaptive prebuffer tiers: clean LAN starts at 11 ms (matching 10 ms Opus
  // frame cadence plus 5.33 ms CoreAudio callback phase margin) and steps up
  // smoothly through 14 -> 20 -> 30 ms only on confirmed active-stream
  // underruns/jitter, slowly decaying back to 11 ms when stable.
  static constexpr int kMinPrebufferMs = 11;
  static constexpr int kInitialPrebufferMs = 11;
  static constexpr int kHealthyPrebufferMs = 11;
  static constexpr int kMaxPrebufferMs = 30;
  static constexpr int kPrebufferMs = kInitialPrebufferMs;

  // Queue-depth hysteresis offsets relative to the active target queue level.
  static constexpr int kNormalRecoverOffsetMs = 3;
  static constexpr int kMildCatchupEnterOffsetMs = 14;
  static constexpr int kFastCatchupExitOffsetMs = 26;
  static constexpr int kFastCatchupEnterOffsetMs = 44;

  // Legacy baseline constants (target = 20 ms) preserved for reference/tests.
  static constexpr int kNormalRecoverMs = 22;
  static constexpr int kMildCatchupEnterMs = 38;
  static constexpr int kFastCatchupExitMs = 48;
  static constexpr int kFastCatchupEnterMs = 70;
  static constexpr int kMaxQueuedMs = 70;
  static constexpr int kResetRetainMs = 20;
  static constexpr size_t kFadeInSamples = 96;  // 2 ms linear ramp after cut.

  static constexpr float kNormalRatio = 1.0f;
  static constexpr float kMildCatchupRatio = 1.02f;
  static constexpr float kFastCatchupRatio = 1.04f;

  // RTCP SR closed-loop A/V synchronization parameters.
  static constexpr int64_t kAvSyncFreshnessUs = 2'000'000;  // 2 s freshness.
  static constexpr int64_t kAvSyncMaxValidAgeUs = 500'000;  // 500 ms sanity cap.
  static constexpr int64_t kAvSyncClockSkewToleranceUs = 100'000;
  static constexpr double kAvSyncBehindEnterMs = 6.0;
  static constexpr double kAvSyncBehindExitMs = 2.0;
  static constexpr double kAvSyncAheadEnterMs = -10.0;
  static constexpr double kAvSyncAheadExitMs = -4.0;
  static constexpr double kAvSyncExtremeBehindMs = 50.0;
  static constexpr int kAvSyncMaxTargetQueueMs = 20;
  static constexpr float kAvSyncMinSlowRatio = 0.985f;
  static constexpr float kAvSyncMildSlowRatio = 0.992f;
  static constexpr float kAvSyncMildFastRatio = 1.015f;
  static constexpr float kAvSyncMaxFastRatio = 1.035f;

  struct VideoTimingSnapshot {
    int64_t captured_us = 0;
    int64_t present_us = 0;
    int64_t observed_us = 0;
  };

  // Pure adaptive prebuffer policy (unit-testable without OS audio devices).
  class AdaptivePrebufferController {
   public:
    static constexpr std::array<int, 4> kTiersMs = {11, 14, 20, 30};
    static constexpr int64_t kActiveStreamMaxGapUs = 80'000;      // 80 ms.
    static constexpr int64_t kUnderrunCooldownUs = 150'000;       // 150 ms.
    static constexpr int64_t kStepDownStableIntervalUs = 8'000'000;  // 8 s.
    static constexpr int64_t kJitterSpikeThresholdUs = 28'000;    // 28 ms gap.
    static constexpr int64_t kJitterWindowUs = 2'000'000;         // 2 s window.
    static constexpr int kJitterHitsToStepUp = 3;

    void Reset() noexcept {
      tier_index_ = 0;
      stable_since_us_ = 0;
      last_underrun_step_us_ = 0;
      last_push_us_ = 0;
      jitter_window_start_us_ = 0;
      jitter_hits_ = 0;
    }

    int TargetMs() const noexcept { return kTiersMs[tier_index_]; }
    int TargetBytes() const noexcept { return TargetMs() * kBytesPerMs; }
    size_t TargetSamples() const noexcept {
      return static_cast<size_t>(TargetMs() * kSamplesPerMs);
    }

    // Observes a producer frame arrival (monotonic microseconds). Only counts
    // underruns that occurred while the stream was actively delivering audio
    // (gap < 80 ms), preventing idle silence stops from inflating prebuffer.
    void ObservePacket(int64_t now_us, bool underrun_detected) noexcept {
      if (now_us <= 0) return;
      const int64_t gap_us =
          (last_push_us_ > 0 && now_us >= last_push_us_)
              ? (now_us - last_push_us_)
              : 0;
      const bool active_stream = (last_push_us_ > 0) &&
                                 (gap_us < kActiveStreamMaxGapUs);
      last_push_us_ = now_us;

      if (underrun_detected && active_stream) {
        OnConfirmedUnderrun(now_us);
        return;
      }

      if (active_stream && gap_us >= kJitterSpikeThresholdUs) {
        if (jitter_window_start_us_ == 0 ||
            now_us - jitter_window_start_us_ > kJitterWindowUs) {
          jitter_window_start_us_ = now_us;
          jitter_hits_ = 1;
        } else {
          ++jitter_hits_;
        }
        if (jitter_hits_ >= kJitterHitsToStepUp) {
          // Mildly step up to absorb persistent jitter (capped at 20 ms unless
          // an actual underrun requires 30 ms).
          if (tier_index_ + 2 < kTiersMs.size()) {
            ++tier_index_;
          }
          stable_since_us_ = now_us;
          jitter_window_start_us_ = now_us;
          jitter_hits_ = 0;
          return;
        }
      }

      OnHealthyFrame(now_us);
    }

    // Directly records a confirmed underrun during active playback.
    void OnConfirmedUnderrun(int64_t now_us) noexcept {
      stable_since_us_ = now_us;
      jitter_hits_ = 0;
      if (last_underrun_step_us_ != 0 && now_us >= last_underrun_step_us_ &&
          now_us - last_underrun_step_us_ < kUnderrunCooldownUs) {
        return;
      }
      last_underrun_step_us_ = now_us;
      if (tier_index_ + 1 < kTiersMs.size()) {
        ++tier_index_;
      }
    }

    void OnHealthyFrame(int64_t now_us) noexcept {
      if (stable_since_us_ == 0 || now_us < stable_since_us_) {
        stable_since_us_ = now_us;
        return;
      }
      if (tier_index_ > 0 &&
          now_us - stable_since_us_ >= kStepDownStableIntervalUs) {
        --tier_index_;
        stable_since_us_ = now_us;
      }
    }

   private:
    size_t tier_index_ = 0;
    int64_t stable_since_us_ = 0;
    int64_t last_underrun_step_us_ = 0;
    int64_t last_push_us_ = 0;
    int64_t jitter_window_start_us_ = 0;
    int jitter_hits_ = 0;
  };

  // Pure RTCP SR closed-loop A/V synchronization controller. Never delays
  // video rendering; only steers audio resampling (0.985x - 1.035x), target
  // audio buffer headroom (capped at 20 ms when audio leads video), or fast-cut
  // with 2 ms fade-in on extreme audio lag (> 50 ms).
  class AvSyncController {
   public:
    struct Input {
      bool priming = false;
      int64_t now_us = 0;
      int64_t audio_captured_us = 0;
      int64_t queued_us = 0;
      int64_t output_device_latency_us = 0;
      VideoTimingSnapshot video{};
      int base_prebuffer_ms = kInitialPrebufferMs;
      float current_ratio = kNormalRatio;
    };

    struct Decision {
      bool av_sync_active = false;
      bool request_fast_cut = false;
      int retain_ms = kInitialPrebufferMs;
      int target_queue_ms = kInitialPrebufferMs;
      float frequency_ratio = kNormalRatio;
      double smoothed_behind_ms = 0.0;
    };

    static constexpr double kEmaAlpha = 0.15;
    static constexpr int64_t kFastCutCooldownUs = 500'000;  // 500 ms.

    void Reset() noexcept {
      has_ema_ = false;
      smoothed_behind_us_ = 0.0;
      last_valid_us_ = 0;
      last_fast_cut_us_ = 0;
      mode_ = Mode::kNeutral;
    }

    Decision Evaluate(const Input& in) noexcept {
      Decision out{};
      const int base_ms =
          std::clamp(in.base_prebuffer_ms, kMinPrebufferMs, kMaxPrebufferMs);
      out.retain_ms = base_ms;
      out.target_queue_ms = base_ms;

      const int queued_bytes = static_cast<int>(
          std::clamp<int64_t>(in.queued_us * kBytesPerMs / 1000, 0,
                              static_cast<int64_t>(kMaxQueuedMs) * kBytesPerMs * 2));

      const bool timestamps_present =
          in.now_us > 0 && in.audio_captured_us > 0 &&
          in.video.captured_us > 0 && in.video.present_us > 0 &&
          in.video.observed_us > 0;
      const bool video_fresh =
          timestamps_present &&
          (in.now_us - in.video.observed_us <= kAvSyncFreshnessUs) &&
          (in.video.observed_us - in.now_us <= kAvSyncClockSkewToleranceUs);

      const int64_t video_age_us =
          video_fresh ? (in.video.present_us - in.video.captured_us) : -1;
      const int64_t audio_age_us =
          video_fresh
              ? ((in.now_us + std::max<int64_t>(0, in.queued_us) +
                  std::max<int64_t>(0, in.output_device_latency_us)) -
                 in.audio_captured_us)
              : -1;
      const bool ages_valid =
          video_fresh && video_age_us > 0 && video_age_us < kAvSyncMaxValidAgeUs &&
          audio_age_us > 0 && audio_age_us < kAvSyncMaxValidAgeUs;

      if (!ages_valid) {
        if (last_valid_us_ != 0 && in.now_us > last_valid_us_ &&
            in.now_us - last_valid_us_ > kAvSyncFreshnessUs) {
          has_ema_ = false;
          mode_ = Mode::kNeutral;
        }
        out.av_sync_active = false;
        out.target_queue_ms = base_ms;
        out.frequency_ratio = ComputeQueueFrequencyRatio(
            in.priming, queued_bytes, in.current_ratio, base_ms);
        return out;
      }

      const double raw_behind_us = static_cast<double>(audio_age_us - video_age_us);
      if (!has_ema_ || last_valid_us_ == 0 || in.now_us < last_valid_us_ ||
          in.now_us - last_valid_us_ > kAvSyncFreshnessUs) {
        smoothed_behind_us_ = raw_behind_us;
        has_ema_ = true;
      } else {
        smoothed_behind_us_ =
            (1.0 - kEmaAlpha) * smoothed_behind_us_ + kEmaAlpha * raw_behind_us;
      }
      last_valid_us_ = in.now_us;

      const double behind_ms = smoothed_behind_us_ / 1000.0;
      const double queued_ms = static_cast<double>(std::max<int64_t>(0, in.queued_us)) / 1000.0;
      out.av_sync_active = true;
      out.smoothed_behind_ms = behind_ms;

      // Desired steady-state audio queue depth that places audio playout right
      // at video presentation, clamped to [base_prebuffer_ms, max(base, 20 ms)].
      const int max_target_ms = std::max(base_ms, kAvSyncMaxTargetQueueMs);
      const int ideal_queue_ms = std::clamp(
          static_cast<int>(std::lround(queued_ms - behind_ms)),
          base_ms, max_target_ms);
      out.target_queue_ms = ideal_queue_ms;

      if (in.priming) {
        mode_ = Mode::kNeutral;
        out.frequency_ratio = kNormalRatio;
        return out;
      }

      // Extreme audio lag (> 50 ms): fast-cut back to base prebuffer with 2 ms
      // fade-in only if the queue actually holds trimmable surplus (>= +15 ms),
      // avoiding repeated cuts when hardware latency itself dominates.
      const bool cut_cooldown_elapsed =
          last_fast_cut_us_ == 0 || in.now_us < last_fast_cut_us_ ||
          in.now_us - last_fast_cut_us_ >= kFastCutCooldownUs;
      if (behind_ms > kAvSyncExtremeBehindMs &&
          queued_ms >= static_cast<double>(base_ms + 15) &&
          cut_cooldown_elapsed) {
        out.request_fast_cut = true;
        out.retain_ms = base_ms;
        out.target_queue_ms = base_ms;
        out.frequency_ratio = kNormalRatio;
        has_ema_ = false;
        mode_ = Mode::kNeutral;
        last_fast_cut_us_ = in.now_us;
        return out;
      }

      // Hysteresis state transitions for smooth speed steering.
      if (behind_ms > kAvSyncBehindEnterMs) {
        mode_ = Mode::kCatchUp;
      } else if (behind_ms < kAvSyncAheadEnterMs) {
        mode_ = Mode::kSlowDown;
      } else if (mode_ == Mode::kCatchUp && behind_ms <= kAvSyncBehindExitMs) {
        mode_ = Mode::kNeutral;
      } else if (mode_ == Mode::kSlowDown && behind_ms >= kAvSyncAheadExitMs) {
        mode_ = Mode::kNeutral;
      }

      const float queue_guard_ratio = ComputeQueueFrequencyRatio(
          false, queued_bytes, std::max(in.current_ratio, kNormalRatio),
          out.target_queue_ms);

      if (mode_ == Mode::kCatchUp) {
        // Do not starve the playback buffer below its adaptive prebuffer floor.
        if (queued_ms <= static_cast<double>(base_ms)) {
          out.frequency_ratio = kNormalRatio;
        } else {
          const double t = std::clamp(
              (behind_ms - kAvSyncBehindEnterMs) / 34.0, 0.0, 1.0);
          const float sync_ratio = static_cast<float>(
              kAvSyncMildFastRatio +
              t * (kAvSyncMaxFastRatio - kAvSyncMildFastRatio));
          out.frequency_ratio = std::max(sync_ratio, queue_guard_ratio);
        }
        return out;
      }

      if (mode_ == Mode::kSlowDown) {
        // Stop slowing down once the audio queue reaches the 20 ms sync cap so
        // video spikes or WAN video latency can never bloat the audio queue.
        if (queued_ms >= static_cast<double>(kAvSyncMaxTargetQueueMs - 2)) {
          out.frequency_ratio = queue_guard_ratio;
        } else {
          const double lead_ms = -behind_ms;
          const double t = std::clamp((lead_ms - 10.0) / 25.0, 0.0, 1.0);
          out.frequency_ratio = static_cast<float>(
              kAvSyncMildSlowRatio -
              t * (kAvSyncMildSlowRatio - kAvSyncMinSlowRatio));
        }
        return out;
      }

      // Neutral deadband (within +/-8 ms perceptual tolerance): stay locked at
      // 1.0x unless queue depth exceeds the relaxed target guard.
      out.frequency_ratio = queue_guard_ratio;
      return out;
    }

   private:
    enum class Mode { kNeutral, kCatchUp, kSlowDown };
    bool has_ema_ = false;
    double smoothed_behind_us_ = 0.0;
    int64_t last_valid_us_ = 0;
    int64_t last_fast_cut_us_ = 0;
    Mode mode_ = Mode::kNeutral;
  };

  // Queue-depth hysteresis catch-up policy parameterized by target buffer ms.
  static constexpr float ComputeQueueFrequencyRatio(bool priming,
                                                    int queued_bytes,
                                                    float current_ratio,
                                                    int target_ms) {
    const int recover_ms = target_ms + kNormalRecoverOffsetMs;
    const int mild_enter_ms = target_ms + kMildCatchupEnterOffsetMs;
    const int fast_exit_ms = target_ms + kFastCatchupExitOffsetMs;
    const int fast_enter_ms = target_ms + kFastCatchupEnterOffsetMs;

    if (priming || queued_bytes <= recover_ms * kBytesPerMs) {
      return kNormalRatio;
    }
    if (queued_bytes >= fast_enter_ms * kBytesPerMs) {
      return kFastCatchupRatio;
    }
    if (current_ratio >= kFastCatchupRatio - 0.001f) {
      return queued_bytes > fast_exit_ms * kBytesPerMs ? kFastCatchupRatio
                                                       : kMildCatchupRatio;
    }
    if (queued_bytes >= mild_enter_ms * kBytesPerMs) {
      return kMildCatchupRatio;
    }
    if (current_ratio > kNormalRatio + 0.001f) {
      return kMildCatchupRatio;
    }
    return kNormalRatio;
  }

  // Legacy baseline 20 ms hysteresis catch-up policy.
  static constexpr float ComputeFrequencyRatio(bool priming, int queued_bytes,
                                               float current_ratio) {
    if (priming || queued_bytes <= kNormalRecoverMs * kBytesPerMs) {
      return kNormalRatio;
    }
    if (queued_bytes >= kFastCatchupEnterMs * kBytesPerMs) {
      return kFastCatchupRatio;
    }
    if (current_ratio >= kFastCatchupRatio - 0.001f) {
      return queued_bytes > kFastCatchupExitMs * kBytesPerMs
                 ? kFastCatchupRatio
                 : kMildCatchupRatio;
    }
    if (queued_bytes >= kMildCatchupEnterMs * kBytesPerMs) {
      return kMildCatchupRatio;
    }
    if (current_ratio > kNormalRatio + 0.001f) {
      return kMildCatchupRatio;
    }
    return kNormalRatio;
  }

  static constexpr bool ExceedsBacklogLimit(int queued_bytes,
                                            size_t pending_bytes,
                                            int incoming_bytes) {
    constexpr int kMaxBytes = kMaxQueuedMs * kBytesPerMs;
    return queued_bytes >
           kMaxBytes - incoming_bytes - static_cast<int>(pending_bytes);
  }

  static constexpr int BacklogRetainBytes(int incoming_bytes,
                                          int retain_ms = kResetRetainMs) {
    const int retain_bytes = retain_ms * kBytesPerMs;
    if (incoming_bytes <= retain_bytes) return incoming_bytes;
    return retain_bytes - (retain_bytes % kSampleFrameBytes);
  }

  static void ApplyLinearFadeIn(int16_t* samples, size_t sample_count,
                                int channels = kChannels) {
    const size_t ch = channels <= 1 ? 1u : static_cast<size_t>(kChannels);
    const size_t frames = sample_count / ch;
    const size_t ramp = std::min(frames, kFadeInSamples);
    for (size_t i = 0; i < ramp; ++i) {
      for (size_t c = 0; c < ch; ++c) {
        const size_t idx = i * ch + c;
        const int32_t scaled =
            static_cast<int32_t>(samples[idx]) * static_cast<int32_t>(i + 1) /
            static_cast<int32_t>(kFadeInSamples);
        samples[idx] = static_cast<int16_t>(scaled);
      }
    }
  }

  static size_t DownmixStereoToMono(const int16_t* stereo, size_t frame_count,
                                    int16_t* mono_out) noexcept {
    for (size_t i = 0; i < frame_count; ++i) {
      const int32_t sum = static_cast<int32_t>(stereo[i * 2]) +
                          static_cast<int32_t>(stereo[i * 2 + 1]);
      mono_out[i] = static_cast<int16_t>(sum / 2);
    }
    return frame_count;
  }

  PeerAudioStream() = default;
  ~PeerAudioStream();
  PeerAudioStream(const PeerAudioStream&) = delete;
  PeerAudioStream& operator=(const PeerAudioStream&) = delete;

#ifdef __APPLE__
  bool OpenNative();
  void CloseNative();
  bool IsUsingNativeOutput() const noexcept { return native_output_ != nullptr; }
#endif

  bool Open(uint32_t device, int64_t output_device_latency_us = 10'000,
            int output_channels = kChannels);
  bool Push(const char* data, size_t size, int64_t audio_captured_us = 0,
            int64_t local_now_us = 0,
            const VideoTimingSnapshot* video_timing = nullptr);

 private:
  SDL_AudioStream* stream_ = nullptr;
#ifdef __APPLE__
  std::unique_ptr<MacAudioUnitOutput> native_output_;
  uint64_t last_native_underruns_ = 0;
  std::chrono::steady_clock::time_point native_first_unprimed_input_{};
  bool PushNative(const char* data, size_t size, int64_t audio_captured_us,
                  int64_t local_now_us,
                  const VideoTimingSnapshot* video_timing);
#endif
#ifndef __OHOS__
  struct PlayoutLatencySnapshot {
    uint64_t samples = 0;
    double queued_avg_ms = 0.0;
    double queued_max_ms = 0.0;
    int prebuffer_ms = kInitialPrebufferMs;
    uint64_t underruns = 0;
    double audio_e2e_avg_ms = -1.0;
    double video_p50_ms = -1.0;
    double behind_ms = 0.0;
    float ratio = kNormalRatio;
    double dev_latency_ms = 0.0;
  };

  struct PlayoutLatencyWindow {
    std::chrono::steady_clock::time_point window_start{};
    uint64_t samples = 0;
    double queued_sum_ms = 0.0;
    double queued_max_ms = 0.0;
    uint64_t underruns = 0;
    uint64_t audio_e2e_samples = 0;
    double audio_e2e_sum_ms = 0.0;
    uint64_t video_samples = 0;
    double video_p50_sum_ms = 0.0;
    uint64_t behind_samples = 0;
    double behind_sum_ms = 0.0;
    int last_prebuffer_ms = kInitialPrebufferMs;
    float last_ratio = kNormalRatio;
    double last_dev_latency_ms = 0.0;

    void Reset() noexcept { *this = PlayoutLatencyWindow{}; }

    PlayoutLatencySnapshot RecordAndTakeIfDue(
        std::chrono::steady_clock::time_point steady_now,
        const AvSyncController::Input& sync_in,
        const AvSyncController::Decision& decision,
        uint64_t underrun_delta) noexcept {
      if (window_start == std::chrono::steady_clock::time_point{}) {
        window_start = steady_now;
      }
      ++samples;
      const double queued_ms =
          static_cast<double>(std::max<int64_t>(0, sync_in.queued_us)) / 1000.0;
      queued_sum_ms += queued_ms;
      queued_max_ms = std::max(queued_max_ms, queued_ms);
      underruns += underrun_delta;

      if (sync_in.now_us > 0 && sync_in.audio_captured_us > 0) {
        const int64_t audio_e2e_us =
            (sync_in.now_us + std::max<int64_t>(0, sync_in.queued_us) +
             std::max<int64_t>(0, sync_in.output_device_latency_us)) -
            sync_in.audio_captured_us;
        if (audio_e2e_us > 0 && audio_e2e_us < kAvSyncMaxValidAgeUs) {
          audio_e2e_sum_ms += static_cast<double>(audio_e2e_us) / 1000.0;
          ++audio_e2e_samples;
        }
      }

      if (sync_in.now_us > 0 && sync_in.video.captured_us > 0 &&
          sync_in.video.present_us > sync_in.video.captured_us &&
          sync_in.video.observed_us > 0 &&
          (sync_in.now_us - sync_in.video.observed_us <= kAvSyncFreshnessUs) &&
          (sync_in.video.observed_us - sync_in.now_us <=
           kAvSyncClockSkewToleranceUs)) {
        const int64_t video_age_us =
            sync_in.video.present_us - sync_in.video.captured_us;
        if (video_age_us > 0 && video_age_us < kAvSyncMaxValidAgeUs) {
          video_p50_sum_ms += static_cast<double>(video_age_us) / 1000.0;
          ++video_samples;
        }
      }

      if (decision.av_sync_active) {
        behind_sum_ms += decision.smoothed_behind_ms;
        ++behind_samples;
      }
      last_prebuffer_ms = sync_in.base_prebuffer_ms;
      last_ratio = decision.frequency_ratio;
      last_dev_latency_ms =
          static_cast<double>(
              std::max<int64_t>(0, sync_in.output_device_latency_us)) /
          1000.0;

      PlayoutLatencySnapshot snap{};
      if (steady_now < window_start ||
          steady_now - window_start < std::chrono::seconds(5)) {
        return snap;
      }
      snap.samples = samples;
      snap.queued_avg_ms =
          samples > 0 ? queued_sum_ms / static_cast<double>(samples) : 0.0;
      snap.queued_max_ms = queued_max_ms;
      snap.prebuffer_ms = last_prebuffer_ms;
      snap.underruns = underruns;
      snap.audio_e2e_avg_ms =
          audio_e2e_samples > 0
              ? audio_e2e_sum_ms / static_cast<double>(audio_e2e_samples)
              : -1.0;
      snap.video_p50_ms =
          video_samples > 0
              ? video_p50_sum_ms / static_cast<double>(video_samples)
              : -1.0;
      snap.behind_ms =
          behind_samples > 0
              ? behind_sum_ms / static_cast<double>(behind_samples)
              : 0.0;
      snap.ratio = last_ratio;
      snap.dev_latency_ms = last_dev_latency_ms;

      Reset();
      window_start = steady_now;
      return snap;
    }
  };

  // Both the producer and the SDL device callback access these under SDL's
  // stream lock. Prebuffer storage is sized for the adaptive 30 ms ceiling;
  // active priming release threshold tracks prebuffer_.TargetBytes() (11-30 ms).
  std::array<char, kMaxPrebufferMs * kBytesPerMs> pending_{};
  size_t pending_bytes_ = 0;
  int current_prebuffer_ms_ = kInitialPrebufferMs;
  int64_t sdl_output_latency_us_ = 10'000;
  std::chrono::steady_clock::time_point first_input_{};
  std::chrono::steady_clock::time_point last_reset_log_{};
  bool priming_ = true;
  bool fade_in_next_ = false;
  bool underrun_pending_ = false;
  AdaptivePrebufferController prebuffer_;
  AvSyncController av_sync_;
  PlayoutLatencyWindow playout_stats_;
  static void LogPlayoutLatency(const char* backend,
                                const PlayoutLatencySnapshot& snap);
  bool SubmitPending();
  bool PutStreamData(const char* data, int size);
  void OnGet(int missing_bytes);
#endif
  std::vector<int16_t> mono_downmix_scratch_;
  int output_channels_ = kChannels;
};

}  // namespace crossdesk

#endif
