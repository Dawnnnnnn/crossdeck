/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _CAPTURE_TIMING_GUARD_H_
#define _CAPTURE_TIMING_GUARD_H_

#include <Windows.h>
#include <timeapi.h>

#include <utility>

namespace crossdesk {

// Requests 1 ms Windows multimedia timer resolution strictly for the lifetime
// of an active capture session or worker thread. Never hold while idle.
class TimerPeriodGuard {
 public:
  explicit TimerPeriodGuard(UINT period_ms = 1) {
    if (period_ms > 0 && timeBeginPeriod(period_ms) == TIMERR_NOERROR) {
      period_ms_ = period_ms;
    }
  }

  ~TimerPeriodGuard() { Reset(); }

  TimerPeriodGuard(const TimerPeriodGuard&) = delete;
  TimerPeriodGuard& operator=(const TimerPeriodGuard&) = delete;

  TimerPeriodGuard(TimerPeriodGuard&& other) noexcept
      : period_ms_(std::exchange(other.period_ms_, 0)) {}

  TimerPeriodGuard& operator=(TimerPeriodGuard&& other) noexcept {
    if (this != &other) {
      Reset();
      period_ms_ = std::exchange(other.period_ms_, 0);
    }
    return *this;
  }

  void Reset() {
    if (period_ms_ != 0) {
      timeEndPeriod(period_ms_);
      period_ms_ = 0;
    }
  }

  bool Active() const { return period_ms_ != 0; }

 private:
  UINT period_ms_ = 0;
};

// Raises the calling capture worker thread's priority while active and restores
// the prior priority on scope exit.
class ScopedThreadPriority {
 public:
  explicit ScopedThreadPriority(int priority = THREAD_PRIORITY_ABOVE_NORMAL)
      : thread_(GetCurrentThread()) {
    const int previous = GetThreadPriority(thread_);
    if (previous != THREAD_PRIORITY_ERROR_RETURN && previous != priority &&
        SetThreadPriority(thread_, priority) != FALSE) {
      previous_priority_ = previous;
      changed_ = true;
    }
  }

  ~ScopedThreadPriority() { Reset(); }

  ScopedThreadPriority(const ScopedThreadPriority&) = delete;
  ScopedThreadPriority& operator=(const ScopedThreadPriority&) = delete;

  void Reset() {
    if (changed_) {
      SetThreadPriority(thread_, previous_priority_);
      changed_ = false;
    }
  }

 private:
  HANDLE thread_ = nullptr;
  int previous_priority_ = THREAD_PRIORITY_NORMAL;
  bool changed_ = false;
};

}  // namespace crossdesk
#endif
