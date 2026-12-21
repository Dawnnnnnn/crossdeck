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
#include <cstddef>
#include <cstdint>

struct SDL_AudioStream;

namespace crossdesk {

// One bound stream per remote. Its address stays fixed for the SDL callback.
class PeerAudioStream {
 public:
  // Shared mono 48 kHz S16 playback latency parameters (exposed for unit tests).
  static constexpr int kSampleRate = 48000;
  static constexpr int kBytesPerMs = (kSampleRate / 1000) * static_cast<int>(sizeof(int16_t));
  static constexpr int kPrebufferMs = 20;
  static constexpr int kNormalRecoverMs = 22;
  static constexpr int kMildCatchupEnterMs = 38;
  static constexpr int kFastCatchupExitMs = 48;
  static constexpr int kFastCatchupEnterMs = 70;
  static constexpr int kMaxQueuedMs = 140;
  static constexpr int kResetRetainMs = 20;
  static constexpr size_t kFadeInSamples = 96;  // 2 ms linear ramp after backlog cut.
  static constexpr float kNormalRatio = 1.0f;
  static constexpr float kMildCatchupRatio = 1.02f;
  static constexpr float kFastCatchupRatio = 1.04f;

  // Hysteresis catch-up policy: eliminates the old 50-100 ms dead zone while
  // keeping steady-state 20 ms (+/-10 ms) playback locked at 1.0x without pitch wobble.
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

  static constexpr bool ExceedsBacklogLimit(int queued_bytes, size_t pending_bytes,
                                            int incoming_bytes) {
    constexpr int kMaxBytes = kMaxQueuedMs * kBytesPerMs;
    return queued_bytes > kMaxBytes - incoming_bytes - static_cast<int>(pending_bytes);
  }

  static constexpr int BacklogRetainBytes(int incoming_bytes) {
    constexpr int kRetainBytes = kResetRetainMs * kBytesPerMs;
    if (incoming_bytes <= kRetainBytes) return incoming_bytes;
    return kRetainBytes - (kRetainBytes % static_cast<int>(sizeof(int16_t)));
  }

  static void ApplyLinearFadeIn(int16_t* samples, size_t sample_count) {
    const size_t ramp = std::min(sample_count, kFadeInSamples);
    for (size_t i = 0; i < ramp; ++i) {
      const int32_t scaled =
          static_cast<int32_t>(samples[i]) * static_cast<int32_t>(i + 1) /
          static_cast<int32_t>(kFadeInSamples);
      samples[i] = static_cast<int16_t>(scaled);
    }
  }

  PeerAudioStream() = default;
  ~PeerAudioStream();
  PeerAudioStream(const PeerAudioStream&) = delete;
  PeerAudioStream& operator=(const PeerAudioStream&) = delete;

  bool Open(uint32_t device);
  bool Push(const char* data, size_t size);

 private:
  SDL_AudioStream* stream_ = nullptr;
#ifndef __OHOS__
  // Both the producer and the device callback access these under SDL's stream lock.
  static constexpr auto kPrebuffer = std::chrono::milliseconds(kPrebufferMs);
  std::array<char, kPrebuffer.count() * kBytesPerMs> pending_{};
  size_t pending_bytes_ = 0;
  std::chrono::steady_clock::time_point first_input_{};
  std::chrono::steady_clock::time_point last_reset_log_{};
  bool priming_ = true;
  bool fade_in_next_ = false;
  bool SubmitPending();
  bool PutStreamData(const char* data, int size);
  void OnGet(int missing_bytes);
#endif
};

}  // namespace crossdesk

#endif
