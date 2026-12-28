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

// Transport-status mirror independent of MiniRTC headers so connection-phase
// classification remains pure and unit-testable without transport dependencies.
enum class HomeRemoteUpdateTransportStatus {
  Connecting = 0,
  Connected,
  Gathering,
  Disconnected,
  Failed,
  Closed,
  IncorrectPassword,
  NoSuchTransmissionId,
  RemoteUnavailable,
  ProxyRelayUnavailable,
};

enum class HomeRemoteUpdateConnectionPhase {
  Connected = 0,
  Connecting,
  TerminalFailure,
};

struct HomeRemoteUpdateConnectionState {
  bool session_exists = false;
  bool closing = false;
  bool established = false;
  bool pending_cleanup = false;
  bool lan_connecting = false;
  bool auth_in_progress = false;
  int64_t elapsed_ms = 0;
  int64_t handshake_elapsed_ms = 0;
  HomeRemoteUpdateTransportStatus status =
      HomeRemoteUpdateTransportStatus::Closed;
};

inline constexpr int64_t kHomeRemoteUpdateConnectGraceMs = 300;
inline constexpr int64_t kHomeRemoteUpdateHandshakeTimeoutMs = 15000;
inline constexpr int64_t kHomeRemoteUpdateConnectTimeoutMs = 45000;

inline HomeRemoteUpdateConnectionPhase ClassifyHomeRemoteUpdateConnection(
    const HomeRemoteUpdateConnectionState& state) noexcept {
  // 1. Healthy established connection.
  if (state.session_exists && !state.closing && state.established &&
      state.status == HomeRemoteUpdateTransportStatus::Connected) {
    return HomeRemoteUpdateConnectionPhase::Connected;
  }

  // 2. Active teardown/reconnect handoff or LAN handshake still in flight.
  if (state.pending_cleanup || state.lan_connecting) {
    return state.elapsed_ms > kHomeRemoteUpdateConnectTimeoutMs
               ? HomeRemoteUpdateConnectionPhase::TerminalFailure
               : HomeRemoteUpdateConnectionPhase::Connecting;
  }

  // 3. No session object remains (and no pending cleanup / LAN handshake).
  if (!state.session_exists) {
    return HomeRemoteUpdateConnectionPhase::TerminalFailure;
  }

  // 4. Explicit close without pending reconnect or LAN handoff.
  if (state.closing) {
    return state.elapsed_ms <= kHomeRemoteUpdateConnectGraceMs
               ? HomeRemoteUpdateConnectionPhase::Connecting
               : HomeRemoteUpdateConnectionPhase::TerminalFailure;
  }

  // 5. Interactive password prompt, throttle cooldown, or rejoin validation
  //    in flight: never fail on stale IncorrectPassword while auth is active.
  if (state.auth_in_progress) {
    return state.elapsed_ms > kHomeRemoteUpdateConnectTimeoutMs
               ? HomeRemoteUpdateConnectionPhase::TerminalFailure
               : HomeRemoteUpdateConnectionPhase::Connecting;
  }

  // 6. Bounded overall connection timeout so stalled negotiations never spin
  //    indefinitely.
  if (state.elapsed_ms > kHomeRemoteUpdateConnectTimeoutMs) {
    return HomeRemoteUpdateConnectionPhase::TerminalFailure;
  }

  // 7. ICE/DTLS is connected while host_info handshake finalization is still
  //    in flight: never treat Connected as an immediate failure, but enforce
  //    a bounded handshake timeout if finalization stalls.
  if (state.status == HomeRemoteUpdateTransportStatus::Connected) {
    return state.handshake_elapsed_ms > kHomeRemoteUpdateHandshakeTimeoutMs
               ? HomeRemoteUpdateConnectionPhase::TerminalFailure
               : HomeRemoteUpdateConnectionPhase::Connecting;
  }

  // 8. Transport is still negotiating (bounded by step 6 overall timeout).
  if (state.status == HomeRemoteUpdateTransportStatus::Connecting ||
      state.status == HomeRemoteUpdateTransportStatus::Gathering) {
    return HomeRemoteUpdateConnectionPhase::Connecting;
  }

  // 9. Short startup grace window before surfacing transient transport states.
  if (state.elapsed_ms <= kHomeRemoteUpdateConnectGraceMs) {
    return HomeRemoteUpdateConnectionPhase::Connecting;
  }

  // 10. True terminal disconnect / failure statuses.
  return HomeRemoteUpdateConnectionPhase::TerminalFailure;
}

inline HomeRemoteUpdateTransportStatus NormalizeHomeRemoteUpdateFailureStatus(
    HomeRemoteUpdateTransportStatus status, bool closing) noexcept {
  if (status == HomeRemoteUpdateTransportStatus::Connected ||
      status == HomeRemoteUpdateTransportStatus::Connecting ||
      status == HomeRemoteUpdateTransportStatus::Gathering) {
    return closing ? HomeRemoteUpdateTransportStatus::Closed
                   : HomeRemoteUpdateTransportStatus::Failed;
  }
  return status;
}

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
