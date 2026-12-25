/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MAC_AUDIO_UNIT_OUTPUT_H_
#define _MAC_AUDIO_UNIT_OUTPUT_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>
#if defined(__BLOCKS__)
#include <Block.h>
#endif
#endif

namespace crossdesk {

// Lock-free single-producer / single-consumer PCM ring buffer with fractional
// linear-interpolation resampling (0.985x - 1.04x), lock-free trim requests,
// priming gate, and 2 ms linear fade-in on discontinuity/recovery.
//
// Threading contract:
// - Producer thread: Write, RequestTrimToLatest, ForceReleasePlayout,
//   SetMinStartSamples, SetPlaybackRatio, QueuedSamples, FreeSpaceForWrite,
//   UnderrunEvents, IsPrimed.
// - Consumer (real-time audio callback) thread: Render.
// - Reset() must only be called while the consumer is stopped.
class SpscAudioRingBuffer {
 public:
  static constexpr int kSampleRate = 48000;
  static constexpr int kChannels = 2;
  static constexpr size_t kCapacity = 16384;  // Power of two (~341 ms @ 48 kHz frames).
  static constexpr size_t kMask = kCapacity - 1;
  static constexpr size_t kFadeInSamples = 96;  // 2 ms linear ramp @ 48 kHz frames.
  static constexpr float kMinRatio = 0.985f;
  static constexpr float kMaxRatio = 1.04f;

  static_assert((kCapacity & kMask) == 0, "kCapacity must be a power of two");

  SpscAudioRingBuffer() = default;

  void Reset(size_t min_start_samples = 528) noexcept {
    write_pos_.store(0, std::memory_order_relaxed);
    read_pos_.store(0, std::memory_order_relaxed);
    trim_to_pos_.store(0, std::memory_order_relaxed);
    force_release_pos_.store(0, std::memory_order_relaxed);
    min_start_samples_.store(ClampMinStart(min_start_samples),
                             std::memory_order_relaxed);
    playback_ratio_.store(1.0f, std::memory_order_relaxed);
    underrun_events_.store(0, std::memory_order_relaxed);
    primed_snapshot_.store(false, std::memory_order_relaxed);
    consumer_primed_ = false;
    need_fade_on_resume_ = false;
    fade_in_remaining_ = 0;
    priming_wait_samples_ = 0;
    frac_pos_ = 0.0;
  }

  void SetMinStartSamples(size_t samples) noexcept {
    min_start_samples_.store(ClampMinStart(samples), std::memory_order_relaxed);
  }

  size_t MinStartSamples() const noexcept {
    return min_start_samples_.load(std::memory_order_relaxed);
  }

  void SetPlaybackRatio(float ratio) noexcept {
    if (!std::isfinite(ratio)) ratio = 1.0f;
    ratio = std::clamp(ratio, kMinRatio, kMaxRatio);
    playback_ratio_.store(ratio, std::memory_order_relaxed);
  }

  float PlaybackRatio() const noexcept {
    return playback_ratio_.load(std::memory_order_relaxed);
  }

  // Logical queued stereo frame count taking any pending producer trim into account.
  size_t QueuedSamples() const noexcept {
    const uint64_t w = write_pos_.load(std::memory_order_relaxed);
    const uint64_t r = read_pos_.load(std::memory_order_acquire);
    const uint64_t t = trim_to_pos_.load(std::memory_order_relaxed);
    const uint64_t effective_r = (t > r && t <= w) ? t : r;
    return static_cast<size_t>(w - effective_r);
  }

  // Physical free stereo frame slots relative to the consumer's committed read position.
  size_t FreeSpaceForWrite() const noexcept {
    const uint64_t w = write_pos_.load(std::memory_order_relaxed);
    const uint64_t r = read_pos_.load(std::memory_order_acquire);
    const uint64_t used = w - r;
    return used >= kCapacity ? 0 : static_cast<size_t>(kCapacity - used);
  }

