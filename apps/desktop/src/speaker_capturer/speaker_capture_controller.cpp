#include "speaker_capture_controller.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#include "rd_log.h"

namespace crossdesk {
namespace {

constexpr size_t kMonoFrameBytes = SpeakerCaptureController::kMonoFrameBytes;
constexpr size_t kStereoFrameBytes = SpeakerCaptureController::kStereoFrameBytes;
constexpr size_t kMaxFrameBytes = kStereoFrameBytes;
constexpr size_t kQueueMaxFrames = 8u;  // 80 ms bounded capture ring.

constexpr size_t DefaultPlatformFrameBytes() {
#if defined(_WIN32) || defined(__APPLE__) || \
    (defined(__linux__) && !defined(__OHOS__))
  // Windows, macOS, and desktop Linux capture 48 kHz 2ch stereo (1920 B/10 ms).
  return kStereoFrameBytes;
#else
  return kMonoFrameBytes;
#endif
}

size_t ResolveFrameBytes(const char* label, uint8_t configured_channels) {
  if (label != nullptr && label[0] != '\0') {
    const std::string_view tag(label);
    if (tag == "audio_stereo" || tag == "audio_2ch") {
      return kStereoFrameBytes;
    }
    if (tag == "audio_mono" || tag == "audio_1ch") {
      return kMonoFrameBytes;
    }
  }
  if (configured_channels == 1u) return kMonoFrameBytes;
  if (configured_channels == 2u) return kStereoFrameBytes;
  return DefaultPlatformFrameBytes();
}

class CaptureQueue {
 public:
  explicit CaptureQueue(size_t frame_bytes = DefaultPlatformFrameBytes())
      : frame_bytes_(SanitizeFrameBytes(frame_bytes)) {}

  void SetFrameBytes(size_t frame_bytes) {
    const size_t sanitized = SanitizeFrameBytes(frame_bytes);
    if (frame_bytes_ != sanitized) {
      frame_bytes_ = sanitized;
      Clear();
    }
  }

  size_t FrameBytes() const { return frame_bytes_; }

  bool Push(const unsigned char* data, size_t size) {
    // Keep the most recent 80 ms (8 x frame_bytes_) if delivery stalls. The
    // producer never waits for space, and a large native callback takes bounded
    // copy time.
    const size_t capacity = ActiveCapacity();
    const bool overflow = size > (capacity - queued_);
    size_t count = std::min(size, capacity);
    // Preserve sample-frame alignment (2 B mono, 4 B stereo) on overflow trim.
    const size_t sample_align = (frame_bytes_ == kStereoFrameBytes)
                                    ? (2u * sizeof(int16_t))
                                    : sizeof(int16_t);
    size_t drop = size - count;
    const size_t rem = drop % sample_align;
    if (rem != 0u && count >= (sample_align - rem)) {
      drop += (sample_align - rem);
      count = size - drop;
    }
    data += drop;

    if (overflow && queued_ + count > capacity) {
      const size_t excess = (queued_ + count) - capacity;
      const size_t aligned_excess =
          ((excess + sample_align - 1u) / sample_align) * sample_align;
      queued_ = (aligned_excess >= queued_) ? 0u : (queued_ - aligned_excess);
    }

    const size_t first = std::min(count, capacity - write_);
    std::memcpy(bytes_.data() + write_, data, first);
    std::memcpy(bytes_.data(), data + first, count - first);
    write_ = (write_ + count) % capacity;
    queued_ = std::min(capacity, queued_ + count);
    return overflow;
  }

  bool HasFrame() const { return queued_ >= frame_bytes_; }
  size_t QueuedBytes() const { return queued_; }

  size_t Pop(std::array<unsigned char, kMaxFrameBytes>& frame) {
    const size_t frame_size = frame_bytes_;
    const size_t capacity = ActiveCapacity();
    const size_t read = (write_ + capacity - queued_) % capacity;
    const size_t first = std::min(frame_size, capacity - read);
    std::memcpy(frame.data(), bytes_.data() + read, first);
    std::memcpy(frame.data() + first, bytes_.data(), frame_size - first);
    queued_ -= frame_size;
    return frame_size;
  }

