/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-21
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MAC_UNLOCK_H_
#define _MAC_UNLOCK_H_

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace crossdesk::macos_unlock {

struct LockedConsole {
  uint32_t uid = 0;
  std::string username;
  std::string account;
};

enum class Outcome { pending, accepted, rejected, expired };

enum class OpenDirectoryErrorKind {
  invalid_password,
  account_locked,
  unavailable,
};

// Standard Apple OpenDirectory.framework ODFrameworkErrors codes.
inline constexpr long kOdErrorCredentialsInvalid = 5000;
inline constexpr long kOdErrorCredentialsAccountDisabled = 5301;
inline constexpr long kOdErrorCredentialsAccountExpired = 5302;
inline constexpr long kOdErrorCredentialsAccountInactive = 5303;
inline constexpr long kOdErrorCredentialsAccountTemporarilyLocked = 5304;
inline constexpr long kOdErrorCredentialsAccountLocked = 5305;

inline OpenDirectoryErrorKind ClassifyOpenDirectoryError(long code) {
  if (code == kOdErrorCredentialsInvalid) return OpenDirectoryErrorKind::invalid_password;
  switch (code) {
    case kOdErrorCredentialsAccountDisabled:
    case kOdErrorCredentialsAccountExpired:
    case kOdErrorCredentialsAccountInactive:
    case kOdErrorCredentialsAccountTemporarilyLocked:
    case kOdErrorCredentialsAccountLocked:
      return OpenDirectoryErrorKind::account_locked;
    default:
      return OpenDirectoryErrorKind::unavailable;
  }
}

// Formats and strictly validates "macos:<uid>:<username>".
// Rejects root (uid == 0), empty names, controls, whitespace, colons, slashes, and >184 bytes.
inline std::string FormatAccount(uint32_t uid, std::string_view username) {
  if (uid == 0 || username.empty()) return {};
  const bool valid_name = std::none_of(username.begin(), username.end(), [](unsigned char c) {
    return c <= 0x20 || c == 0x7f || c == ':' || c == '/';
  });
  if (!valid_name) return {};
  std::string account = "macos:" + std::to_string(uid) + ":";
  account.append(username.data(), username.size());
  if (account.size() > 184) return {};
  return account;
}

// Process-wide sliding-window failure backoff (default: 3 failures in 5 min -> 5 min cooldown).
class FailureBackoff {
 public:
  using Clock = std::chrono::steady_clock;

  static constexpr size_t kDefaultMaxFailures = 3;
  static constexpr auto kDefaultWindow = std::chrono::minutes(5);
  static constexpr auto kDefaultCooldown = std::chrono::minutes(5);

  explicit FailureBackoff(size_t max_failures = kDefaultMaxFailures,
                          Clock::duration window = kDefaultWindow,
                          Clock::duration cooldown = kDefaultCooldown)
      : max_failures_(max_failures > 0 ? max_failures : 1),
        window_(window),
        cooldown_(cooldown) {}

  bool IsCoolingDown(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    if (!cooldown_active_) return false;
    if (now >= cooldown_until_) {
      cooldown_active_ = false;
      failures_.clear();
      return false;
    }
    return true;
  }

  // Records one authentication failure and returns true if cooldown is now active.
  bool RecordFailure(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    if (cooldown_active_ && now < cooldown_until_) return true;
    if (cooldown_active_) {
      cooldown_active_ = false;
      failures_.clear();
    }
    PruneLocked(now);
    failures_.push_back(now);
    if (failures_.size() >= max_failures_) {
      cooldown_active_ = true;
      cooldown_until_ = now + cooldown_;
      failures_.clear();
      return true;
    }
    return false;
  }

  void TriggerCooldown(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    cooldown_active_ = true;
    cooldown_until_ = now + cooldown_;
    failures_.clear();
  }

  void RecordSuccess() {
    std::lock_guard lock(mutex_);
    cooldown_active_ = false;
    cooldown_until_ = {};
    failures_.clear();
  }

  void Reset() { RecordSuccess(); }

 private:
  void PruneLocked(Clock::time_point now) {
    while (!failures_.empty() && now - failures_.front() >= window_) {
      failures_.pop_front();
    }
  }

  const size_t max_failures_;
  const Clock::duration window_;
  const Clock::duration cooldown_;
  std::mutex mutex_;
  std::deque<Clock::time_point> failures_;
  bool cooldown_active_ = false;
  Clock::time_point cooldown_until_{};
};

struct HostRequest;

LockedConsole CurrentLock();
bool StillLocked(const LockedConsole& console);
std::shared_ptr<HostRequest> Request(const LockedConsole& console, std::string_view password);
Outcome Poll(const std::shared_ptr<HostRequest>& request);

}  // namespace crossdesk::macos_unlock

#endif