  // Producer-side write of interleaved stereo S16 frames (2 int16_t per frame).
  // Returns the number of stereo frames written (may be less than count if the
  // consumer has stalled and the physical ring is full).
  size_t Write(const int16_t* samples, size_t count) noexcept {
    if (!samples || count == 0) return 0;
    const uint64_t w = write_pos_.load(std::memory_order_relaxed);
    const uint64_t r = read_pos_.load(std::memory_order_acquire);
    const uint64_t used = w - r;
    if (used >= kCapacity) return 0;
    const size_t free_slots = static_cast<size_t>(kCapacity - used);
    const size_t to_write = std::min(count, free_slots);
    const size_t start = static_cast<size_t>(w & kMask);
    const size_t first = std::min(to_write, kCapacity - start);
    std::memcpy(buffer_.data() + start * kChannels, samples,
                first * kChannels * sizeof(int16_t));
    if (to_write > first) {
      std::memcpy(buffer_.data(), samples + first * kChannels,
                  (to_write - first) * kChannels * sizeof(int16_t));
    }
    write_pos_.store(w + to_write, std::memory_order_release);
    return to_write;
  }

  // Requests the consumer to fast-forward its read cursor to retain at most
  // retain_samples stereo frames of the newest written audio and apply a 2 ms
  // linear fade-in. Preserves strict SPSC ownership (the producer never mutates read_pos_).
  void RequestTrimToLatest(size_t retain_samples) noexcept {
    const uint64_t w = write_pos_.load(std::memory_order_relaxed);
    const uint64_t target = (w > retain_samples) ? (w - retain_samples) : 0;
    const uint64_t cur_trim = trim_to_pos_.load(std::memory_order_relaxed);
    if (target > cur_trim) {
      trim_to_pos_.store(target, std::memory_order_release);
    }
  }

  // Allows a short isolated burst smaller than min_start_samples to play out
  // once its prebuffer deadline expires.
  void ForceReleasePlayout() noexcept {
    const uint64_t w = write_pos_.load(std::memory_order_relaxed);
    force_release_pos_.store(w, std::memory_order_release);
  }

  uint64_t UnderrunEvents() const noexcept {
    return underrun_events_.load(std::memory_order_acquire);
  }

  bool IsPrimed() const noexcept {
    return primed_snapshot_.load(std::memory_order_acquire);
  }