  void Clear() {
    write_ = 0;
    queued_ = 0;
  }

 private:
  static size_t SanitizeFrameBytes(size_t frame_bytes) {
    return (frame_bytes == kStereoFrameBytes) ? kStereoFrameBytes
                                              : kMonoFrameBytes;
  }

  size_t ActiveCapacity() const { return kQueueMaxFrames * frame_bytes_; }

  std::array<unsigned char, kQueueMaxFrames * kMaxFrameBytes> bytes_{};
  size_t frame_bytes_ = DefaultPlatformFrameBytes();
  size_t write_ = 0;
  size_t queued_ = 0;
};

struct QueueDiagSnapshot {
  uint64_t delivered = 0;
  double queued_max_ms = 0.0;
  uint64_t overflow_drops = 0;
  size_t frame_bytes = DefaultPlatformFrameBytes();
};
}  // namespace

struct SpeakerCaptureController::State {
  Factory factory;
  RetryPolicy policy;
  std::mutex mutex;
  std::condition_variable wake;
  bool enabled = false;
  std::function<bool()> needed;
  bool shutdown = false;
  Options options;
  bool muted_capture_in_flight = false;
  std::atomic<bool> mute_failed{false};
  uint64_t generation = 0;
  std::atomic<bool> running{false};

  CaptureQueue queue;
  SpeakerCapturer::speaker_data_cb callback;
  std::condition_variable delivery_idle;
  uint64_t delivering_attempt = 0;
  uint64_t callback_attempt = 0;
  std::chrono::steady_clock::time_point queue_diag_window_start{};
  uint64_t queue_diag_delivered = 0;
  size_t queue_diag_queued_max_bytes = 0;
  uint64_t queue_diag_overflow_drops = 0;

  void ResetQueueDiag(std::chrono::steady_clock::time_point now) {
    queue_diag_window_start = now;
    queue_diag_delivered = 0;
    queue_diag_queued_max_bytes = 0;
    queue_diag_overflow_drops = 0;
  }

  QueueDiagSnapshot TakeQueueDiagIfDue(
      std::chrono::steady_clock::time_point now) {
    QueueDiagSnapshot snap{};
    if (queue_diag_window_start == std::chrono::steady_clock::time_point{}) {
      queue_diag_window_start = now;
      return snap;
    }
    if (now < queue_diag_window_start ||
        now - queue_diag_window_start < std::chrono::seconds(5)) {
      return snap;
    }
    snap.delivered = queue_diag_delivered;
    snap.frame_bytes = queue.FrameBytes();
    snap.queued_max_ms =
        static_cast<double>(queue_diag_queued_max_bytes) /
        (static_cast<double>(snap.frame_bytes) / 10.0);
    snap.overflow_drops = queue_diag_overflow_drops;
    ResetQueueDiag(now);
    return snap;
  }

  static void LogQueueDiag(const QueueDiagSnapshot& snap) {
    if (snap.delivered == 0) return;
    LOG_INFO(
        "Audio capture queue: delivered={} frame_bytes={} queued_max_ms={:.1f} "
        "overflow_drops={}",
        snap.delivered, snap.frame_bytes, snap.queued_max_ms,
        snap.overflow_drops);
  }

  void StopIfIdle() {
    if (!enabled || !needed || needed()) return;
    enabled = false;
    running = false;
    mute_failed = false;
    ++generation;
    wake.notify_one();
  }

