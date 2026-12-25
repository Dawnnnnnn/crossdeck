/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AUDIO_OUTPUT_H_
#define _AUDIO_OUTPUT_H_

#include <aaudio/AAudio.h>
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace crossdesk::android_controller {

/**
 * Strictly lock-free single-producer / single-consumer ring buffer for
 * interleaved 48 kHz 2-channel 16-bit PCM stereo frames.
 *
 * Producer (MiniRTC audio receive thread) exclusively advances write_pos_.
 * Consumer (AAudio real-time callback thread) exclusively advances read_pos_.
 */
class StereoSpscRingBuffer {
 public:
  static constexpr size_t kChannels = 2;
  static constexpr size_t kBytesPerFrame = sizeof(int16_t) * kChannels;
  static constexpr size_t kCapacityFrames = 4096;  // Power of 2 (~85.3 ms @ 48 kHz)
  static constexpr size_t kIndexMask = kCapacityFrames - 1;
  static constexpr size_t kPrebufferFrames = 576;     // 12 ms startup cushion
  static constexpr size_t kMaxLatencyFrames = 3360;   // 70 ms upper bound
  static constexpr size_t kTrimTargetFrames = 960;    // 20 ms target after drift trim

  static_assert((kCapacityFrames & (kCapacityFrames - 1)) == 0,
                "kCapacityFrames must be a power of two");

  size_t Push(const int16_t* interleaved_pcm, size_t frames) {
    if (!interleaved_pcm || frames == 0) return 0;
    const uint64_t write = write_pos_.load(std::memory_order_relaxed);
    const uint64_t read = read_pos_.load(std::memory_order_acquire);
    const uint64_t used = write - read;
    if (used >= kCapacityFrames) return 0;
    const size_t free_frames = static_cast<size_t>(kCapacityFrames - used);
    const size_t to_write = std::min(frames, free_frames);
    const size_t start = static_cast<size_t>(write & kIndexMask);
    const size_t first = std::min(to_write, kCapacityFrames - start);
    std::memcpy(&samples_[start * kChannels], interleaved_pcm,
                first * kBytesPerFrame);
    const size_t second = to_write - first;
    if (second > 0) {
      std::memcpy(&samples_[0], interleaved_pcm + first * kChannels,
                  second * kBytesPerFrame);
    }
    write_pos_.store(write + to_write, std::memory_order_release);
    return to_write;
  }

  size_t Pop(int16_t* out_pcm, size_t frames) {
    if (!out_pcm || frames == 0) return 0;
    uint64_t read = read_pos_.load(std::memory_order_relaxed);
    const uint64_t write = write_pos_.load(std::memory_order_acquire);

    const uint64_t pending_flush = flush_gen_.load(std::memory_order_acquire);
    if (pending_flush != consumed_flush_gen_) {
      consumed_flush_gen_ = pending_flush;
      read = write;
      read_pos_.store(read, std::memory_order_release);
      primed_ = false;
      return 0;
    }

    uint64_t available = write - read;
    if (!primed_) {
      if (available < kPrebufferFrames) return 0;
      primed_ = true;
    }

    // Consumer-only latency trim prevents unbounded drift without mutating read_pos_ on producer.
    if (available > kMaxLatencyFrames) {
      const uint64_t skip = available - kTrimTargetFrames;
      read += skip;
      available = kTrimTargetFrames;
    }

    const size_t to_read = std::min<size_t>(frames, static_cast<size_t>(available));
    if (to_read == 0) {
      primed_ = false;
      return 0;
    }

    const size_t start = static_cast<size_t>(read & kIndexMask);
    const size_t first = std::min(to_read, kCapacityFrames - start);
    std::memcpy(out_pcm, &samples_[start * kChannels], first * kBytesPerFrame);
    const size_t second = to_read - first;
    if (second > 0) {
      std::memcpy(out_pcm + first * kChannels, &samples_[0],
                  second * kBytesPerFrame);
    }
    read += to_read;
    read_pos_.store(read, std::memory_order_release);
    if (to_read < frames) {
      primed_ = false;
    }
    return to_read;
  }

  void DrainConsumer() {
    const uint64_t write = write_pos_.load(std::memory_order_acquire);
    consumed_flush_gen_ = flush_gen_.load(std::memory_order_acquire);
    read_pos_.store(write, std::memory_order_release);
    primed_ = false;
  }

  void RequestFlush() {
    flush_gen_.fetch_add(1, std::memory_order_release);
  }

  size_t BufferedFrames() const {
    const uint64_t write = write_pos_.load(std::memory_order_acquire);
    const uint64_t read = read_pos_.load(std::memory_order_acquire);
    return write >= read ? static_cast<size_t>(write - read) : 0;
  }

  // Must only be called when neither producer nor consumer is running (stream stopped).
  void Reset() {
    write_pos_.store(0, std::memory_order_relaxed);
    read_pos_.store(0, std::memory_order_relaxed);
    flush_gen_.store(0, std::memory_order_relaxed);
    consumed_flush_gen_ = 0;
    primed_ = false;
  }

 private:
  alignas(64) std::atomic<uint64_t> write_pos_{0};
  alignas(64) std::atomic<uint64_t> read_pos_{0};
  alignas(64) std::atomic<uint64_t> flush_gen_{0};
  uint64_t consumed_flush_gen_ = 0;
  bool primed_ = false;
  std::array<int16_t, kCapacityFrames * kChannels> samples_{};
};

/**
 * Low-latency native AAudio 48 kHz stereo output backed by a lock-free SPSC ring buffer.
 * Supports smooth float gain scaling, Android AudioFocus pause/duck synchronization,
 * EXCLUSIVE -> SHARED fallback, and asynchronous ErrorCallback hotplug recovery.
 */
class AudioOutput {
 public:
  static constexpr int32_t kTargetSampleRate = 48000;
  static constexpr int32_t kTargetChannels = 2;
  static constexpr size_t kBytesPerFrame = StereoSpscRingBuffer::kBytesPerFrame;

  using Clock = std::chrono::steady_clock;

  ~AudioOutput() { Stop(); }

  bool Start() {
    std::lock_guard<std::mutex> lock(stream_mutex_);
    StopLocked();
    ring_.DrainConsumer();
    smoothed_gain_ = EffectiveGain();
    started_ = true;
    disconnected_.store(false, std::memory_order_release);
    next_retry_ = {};
    if (OpenBestStreamLocked()) {
      active_.store(true, std::memory_order_release);
      return true;
    }
    started_ = false;
    active_.store(false, std::memory_order_release);
    return false;
  }

  void Stop() {
    std::lock_guard<std::mutex> lock(stream_mutex_);
    started_ = false;
    active_.store(false, std::memory_order_release);
    disconnected_.store(false, std::memory_order_release);
    next_retry_ = {};
    StopLocked();
    ring_.RequestFlush();
  }

  bool IsActive() const {
    return active_.load(std::memory_order_acquire);
  }

  void SetEnabled(bool enabled) {
    const bool previous = enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (!enabled || previous != enabled) {
      ring_.RequestFlush();
    }
  }

  bool IsEnabled() const {
    return enabled_.load(std::memory_order_acquire);
  }

  void SetVolume(float volume) {
    if (!std::isfinite(volume)) volume = 1.0f;
    user_volume_.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_release);
  }

  float Volume() const {
    return user_volume_.load(std::memory_order_acquire);
  }

  void SetFocusState(bool paused, float duck_gain) {
    if (!std::isfinite(duck_gain)) duck_gain = 1.0f;
    focus_duck_.store(std::clamp(duck_gain, 0.0f, 1.0f), std::memory_order_release);
    const bool previous = focus_paused_.exchange(paused, std::memory_order_acq_rel);
    if (paused || previous != paused) {
      ring_.RequestFlush();
    }
  }

  float EffectiveGain() const {
    if (!enabled_.load(std::memory_order_acquire) ||
        focus_paused_.load(std::memory_order_acquire)) {
      return 0.0f;
    }
    return user_volume_.load(std::memory_order_acquire) *
           focus_duck_.load(std::memory_order_acquire);
  }

  // Hot path: lock-free push from MiniRTC audio callback thread.
  // Returns true if native AAudio owns playback; false if caller should fall back.
  bool Push(const void* pcm, size_t byte_size) {
    if (disconnected_.load(std::memory_order_acquire)) {
      TryReconnect();
    }
    if (!active_.load(std::memory_order_acquire)) return false;
    if (!pcm || byte_size == 0 || (byte_size % kBytesPerFrame) != 0) return true;
    if (!enabled_.load(std::memory_order_acquire) ||
        focus_paused_.load(std::memory_order_acquire)) {
      return true;
    }
    ring_.Push(static_cast<const int16_t*>(pcm), byte_size / kBytesPerFrame);
    return true;
  }

  // Real-time render path exposed for deterministic host unit testing.
  void RenderFrames(int16_t* out_pcm, int32_t frames) {
    if (!out_pcm || frames <= 0) return;
    const size_t frame_count = static_cast<size_t>(frames);
    const size_t total_bytes = frame_count * kBytesPerFrame;
    if (!enabled_.load(std::memory_order_acquire) ||
        focus_paused_.load(std::memory_order_acquire)) {
      ring_.DrainConsumer();
      std::memset(out_pcm, 0, total_bytes);
      smoothed_gain_ = 0.0f;
      return;
    }

    const size_t popped = ring_.Pop(out_pcm, frame_count);
    if (popped == 0) {
      std::memset(out_pcm, 0, total_bytes);
      return;
    }
    if (popped < frame_count) {
      std::memset(out_pcm + popped * kTargetChannels, 0,
                  (frame_count - popped) * kBytesPerFrame);
    }

    const float target_gain = EffectiveGain();
    if (target_gain <= 0.0001f && smoothed_gain_ <= 0.0001f) {
      std::memset(out_pcm, 0, popped * kBytesPerFrame);
      smoothed_gain_ = 0.0f;
      return;
    }
    if (target_gain >= 0.9999f && smoothed_gain_ >= 0.9999f) {
      smoothed_gain_ = 1.0f;
      return;
    }

    // Linear per-frame ramp over the callback block prevents zipper noise on slider drags.
    const float start_gain = smoothed_gain_;
    const float step = (target_gain - start_gain) / static_cast<float>(popped);
    for (size_t i = 0; i < popped; ++i) {
      const float gain = start_gain + step * static_cast<float>(i + 1);
      const size_t idx = i * kTargetChannels;
      out_pcm[idx] = ScaleSample(out_pcm[idx], gain);
      out_pcm[idx + 1] = ScaleSample(out_pcm[idx + 1], gain);
    }
    smoothed_gain_ = target_gain;
  }

  // Triggered by AAudio ErrorCallback on audio routing / hotplug disconnects.
  void NotifyDisconnected() {
    disconnected_.store(true, std::memory_order_release);
  }

  aaudio_sharing_mode_t ActiveSharingMode() const {
    return active_sharing_mode_.load(std::memory_order_acquire);
  }

  uint32_t ReconnectCount() const {
    return reconnect_count_.load(std::memory_order_acquire);
  }

 private:
  static int16_t ScaleSample(int16_t sample, float gain) {
    const float scaled = static_cast<float>(sample) * gain;
    if (scaled >= 32767.0f) return 32767;
    if (scaled <= -32768.0f) return -32768;
    return static_cast<int16_t>(std::lrint(scaled));
  }

  static aaudio_data_callback_result_t DataCallback(
      AAudioStream*, void* user, void* audio_data, int32_t num_frames) {
    if (audio_data && num_frames > 0) {
      static_cast<AudioOutput*>(user)->RenderFrames(
          static_cast<int16_t*>(audio_data), num_frames);
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }

  static void ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    if (error != AAUDIO_OK) {
      // Never close the stream on AAudio's callback thread; rebuild asynchronously on Push().
      static_cast<AudioOutput*>(user)->NotifyDisconnected();
    }
  }

  static void ApplyOptionalStreamAttributes(AAudioStreamBuilder* builder) {
#ifndef CROSSDESK_AUDIO_OUTPUT_NO_DLSYM
    using SetUsageFn = void (*)(AAudioStreamBuilder*, int32_t);
    using SetContentTypeFn = void (*)(AAudioStreamBuilder*, int32_t);
    static const auto set_usage = reinterpret_cast<SetUsageFn>(
        dlsym(RTLD_DEFAULT, "AAudioStreamBuilder_setUsage"));
    static const auto set_content_type = reinterpret_cast<SetContentTypeFn>(
        dlsym(RTLD_DEFAULT, "AAudioStreamBuilder_setContentType"));
    // AAUDIO_USAGE_MEDIA = 1, AAUDIO_CONTENT_TYPE_MOVIE = 3 (API 28+).
    if (set_usage) set_usage(builder, 1);
    if (set_content_type) set_content_type(builder, 3);
#else
    (void)builder;
#endif
  }

  void TryReconnect() {
    std::lock_guard<std::mutex> lock(stream_mutex_);
    if (!started_ || !disconnected_.load(std::memory_order_acquire)) return;
    const auto now = Clock::now();
    if (next_retry_ != Clock::time_point{} && now < next_retry_) return;

    disconnected_.store(false, std::memory_order_release);
    StopLocked();
    ring_.DrainConsumer();
    smoothed_gain_ = EffectiveGain();
    if (OpenBestStreamLocked()) {
      active_.store(true, std::memory_order_release);
      reconnect_count_.fetch_add(1, std::memory_order_relaxed);
      next_retry_ = {};
    } else {
      // Wait briefly while Bluetooth/USB audio route transitions settle.
      next_retry_ = now + std::chrono::milliseconds(150);
      disconnected_.store(true, std::memory_order_release);
    }
  }

  bool OpenBestStreamLocked() {
    if (OpenStreamLocked(AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
                         AAUDIO_SHARING_MODE_EXCLUSIVE)) {
      return true;
    }
    if (OpenStreamLocked(AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
                         AAUDIO_SHARING_MODE_SHARED)) {
      return true;
    }
    return OpenStreamLocked(AAUDIO_PERFORMANCE_MODE_NONE,
                            AAUDIO_SHARING_MODE_SHARED);
  }

  bool OpenStreamLocked(aaudio_performance_mode_t performance_mode,
                        aaudio_sharing_mode_t sharing_mode) {
    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) {
      return false;
    }
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(builder, performance_mode);
    AAudioStreamBuilder_setSharingMode(builder, sharing_mode);
    AAudioStreamBuilder_setSampleRate(builder, kTargetSampleRate);
    AAudioStreamBuilder_setChannelCount(builder, kTargetChannels);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    ApplyOptionalStreamAttributes(builder);
    AAudioStreamBuilder_setDataCallback(builder, DataCallback, this);
    AAudioStreamBuilder_setErrorCallback(builder, ErrorCallback, this);

    AAudioStream* candidate = nullptr;
    const aaudio_result_t open_result =
        AAudioStreamBuilder_openStream(builder, &candidate);
    AAudioStreamBuilder_delete(builder);
    if (open_result != AAUDIO_OK || !candidate) {
      if (candidate) AAudioStream_close(candidate);
      return false;
    }

    const int32_t actual_rate = AAudioStream_getSampleRate(candidate);
    const int32_t actual_channels = AAudioStream_getChannelCount(candidate);
    const aaudio_format_t actual_format = AAudioStream_getFormat(candidate);
    if (actual_rate != kTargetSampleRate ||
        actual_channels != kTargetChannels ||
        actual_format != AAUDIO_FORMAT_PCM_I16) {
      AAudioStream_close(candidate);
      return false;
    }

    const int32_t burst = AAudioStream_getFramesPerBurst(candidate);
    if (burst > 0) {
      const int32_t capacity = AAudioStream_getBufferCapacityInFrames(candidate);
      const int32_t target = std::max(burst * 2, 192);
      const int32_t clamped = capacity > 0 ? std::min(target, capacity) : target;
      AAudioStream_setBufferSizeInFrames(candidate, clamped);
    }

    if (AAudioStream_requestStart(candidate) != AAUDIO_OK) {
      AAudioStream_close(candidate);
      return false;
    }
    stream_ = candidate;
    active_sharing_mode_.store(AAudioStream_getSharingMode(candidate),
                               std::memory_order_release);
    return true;
  }

  void StopLocked() {
    if (stream_) {
      AAudioStream_requestStop(stream_);
      AAudioStream_close(stream_);
      stream_ = nullptr;
    }
  }

  StereoSpscRingBuffer ring_;
  std::mutex stream_mutex_;
  AAudioStream* stream_ = nullptr;
  bool started_ = false;
  std::atomic<bool> active_{false};
  std::atomic<bool> enabled_{true};
  std::atomic<bool> focus_paused_{false};
  std::atomic<float> user_volume_{1.0f};
  std::atomic<float> focus_duck_{1.0f};
  std::atomic<bool> disconnected_{false};
  std::atomic<aaudio_sharing_mode_t> active_sharing_mode_{AAUDIO_SHARING_MODE_SHARED};
  std::atomic<uint32_t> reconnect_count_{0};
  float smoothed_gain_ = 1.0f;
  Clock::time_point next_retry_{};
};

}  // namespace crossdesk::android_controller

#endif