  // Real-time audio callback entry point. Writes exactly frame_count frames
  // into output (interleaved 2ch stereo, or mono downmix when output_channels == 1),
  // zero-filling any silence/underrun tail, and returns the number of active
  // media frames rendered.
  size_t Render(int16_t* output, size_t frame_count,
                int output_channels = kChannels) noexcept {
    if (!output || frame_count == 0) return 0;
    const size_t out_ch = (output_channels == 1) ? 1u : static_cast<size_t>(kChannels);

    const uint64_t w = write_pos_.load(std::memory_order_acquire);
    uint64_t r = read_pos_.load(std::memory_order_relaxed);
    const uint64_t trim = trim_to_pos_.load(std::memory_order_acquire);
    bool trimmed = false;
    if (trim > r && trim <= w) {
      r = trim;
      frac_pos_ = 0.0;
      fade_in_remaining_ = kFadeInSamples;
      need_fade_on_resume_ = false;
      priming_wait_samples_ = 0;
      trimmed = true;
      if (w - r < min_start_samples_.load(std::memory_order_relaxed)) {
        consumer_primed_ = false;
        primed_snapshot_.store(false, std::memory_order_release);
      }
    }

    if (!consumer_primed_) {
      const size_t avail = static_cast<size_t>(w - r);
      const size_t min_start = min_start_samples_.load(std::memory_order_relaxed);
      const uint64_t force_pos =
          force_release_pos_.load(std::memory_order_acquire);
      if (avail == 0) {
        priming_wait_samples_ = 0;
      } else {
        priming_wait_samples_ += frame_count;
      }
      if (avail > 0 &&
          (avail >= min_start || force_pos > r ||
           priming_wait_samples_ >= min_start)) {
        consumer_primed_ = true;
        priming_wait_samples_ = 0;
        primed_snapshot_.store(true, std::memory_order_release);
        if (fade_in_remaining_ == 0 && need_fade_on_resume_) {
          fade_in_remaining_ = kFadeInSamples;
          need_fade_on_resume_ = false;
        }
      } else {
        std::memset(output, 0, frame_count * out_ch * sizeof(int16_t));
        if (trimmed) {
          read_pos_.store(r, std::memory_order_release);
        }
        return 0;
      }
    }

    double ratio =
        static_cast<double>(playback_ratio_.load(std::memory_order_relaxed));
    if (!std::isfinite(ratio) || ratio < kMinRatio || ratio > kMaxRatio) {
      ratio = 1.0;
    }
    const bool unity = std::abs(ratio - 1.0) < 1e-5 && frac_pos_ < 1e-6;

    size_t rendered = 0;
    for (size_t i = 0; i < frame_count; ++i) {
      if (r >= w) {
        std::memset(output + i * out_ch, 0,
                    (frame_count - i) * out_ch * sizeof(int16_t));
        consumer_primed_ = false;
        primed_snapshot_.store(false, std::memory_order_release);
        frac_pos_ = 0.0;
        priming_wait_samples_ = 0;
        need_fade_on_resume_ = true;
        underrun_events_.fetch_add(1, std::memory_order_release);
        break;
      }

      const size_t idx0 = static_cast<size_t>(r & kMask) * kChannels;
      int32_t left = buffer_[idx0];
      int32_t right = buffer_[idx0 + 1];
      if (unity) {
        ++r;
      } else {
        if (r + 1 < w) {
          const size_t idx1 = static_cast<size_t>((r + 1) & kMask) * kChannels;
          const int32_t l1 = buffer_[idx1];
          const int32_t r1 = buffer_[idx1 + 1];
          const double interp_l =
              static_cast<double>(left) +
              static_cast<double>(l1 - left) * frac_pos_;
          const double interp_r =
              static_cast<double>(right) +
              static_cast<double>(r1 - right) * frac_pos_;
          left = std::clamp<int32_t>(
              static_cast<int32_t>(std::lround(interp_l)), -32768, 32767);
          right = std::clamp<int32_t>(
              static_cast<int32_t>(std::lround(interp_r)), -32768, 32767);
        }
        frac_pos_ += ratio;
        const uint64_t step = static_cast<uint64_t>(frac_pos_);
        frac_pos_ -= static_cast<double>(step);
        r += step;
        if (r > w) {
          r = w;
          frac_pos_ = 0.0;
        }
      }

      if (fade_in_remaining_ > 0) {
        const size_t step_idx = kFadeInSamples - fade_in_remaining_ + 1;
        left = static_cast<int32_t>(
            (static_cast<int64_t>(left) * static_cast<int64_t>(step_idx)) /
            static_cast<int64_t>(kFadeInSamples));
        right = static_cast<int32_t>(
            (static_cast<int64_t>(right) * static_cast<int64_t>(step_idx)) /
            static_cast<int64_t>(kFadeInSamples));
        --fade_in_remaining_;
      }

      if (out_ch == 1) {
        output[i] = static_cast<int16_t>((left + right) / 2);
      } else {
        output[i * 2] = static_cast<int16_t>(left);
        output[i * 2 + 1] = static_cast<int16_t>(right);
      }
      ++rendered;
    }

    read_pos_.store(r, std::memory_order_release);
    return rendered;
  }

 private:
  static constexpr size_t ClampMinStart(size_t samples) noexcept {
    constexpr size_t kMin = 48;  // 1 ms floor.
    constexpr size_t kMax = kCapacity / 2;
    return samples < kMin ? kMin : (samples > kMax ? kMax : samples);
  }

  std::array<int16_t, kCapacity * kChannels> buffer_{};
  std::atomic<uint64_t> write_pos_{0};
  std::atomic<uint64_t> read_pos_{0};
  std::atomic<uint64_t> trim_to_pos_{0};
  std::atomic<uint64_t> force_release_pos_{0};
  std::atomic<size_t> min_start_samples_{528};
  std::atomic<float> playback_ratio_{1.0f};
  std::atomic<uint64_t> underrun_events_{0};
  std::atomic<bool> primed_snapshot_{false};

