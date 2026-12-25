/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _STREAM_LIVENESS_H_
#define _STREAM_LIVENESS_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>

#include "minirtc.h"

namespace crossdesk::gui_detail {

class StreamLiveness {
 public:
  using Clock = std::chrono::steady_clock;
  enum class State { Active, Waiting, TimedOut };

  // MiniRTC reports once per second even after a silent shutdown. Only
  // inbound bytes or a fresh RTT sample (including zero) prove a response.
  void Observe(const MiniRtcNetTrafficStats& report) {
    if (report.total_inbound_stats.bitrate ||
        (report.rtt_ms >= 0 && report.rtt_ms <= 2000))
      Received();
  }

  void Received() { received_.store(true, std::memory_order_relaxed); }

  void Reset(Clock::time_point now) {
    received_.store(false, std::memory_order_relaxed);
    last_response_ = now;
    last_poll_ = now;
  }

  int SilenceSeconds(Clock::time_point now) const {
    if (last_response_ == Clock::time_point{} || now <= last_response_) {
      return 0;
    }
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::seconds>(now - last_response_)
            .count());
  }

  // Only the UI thread advances the timer. Give the peer a fresh interval
  // after local sleep or a long event-loop pause.
  State Poll(bool connected, Clock::time_point now) {
    using namespace std::chrono_literals;
    const bool received = received_.exchange(false, std::memory_order_relaxed);
    if (!connected || received || now - last_poll_ >= 3s)
      last_response_ = now;
    last_poll_ = now;
    const auto silence = now - last_response_;
    if (silence >= 15s) return State::TimedOut;
    if (silence >= 5s) return State::Waiting;
    return State::Active;
  }

 private:
  std::atomic<bool> received_{false};
  Clock::time_point last_response_{}, last_poll_{};
};

// Exponential-backoff scheduler for seamless in-session auto-reconnect.
class InSessionReconnectBackoff {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr int kMaxAutoAttempts = 6;
  static constexpr std::array<int, kMaxAutoAttempts> kBackoffSeconds{
      1, 2, 4, 8, 12, 15};

  void Start(Clock::time_point now, int initial_silence_seconds = 0) {
    active_ = true;
    exhausted_ = false;
    attempt_ = 0;
    started_at_ = now - std::chrono::seconds(std::max(0, initial_silence_seconds));
    next_attempt_at_ = now;
  }

  void Reset() {
    active_ = false;
    exhausted_ = false;
    attempt_ = 0;
    started_at_ = {};
    next_attempt_at_ = {};
  }

  void TriggerImmediateRetry(Clock::time_point now) {
    if (!active_) {
      Start(now, 0);
      return;
    }
    if (exhausted_) {
      exhausted_ = false;
      attempt_ = 0;
    }
    next_attempt_at_ = now;
  }

  // Returns true when it is time to launch the next reconnect attempt.
  bool ConsumeAttemptDue(Clock::time_point now) {
    if (!active_ || exhausted_ || now < next_attempt_at_) return false;
    if (attempt_ >= kMaxAutoAttempts) {
      exhausted_ = true;
      return false;
    }
    const int delay = kBackoffSeconds[static_cast<size_t>(attempt_)];
    ++attempt_;
    if (attempt_ >= kMaxAutoAttempts) {
      // Wait one final grace interval before marking exhausted.
      next_attempt_at_ = now + std::chrono::seconds(delay);
    } else {
      next_attempt_at_ = now + std::chrono::seconds(delay);
    }
    return true;
  }

  void CheckExhausted(Clock::time_point now) {
    if (active_ && !exhausted_ && attempt_ >= kMaxAutoAttempts &&
        now >= next_attempt_at_) {
      exhausted_ = true;
    }
  }

  bool Active() const noexcept { return active_; }
  bool Exhausted() const noexcept { return exhausted_; }
  int Attempt() const noexcept { return attempt_; }
  int ElapsedSeconds(Clock::time_point now) const {
    if (!active_ || started_at_ == Clock::time_point{} || now <= started_at_) {
      return 0;
    }
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::seconds>(now - started_at_)
            .count());
  }
  int SecondsUntilNextAttempt(Clock::time_point now) const {
    if (!active_ || exhausted_ || now >= next_attempt_at_) return 0;
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::seconds>(
            next_attempt_at_ - now + std::chrono::milliseconds(999))
            .count());
  }

 private:
  bool active_ = false;
  bool exhausted_ = false;
  int attempt_ = 0;
  Clock::time_point started_at_{};
  Clock::time_point next_attempt_at_{};
};