  void DeliverFrame(std::unique_lock<std::mutex>& lock) {
    std::array<unsigned char, kMaxFrameBytes> frame{};
    const size_t frame_size = queue.Pop(frame);
    if (!callback) return;
    ++queue_diag_delivered;
    const auto diag = TakeQueueDiagIfDue(std::chrono::steady_clock::now());
    delivering_attempt = callback_attempt;
    lock.unlock();
    LogQueueDiag(diag);
    callback(frame.data(), frame_size, "audio");
    lock.lock();
    delivering_attempt = 0;
    delivery_idle.notify_all();
  }
};

SpeakerCaptureController::SpeakerCaptureController(
    Factory factory, SpeakerCapturer::speaker_data_cb cb)
    : SpeakerCaptureController(std::move(factory), std::move(cb),
                               RetryPolicy{}) {}

SpeakerCaptureController::SpeakerCaptureController(
    Factory factory, SpeakerCapturer::speaker_data_cb cb, RetryPolicy policy)
    : state_(std::make_shared<State>()) {
  state_->factory = std::move(factory);
  state_->callback = std::move(cb);
  policy.max_attempts = std::max(1u, policy.max_attempts);
  state_->policy = policy;
  // The worker owns only shared state, never this/controller/GUI. Even a
  // driver stuck inside a native API cannot block shutdown or outlive an
  // unguarded callback target. There is at most one worker per controller.
  std::thread([state = state_] { Run(state); }).detach();
}

SpeakerCaptureController::~SpeakerCaptureController() { Shutdown(); }

void SpeakerCaptureController::SetEnabled(bool enabled, std::function<bool()> needed) {
  std::unique_lock lock(state_->mutex);
  if (!state_->shutdown) state_->needed = std::move(needed);
  if (!state_->shutdown && state_->enabled != enabled) {
    state_->enabled = enabled;
    state_->mute_failed = false;
    ++state_->generation;
    if (!enabled) state_->running = false;
    state_->wake.notify_one();
  }
  if (!enabled && state_->delivering_attempt) {
    const auto revoked = state_->delivering_attempt;
    state_->delivery_idle.wait(lock, [&] { return state_->delivering_attempt != revoked; });
  }
}

void SpeakerCaptureController::StopIfIdle() {
  std::lock_guard lock(state_->mutex);
  state_->StopIfIdle();
}

void SpeakerCaptureController::SetOptions(Options options) {
  std::lock_guard lock(state_->mutex);
  if (state_->shutdown ||
      (state_->options.mute_local_output == options.mute_local_output &&
       state_->options.capture_all_outputs == options.capture_all_outputs &&
       state_->options.channels == options.channels)) return;
  // Changing the capture scope must also invalidate queued and late audio.
  state_->options = options;
  state_->mute_failed = false;
  ++state_->generation;
  state_->wake.notify_all();
}

bool SpeakerCaptureController::IsRunning() const { return state_->running; }

bool SpeakerCaptureController::TakeMuteFailure() {
  return state_->mute_failed.exchange(false);
}

void SpeakerCaptureController::Shutdown() {
  std::unique_lock lock(state_->mutex);
  state_->shutdown = true;
  state_->enabled = false;
  state_->running = false;
  state_->delivery_idle.wait(lock, [&] { return !state_->delivering_attempt; });
  state_->callback = nullptr;
  state_->wake.notify_all();
  // Allow the native worker to restore the user's output before process exit.
  if (!state_->wake.wait_for(lock, std::chrono::seconds(5),
                             [&] { return !state_->muted_capture_in_flight; }))
    LOG_WARN("Timed out restoring local audio output");
}

void SpeakerCaptureController::Run(const std::shared_ptr<State>& state) {
  uint64_t callback_attempt = 0;
  std::unique_lock<std::mutex> lock(state->mutex);
  while (!state->shutdown) {
    state->wake.wait(lock, [&] { return state->shutdown || state->enabled; });
    if (state->shutdown) break;
    const uint64_t generation = state->generation;
    const auto cancelled = [&] {
      if (state->generation == generation) state->StopIfIdle();
      return state->shutdown || !state->enabled || state->generation != generation;
    };

    for (unsigned attempt = 1; !cancelled(); ++attempt) {
      const uint64_t current_attempt = ++callback_attempt;
      state->callback_attempt = current_attempt;
      const auto options = state->options;
      state->queue.SetFrameBytes(ResolveFrameBytes(nullptr, options.channels));
      state->muted_capture_in_flight = options.mute_local_output;
      lock.unlock();
      auto capturer = state->factory();
      std::weak_ptr<State> weak = state;
      const uint8_t configured_channels = options.channels;
      auto callback = [weak, generation, current_attempt, configured_channels](
                          unsigned char* data, size_t size, const char* label) {
        if (!data || !size || size % sizeof(int16_t)) return;
        const size_t frame_bytes =
            ResolveFrameBytes(label, configured_channels);
        if (frame_bytes == kStereoFrameBytes &&
            (size % (2u * sizeof(int16_t))) != 0u) {
          return;
        }
        if (auto current = weak.lock()) {
          std::lock_guard lock(current->mutex);
          if (current->shutdown || current->generation != generation ||
              current->callback_attempt != current_attempt) return;
          current->queue.SetFrameBytes(frame_bytes);
          const bool had_frame = current->queue.HasFrame();
          if (current->queue.Push(data, size)) {
            ++current->queue_diag_overflow_drops;
          }
          current->queue_diag_queued_max_bytes = std::max(
              current->queue_diag_queued_max_bytes,
              current->queue.QueuedBytes());
          if (!had_frame && current->queue.HasFrame()) current->wake.notify_one();
        }
      };
      if (capturer) {
        capturer->SetMuteLocalOutput(options.mute_local_output);
        capturer->SetCaptureAllOutputs(options.capture_all_outputs);
      }
      const bool initialized = capturer && capturer->Init(callback) == 0;
      lock.lock();
      const bool should_start = initialized && !cancelled();
      lock.unlock();
      const bool started = should_start && capturer->Start() == 0;
      lock.lock();
      if (started && !cancelled()) {
        state->running = true;
        const auto started_at = std::chrono::steady_clock::now();
        state->ResetQueueDiag(started_at);
        LOG_INFO("System audio capture started (attempt {}, mute local output: {})",
                 attempt, options.mute_local_output);
        const auto stable_after = started_at + state->policy.initial_delay;
        auto next_health_check = started_at + state->policy.health_interval;
        while (!cancelled()) {
          state->wake.wait_until(lock, next_health_check, [&] {
            return cancelled() || state->queue.HasFrame();
          });
          if (cancelled()) break;
          const auto now = std::chrono::steady_clock::now();
          if (now >= next_health_check) {
            const auto diag = state->TakeQueueDiagIfDue(now);
            lock.unlock();
            State::LogQueueDiag(diag);
            const bool healthy = capturer->RefreshCapture();
            lock.lock();
            if (!healthy) {
              LOG_WARN("System audio capture stopped unexpectedly");
              break;
            }
            if (now >= stable_after) attempt = 1;
            next_health_check = now + state->policy.health_interval;
            if (cancelled()) break;
          }
          if (state->queue.HasFrame()) state->DeliverFrame(lock);
        }
      }
      state->callback_attempt = 0;
      state->queue.Clear();
      state->ResetQueueDiag({});
      state->running = false;
      lock.unlock();
      // Recreate on every attempt/reconnection to discard stale displays,
      // PulseAudio sources and invalidated WASAPI devices.
      if (capturer) capturer->Destroy();
      capturer.reset();
      lock.lock();
      state->muted_capture_in_flight = false;
      state->wake.notify_all();
      if (cancelled()) break;
      if (attempt >= state->policy.max_attempts) {
        LOG_ERROR(
            "System audio capture disabled after {} attempts; toggle audio "
            "or reconnect to retry",
            attempt);
        state->mute_failed = options.mute_local_output;
        state->wake.wait(lock, cancelled);
        break;
      }
      const auto delay =
          state->policy.initial_delay * (1u << std::min(attempt - 1, 5u));
      LOG_WARN("System audio capture failed (attempt {}); retry in {} ms",
               attempt, delay.count());
      state->wake.wait_for(lock, delay, cancelled);
    }
  }
}

}  // namespace crossdesk