  // Consumer-private state (accessed exclusively by Render or Reset when stopped).
  bool consumer_primed_ = false;
  bool need_fade_on_resume_ = false;
  size_t fade_in_remaining_ = 0;
  size_t priming_wait_samples_ = 0;
  double frac_pos_ = 0.0;
};

#ifdef __APPLE__

// Lightweight pure-C CoreAudio AudioUnit (kAudioUnitSubType_DefaultOutput)
// playback backend for macOS. Bypasses SDL3's AudioQueue >= 32 ms forced
// buffering, delivering ~4-6 ms hardware output latency with lock-free SPSC
// resampling and automatic default-device hotplug recovery.
class MacAudioUnitOutput {
 public:
  static constexpr int kSampleRate = SpscAudioRingBuffer::kSampleRate;
  static constexpr int64_t kDefaultLatencyUs = 6000;
  static constexpr int64_t kStallTimeoutUs = 350000;

  MacAudioUnitOutput() = default;
  ~MacAudioUnitOutput() { Close(); }
  MacAudioUnitOutput(const MacAudioUnitOutput&) = delete;
  MacAudioUnitOutput& operator=(const MacAudioUnitOutput&) = delete;

  bool Open(size_t min_start_samples = 528) {
    // Prefer 48 kHz 2ch stereo; safely fall back to 1ch with stereo-to-mono
    // downmix if the active output device only accepts mono.
    if (OpenWithChannels(SpscAudioRingBuffer::kChannels, min_start_samples)) {
      return true;
    }
    return OpenWithChannels(1, min_start_samples);
  }

  int OutputChannels() const noexcept {
    return output_channels_.load(std::memory_order_acquire);
  }

  void Close() {
    UnregisterDefaultDeviceListener();
    if (audio_unit_) {
      if (started_) {
        AudioOutputUnitStop(audio_unit_);
        started_ = false;
      }
      if (initialized_) {
        AudioUnitUninitialize(audio_unit_);
        initialized_ = false;
      }
      AudioComponentInstanceDispose(audio_unit_);
      audio_unit_ = nullptr;
    }
    if (device_changed_) {
      device_changed_->store(false, std::memory_order_relaxed);
    }
    last_observed_callbacks_ = 0;
    last_callback_progress_us_ = 0;
  }

  bool IsOpen() const noexcept { return audio_unit_ != nullptr && started_; }

  // Called on the producer thread before queuing new audio. Rebuilds the
  // AudioUnit if the macOS default output device changed or the render thread
  // stopped making progress. Returns false if recovery fails (caller should
  // fall back to SDL3).
  bool EnsureHealthy(int64_t steady_now_us, size_t min_start_samples) {
    if (!IsOpen()) return false;

    const uint64_t cb_count =
        render_callbacks_.load(std::memory_order_relaxed);
    if (last_callback_progress_us_ == 0 || cb_count != last_observed_callbacks_) {
      last_observed_callbacks_ = cb_count;
      last_callback_progress_us_ = steady_now_us;
    }

    const bool route_changed =
        device_changed_ &&
        device_changed_->exchange(false, std::memory_order_acq_rel);
    const bool stalled =
        (steady_now_us > last_callback_progress_us_) &&
        (steady_now_us - last_callback_progress_us_ >= kStallTimeoutUs);

    if (!route_changed && !stalled) {
      return true;
    }
    return Open(min_start_samples);
  }

  SpscAudioRingBuffer& Ring() noexcept { return ring_; }
  const SpscAudioRingBuffer& Ring() const noexcept { return ring_; }

  int64_t OutputLatencyUs() const noexcept {
    return device_latency_us_.load(std::memory_order_relaxed);
  }

  int64_t QueuedUs() const noexcept {
    return static_cast<int64_t>(ring_.QueuedSamples()) * 1'000'000 / kSampleRate;
  }

 private:
  static constexpr AudioObjectPropertyElement kMainElement =
      static_cast<AudioObjectPropertyElement>(0);

