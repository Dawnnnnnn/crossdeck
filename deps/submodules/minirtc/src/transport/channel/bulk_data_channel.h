/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _BULK_DATA_CHANNEL_H_
#define _BULK_DATA_CHANNEL_H_

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string_view>

namespace minirtc {

inline bool IsBulkDataChannel(std::string_view name) {
  return name == "file" || name == "clipboard_files" || name == "tunnel";
}

inline constexpr unsigned kBulkWindowSegments = 4096;
inline constexpr unsigned kInitialBulkBytesPerSecond = 256 * 1024;
inline constexpr unsigned kSoftYieldMinBulkBytesPerSecond = 128 * 1024;

struct BulkRateControlState {
  unsigned rate = kInitialBulkBytesPerSecond;
  bool startup = true;
  unsigned clean_windows = 0;
};

// Pure KCP bulk delivery rate update policy used by DataChannelSend.
// Relaxes low-RTT margin to [15, 25] ms, avoids dragging bulk_rate down while
// BulkPacer is externally yielding/pausing to protect video, and accelerates
// recovery ramp to 118% after consecutive clean uncongested windows.
inline void UpdateBulkDeliveryRate(BulkRateControlState& state, int32_t rtt_ms,
                                   int32_t baseline_rtt_ms,
                                   uint64_t measured_rate_bps,
                                   bool has_queued_data,
                                   bool externally_throttled) {
  constexpr uint64_t kMinBulkRate = 64ULL * 1024;
  constexpr uint64_t kMaxBulkRate = 512ULL * 1024 * 1024;
  const int32_t margin = std::clamp<int32_t>(baseline_rtt_ms / 3, 15, 25);
  if (rtt_ms > baseline_rtt_ms + margin) {
    state.clean_windows = 0;
    if (!externally_throttled) {
      // Leave room for interactive traffic and use smaller probes after a cut.
      state.startup = false;
      state.rate = static_cast<unsigned>(std::clamp<uint64_t>(
          measured_rate_bps * 85 / 100, kMinBulkRate, state.rate));
    }
  } else if (!externally_throttled && has_queued_data) {
    if (state.clean_windows < 100) ++state.clean_windows;
    // Grow only on demonstrated delivery. After 3 consecutive clean windows,
    // recover promptly (+18%) instead of stalling at +6% per sample.
    const unsigned gain =
        state.startup ? (rtt_ms < 10 ? 150u : 130u)
                      : (state.clean_windows >= 3 ? 118u : 106u);
    const uint64_t base = (std::min<uint64_t>)(state.rate, measured_rate_bps);
    const uint64_t target = base * gain / 100;
    state.rate = static_cast<unsigned>(
        std::clamp<uint64_t>(target, state.rate, kMaxBulkRate));
  } else if (externally_throttled) {
    state.clean_windows = 0;
  }
}

// Each KCP sender still estimates its own delivery rate. A single bucket
// bounds the sum of new segments and repairs leaving this connection.
class BulkPacer {
 public:
  using Clock = std::chrono::steady_clock;
  struct Share {
    unsigned bytes_per_second;
    size_t overhead;
    bool pause_new;
  };

  // Inputs are wire bitrates. Lend unused video capacity to files without
  // subtracting borrowed bandwidth from the next encoder allocation.
  // Tiered yielding:
  // - Hard pause (pause_new=true, 8 KiB/s) ONLY on severe queue (>= 80 ms) or
  //   hard transport congestion (!media_transport_ready_ || is_congested_).
  // - Mild yield (25%-50% of spare with >= 128 KiB/s floor bounded by link
  //   capacity, pause_new=false) on mild queue (50-79 ms) or transient overuse.
  int64_t Allocate(int64_t target_bps, int64_t audio_bps, int64_t control_bps,
                   int64_t video_bps, bool idle, int64_t queue_ms,
                   bool hard_pressure, size_t overhead,
                   Clock::time_point now = Clock::now(),
                   bool soft_overuse = false) {
    const bool hard_pause = queue_ms >= 80 || hard_pressure;
    const bool mild_yield = !hard_pause && (queue_ms >= 50 || soft_overuse);
    const int64_t priority_bps = audio_bps + control_bps;
    const int64_t available = (std::max<int64_t>)(0, target_bps - priority_bps);
    // Steady Opus/RED traffic is independent of video GCC. Let KCP probe
    // on delivery and RTT only when control traffic is quiet and at least
    // half the estimated path remains available after priority traffic.
    const bool allow_probe = !hard_pause && !mild_yield && idle &&
                             queue_ms == 0 && control_bps < 32000 &&
                             priority_bps <= target_bps / 2;
    // Reserve a small progress rate only while a file is backlogged. When
    // screen updates stop, GCC may be application-limited for many seconds.
    const int64_t floor = (std::min<int64_t>)(available, kMinRate * 8);
    const int64_t spare = (std::max)(floor, available - video_bps);
    constexpr unsigned kMaxRate = 512u * 1024 * 1024;
    unsigned rate = kMinRate;
    if (hard_pause) {
      rate = kMinRate;
    } else if (allow_probe) {
      rate = kMaxRate;
    } else if (mild_yield) {
      const bool both_mild = queue_ms >= 50 && soft_overuse;
      const int64_t divisor = both_mild ? 32 : 16;  // 25% or 50% of spare/8
      const int64_t yielded = spare / divisor;
      const int64_t bounded_floor = (std::min<int64_t>)(
          available / 8,
          static_cast<int64_t>(kSoftYieldMinBulkBytesPerSecond));
      rate = static_cast<unsigned>((std::min<int64_t>)(
          kMaxRate,
          (std::max<int64_t>)({static_cast<int64_t>(kMinRate), bounded_floor,
                               yielded})));
    } else {
      rate = static_cast<unsigned>(
          (std::min<int64_t>)(kMaxRate, spare / (queue_ms >= 20 ? 16 : 8)));
    }
    SetBudget(rate, hard_pause, overhead, now, mild_yield);
    std::lock_guard lock(mutex_);
    return !hard_pause && has_demand_ &&
                   now - last_demand_ < std::chrono::milliseconds(250)
               ? floor
               : 0;
  }

