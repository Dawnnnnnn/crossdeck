/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _REMOTE_UPDATE_RECONNECT_H_
#define _REMOTE_UPDATE_RECONNECT_H_

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>

#include <app_version.h>

namespace crossdesk {

// Tracks controller-side automatic backoff reconnect while a remote host is
// applying an upgrade and restarting. Keeps reconnect policy pure and testable
// independent of Slint or MiniRTC transport state.
class RemoteUpdateReconnectTracker {
 public:
  using Clock = std::chrono::steady_clock;

  enum class Phase {
    Idle,
    WaitingForRestart,
    Reconnecting,
    Succeeded,
    VersionUnchanged,
    TimedOut,
  };

  struct Target {
    std::string remote_id;
    bool is_lan = false;
    std::string lan_address;
    unsigned lan_port = 0;
    std::string password;
    bool remember_password = false;
    bool background = false;
    bool view_only = false;
    bool remote_app = false;
    bool remote_update_only = false;
    std::string previous_version;
    std::string expected_version;
    int estimated_restart_seconds = 30;
  };

  struct Snapshot {
    Phase phase = Phase::Idle;
    std::string remote_id;
    std::string previous_version;
    std::string expected_version;
    std::string confirmed_version;
    int attempts = 0;
    int remaining_seconds = 0;
    bool attempt_in_flight = false;
    bool remote_update_only = false;
  };

  static constexpr auto kMaxWaitDuration = std::chrono::seconds(90);
  static constexpr std::array<int, 6> kBackoffSeconds = {5, 6, 8, 10, 12, 15};

  ~RemoteUpdateReconnectTracker() { ScrubPassword(); }

  void Begin(Target target, Clock::time_point now) {
    ScrubPassword();
    target_ = std::move(target);
    phase_ = Phase::WaitingForRestart;
    confirmed_version_.clear();
    started_at_ = now;
    deadline_ = now + kMaxWaitDuration;
    disconnected_seen_ = false;
    attempt_in_flight_ = false;
    attempts_ = 0;
    const int initial_delay = ComputeInitialDelaySeconds(
        target_.estimated_restart_seconds);
    next_attempt_at_ = now + std::chrono::seconds(initial_delay);
  }

  void Cancel() {
    ScrubPassword();
    target_ = {};
    phase_ = Phase::Idle;
    confirmed_version_.clear();
    started_at_ = {};
    deadline_ = {};
    next_attempt_at_ = {};
    disconnected_seen_ = false;
    attempt_in_flight_ = false;
    attempts_ = 0;
  }

  bool Active() const noexcept {
    return phase_ == Phase::WaitingForRestart || phase_ == Phase::Reconnecting;
  }

  bool Matches(const std::string& remote_id) const noexcept {
    return !target_.remote_id.empty() && target_.remote_id == remote_id;
  }

  void UpdateSessionId(std::string remote_id) {
    if (!remote_id.empty()) target_.remote_id = std::move(remote_id);
  }

  void OnDisconnected(Clock::time_point now) {
    if (!Active()) return;
    disconnected_seen_ = true;
    attempt_in_flight_ = false;
    if (now >= deadline_) {
      FinishTimeout();
      return;
    }
    phase_ = Phase::Reconnecting;
    if (attempts_ == 0) {
      const int delay = ComputeDisconnectInitialDelaySeconds(
          target_.estimated_restart_seconds);
      next_attempt_at_ = (std::min)(deadline_, now + std::chrono::seconds(delay));
    } else {
      ScheduleNextAttempt(now);
    }
  }

  void OnAttemptFailed(Clock::time_point now) {
    if (!Active()) return;
    attempt_in_flight_ = false;
    if (now >= deadline_) {
      FinishTimeout();
      return;
    }
    phase_ = Phase::Reconnecting;
    ScheduleNextAttempt(now);
  }