  bool OpenWithChannels(int channels, size_t min_start_samples) {
    Close();
    ring_.Reset(min_start_samples);
    if (!device_changed_) {
      device_changed_ = std::make_shared<std::atomic<bool>>(false);
    } else {
      device_changed_->store(false, std::memory_order_relaxed);
    }
    output_channels_.store(channels == 1 ? 1 : SpscAudioRingBuffer::kChannels,
                           std::memory_order_release);
    render_callbacks_.store(0, std::memory_order_relaxed);
    last_observed_callbacks_ = 0;
    last_callback_progress_us_ = 0;

    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    desc.componentFlags = 0;
    desc.componentFlagsMask = 0;

    AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
    if (!comp) return false;

    if (AudioComponentInstanceNew(comp, &audio_unit_) != noErr ||
        !audio_unit_) {
      audio_unit_ = nullptr;
      return false;
    }

    const UInt32 ch = static_cast<UInt32>(output_channels_.load(std::memory_order_relaxed));
    AudioStreamBasicDescription asbd{};
    asbd.mSampleRate = static_cast<Float64>(kSampleRate);
    asbd.mFormatID = kAudioFormatLinearPCM;
    asbd.mFormatFlags =
        kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    asbd.mFramesPerPacket = 1;
    asbd.mChannelsPerFrame = ch;
    asbd.mBitsPerChannel = 16;
    asbd.mBytesPerFrame = ch * sizeof(int16_t);
    asbd.mBytesPerPacket = ch * sizeof(int16_t);

    if (AudioUnitSetProperty(audio_unit_, kAudioUnitProperty_StreamFormat,
                             kAudioUnitScope_Input, 0, &asbd,
                             sizeof(asbd)) != noErr) {
      Close();
      return false;
    }

    AURenderCallbackStruct cb{};
    cb.inputProc = &MacAudioUnitOutput::RenderCallback;
    cb.inputProcRefCon = this;
    if (AudioUnitSetProperty(audio_unit_, kAudioUnitProperty_SetRenderCallback,
                             kAudioUnitScope_Input, 0, &cb,
                             sizeof(cb)) != noErr) {
      Close();
      return false;
    }

    ConfigureLowLatencyIoPeriod();

    if (AudioUnitInitialize(audio_unit_) != noErr) {
      Close();
      return false;
    }
    initialized_ = true;

    RefreshDeviceLatencyUs();
    RegisterDefaultDeviceListener();

    if (AudioOutputUnitStart(audio_unit_) != noErr) {
      Close();
      return false;
    }
    started_ = true;
    return true;
  }