  void OnDelivery(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    has_delivery_ = true;
    last_delivery_ = now;
  }

  void SetBudget(unsigned bytes_per_second, bool pause_new, size_t overhead,
                 Clock::time_point now = Clock::now(),
                 bool externally_yielding = false) {
    std::lock_guard lock(mutex_);
    Refill(now);
    overhead_ = overhead;
    pause_new_ = pause_new;
    externally_yielding_ = pause_new || externally_yielding;
    // Cut immediately. Start cold after idle and ramp once per time interval,
    // independently of the number of channels and the CCFB reporting rate.
    if (!has_demand_ || now - last_demand_ >= std::chrono::seconds(1)) {
      rate_ = kInitialBulkBytesPerSecond;
      last_growth_ = now;
    } else if (now - last_growth_ >= std::chrono::milliseconds(25)) {
      rate_ += rate_ / 2;
      last_growth_ = now;
    }
    // Multiple newly opened channels cannot multiply the cold-start rate
    // before we have evidence of delivery on this path.
    if (!has_delivery_ || now - last_delivery_ >= std::chrono::seconds(1)) {
      rate_ = (std::min)(rate_, kInitialBulkBytesPerSecond);
    }
    rate_ = std::clamp(rate_, kMinRate, (std::max)(kMinRate, bytes_per_second));
    tokens_ = (std::min)(tokens_, Capacity());
  }

  bool HasRecentDemand(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    return has_demand_ && now - last_demand_ < std::chrono::milliseconds(500);
  }

  bool IsThrottling(uint32_t ssrc, unsigned delivery_rate,
                    Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    (void)ssrc;
    if (pause_new_ || externally_yielding_) return true;
    unsigned active_count = 0;
    for (const auto& [_, seen_at] : active_) {
      if (now - seen_at < std::chrono::milliseconds(100)) ++active_count;
    }
    const unsigned share = rate_ / (std::max)(1u, active_count);
    return share < delivery_rate;
  }

  Share GetShare(uint32_t ssrc, unsigned delivery_rate, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    has_demand_ = true;
    last_demand_ = now;
    active_[ssrc] = now;
    for (auto it = active_.begin(); it != active_.end();) {
      if (now - it->second >= std::chrono::milliseconds(100))
        it = active_.erase(it);
      else
        ++it;
    }
    const unsigned share = rate_ / static_cast<unsigned>(active_.size());
    return {(std::min)(delivery_rate, share), overhead_, pause_new_};
  }

  // Return the wait until sufficient credit is available. Do not reserve
  // future credit: a sudden cut must also apply to already queued repairs.
  std::chrono::microseconds Spend(size_t bytes, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    Refill(now);
    if (tokens_ >= bytes) {
      tokens_ -= bytes;
      return std::chrono::microseconds::zero();
    }
    return std::chrono::microseconds(
        1 + static_cast<int64_t>((bytes - tokens_) * 1000000 / rate_));
  }

 private:
  static constexpr unsigned kMinRate = 8192;  // Drain repairs even during a pause.
  double Capacity() const { return (std::max)(1500u, rate_ / 500); }
  void Refill(Clock::time_point now) {
    if (now <= last_refill_) return;
    tokens_ = (std::min)(Capacity(), tokens_ +
        std::chrono::duration<double>(now - last_refill_).count() * rate_);
    last_refill_ = now;
  }

  std::mutex mutex_;
  unsigned rate_ = kInitialBulkBytesPerSecond;
  size_t overhead_ = 28;
  bool pause_new_ = false;
  bool externally_yielding_ = false;
  bool has_demand_ = false;
  bool has_delivery_ = false;
  double tokens_ = 1500;
  Clock::time_point last_refill_ = Clock::now();
  Clock::time_point last_growth_ = last_refill_;
  Clock::time_point last_demand_{}, last_delivery_{};
  std::map<uint32_t, Clock::time_point> active_;
};

}  // namespace minirtc

#endif
