#import "muted_audio_tap.h"

#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <Foundation/Foundation.h>
#include <SDL3/SDL_audio.h>
#include <dispatch/dispatch.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include "rd_log.h"

namespace crossdesk {
namespace {
constexpr int kOutputSampleRate = 48000;
constexpr int kOutputChannels = 2;
constexpr size_t kFrameSamplesPerChannel = 480;  // 10 ms at 48 kHz
constexpr size_t kFrameSamples = kFrameSamplesPerChannel * kOutputChannels;
constexpr int kFrameBytes = static_cast<int>(kFrameSamples * sizeof(int16_t));  // 1920 bytes
constexpr size_t kScratchInterleaveFrames = 4096;

bool Succeeded(OSStatus status, const char* operation) {
  if (status == noErr) return true;
  LOG_WARN("Local audio suppression failed during {}: {}", operation, status);
  return false;
}

bool ReadAggregateInputFormat(AudioObjectID aggregate,
                              int* out_sample_rate,
                              int* out_channels,
                              bool* out_non_interleaved) {
  if (aggregate == kAudioObjectUnknown || !out_sample_rate || !out_channels ||
      !out_non_interleaved) {
    return false;
  }
  const AudioObjectPropertyAddress input_format{
      kAudioDevicePropertyStreamFormat,
      kAudioObjectPropertyScopeInput,
      kAudioObjectPropertyElementMain};
  AudioStreamBasicDescription format{};
  UInt32 size = sizeof(format);
  if (AudioObjectGetPropertyData(aggregate, &input_format, 0, nullptr, &size, &format) != noErr) {
    return false;
  }
  if (format.mFormatID != kAudioFormatLinearPCM ||
      !(format.mFormatFlags & kAudioFormatFlagIsFloat) ||
      format.mBitsPerChannel != 32 ||
      (format.mChannelsPerFrame != 1 && format.mChannelsPerFrame != 2)) {
    LOG_WARN("Unsupported audio tap format: {} channels, {} bits, flags=0x{:x}, rate={}",
             format.mChannelsPerFrame, format.mBitsPerChannel,
             format.mFormatFlags, format.mSampleRate);
    return false;
  }

  double sample_rate = format.mSampleRate;
  const AudioObjectPropertyAddress nominal_addr{
      kAudioDevicePropertyNominalSampleRate,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain};
  Float64 nominal_rate = 0.0;
  UInt32 nominal_size = sizeof(nominal_rate);
  if (AudioObjectGetPropertyData(aggregate, &nominal_addr, 0, nullptr,
                                 &nominal_size, &nominal_rate) == noErr &&
      std::isfinite(nominal_rate) && nominal_rate > 0.0) {
    sample_rate = nominal_rate;
  }
  if (!std::isfinite(sample_rate) || sample_rate <= 0.0 || sample_rate > 768000.0) {
    return false;
  }

  *out_sample_rate = static_cast<int>(std::llround(sample_rate));
  *out_channels = static_cast<int>(format.mChannelsPerFrame);
  *out_non_interleaved = (format.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
  return *out_sample_rate > 0;
}

bool IsAggregateDeviceAlive(AudioObjectID aggregate) {
  if (aggregate == kAudioObjectUnknown) return false;
  const AudioObjectPropertyAddress address{
      kAudioDevicePropertyDeviceIsAlive,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain};
  UInt32 alive = 0;
  UInt32 size = sizeof(alive);
  return AudioObjectGetPropertyData(aggregate, &address, 0, nullptr, &size, &alive) == noErr &&
         alive != 0;
}
}  // namespace

struct MutedAudioTap::State {
  AudioObjectID tap = kAudioObjectUnknown;
  AudioObjectID aggregate = kAudioObjectUnknown;
  AudioDeviceIOProcID io = nullptr;
  SDL_AudioStream* pcm = nullptr;
  SpeakerCapturer::speaker_data_cb callback;

  dispatch_semaphore_t wake_sem = nil;
  dispatch_queue_t listener_queue = nil;

  AudioObjectPropertyListenerBlock format_listener = nil;
  AudioObjectPropertyListenerBlock rate_listener = nil;
  AudioObjectPropertyListenerBlock alive_listener = nil;
  AudioObjectPropertyListenerBlock default_output_listener = nil;