  static AudioDeviceID QueryDefaultOutputDevice() {
    AudioDeviceID device_id = kAudioObjectUnknown;
    UInt32 size = sizeof(device_id);
    const AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal, kMainElement};
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr,
                                   &size, &device_id) != noErr) {
      return kAudioObjectUnknown;
    }
    return device_id;
  }

  // Best-effort request for a 128-256 frame (2.7-5.3 ms @ 48 kHz) IO cycle on
  // the default output device. Never fails Open() if a device declines.
  void ConfigureLowLatencyIoPeriod() {
    const AudioDeviceID device_id = QueryDefaultOutputDevice();
    if (device_id == kAudioObjectUnknown) return;

    UInt32 current_frames = 0;
    UInt32 size = sizeof(current_frames);
    const AudioObjectPropertyAddress buf_addr{
        kAudioDevicePropertyBufferFrameSize, kAudioDevicePropertyScopeOutput,
        kMainElement};
    if (AudioObjectGetPropertyData(device_id, &buf_addr, 0, nullptr, &size,
                                   &current_frames) == noErr &&
        current_frames > 0 && current_frames <= 256) {
      // Already running at <= 256 frames (~5.3 ms @ 48 kHz); keep it as-is.
      return;
    }

    AudioValueRange range{};
    UInt32 range_size = sizeof(range);
    const AudioObjectPropertyAddress range_addr{
        kAudioDevicePropertyBufferFrameSizeRange,
        kAudioDevicePropertyScopeOutput, kMainElement};
    UInt32 min_frames = 128;
    UInt32 max_frames = 256;
    if (AudioObjectGetPropertyData(device_id, &range_addr, 0, nullptr,
                                   &range_size, &range) == noErr &&
        range.mMaximum >= range.mMinimum && range.mMinimum > 0.0) {
      min_frames = static_cast<UInt32>(std::ceil(range.mMinimum));
      max_frames = static_cast<UInt32>(std::floor(range.mMaximum));
      if (max_frames < min_frames) max_frames = min_frames;
    }

    const UInt32 candidates[2] = {192u, 256u};
    for (UInt32 preferred : candidates) {
      UInt32 requested = std::clamp(preferred, min_frames, max_frames);
      if (requested > 256u && current_frames > 0 && requested >= current_frames) {
        continue;
      }
      if (AudioObjectSetPropertyData(device_id, &buf_addr, 0, nullptr,
                                     sizeof(requested), &requested) == noErr) {
        return;
      }
    }
  }

  void RefreshDeviceLatencyUs() {
    int64_t total_us = kDefaultLatencyUs;
    const AudioDeviceID device_id = QueryDefaultOutputDevice();
    if (device_id != kAudioObjectUnknown) {
      Float64 nominal_rate = static_cast<Float64>(kSampleRate);
      UInt32 rate_size = sizeof(nominal_rate);
      const AudioObjectPropertyAddress rate_addr{
          kAudioDevicePropertyNominalSampleRate,
          kAudioObjectPropertyScopeGlobal, kMainElement};
      if (AudioObjectGetPropertyData(device_id, &rate_addr, 0, nullptr,
                                     &rate_size, &nominal_rate) != noErr ||
          !(nominal_rate >= 8000.0 && nominal_rate <= 384000.0)) {
        nominal_rate = static_cast<Float64>(kSampleRate);
      }

      const auto query_u32 = [&](AudioObjectPropertySelector selector,
                                 AudioObjectPropertyScope scope) -> UInt32 {
        UInt32 value = 0;
        UInt32 size = sizeof(value);
        const AudioObjectPropertyAddress addr{selector, scope, kMainElement};
        if (AudioObjectGetPropertyData(device_id, &addr, 0, nullptr, &size,
                                       &value) != noErr) {
          return 0;
        }
        return value;
      };

      const UInt32 buf_frames = query_u32(kAudioDevicePropertyBufferFrameSize,
                                          kAudioDevicePropertyScopeOutput);
      const UInt32 dev_latency = query_u32(kAudioDevicePropertyLatency,
                                           kAudioDevicePropertyScopeOutput);
      const UInt32 safety_offset = query_u32(kAudioDevicePropertySafetyOffset,
                                             kAudioDevicePropertyScopeOutput);
      const uint64_t total_frames =
          static_cast<uint64_t>(buf_frames) +
          static_cast<uint64_t>(dev_latency) +
          static_cast<uint64_t>(safety_offset);
      if (total_frames > 0) {
        double latency_s = static_cast<double>(total_frames) / nominal_rate;
        Float64 au_latency_s = 0.0;
        UInt32 au_size = sizeof(au_latency_s);
        if (audio_unit_ &&
            AudioUnitGetProperty(audio_unit_, kAudioUnitProperty_Latency,
                                 kAudioUnitScope_Global, 0, &au_latency_s,
                                 &au_size) == noErr &&
            std::isfinite(au_latency_s) && au_latency_s > 0.0) {
          latency_s += au_latency_s;
        }
        total_us = std::clamp<int64_t>(
            static_cast<int64_t>(std::llround(latency_s * 1'000'000.0)),
            2'000, 150'000);
      }
    }
    device_latency_us_.store(total_us, std::memory_order_relaxed);
  }

  void RegisterDefaultDeviceListener() {
#if defined(__BLOCKS__)
    if (listener_registered_) return;
    if (!device_changed_) {
      device_changed_ = std::make_shared<std::atomic<bool>>(false);
    }
    const AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal, kMainElement};
    auto changed_flag = device_changed_;
    AudioObjectPropertyListenerBlock block = Block_copy(
        ^(UInt32 /*inNumberAddresses*/,
          const AudioObjectPropertyAddress* /*inAddresses*/) {
          if (changed_flag) {
            changed_flag->store(true, std::memory_order_release);
          }
        });
    if (!block) return;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    if (AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &addr,
                                            queue, block) == noErr) {
      device_listener_block_ = block;
      listener_queue_ = queue;
      listener_registered_ = true;
    } else {
      Block_release(block);
    }
