#include "peer_audio_stream.h"

#include <SDL3/SDL_audio.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "rd_log.h"

namespace crossdesk {

PeerAudioStream::~PeerAudioStream() {
  // SDL waits for an in-flight get callback before destroying a bound stream.
  if (stream_) SDL_DestroyAudioStream(stream_);
}

bool PeerAudioStream::Open(uint32_t device) {
  SDL_AudioSpec spec{};
  spec.freq = kSampleRate;
  spec.format = SDL_AUDIO_S16;
  spec.channels = 1;
  stream_ = SDL_CreateAudioStream(&spec, &spec);
  if (!stream_) return false;
#ifndef __OHOS__
  if (!SDL_SetAudioStreamGetCallback(stream_, [](void* user, SDL_AudioStream*, int missing, int) {
        static_cast<PeerAudioStream*>(user)->OnGet(missing);
      }, this)) return false;
#endif
  return SDL_BindAudioStream(device, stream_);
}

#ifndef __OHOS__
bool PeerAudioStream::PutStreamData(const char* data, int size) {
  if (size <= 0) return true;
  if (!fade_in_next_) {
    return SDL_PutAudioStreamData(stream_, data, size);
  }
  fade_in_next_ = false;
  constexpr int kFadeBytes = static_cast<int>(kFadeInSamples * sizeof(int16_t));
  const int fade_bytes = std::min(size, kFadeBytes) & ~static_cast<int>(sizeof(int16_t) - 1);
  if (fade_bytes <= 0) {
    return SDL_PutAudioStreamData(stream_, data, size);
  }
  std::array<int16_t, kFadeInSamples> ramp{};
  std::memcpy(ramp.data(), data, static_cast<size_t>(fade_bytes));
  ApplyLinearFadeIn(ramp.data(), static_cast<size_t>(fade_bytes) / sizeof(int16_t));
  if (!SDL_PutAudioStreamData(stream_, ramp.data(), fade_bytes)) return false;
  if (size > fade_bytes) {
    return SDL_PutAudioStreamData(stream_, data + fade_bytes, size - fade_bytes);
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
  if (priming_) {
    // The device keeps requesting audio even when an isolated short sound is
    // the last packet. Release it by deadline and drain the resampler's tail.
    if (pending_bytes_ && std::chrono::steady_clock::now() - first_input_ >= kPrebuffer &&
        SubmitPending()) {
      SDL_FlushAudioStream(stream_);
    }
  } else if (missing_bytes > static_cast<int>(sizeof(int16_t))) {
    // The device actually requested unavailable PCM. An empty input queue
    // alone does not mean an underrun: SDL may already have fed the device.
    SDL_FlushAudioStream(stream_);
    if (std::abs(SDL_GetAudioStreamFrequencyRatio(stream_) - kNormalRatio) > 1e-4f) {
      SDL_SetAudioStreamFrequencyRatio(stream_, kNormalRatio);
    }
    priming_ = true;
  }
}
#endif

bool PeerAudioStream::Push(const char* data, size_t size) {
#ifdef __OHOS__
  // The OHAudio backend owns its 40 ms prebuffer and 200 ms playback queue.
  constexpr size_t max_bytes = 200 * 48 * sizeof(int16_t);
  const size_t length = std::min(size, max_bytes);
  return SDL_PutAudioStreamData(stream_, data + (size - length), static_cast<int>(length));
#else
  constexpr int max_bytes = kMaxQueuedMs * kBytesPerMs;
  int incoming = static_cast<int>(std::min<size_t>(size, static_cast<size_t>(max_bytes)));
  incoming -= incoming % static_cast<int>(sizeof(int16_t));
  data += size - static_cast<size_t>(incoming);

  if (!SDL_LockAudioStream(stream_)) return false;
  int queued = SDL_GetAudioStreamQueued(stream_);
  bool ok = queued >= 0;
  if (ok && ExceedsBacklogLimit(queued, pending_bytes_, incoming)) {
    const int dropped_ms = (queued + static_cast<int>(pending_bytes_)) / kBytesPerMs;
    ok = SDL_ClearAudioStream(stream_);
    pending_bytes_ = 0;
    priming_ = true;
    fade_in_next_ = true;
    queued = 0;
    // Keep only the newest prebuffer slice after a backlog cut so latency
    // immediately returns to the low-latency floor with a smooth 2 ms ramp.
    const int retain = BacklogRetainBytes(incoming);
    if (retain < incoming) {
      data += static_cast<size_t>(incoming - retain);
      incoming = retain;
    }
    const auto now = std::chrono::steady_clock::now();
    if (last_reset_log_ == std::chrono::steady_clock::time_point{} ||
        now - last_reset_log_ >= std::chrono::seconds(2)) {
      last_reset_log_ = now;
      (void)dropped_ms;
      LOG_WARN("PeerAudioStream backlog reset: dropped={}ms retained={}ms limit={}ms",
               dropped_ms, incoming / kBytesPerMs, kMaxQueuedMs);
    }
  }

  if (ok) {
    const float current_ratio = SDL_GetAudioStreamFrequencyRatio(stream_);
    const float target_ratio = ComputeFrequencyRatio(priming_, queued, current_ratio);
    if (std::abs(current_ratio - target_ratio) > 1e-4f) {
      SDL_SetAudioStreamFrequencyRatio(stream_, target_ratio);
    }
    if (priming_ && pending_bytes_ + static_cast<size_t>(incoming) < pending_.size()) {
      if (!pending_bytes_) first_input_ = std::chrono::steady_clock::now();
      std::memcpy(pending_.data() + pending_bytes_, data, static_cast<size_t>(incoming));
      pending_bytes_ += static_cast<size_t>(incoming);
    } else {
      ok = (!priming_ || SubmitPending()) && PutStreamData(data, incoming);
    }
  }
  SDL_UnlockAudioStream(stream_);
  return ok;
#endif
}

}  // namespace crossdesk
