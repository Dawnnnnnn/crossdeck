#include "peer_audio_stream.h"

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#if defined(__BLOCKS__)
#include <Block.h>
#endif
#endif

#include <SDL3/SDL_audio.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "rd_log.h"

namespace crossdesk {
#ifndef __OHOS__
namespace {

int64_t SteadyNowUs(std::chrono::steady_clock::time_point now) {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             now.time_since_epoch())
      .count();
}

}  // namespace

void PeerAudioStream::LogPlayoutLatency(const char* backend,
                                        const PlayoutLatencySnapshot& snap) {
  if (snap.samples == 0) return;
  (void)backend;
  LOG_INFO(
      "Audio playout latency: backend={} samples={} queued_avg_ms={:.1f} "
      "queued_max_ms={:.1f} prebuffer_ms={} underruns={} "
      "audio_e2e_avg_ms={:.1f} video_p50_ms={:.1f} behind_ms={:.1f} "
      "ratio={:.3f} dev_latency_ms={:.1f}",
      backend, snap.samples, snap.queued_avg_ms, snap.queued_max_ms,
      snap.prebuffer_ms, snap.underruns, snap.audio_e2e_avg_ms,
      snap.video_p50_ms, snap.behind_ms, snap.ratio, snap.dev_latency_ms);
}
#endif

PeerAudioStream::~PeerAudioStream() {
#ifdef __APPLE__
  CloseNative();
#endif
  // SDL waits for an in-flight get callback before destroying a bound stream.
  if (stream_) SDL_DestroyAudioStream(stream_);
}

#ifdef __APPLE__
void MacAudioUnitOutput::RegisterDefaultDeviceListener() {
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
    device_listener_block_ = reinterpret_cast<void*>(block);
    listener_registered_ = true;
  } else {
    Block_release(block);
  }
#endif
}

void MacAudioUnitOutput::UnregisterDefaultDeviceListener() {
#if defined(__BLOCKS__)
  if (!listener_registered_) return;
  const AudioObjectPropertyAddress addr{
      kAudioHardwarePropertyDefaultOutputDevice,
      kAudioObjectPropertyScopeGlobal, kMainElement};
  if (device_listener_block_) {
    auto block = reinterpret_cast<AudioObjectPropertyListenerBlock>(
        device_listener_block_);
    device_listener_block_ = nullptr;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &addr,
                                           queue, block);
    Block_release(block);
  }
  listener_registered_ = false;
#endif
}

bool PeerAudioStream::OpenNative() {
  CloseNative();
  prebuffer_.Reset();
  av_sync_.Reset();
  playout_stats_.Reset();
  last_native_underruns_ = 0;
  native_first_unprimed_input_ = {};

  auto output = std::make_unique<MacAudioUnitOutput>();
  if (!output->Open(prebuffer_.TargetSamples())) {
    return false;
  }
  LOG_INFO("PeerAudioStream opened macOS AudioUnit output (channels={}, latency={}us, prebuffer={}ms)",
           output->OutputChannels(), output->OutputLatencyUs(), prebuffer_.TargetMs());
  native_output_ = std::move(output);
  return true;
}

void PeerAudioStream::CloseNative() {
  if (native_output_) {
    native_output_->Close();
    native_output_.reset();
  }
  playout_stats_.Reset();
  last_native_underruns_ = 0;
  native_first_unprimed_input_ = {};
}