// Active stutter root-cause detector (fires after 5 consecutive degraded seconds).
class StutterAttributionTracker {
 public:
  using Clock = std::chrono::steady_clock;

  enum class Cause {
    NoStutter = 0,
    HighPacketLoss = 1,
    HighRtt = 2,
    CodecLoad = 3,
  };

  struct Sample {
    bool connected = false;
    bool is_lan = false;
    bool is_relay = false;
    std::optional<double> rtt_ms;
    double loss_rate_percent = 0.0;
    int display_fps = 0;
    int target_fps = 0;
    std::optional<double> video_latency_ms;
  };

  struct Diagnosis {
    Cause cause = Cause::NoStutter;
    int rtt_ms = 0;
    int loss_percent = 0;
    int display_fps = 0;
    int target_fps = 0;
    bool can_switch_relay = false;
    bool can_repunch = false;
  };

  static constexpr auto kTriggerDuration = std::chrono::seconds(5);
  static constexpr auto kCooldownDuration = std::chrono::seconds(45);

  void Reset() {
    candidate_cause_ = Cause::NoStutter;
    candidate_since_ = {};
    active_ = {};
  }

  void Dismiss(Clock::time_point now) {
    active_ = {};
    candidate_cause_ = Cause::NoStutter;
    candidate_since_ = {};
    cooldown_until_ = now + kCooldownDuration;
  }

  const Diagnosis& Current() const noexcept { return active_; }

  Diagnosis Update(const Sample& sample, Clock::time_point now,
                   bool suppressed) {
    if (suppressed || !sample.connected) {
      Reset();
      return active_;
    }

    Cause observed = Cause::NoStutter;
    const double rtt = sample.rtt_ms.value_or(0.0);
    const bool high_loss = sample.loss_rate_percent >= 3.0;
    const bool high_rtt = sample.rtt_ms.has_value() && rtt >= 120.0;
    const bool low_fps =
        sample.target_fps >= 30 && sample.display_fps > 0 &&
        sample.display_fps < static_cast<int>(sample.target_fps * 0.6);
    const bool high_video_latency =
        sample.video_latency_ms.has_value() &&
        *sample.video_latency_ms >= 55.0 &&
        (!sample.rtt_ms.has_value() || rtt < 80.0);

    if (high_loss) {
      observed = Cause::HighPacketLoss;
    } else if (high_rtt) {
      observed = Cause::HighRtt;
    } else if (low_fps || high_video_latency) {
      observed = Cause::CodecLoad;
    }

    if (observed == Cause::NoStutter) {
      candidate_cause_ = Cause::NoStutter;
      candidate_since_ = {};
      if (active_.cause != Cause::NoStutter) {
        if (healthy_since_ == Clock::time_point{}) {
          healthy_since_ = now;
        } else if (now - healthy_since_ >= std::chrono::seconds(4)) {
          active_ = {};
          healthy_since_ = {};
        }
      }
      return active_;
    }

    healthy_since_ = {};
    if (now < cooldown_until_ && active_.cause == Cause::NoStutter) {
      return active_;
    }

    if (observed != candidate_cause_) {
      candidate_cause_ = observed;
      candidate_since_ = now;
      return active_;
    }

    if (now - candidate_since_ >= kTriggerDuration) {
      active_.cause = observed;
      active_.rtt_ms = static_cast<int>(std::lround(rtt));
      active_.loss_percent =
          static_cast<int>(std::lround(sample.loss_rate_percent));
      active_.display_fps = sample.display_fps;
      active_.target_fps = sample.target_fps;
      active_.can_switch_relay = !sample.is_lan && !sample.is_relay;
      active_.can_repunch = !sample.is_lan && sample.is_relay;
    }
    return active_;
  }

 private:
  Cause candidate_cause_ = Cause::NoStutter;
  Clock::time_point candidate_since_{};
  Clock::time_point healthy_since_{};
  Clock::time_point cooldown_until_{};
  Diagnosis active_{};
};

}  // namespace crossdesk::gui_detail

#endif
