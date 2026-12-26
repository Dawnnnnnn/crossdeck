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

}  // namespace crossdesk::gui_detail

#endif