bool PeerAudioStream::PushNative(const char* data, size_t size,
                                 int64_t audio_captured_us,
                                 int64_t local_now_us,
                                 const VideoTimingSnapshot* video_timing) {
  if (!native_output_) return false;

  const auto steady_now = std::chrono::steady_clock::now();
  const int64_t steady_now_us =
      std::chrono::duration_cast<std::chrono::microseconds>(
          steady_now.time_since_epoch())
          .count();
  if (!native_output_->EnsureHealthy(steady_now_us,
                                     prebuffer_.TargetSamples())) {
    return false;
  }

  constexpr int max_bytes = kMaxQueuedMs * kBytesPerMs;
  int incoming =
      static_cast<int>(std::min<size_t>(size, static_cast<size_t>(max_bytes)));
  incoming -= incoming % kSampleFrameBytes;
  if (incoming <= 0) return true;
  data += size - static_cast<size_t>(incoming);

  auto& ring = native_output_->Ring();
  const uint64_t underruns = ring.UnderrunEvents();
  const uint64_t underrun_delta =
      underruns >= last_native_underruns_ ? (underruns - last_native_underruns_)
                                          : 0;
  const bool underrun_detected = (underrun_delta > 0);
  last_native_underruns_ = underruns;
  prebuffer_.ObservePacket(steady_now_us, underrun_detected);
  ring.SetMinStartSamples(prebuffer_.TargetSamples());

  int queued_bytes =
      static_cast<int>(ring.QueuedSamples() * static_cast<size_t>(kSampleFrameBytes));
  const bool priming = !ring.IsPrimed();

  const auto do_fast_cut = [&](int retain_ms, const char* reason) {
    const int dropped_ms = queued_bytes / kBytesPerMs;
    const int retain_bytes = BacklogRetainBytes(incoming, retain_ms);
    if (retain_bytes < incoming) {
      data += static_cast<size_t>(incoming - retain_bytes);
      incoming = retain_bytes;
    }
    const size_t incoming_frames =
        static_cast<size_t>(incoming) / static_cast<size_t>(kSampleFrameBytes);
    const size_t retain_frames =
        static_cast<size_t>(retain_ms * kSamplesPerMs);
    const size_t keep_existing =
        retain_frames > incoming_frames ? (retain_frames - incoming_frames)
                                        : 0;
    ring.RequestTrimToLatest(keep_existing);
    queued_bytes =
        static_cast<int>(keep_existing * static_cast<size_t>(kSampleFrameBytes));
    if (last_reset_log_ == std::chrono::steady_clock::time_point{} ||
        steady_now - last_reset_log_ >= std::chrono::seconds(2)) {
      last_reset_log_ = steady_now;
      (void)dropped_ms;
      (void)reason;
      LOG_WARN("PeerAudioStream(AudioUnit) {}: dropped={}ms retained={}ms prebuffer={}ms",
               reason, dropped_ms, incoming / kBytesPerMs, prebuffer_.TargetMs());
    }
  };

  if (ExceedsBacklogLimit(queued_bytes, 0, incoming)) {
    do_fast_cut(prebuffer_.TargetMs(), "backlog reset");
  }

  AvSyncController::Input sync_in{};
  sync_in.priming = priming;
  sync_in.now_us = local_now_us;
  sync_in.audio_captured_us = audio_captured_us;
  sync_in.queued_us =
      static_cast<int64_t>(queued_bytes) * 1000 / kBytesPerMs;
  sync_in.output_device_latency_us = native_output_->OutputLatencyUs();
  if (video_timing) {
    sync_in.video = *video_timing;
  }
  sync_in.base_prebuffer_ms = prebuffer_.TargetMs();
  sync_in.current_ratio = ring.PlaybackRatio();

  const auto decision = av_sync_.Evaluate(sync_in);
  if (decision.request_fast_cut) {
    do_fast_cut(decision.retain_ms, "av-sync lag reset");
  }
  ring.SetPlaybackRatio(decision.frequency_ratio);
  const auto diag_snap = playout_stats_.RecordAndTakeIfDue(
      steady_now, sync_in, decision, underrun_delta);
  LogPlayoutLatency("audiounit", diag_snap);

  const size_t incoming_frames =
      static_cast<size_t>(incoming) / static_cast<size_t>(kSampleFrameBytes);
  if (ring.FreeSpaceForWrite() < incoming_frames) {
    // Physical ring is full despite backlog trimming (render callback stalled).
    return false;
  }
  const size_t written =
      ring.Write(reinterpret_cast<const int16_t*>(data), incoming_frames);
  if (written < incoming_frames) {
    return false;
  }

  if (!ring.IsPrimed()) {
    if (native_first_unprimed_input_ == std::chrono::steady_clock::time_point{}) {
      native_first_unprimed_input_ = steady_now;
    } else if (steady_now - native_first_unprimed_input_ >=
               std::chrono::milliseconds(prebuffer_.TargetMs())) {
      ring.ForceReleasePlayout();
      native_first_unprimed_input_ = {};
    }
  } else {
    native_first_unprimed_input_ = {};
  }
  return true;
}
#endif