  std::atomic<bool> alive{false};
  std::atomic<bool> running{false};
  std::atomic<bool> reconfiguring{false};
  std::atomic<int> input_rate{48000};
  std::atomic<int> input_channels{2};
  std::atomic<bool> non_interleaved{false};
  std::atomic<int> max_queued_bytes{48000 * 2 * static_cast<int>(sizeof(float)) / 4};

  // Pre-allocated scratch buffer used exclusively by the HAL IOProc to
  // interleave planar stereo float buffers without heap allocation.
  std::vector<float> interleave_scratch;

  void RefreshFormatOnListenerQueue() {
    if (!alive.load(std::memory_order_acquire) ||
        !running.load(std::memory_order_acquire) ||
        aggregate == kAudioObjectUnknown || pcm == nullptr) {
      return;
    }

    if (!IsAggregateDeviceAlive(aggregate)) {
      LOG_WARN("MutedAudioTap aggregate device is no longer alive; signaling restart");
      running.store(false, std::memory_order_release);
      if (wake_sem != nil) dispatch_semaphore_signal(wake_sem);
      return;
    }

    int new_rate = 0;
    int new_channels = 0;
    bool new_non_interleaved = false;
    if (!ReadAggregateInputFormat(aggregate, &new_rate, &new_channels,
                                  &new_non_interleaved)) {
      LOG_WARN("MutedAudioTap failed to read updated tap format; signaling restart");
      running.store(false, std::memory_order_release);
      if (wake_sem != nil) dispatch_semaphore_signal(wake_sem);
      return;
    }

    const int cur_rate = input_rate.load(std::memory_order_relaxed);
    const int cur_channels = input_channels.load(std::memory_order_relaxed);
    const bool cur_non_interleaved = non_interleaved.load(std::memory_order_relaxed);
    if (new_rate != cur_rate || new_channels != cur_channels ||
        new_non_interleaved != cur_non_interleaved) {
      reconfiguring.store(true, std::memory_order_release);
      SDL_LockAudioStream(pcm);
      SDL_ClearAudioStream(pcm);
      const SDL_AudioSpec new_input{SDL_AUDIO_F32, new_channels, new_rate};
      const SDL_AudioSpec output{SDL_AUDIO_S16, kOutputChannels, kOutputSampleRate};
      const bool updated = SDL_SetAudioStreamFormat(pcm, &new_input, &output);
      if (updated) {
        input_rate.store(new_rate, std::memory_order_release);
        input_channels.store(new_channels, std::memory_order_release);
        non_interleaved.store(new_non_interleaved, std::memory_order_release);
        max_queued_bytes.store(
            std::max(4096, new_rate * new_channels * static_cast<int>(sizeof(float)) / 4),
            std::memory_order_release);
      }
      SDL_UnlockAudioStream(pcm);
      reconfiguring.store(false, std::memory_order_release);

      if (!updated) {
        LOG_WARN("MutedAudioTap failed to update SDL_AudioStream format ({} ch @ {} Hz)",
                 new_channels, new_rate);
        running.store(false, std::memory_order_release);
        if (wake_sem != nil) dispatch_semaphore_signal(wake_sem);
        return;
      }
      LOG_INFO("MutedAudioTap updated input format: {} ch @ {} Hz ({}) -> 2 ch @ 48000 Hz",
               new_channels, new_rate,
               new_non_interleaved ? "planar" : "interleaved");
    }
  }
};

MutedAudioTap::~MutedAudioTap() { Stop(); }

bool MutedAudioTap::Start(SpeakerCapturer::speaker_data_cb callback) {
  Stop();
  if (@available(macOS 14.2, *)) {
    const pid_t pid = getpid();
    AudioObjectID process = kAudioObjectUnknown;
    UInt32 size = sizeof(process);
    const AudioObjectPropertyAddress address{
        kAudioHardwarePropertyTranslatePIDToProcessObject,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    if (!Succeeded(AudioObjectGetPropertyData(kAudioObjectSystemObject, &address,
                                              sizeof(pid), &pid, &size, &process),
                   "resolve process") ||
        process == kAudioObjectUnknown) {
      return false;
    }

    auto state = std::make_shared<State>();
    state->wake_sem = dispatch_semaphore_create(0);
    state->listener_queue = dispatch_queue_create(
        "io.crossdeck.muted_audio_tap.listener", DISPATCH_QUEUE_SERIAL);
    state->interleave_scratch.resize(kScratchInterleaveFrames * kOutputChannels);
    if (state->wake_sem == nil || state->listener_queue == nil) {
      return false;
    }
    state_ = state;

    CATapDescription* desc = [[CATapDescription alloc]
        initStereoGlobalTapButExcludeProcesses:@[@(process)]];
    desc.name = @"CrossDeck remote audio";
    desc.privateTap = YES;
    desc.muteBehavior = CATapMutedWhenTapped;
    if (!Succeeded(AudioHardwareCreateProcessTap(desc, &state->tap), "create tap")) {
      Stop();
      return false;
    }

    NSString* uid = NSUUID.UUID.UUIDString;
    NSDictionary* device = @{
      @kAudioAggregateDeviceNameKey: desc.name,
      @kAudioAggregateDeviceUIDKey: uid,
      @kAudioAggregateDeviceIsPrivateKey: @YES,
      @kAudioAggregateDeviceTapAutoStartKey: @NO,
      @kAudioAggregateDeviceTapListKey: @[@{@kAudioSubTapUIDKey: desc.UUID.UUIDString}]
    };
    if (!Succeeded(AudioHardwareCreateAggregateDevice(
                       (__bridge CFDictionaryRef)device, &state->aggregate),
                   "create aggregate")) {
      Stop();
      return false;
    }

    int sample_rate = 0;
    int channels = 0;
    bool non_interleaved = false;
    if (!ReadAggregateInputFormat(state->aggregate, &sample_rate, &channels,
                                  &non_interleaved)) {
      Stop();
      return false;
    }

    const SDL_AudioSpec input{SDL_AUDIO_F32, channels, sample_rate};
    const SDL_AudioSpec output{SDL_AUDIO_S16, kOutputChannels, kOutputSampleRate};
    state->pcm = SDL_CreateAudioStream(&input, &output);
    if (!state->pcm) {
      Stop();
      return false;
    }
    state->input_rate.store(sample_rate, std::memory_order_release);
    state->input_channels.store(channels, std::memory_order_release);
    state->non_interleaved.store(non_interleaved, std::memory_order_release);
    state->max_queued_bytes.store(
        std::max(4096, sample_rate * channels * static_cast<int>(sizeof(float)) / 4),
        std::memory_order_release);
    state->callback = std::move(callback);
    state->alive.store(true, std::memory_order_release);
    state->running.store(true, std::memory_order_release);

    // Register CoreAudio property listeners using weak_ptr<State> guards so
    // late asynchronous notifications never touch a destroyed tap.
    std::weak_ptr<State> weak_state = state;
    auto make_listener = [weak_state](bool is_default_output) -> AudioObjectPropertyListenerBlock {
      return ^(UInt32, const AudioObjectPropertyAddress*) {
        auto locked = weak_state.lock();
        if (!locked || !locked->alive.load(std::memory_order_acquire)) return;
        locked->RefreshFormatOnListenerQueue();
        if (is_default_output && locked->listener_queue != nil) {
          std::weak_ptr<State> follow_weak = locked;
          dispatch_after(
              dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC),
              locked->listener_queue, ^{
                auto follow = follow_weak.lock();
                if (!follow || !follow->alive.load(std::memory_order_acquire)) return;
                follow->RefreshFormatOnListenerQueue();
              });
        }
      };
    };

    const AudioObjectPropertyAddress format_addr{
        kAudioDevicePropertyStreamFormat,
        kAudioObjectPropertyScopeInput,
        kAudioObjectPropertyElementMain};
    const AudioObjectPropertyAddress rate_addr{
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    const AudioObjectPropertyAddress alive_addr{
        kAudioDevicePropertyDeviceIsAlive,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    const AudioObjectPropertyAddress default_out_addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};

    state->format_listener = make_listener(false);
    if (AudioObjectAddPropertyListenerBlock(state->aggregate, &format_addr,
                                            state->listener_queue,
                                            state->format_listener) != noErr) {
      state->format_listener = nil;
    }
    state->rate_listener = make_listener(false);
    if (AudioObjectAddPropertyListenerBlock(state->aggregate, &rate_addr,
                                            state->listener_queue,
                                            state->rate_listener) != noErr) {
      state->rate_listener = nil;
    }
    state->alive_listener = make_listener(false);
    if (AudioObjectAddPropertyListenerBlock(state->aggregate, &alive_addr,
                                            state->listener_queue,
                                            state->alive_listener) != noErr) {
      state->alive_listener = nil;
    }
    state->default_output_listener = make_listener(true);
    if (AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &default_out_addr,
                                            state->listener_queue,
                                            state->default_output_listener) != noErr) {
      state->default_output_listener = nil;
    }

    // Keep transport delivery off the HAL I/O thread. Only enqueue tap samples
    // and wake the delivery thread via a lock-free semaphore signal.
    std::shared_ptr<State> io_state = state;
    auto receive = ^(const AudioTimeStamp*, const AudioBufferList* buffers,
                     const AudioTimeStamp*, AudioBufferList*, const AudioTimeStamp*) {
      if (!io_state->alive.load(std::memory_order_acquire) ||
          !io_state->running.load(std::memory_order_acquire) ||
          io_state->reconfiguring.load(std::memory_order_acquire)) {
        return;
      }
      if (!buffers || buffers->mNumberBuffers == 0) return;
      SDL_AudioStream* pcm = io_state->pcm;
      if (!pcm) return;

      const int max_queued = io_state->max_queued_bytes.load(std::memory_order_relaxed);
      if (SDL_GetAudioStreamQueued(pcm) >= max_queued) return;

      const int expected_channels = io_state->input_channels.load(std::memory_order_acquire);
      const bool expect_planar = io_state->non_interleaved.load(std::memory_order_acquire);

      bool enqueued = false;
      if (!expect_planar) {
        const auto& buffer = buffers->mBuffers[0];
        if (buffer.mData &&
            static_cast<int>(buffer.mNumberChannels) == expected_channels &&
            buffer.mDataByteSize > 0) {
          enqueued = SDL_PutAudioStreamData(
              pcm, buffer.mData, static_cast<int>(buffer.mDataByteSize));
        } else if (io_state->listener_queue != nil) {
          std::weak_ptr<State> mismatch_weak = io_state;
          dispatch_async(io_state->listener_queue, ^{
            if (auto s = mismatch_weak.lock()) {
              s->RefreshFormatOnListenerQueue();
            }
          });
        }
      } else if (expected_channels == 1) {
        const auto& buffer = buffers->mBuffers[0];
        if (buffer.mData && buffer.mNumberChannels == 1 && buffer.mDataByteSize > 0) {
          enqueued = SDL_PutAudioStreamData(
              pcm, buffer.mData, static_cast<int>(buffer.mDataByteSize));
        }
      } else if (expected_channels == 2 && buffers->mNumberBuffers >= 2) {
        const auto& left_buf = buffers->mBuffers[0];
        const auto& right_buf = buffers->mBuffers[1];
        if (left_buf.mData && right_buf.mData &&
            left_buf.mNumberChannels == 1 && right_buf.mNumberChannels == 1) {
          const size_t total_frames =
              std::min(left_buf.mDataByteSize, right_buf.mDataByteSize) / sizeof(float);
          const auto* left = static_cast<const float*>(left_buf.mData);
          const auto* right = static_cast<const float*>(right_buf.mData);
          float* scratch = io_state->interleave_scratch.data();
          size_t offset = 0;
          while (offset < total_frames) {
            const size_t chunk = std::min(total_frames - offset, kScratchInterleaveFrames);
            for (size_t i = 0; i < chunk; ++i) {
              scratch[i * 2] = left[offset + i];
              scratch[i * 2 + 1] = right[offset + i];
            }
            if (SDL_PutAudioStreamData(
                    pcm, scratch, static_cast<int>(chunk * 2 * sizeof(float)))) {
              enqueued = true;
            }
            offset += chunk;
          }
        }
      }

      if (enqueued && io_state->wake_sem != nil) {
        dispatch_semaphore_signal(io_state->wake_sem);
      }
    };

    if (!Succeeded(AudioDeviceCreateIOProcIDWithBlock(&state->io, state->aggregate,
                                                      nullptr, receive),
                   "attach tap reader") ||
        !Succeeded(AudioDeviceStart(state->aggregate, state->io), "start tap reader")) {
      Stop();
      return false;
    }

    LOG_INFO("MutedAudioTap started: {} ch @ {} Hz ({}) -> 2 ch @ 48000 Hz",
             channels, sample_rate, non_interleaved ? "planar" : "interleaved");
    delivery_ = std::thread([state] { Deliver(state); });
    return true;
  }
  return false;
}

void MutedAudioTap::Deliver(const std::shared_ptr<State>& state) {
  int16_t frame[kFrameSamples];
  while (state->running.load(std::memory_order_acquire)) {
    bool delivered_any = false;
    while (state->running.load(std::memory_order_acquire) &&
           !state->reconfiguring.load(std::memory_order_acquire) &&
           SDL_GetAudioStreamAvailable(state->pcm) >= kFrameBytes) {
      if (SDL_GetAudioStreamData(state->pcm, frame, kFrameBytes) == kFrameBytes) {
        state->callback(reinterpret_cast<unsigned char*>(frame), kFrameBytes, "audio");
        delivered_any = true;
      } else {
        break;
      }
    }
    if (!state->running.load(std::memory_order_acquire)) break;
    if (!delivered_any && state->wake_sem != nil) {
      dispatch_semaphore_wait(
          state->wake_sem, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC));
    }
  }
}

bool MutedAudioTap::IsRunning() const {
  auto state = state_;
  if (!state || !state->running.load(std::memory_order_acquire)) return false;
  return IsAggregateDeviceAlive(state->aggregate);
}

void MutedAudioTap::Stop() {
  auto state = std::exchange(state_, nullptr);
  if (!state) return;

  state->alive.store(false, std::memory_order_release);
  state->running.store(false, std::memory_order_release);

  if (state->aggregate != kAudioObjectUnknown && state->listener_queue != nil) {
    const AudioObjectPropertyAddress format_addr{
        kAudioDevicePropertyStreamFormat,
        kAudioObjectPropertyScopeInput,
        kAudioObjectPropertyElementMain};
    const AudioObjectPropertyAddress rate_addr{
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    const AudioObjectPropertyAddress alive_addr{
        kAudioDevicePropertyDeviceIsAlive,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    if (state->format_listener != nil) {
      AudioObjectRemovePropertyListenerBlock(state->aggregate, &format_addr,
                                             state->listener_queue,
                                             state->format_listener);
      state->format_listener = nil;
    }
    if (state->rate_listener != nil) {
      AudioObjectRemovePropertyListenerBlock(state->aggregate, &rate_addr,
                                             state->listener_queue,
                                             state->rate_listener);
      state->rate_listener = nil;
    }
    if (state->alive_listener != nil) {
      AudioObjectRemovePropertyListenerBlock(state->aggregate, &alive_addr,
                                             state->listener_queue,
                                             state->alive_listener);
      state->alive_listener = nil;
    }
  }
  if (state->default_output_listener != nil && state->listener_queue != nil) {
    const AudioObjectPropertyAddress default_out_addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &default_out_addr,
                                           state->listener_queue,
                                           state->default_output_listener);
    state->default_output_listener = nil;
  }

  if (state->io != nullptr && state->aggregate != kAudioObjectUnknown) {
    AudioDeviceStop(state->aggregate, state->io);
    AudioDeviceDestroyIOProcID(state->aggregate, std::exchange(state->io, nullptr));
  }

  if (state->wake_sem != nil) {
    dispatch_semaphore_signal(state->wake_sem);
  }
  if (delivery_.joinable()) {
    delivery_.join();
  }

  // Drain any in-flight CoreAudio property listener callbacks before releasing
  // the SDL audio stream and CoreAudio objects.
  if (state->listener_queue != nil) {
    dispatch_sync(state->listener_queue, ^{});
  }

  if (state->pcm != nullptr) {
    SDL_DestroyAudioStream(std::exchange(state->pcm, nullptr));
  }
  state->callback = {};
  if (state->aggregate != kAudioObjectUnknown) {
    AudioHardwareDestroyAggregateDevice(
        std::exchange(state->aggregate, kAudioObjectUnknown));
  }
  if (@available(macOS 14.2, *)) {
    if (state->tap != kAudioObjectUnknown) {
      AudioHardwareDestroyProcessTap(
          std::exchange(state->tap, kAudioObjectUnknown));
    }
  }
}
}  // namespace crossdesk
