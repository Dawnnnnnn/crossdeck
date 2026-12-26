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
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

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

// Strict pure-C++ RFC 3629 UTF-8 -> UTF-16 decoder writing directly into a
// caller-controlled buffer that can be scrubbed with OPENSSL_cleanse, avoiding
// immutable CFString/NSString heap allocations for passwords.
inline bool DecodeUtf8ToUtf16Units(std::string_view utf8,
                                   std::vector<uint16_t>& units,
                                   size_t max_units = 2048) {
  auto wipe_and_clear = [&units]() {
    if (!units.empty()) {
      volatile uint16_t* ptr = units.data();
      for (size_t i = 0; i < units.size(); ++i) ptr[i] = 0;
      units.clear();
    }
  };
  wipe_and_clear();
  if (utf8.empty() || max_units == 0) return false;
  units.reserve(std::min<size_t>(utf8.size(), max_units));

  size_t i = 0;
  while (i < utf8.size()) {
    const uint8_t b0 = static_cast<uint8_t>(utf8[i]);
    uint32_t cp = 0;
    size_t seq_len = 0;
    if (b0 < 0x80u) {
      if (b0 == 0x00u) {
        wipe_and_clear();
        return false;
      }
      cp = b0;
      seq_len = 1;
    } else if ((b0 & 0xE0u) == 0xC0u) {
      if (i + 1 >= utf8.size()) {
        wipe_and_clear();
        return false;
      }
      const uint8_t b1 = static_cast<uint8_t>(utf8[i + 1]);
      if ((b1 & 0xC0u) != 0x80u) {
        wipe_and_clear();
        return false;
      }
      cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) | static_cast<uint32_t>(b1 & 0x3Fu);
      if (cp < 0x80u) {
        wipe_and_clear();
        return false;
      }
      seq_len = 2;
    } else if ((b0 & 0xF0u) == 0xE0u) {
      if (i + 2 >= utf8.size()) {
        wipe_and_clear();
        return false;
      }
      const uint8_t b1 = static_cast<uint8_t>(utf8[i + 1]);
      const uint8_t b2 = static_cast<uint8_t>(utf8[i + 2]);
      if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
        wipe_and_clear();
        return false;
      }
      cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
           (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
           static_cast<uint32_t>(b2 & 0x3Fu);
      if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        wipe_and_clear();
        return false;
      }
      seq_len = 3;
    } else if ((b0 & 0xF8u) == 0xF0u) {
      if (i + 3 >= utf8.size()) {
        wipe_and_clear();
        return false;
      }
      const uint8_t b1 = static_cast<uint8_t>(utf8[i + 1]);
      const uint8_t b2 = static_cast<uint8_t>(utf8[i + 2]);
      const uint8_t b3 = static_cast<uint8_t>(utf8[i + 3]);
      if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
        wipe_and_clear();
        return false;
      }
      cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
           (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
           (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
           static_cast<uint32_t>(b3 & 0x3Fu);
      if (cp < 0x10000u || cp > 0x10FFFFu) {
        wipe_and_clear();
        return false;
      }
      seq_len = 4;
    } else {
      wipe_and_clear();
      return false;
    }

    if (cp <= 0xFFFFu) {
      if (units.size() + 1 > max_units) {
        wipe_and_clear();
        return false;
      }
      units.push_back(static_cast<uint16_t>(cp));
    } else {
      if (units.size() + 2 > max_units) {
        wipe_and_clear();
        return false;
      }
      const uint32_t adjusted = cp - 0x10000u;
      units.push_back(static_cast<uint16_t>(0xD800u + (adjusted >> 10)));
      units.push_back(static_cast<uint16_t>(0xDC00u + (adjusted & 0x3FFu)));
    }
    i += seq_len;
  }
  return !units.empty();
}

// Returns true for SIP-protected macOS system executables under /System/Library/
// (such as WindowServer or system shield overlays) that may sit above the lock
// screen window without representing a user application.
inline bool IsSystemLibraryExecutablePath(std::string_view path) {
  constexpr std::string_view kSystemPrefix = "/System/Library/";
  if (path.size() <= kSystemPrefix.size() ||
      path.compare(0, kSystemPrefix.size(), kSystemPrefix) != 0) {
    return false;
  }
  return path.find("..") == std::string_view::npos;
}

// Validates that a foreground process executable path belongs to macOS's
// SIP-protected lock screen / screensaver binaries.
inline bool IsAllowedLockScreenExecutablePath(std::string_view path) {
  if (!IsSystemLibraryExecutablePath(path)) return false;
  const size_t slash = path.rfind('/');
  if (slash == std::string_view::npos || slash + 1 >= path.size()) return false;
  const std::string_view base = path.substr(slash + 1);
  return base == "loginwindow" || base == "ScreenSaverEngine";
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

  uint32_t RemainingCooldownMs(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    if (!cooldown_active_) return 0;
    if (now >= cooldown_until_) {
      cooldown_active_ = false;
      failures_.clear();
      return 0;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        cooldown_until_ - now);
    if (remaining.count() <= 0) return 0;
    constexpr int64_t kMaxMs = static_cast<int64_t>(std::numeric_limits<uint32_t>::max());
    return remaining.count() > kMaxMs ? std::numeric_limits<uint32_t>::max()
                                      : static_cast<uint32_t>(remaining.count());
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

struct LockStatusSnapshot {
  bool locked = false;
  bool unlockable = false;
  uint32_t cooldown_remaining_ms = 0;
  std::string reason;
};

struct HostRequest;

LockedConsole CurrentLock();
LockStatusSnapshot QueryLockStatus();
void EnsureLockNotificationObserver();
uint64_t LockNotificationGeneration();
bool StillLocked(const LockedConsole& console);
std::shared_ptr<HostRequest> Request(const LockedConsole& console, std::string_view password);
Outcome Poll(const std::shared_ptr<HostRequest>& request);

}  // namespace crossdesk::macos_unlock

#endif
