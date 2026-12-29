#ifndef CROSSDESK_GUI_RUNTIME_VIDEO_DECODE_HOT_PATH_H_
#define CROSSDESK_GUI_RUNTIME_VIDEO_DECODE_HOT_PATH_H_

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>

#include "rendering/video_latency.h"

namespace crossdesk {

struct AvSyncVideoTiming {
  int64_t effective_captured_us = 0;
  int64_t present_us = 0;
  bool valid = false;
};

// Computes the effective capture and presentation timestamps passed to
// SessionDeviceManager::ObserveVideoTiming from the latest cached latency
// snapshot without altering VideoLatencyStats measurement definitions.
inline AvSyncVideoTiming ComputeAvSyncVideoTiming(
    uint64_t captured_timestamp, int64_t local_now_us,
    const std::optional<VideoLatencyStats::Snapshot>& snap) noexcept {
  AvSyncVideoTiming out{};
  if (captured_timestamp == 0 || local_now_us <= 0) {
    return out;
  }
  int64_t present_delay_us = 0;
  if (snap && snap->HasPresentBreakdown()) {
    const double present_ms = snap->PresentMedianMs();
    if (std::isfinite(present_ms) && present_ms > 0.0) {
      present_delay_us = std::clamp<int64_t>(
          static_cast<int64_t>(std::llround(present_ms * 1000.0)), 0, 120'000);
    }
  }
  const int64_t present_us = local_now_us + present_delay_us;
  int64_t effective_captured_us = 0;
  if (snap && snap->samples > 0 && std::isfinite(snap->MedianE2eMs()) &&
      snap->MedianE2eMs() > 0.0) {
    const int64_t median_e2e_us =
        static_cast<int64_t>(std::llround(snap->MedianE2eMs() * 1000.0));
    if (median_e2e_us > 0 && present_us > median_e2e_us) {
      effective_captured_us = present_us - median_e2e_us;
    }
  } else {
    const int64_t raw_captured_us = static_cast<int64_t>(captured_timestamp);
    const int64_t raw_e2e_us = present_us - raw_captured_us;
    constexpr int64_t kMaxRawVideoSpikeUs = 80'000;
    if (raw_e2e_us > 0 && raw_e2e_us <= kMaxRawVideoSpikeUs) {
      effective_captured_us = raw_captured_us;
    }
  }
  if (effective_captured_us > 0 && present_us > effective_captured_us) {
    out.effective_captured_us = effective_captured_us;
    out.present_us = present_us;
    out.valid = true;
  }
  return out;
}

// Caches VideoLatencyStats::Get(now) for AV-sync estimation on the decode
// callback hot path, refreshing at most once per ~150 ms instead of acquiring
// VideoLatencyStats::mutex_ and running 3x std::sort on every decoded frame.
class VideoAvSyncLatencyCache {
 public:
  using Clock = VideoLatencyFrame::Clock;
  static constexpr auto kDefaultRefreshInterval =
      std::chrono::milliseconds(150);

  explicit VideoAvSyncLatencyCache(
      Clock::duration refresh_interval = kDefaultRefreshInterval)
      : refresh_interval_(refresh_interval) {}

  template <typename StatsLike>
  std::optional<VideoLatencyStats::Snapshot> Get(StatsLike& stats,
                                                 Clock::time_point now) {
    {
      std::lock_guard lock(mutex_);
      if (has_refreshed_ && now >= last_refresh_ &&
          (now - last_refresh_) < refresh_interval_) {
        return cached_;
      }
    }
    // Never hold cache mutex across stats.Get(now) to prevent lock nesting.
    auto fresh = stats.Get(now);
    std::lock_guard lock(mutex_);
    if (!has_refreshed_ || now >= last_refresh_) {
      cached_ = fresh;
      last_refresh_ = now;
      has_refreshed_ = true;
    }
    return cached_;
  }

  void Reset() {
    std::lock_guard lock(mutex_);
    cached_.reset();
    last_refresh_ = {};
    has_refreshed_ = false;
  }

 private:
  Clock::duration refresh_interval_;
  std::mutex mutex_;
  std::optional<VideoLatencyStats::Snapshot> cached_;
  Clock::time_point last_refresh_{};
  bool has_refreshed_ = false;
};

// Lock-free throttle for synchronous GPU->CPU gallery preview thumbnail
// conversion when the main interactive stream window is open. Wall-only
// previews (!stream_window_open) remain unthrottled at their negotiated rate.
class GalleryPreviewThrottle {
 public:
  using Clock = VideoLatencyFrame::Clock;
  static constexpr auto kDefaultStreamingInterval =
      std::chrono::milliseconds(150);

  explicit GalleryPreviewThrottle(
      Clock::duration streaming_interval = kDefaultStreamingInterval) noexcept
      : streaming_interval_ns_(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                streaming_interval)
                .count()) {}

  bool ShouldConvert(bool stream_window_open,
                     Clock::time_point now) const noexcept {
    if (!stream_window_open) {
      return true;
    }
    const int64_t last_ns = last_convert_ns_.load(std::memory_order_acquire);
    if (last_ns == kUnsetNs) {
      return true;
    }
    const int64_t now_ns = ToNanos(now);
    return now_ns < last_ns || (now_ns - last_ns) >= streaming_interval_ns_;
  }

  void MarkConverted(Clock::time_point now) noexcept {
    last_convert_ns_.store(ToNanos(now), std::memory_order_release);
  }

  void Reset() noexcept {
    last_convert_ns_.store(kUnsetNs, std::memory_order_release);
  }

 private:
  static constexpr int64_t kUnsetNs = (std::numeric_limits<int64_t>::min)();

  static int64_t ToNanos(Clock::time_point tp) noexcept {
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           tp.time_since_epoch())
                           .count();
    return ns == kUnsetNs ? (kUnsetNs + 1) : ns;
  }

  int64_t streaming_interval_ns_;
  std::atomic<int64_t> last_convert_ns_{kUnsetNs};
};

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_RUNTIME_VIDEO_DECODE_HOT_PATH_H_