bool PeerAudioStream::Open(uint32_t device, int64_t output_device_latency_us,
                           int output_channels) {
  if (stream_) {
    SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
  }
  const int resolved_channels = (output_channels == 1) ? 1 : kChannels;
  output_channels_ = resolved_channels;
#ifndef __OHOS__
  pending_bytes_ = 0;
  prebuffer_.Reset();
  av_sync_.Reset();
  playout_stats_.Reset();
  current_prebuffer_ms_ = prebuffer_.TargetMs();
  sdl_output_latency_us_ = std::max<int64_t>(0, output_device_latency_us);
  first_input_ = {};
  priming_ = true;
  fade_in_next_ = false;
  underrun_pending_ = false;
#else
  (void)output_device_latency_us;
#endif
  SDL_AudioSpec spec{};
  spec.freq = kSampleRate;
  spec.format = SDL_AUDIO_S16;
  spec.channels = resolved_channels;
  stream_ = SDL_CreateAudioStream(&spec, &spec);
  if (!stream_) return false;
#ifndef __OHOS__
  if (!SDL_SetAudioStreamGetCallback(
          stream_,
          [](void* user, SDL_AudioStream*, int missing, int) {
            static_cast<PeerAudioStream*>(user)->OnGet(missing);
          },
          this)) {
    SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
    return false;
  }
#endif
  if (!SDL_BindAudioStream(device, stream_)) {
    SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
    return false;
  }
  return true;
}

#ifndef __OHOS__
bool PeerAudioStream::PutStreamData(const char* data, int size) {
  if (size <= 0) return true;
  if (!fade_in_next_) {
    return SDL_PutAudioStreamData(stream_, data, size);
  }
  fade_in_next_ = false;
  const int sample_frame_bytes =
      output_channels_ * static_cast<int>(sizeof(int16_t));
  const int max_fade_bytes =
      static_cast<int>(kFadeInSamples) * sample_frame_bytes;
  const int capped = std::min(size, max_fade_bytes);
  const int fade_bytes = capped - (capped % sample_frame_bytes);
  if (fade_bytes <= 0) {
    return SDL_PutAudioStreamData(stream_, data, size);
  }
  std::array<int16_t, kFadeInSamples * kChannels> ramp{};
  std::memcpy(ramp.data(), data, static_cast<size_t>(fade_bytes));
  ApplyLinearFadeIn(ramp.data(),
                    static_cast<size_t>(fade_bytes) / sizeof(int16_t),
                    output_channels_);
  if (!SDL_PutAudioStreamData(stream_, ramp.data(), fade_bytes)) return false;
  if (size > fade_bytes) {
    return SDL_PutAudioStreamData(stream_, data + fade_bytes,
                                  size - fade_bytes);
  }
  return true;
}

bool PeerAudioStream::SubmitPending() {
  if (pending_bytes_ &&
      !PutStreamData(pending_.data(), static_cast<int>(pending_bytes_))) {
    return false;
  }
  pending_bytes_ = 0;
  priming_ = false;
  return true;
}