#endif
  }

  void UnregisterDefaultDeviceListener() {
#if defined(__BLOCKS__)
    if (!listener_registered_) return;
    const AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal, kMainElement};
    if (device_listener_block_) {
      AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &addr,
                                             listener_queue_,
                                             device_listener_block_);
      Block_release(device_listener_block_);
      device_listener_block_ = nullptr;
    }
    listener_queue_ = nullptr;
    listener_registered_ = false;
#endif
  }

  static OSStatus RenderCallback(void* inRefCon,
                                 AudioUnitRenderActionFlags* ioActionFlags,
                                 const AudioTimeStamp* /*inTimeStamp*/,
                                 UInt32 /*inBusNumber*/,
                                 UInt32 inNumberFrames,
                                 AudioBufferList* ioData) {
    auto* self = static_cast<MacAudioUnitOutput*>(inRefCon);
    if (!self || !ioData || ioData->mNumberBuffers == 0) {
      return noErr;
    }
    self->render_callbacks_.fetch_add(1, std::memory_order_relaxed);

    const int channels =
        self->output_channels_.load(std::memory_order_acquire);
    AudioBuffer& primary = ioData->mBuffers[0];
    const size_t required_bytes =
        static_cast<size_t>(inNumberFrames) *
        static_cast<size_t>(channels == 1 ? 1 : SpscAudioRingBuffer::kChannels) *
        sizeof(int16_t);
    if (!primary.mData || primary.mDataByteSize < required_bytes) {
      for (UInt32 i = 0; i < ioData->mNumberBuffers; ++i) {
        if (ioData->mBuffers[i].mData && ioData->mBuffers[i].mDataByteSize > 0) {
          std::memset(ioData->mBuffers[i].mData, 0,
                      ioData->mBuffers[i].mDataByteSize);
        }
      }
      if (ioActionFlags) {
        *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
      }
      return noErr;
    }

    auto* out = static_cast<int16_t*>(primary.mData);
    const size_t rendered = self->ring_.Render(
        out, static_cast<size_t>(inNumberFrames), channels);
    for (UInt32 i = 1; i < ioData->mNumberBuffers; ++i) {
      if (ioData->mBuffers[i].mData && ioData->mBuffers[i].mDataByteSize > 0) {
        std::memset(ioData->mBuffers[i].mData, 0,
                    ioData->mBuffers[i].mDataByteSize);
      }
    }
    if (rendered == 0 && ioActionFlags) {
      *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
    }
    return noErr;
  }

  SpscAudioRingBuffer ring_;
  AudioUnit audio_unit_ = nullptr;
  bool initialized_ = false;
  bool started_ = false;
  bool listener_registered_ = false;
#if defined(__BLOCKS__)
  AudioObjectPropertyListenerBlock device_listener_block_ = nullptr;
  dispatch_queue_t listener_queue_ = nullptr;
#endif
  std::shared_ptr<std::atomic<bool>> device_changed_ =
      std::make_shared<std::atomic<bool>>(false);
  std::atomic<int> output_channels_{SpscAudioRingBuffer::kChannels};
  std::atomic<uint64_t> render_callbacks_{0};
  std::atomic<int64_t> device_latency_us_{kDefaultLatencyUs};
  uint64_t last_observed_callbacks_ = 0;
  int64_t last_callback_progress_us_ = 0;
};

#endif  // __APPLE__

}  // namespace crossdesk

#endif  // _MAC_AUDIO_UNIT_OUTPUT_H_