  // Returns true when the caller should initiate one reconnect attempt now.
  bool PollShouldAttempt(Clock::time_point now) {
    if (!Active()) return false;
    if (now >= deadline_) {
      FinishTimeout();
      return false;
    }
    if (!disconnected_seen_ || attempt_in_flight_) return false;
    if (now < next_attempt_at_) return false;
    phase_ = Phase::Reconnecting;
    attempt_in_flight_ = true;
    ++attempts_;
    // Guard against a stalled attempt that never fires an explicit failure.
    next_attempt_at_ = (std::min)(deadline_, now + std::chrono::seconds(
        BackoffForAttempt(attempts_)));
    return true;
  }

  // Called once a reconnected session receives host_info with the host's version.
  Phase OnReconnectedWithVersion(const std::string& current_version) {
    if (!Active()) return phase_;
    attempt_in_flight_ = false;
    confirmed_version_ = current_version;
    ScrubPassword();
    if (IsUpgradeVerified(target_.previous_version, target_.expected_version,
                          current_version)) {
      phase_ = Phase::Succeeded;
    } else {
      phase_ = Phase::VersionUnchanged;
    }
    return phase_;
  }

  const Target& target() const noexcept { return target_; }

  Snapshot GetSnapshot(Clock::time_point now) const {
    Snapshot snap{};
    snap.phase = phase_;
    snap.remote_id = target_.remote_id;
    snap.previous_version = target_.previous_version;
    snap.expected_version = target_.expected_version;
    snap.confirmed_version = confirmed_version_;
    snap.attempts = attempts_;
    snap.attempt_in_flight = attempt_in_flight_;
    snap.remote_update_only = target_.remote_update_only;
    if (Active() && now < deadline_) {
      const auto rem = std::chrono::duration_cast<std::chrono::seconds>(
                           deadline_ - now)
                           .count();
      snap.remaining_seconds = static_cast<int>((std::max)(int64_t{0}, rem));
    }
    return snap;
  }

  static bool IsUpgradeVerified(const std::string& previous_version,
                                const std::string& expected_version,
                                const std::string& current_version) {
    if (current_version.empty()) return false;
    if (!previous_version.empty() && current_version == previous_version) {
      return false;
    }
    if (!expected_version.empty() && current_version == expected_version) {
      return true;
    }
    if (!previous_version.empty()) {
      return IsNewerVersion(previous_version, current_version);
    }
    return IsValidAppVersion(current_version);
  }

  static int BackoffForAttempt(int attempt) noexcept {
    if (attempt <= 1) return kBackoffSeconds[0];
    const std::size_t idx =
        (std::min)(static_cast<std::size_t>(attempt - 1),
                   kBackoffSeconds.size() - 1);
    return kBackoffSeconds[idx];
  }

 private:
  static int ComputeInitialDelaySeconds(int estimated_restart_seconds) noexcept {
    if (estimated_restart_seconds <= 0) return 6;
    return (std::clamp)(estimated_restart_seconds / 4, 5, 10);
  }

  static int ComputeDisconnectInitialDelaySeconds(
      int estimated_restart_seconds) noexcept {
    if (estimated_restart_seconds <= 0) return 5;
    return (std::clamp)(estimated_restart_seconds / 5, 4, 8);
  }

  void ScheduleNextAttempt(Clock::time_point now) noexcept {
    const int delay = BackoffForAttempt(attempts_);
    next_attempt_at_ = (std::min)(deadline_, now + std::chrono::seconds(delay));
  }

  void FinishTimeout() {
    ScrubPassword();
    attempt_in_flight_ = false;
    phase_ = Phase::TimedOut;
  }

  void ScrubPassword() noexcept {
    if (!target_.password.empty()) {
      volatile char* p = target_.password.data();
      for (std::size_t i = 0; i < target_.password.size(); ++i) {
        p[i] = '\0';
      }
      target_.password.clear();
    }
  }

  Target target_{};
  Phase phase_ = Phase::Idle;
  std::string confirmed_version_;
  Clock::time_point started_at_{};
  Clock::time_point deadline_{};
  Clock::time_point next_attempt_at_{};
  bool disconnected_seen_ = false;
  bool attempt_in_flight_ = false;
  int attempts_ = 0;
};

}  // namespace crossdesk

#endif