void PeerAudioStream::OnGet(int missing_bytes) {
  const int sample_frame_bytes =
      output_channels_ * static_cast<int>(sizeof(int16_t));
  if (priming_) {
    // The device keeps requesting audio even when an isolated short sound is
    // the last packet. Release it by deadline and drain the resampler's tail.
    if (pending_bytes_ &&
        std::chrono::steady_clock::now() - first_input_ >=
            std::chrono::milliseconds(current_prebuffer_ms_) &&
        SubmitPending()) {
      SDL_FlushAudioStream(stream_);
    }
  } else if (missing_bytes > sample_frame_bytes) {
    // The device actually requested unavailable PCM. An empty input queue
    // alone does not mean an underrun: SDL may already have fed the device.
    SDL_FlushAudioStream(stream_);
    if (std::abs(SDL_GetAudioStreamFrequencyRatio(stream_) - kNormalRatio) >
        1e-4f) {
      SDL_SetAudioStreamFrequencyRatio(stream_, kNormalRatio);
    }
    priming_ = true;
    fade_in_next_ = true;
    underrun_pending_ = true;
  }
}
#endif

bool PeerAudioStream::Push(const char* data, size_t size,
                           int64_t audio_captured_us, int64_t local_now_us,
                           const VideoTimingSnapshot* video_timing) {
#ifdef __APPLE__
  if (native_output_) {
    return PushNative(data, size, audio_captured_us, local_now_us, video_timing);
  }
#endif
#ifdef __OHOS__
  (void)audio_captured_us;
  (void)local_now_us;
  (void)video_timing;
  // The OHAudio backend owns its 40 ms prebuffer and 200 ms playback queue.
  constexpr size_t max_bytes = 200 * static_cast<size_t>(kBytesPerMs);
  size_t length = std::min(size, max_bytes);
  length -= length % static_cast<size_t>(kSampleFrameBytes);
  if (length == 0) return true;
  const char* src = data + (size - length);
  if (output_channels_ == 1) {
    const size_t frames = length / static_cast<size_t>(kSampleFrameBytes);
    mono_downmix_scratch_.resize(frames);
    DownmixStereoToMono(reinterpret_cast<const int16_t*>(src), frames,
                        mono_downmix_scratch_.data());
    return SDL_PutAudioStreamData(stream_, mono_downmix_scratch_.data(),
                                  static_cast<int>(frames * sizeof(int16_t)));
  }
  return SDL_PutAudioStreamData(stream_, src, static_cast<int>(length));
#else
  if (!stream_) return false;
  constexpr int max_bytes = kMaxQueuedMs * kBytesPerMs;
  int incoming_stereo =
      static_cast<int>(std::min<size_t>(size, static_cast<size_t>(max_bytes)));
  incoming_stereo -= incoming_stereo % kSampleFrameBytes;
  if (incoming_stereo <= 0) return true;
  data += size - static_cast<size_t>(incoming_stereo);

  const int scale_to_stereo = (output_channels_ == 1) ? kChannels : 1;
  const char* stream_data = data;
  int stream_incoming = incoming_stereo;
  if (output_channels_ == 1) {
    const size_t frames =
        static_cast<size_t>(incoming_stereo) / static_cast<size_t>(kSampleFrameBytes);
    mono_downmix_scratch_.resize(frames);
    DownmixStereoToMono(reinterpret_cast<const int16_t*>(data), frames,
                        mono_downmix_scratch_.data());
    stream_data = reinterpret_cast<const char*>(mono_downmix_scratch_.data());
    stream_incoming = static_cast<int>(frames * sizeof(int16_t));
  }

  if (!SDL_LockAudioStream(stream_)) return false;
  const auto steady_now = std::chrono::steady_clock::now();
  const int64_t steady_now_us = SteadyNowUs(steady_now);
  const bool underrun_detected = underrun_pending_;
  underrun_pending_ = false;
  prebuffer_.ObservePacket(steady_now_us, underrun_detected);
  current_prebuffer_ms_ = prebuffer_.TargetMs();
  const size_t target_prebuffer_bytes =
      std::min(static_cast<size_t>(prebuffer_.TargetBytes() / scale_to_stereo),
               pending_.size());

  int queued_stream = SDL_GetAudioStreamQueued(stream_);
  bool ok = queued_stream >= 0;
  PlayoutLatencySnapshot diag_snap{};

  const auto reset_queue_with_fade = [&](int retain_ms, const char* reason) {
    const int dropped_ms =
        ((queued_stream + static_cast<int>(pending_bytes_)) * scale_to_stereo) /
        kBytesPerMs;
    ok = SDL_ClearAudioStream(stream_);
    pending_bytes_ = 0;
    priming_ = true;
    fade_in_next_ = true;
    queued_stream = 0;
    const int retain_stereo = BacklogRetainBytes(incoming_stereo, retain_ms);
    const int retain_stream = retain_stereo / scale_to_stereo;
    if (retain_stream < stream_incoming) {
      stream_data += static_cast<size_t>(stream_incoming - retain_stream);
      stream_incoming = retain_stream;
      incoming_stereo = retain_stereo;
    }
    if (last_reset_log_ == std::chrono::steady_clock::time_point{} ||
        steady_now - last_reset_log_ >= std::chrono::seconds(2)) {
      last_reset_log_ = steady_now;
      (void)dropped_ms;
      (void)reason;
      LOG_WARN("PeerAudioStream {}: dropped={}ms retained={}ms limit={}ms prebuffer={}ms",
               reason, dropped_ms, incoming_stereo / kBytesPerMs, kMaxQueuedMs,
               current_prebuffer_ms_);
    }
  };

  if (ok && ExceedsBacklogLimit(queued_stream * scale_to_stereo,
                                pending_bytes_ * static_cast<size_t>(scale_to_stereo),
                                incoming_stereo)) {
    reset_queue_with_fade(current_prebuffer_ms_, "backlog reset");
  }

  if (ok) {
    const float current_ratio = SDL_GetAudioStreamFrequencyRatio(stream_);
    AvSyncController::Input sync_in{};
    sync_in.priming = priming_;
    sync_in.now_us = local_now_us;
    sync_in.audio_captured_us = audio_captured_us;
    sync_in.queued_us =
        static_cast<int64_t>(queued_stream + static_cast<int>(pending_bytes_)) *
        scale_to_stereo * 1000 / kBytesPerMs;
    sync_in.output_device_latency_us = sdl_output_latency_us_;
    if (video_timing) {
      sync_in.video = *video_timing;
    }
    sync_in.base_prebuffer_ms = current_prebuffer_ms_;
    sync_in.current_ratio = current_ratio;

    const auto decision = av_sync_.Evaluate(sync_in);
    diag_snap = playout_stats_.RecordAndTakeIfDue(
        steady_now, sync_in, decision, underrun_detected ? 1u : 0u);
    if (decision.request_fast_cut) {
      reset_queue_with_fade(decision.retain_ms, "av-sync lag reset");
    }
    if (ok) {
      const float target_ratio = decision.frequency_ratio;
      if (std::abs(current_ratio - target_ratio) > 1e-4f) {
        SDL_SetAudioStreamFrequencyRatio(stream_, target_ratio);
      }
      if (priming_ &&
          pending_bytes_ + static_cast<size_t>(stream_incoming) <
              target_prebuffer_bytes) {
        if (!pending_bytes_) first_input_ = steady_now;
        std::memcpy(pending_.data() + pending_bytes_, stream_data,
                    static_cast<size_t>(stream_incoming));
        pending_bytes_ += static_cast<size_t>(stream_incoming);
      } else {
        ok = (!priming_ || SubmitPending()) &&
             PutStreamData(stream_data, stream_incoming);
      }
    }
  }
  SDL_UnlockAudioStream(stream_);
  LogPlayoutLatency("sdl3", diag_snap);
  return ok;
#endif
}

}  // namespace crossdesk
