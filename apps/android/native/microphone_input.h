/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-09
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MICROPHONE_INPUT_H_
#define _MICROPHONE_INPUT_H_

#include <aaudio/AAudio.h>
#include <mobile_microphone.h>

#include <atomic>
#include <chrono>

namespace crossdesk::android_controller {
class MicrophoneInput : public mobile_controller::MicrophoneSamples {
 public:
  ~MicrophoneInput() { Stop(); }

  bool Start() {
    Stop();
    disconnected_.store(false, std::memory_order_release);
    next_retry_ = {};
    if (OpenStream(AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
                   AAUDIO_SHARING_MODE_EXCLUSIVE)) {
      return true;
    }
    return OpenStream(AAUDIO_PERFORMANCE_MODE_NONE, AAUDIO_SHARING_MODE_SHARED);
  }

  size_t Take(Batch& frames) {
    if (disconnected_.load(std::memory_order_acquire)) {
      const auto now = Clock::now();
      if (next_retry_ == Clock::time_point{} || now >= next_retry_) {
        disconnected_.store(false, std::memory_order_release);
        Clear();
        if (!Start()) {
          // Audio route transitions (e.g. Bluetooth SCO / USB hotplug) can take
          // a moment to settle; retry on subsequent ticks until deadline.
          next_retry_ = now + std::chrono::milliseconds(100);
          disconnected_.store(true, std::memory_order_release);
          return 0;
        }
      } else {
        return 0;
      }
    }
    return MicrophoneSamples::Take(frames);
  }

  void Stop() {
    if (stream_) {
      AAudioStream_requestStop(stream_);
      AAudioStream_close(stream_);
      stream_ = nullptr;
    }
    disconnected_.store(false, std::memory_order_release);
    next_retry_ = {};
  }

 private:
  static constexpr int32_t kTargetSampleRate = 48000;
  static constexpr int32_t kTargetChannels = 1;
  static constexpr int32_t kFramesPerCallback = 480;

  static aaudio_data_callback_result_t DataCallback(
      AAudioStream*, void* user, void* pcm, int32_t frames) {
    if (pcm && frames > 0) {
      static_cast<MicrophoneInput*>(user)->Push(
          pcm, static_cast<size_t>(frames) * sizeof(int16_t));
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }

  static void ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    if (error != AAUDIO_OK) {
      static_cast<MicrophoneInput*>(user)->disconnected_.store(
          true, std::memory_order_release);
    }
  }

  bool OpenStream(aaudio_performance_mode_t performance_mode,
                  aaudio_sharing_mode_t sharing_mode) {
    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) {
      return false;
    }
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setPerformanceMode(builder, performance_mode);
    AAudioStreamBuilder_setSharingMode(builder, sharing_mode);
    AAudioStreamBuilder_setSampleRate(builder, kTargetSampleRate);
    AAudioStreamBuilder_setChannelCount(builder, kTargetChannels);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setFramesPerDataCallback(builder, kFramesPerCallback);
    AAudioStreamBuilder_setDataCallback(builder, DataCallback, this);
    AAudioStreamBuilder_setErrorCallback(builder, ErrorCallback, this);

    AAudioStream* candidate = nullptr;
    const auto open_result = AAudioStreamBuilder_openStream(builder, &candidate);
    AAudioStreamBuilder_delete(builder);
    if (open_result != AAUDIO_OK || !candidate) {
      if (candidate) AAudioStream_close(candidate);
      return false;
    }

    const int32_t actual_rate = AAudioStream_getSampleRate(candidate);
    const int32_t actual_channels = AAudioStream_getChannelCount(candidate);
    const aaudio_format_t actual_format = AAudioStream_getFormat(candidate);
    if (actual_rate != kTargetSampleRate || actual_channels != kTargetChannels ||
        actual_format != AAUDIO_FORMAT_PCM_I16) {
      AAudioStream_close(candidate);
      return false;
    }

    if (AAudioStream_requestStart(candidate) != AAUDIO_OK) {
      AAudioStream_close(candidate);
      return false;
    }
    stream_ = candidate;
    return true;
  }

  AAudioStream* stream_ = nullptr;
  std::atomic<bool> disconnected_{false};
  Clock::time_point next_retry_{};
};
}  // namespace crossdesk::android_controller

#endif
