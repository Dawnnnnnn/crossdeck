/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-11
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DISPLAY_RESOLUTION_STATE_H_
#define _DISPLAY_RESOLUTION_STATE_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !defined(CROSSDESK_AUTO_MATCH_POLICY_ONLY)
#include <display_resolution.h>
#endif

namespace crossdesk {

#if !defined(CROSSDESK_AUTO_MATCH_POLICY_ONLY)
inline const DisplayResolutionInfo *FindResolutionDisplay(
    const std::vector<DisplayResolutionInfo> &displays,
    const DisplayResolutionChange &change) {
  for (const auto &display : displays)
    if (display.display_id == change.display_id && display.display_key == change.display_key)
      return &display;
  return nullptr;
}

// Guarded by RemoteSession::display_resolution_mutex_. The current selection
// always comes from the host, never from an unacknowledged request.
struct DisplayResolutionState {
  std::vector<DisplayResolutionInfo> displays;
  DisplayResolutionChange requested;
  bool pending = false;
  bool failed = false;
  uint64_t request_tick = 0;

  bool Begin(const DisplayResolutionChange &selection, uint64_t now) {
    if (pending)
      return false;
    for (const auto &display : displays) {
      if (!SupportsDisplayResolution(display, selection))
        continue;
      if (display.current == selection.resolution)
        return false;
      uint32_t next = requested.request_id + 1;
      if (next == 0)
        next = 1;
      requested = {display.display_id, display.display_key,
                   selection.resolution, next, false};
      pending = true;
      failed = false;
      request_tick = now;
      return true;
    }
    return false;
  }

  // Older hosts can accept a change before the driver reports the new mode.
  // Only an explicit acceptance allows a later host snapshot to confirm it.
  std::optional<DisplayResolutionPreference> UpdateDisplays(
      std::vector<DisplayResolutionInfo> actual) {
    displays = std::move(actual);
    if (!pending || !requested.accepted) return std::nullopt;
    const auto *display = FindResolutionDisplay(displays, requested);
    if (!display || !(display->current == requested.resolution)) return std::nullopt;
    pending = false;
    failed = false;
    return display->CurrentPreference();
  }

  bool Matches(const DisplayResolutionChange &response) const {
    return pending && response.request_id == requested.request_id &&
           response.display_id == requested.display_id &&
           response.display_key == requested.display_key &&
           response.resolution == requested.resolution;
  }

  std::optional<DisplayResolutionPreference> Complete(const DisplayResolutionChange &response,
                std::vector<DisplayResolutionInfo> actual) {
    if (!Matches(response)) return std::nullopt;
    requested.accepted = response.accepted;
    pending = response.accepted;
    failed = !response.accepted;
    return UpdateDisplays(std::move(actual));
  }

  bool Expire(uint64_t now) {
    if (pending && now - request_tick >= 10000) {
      pending = false;
      failed = true;
      return true;
    }
    return false;
  }
};

// Initial host information can arrive before Connected. Give the remembered
// modes a head start, then let capture run while pending modes are retried.
struct DisplayResolutionStartup {
  bool connected = false;
  bool received = false;
  uint64_t capture_deadline = 0;
  uint64_t next_attempt = 0;
  uint64_t retry_deadline = 0;
  std::vector<DisplayResolutionPreference> preferences;

  void Begin(uint64_t now) {
    if (connected) return;
    connected = true;
    capture_deadline = now + 2000;
  }

  void Receive(std::vector<DisplayResolutionPreference> values) {
    if (received) return;
    preferences = std::move(values);
    received = true;
  }

  bool NeedsApply(uint64_t now) const {
    return connected && !preferences.empty() && now >= next_attempt;
  }

  void RetryPending(std::vector<DisplayResolutionPreference> remaining,
                    uint64_t now) {
    if (retry_deadline == 0) retry_deadline = now + 5000;
    if (now >= retry_deadline) remaining.clear();
    preferences = std::move(remaining);
    next_attempt = (now + 250 < retry_deadline) ? (now + 250) : retry_deadline;
  }

  bool Ready(uint64_t now) const {
    return !connected || (received && preferences.empty()) || now >= capture_deadline;
  }
};
#endif  // !defined(CROSSDESK_AUTO_MATCH_POLICY_ONLY)

enum class AutoMatchWaitCondition : uint8_t {
  kNone = 0,
  kDesktopActive,
  kPrivacySettled,
  kPrivacyInactive,
  kShortBackoff,
};

inline AutoMatchWaitCondition ClassifyHostAutoMatchWait(
    std::string_view reason) {
  if (reason == "user_desktop_inactive") {
    return AutoMatchWaitCondition::kDesktopActive;
  }
  if (reason == "privacy_display_transitioning" ||
      reason == "display_publication_deferred") {
    return AutoMatchWaitCondition::kPrivacySettled;
  }
  if (reason == "privacy_display_active") {
    return AutoMatchWaitCondition::kPrivacyInactive;
  }
  if (reason == "target_display_unavailable" ||
      reason == "display_unavailable" ||
      reason == "pending_virtual_release") {
    return AutoMatchWaitCondition::kShortBackoff;
  }
  return AutoMatchWaitCondition::kNone;
}

inline bool IsRecoverableAutoMatchReason(std::string_view reason) {
  return ClassifyHostAutoMatchWait(reason) != AutoMatchWaitCondition::kNone ||
         reason == "local_display_unavailable" ||
         reason == "send_failed" ||
         reason == "timeout";
}

struct AutoMatchHostEnvironment {
  bool user_desktop_active = true;
  bool defer_display_publication = false;
  bool privacy_active = false;
  bool privacy_transitioning = false;
};

struct DeferredAutoMatchEntry {
  std::string remote_id;
  uint64_t epoch = 0;
  uint32_t request_id = 0;
  int target_width = 0;
  int target_height = 0;
  bool allow_virtual_display = true;
  AutoMatchWaitCondition wait = AutoMatchWaitCondition::kNone;
  std::string last_reason;
  uint64_t created_at = 0;
  uint64_t next_attempt_at = 0;
  uint64_t backoff_deadline = 0;
  uint32_t backoff_attempts = 0;
};

// Host-side deferred execution queue for auto-match resolution commands that
// hit transient blockers (lock screen, privacy transition, privacy Step 2
// exclusion, or short display-enumeration hiccups). Retains at most one latest
// entry per controller and wakes immediately when the blocking condition clears
// without busy-polling or log spam.
class AutoMatchDeferredState {
 public:
  static constexpr uint64_t kShortBackoffIntervalMs = 250;
  static constexpr uint64_t kShortBackoffMaxDurationMs = 10000;

  bool Defer(DeferredAutoMatchEntry entry, std::string_view reason,
             uint64_t now) {
    const AutoMatchWaitCondition wait = ClassifyHostAutoMatchWait(reason);
    if (wait == AutoMatchWaitCondition::kNone || entry.remote_id.empty()) {
      entries_.erase(entry.remote_id);
      return false;
    }

    const bool resuming_same_backoff =
        wait == AutoMatchWaitCondition::kShortBackoff &&
        entry.backoff_deadline != 0;
    if (resuming_same_backoff) {
      if (now >= entry.backoff_deadline) {
        entries_.erase(entry.remote_id);
        return false;
      }
      entry.wait = wait;
      entry.last_reason = std::string(reason);
      const uint64_t next_tick = now + kShortBackoffIntervalMs;
      entry.next_attempt_at =
          next_tick < entry.backoff_deadline ? next_tick : entry.backoff_deadline;
      ++entry.backoff_attempts;
      entries_[entry.remote_id] = std::move(entry);
      return true;
    }

    entry.wait = wait;
    entry.last_reason = std::string(reason);
    if (entry.created_at == 0) {
      entry.created_at = now;
    }
    if (wait == AutoMatchWaitCondition::kShortBackoff) {
      entry.backoff_deadline = now + kShortBackoffMaxDurationMs;
      entry.next_attempt_at = now + kShortBackoffIntervalMs;
      entry.backoff_attempts = 1;
    } else {
      entry.backoff_deadline = 0;
      entry.next_attempt_at = now;
      entry.backoff_attempts = 0;
    }
    entries_[entry.remote_id] = std::move(entry);
    return true;
  }

  static bool IsReady(const DeferredAutoMatchEntry &entry,
                      const AutoMatchHostEnvironment &env, uint64_t now) {
    switch (entry.wait) {
      case AutoMatchWaitCondition::kDesktopActive:
        return env.user_desktop_active;
      case AutoMatchWaitCondition::kPrivacySettled:
        return !env.defer_display_publication && !env.privacy_transitioning;
      case AutoMatchWaitCondition::kPrivacyInactive:
        return !env.defer_display_publication && !env.privacy_transitioning &&
               !env.privacy_active;
      case AutoMatchWaitCondition::kShortBackoff:
        return env.user_desktop_active && !env.defer_display_publication &&
               !env.privacy_transitioning && now >= entry.next_attempt_at;
      case AutoMatchWaitCondition::kNone:
        return false;
    }
    return false;
  }

  void PruneEpoch(uint64_t current_epoch) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (it->second.epoch != current_epoch) {
        it = entries_.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::optional<DeferredAutoMatchEntry> TakeReady(
      uint64_t current_epoch, const AutoMatchHostEnvironment &env,
      uint64_t now) {
    PruneEpoch(current_epoch);
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (IsReady(it->second, env, now)) {
        auto ready = std::move(it->second);
        entries_.erase(it);
        return ready;
      }
      if (it->second.wait == AutoMatchWaitCondition::kShortBackoff &&
          it->second.backoff_deadline != 0 &&
          now >= it->second.backoff_deadline) {
        it = entries_.erase(it);
        continue;
      }
      ++it;
    }
    return std::nullopt;
  }

  std::vector<DeferredAutoMatchEntry> TakeAllReady(
      uint64_t current_epoch, const AutoMatchHostEnvironment &env,
      uint64_t now) {
    PruneEpoch(current_epoch);
    std::vector<DeferredAutoMatchEntry> ready;
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (IsReady(it->second, env, now)) {
        ready.push_back(std::move(it->second));
        it = entries_.erase(it);
        continue;
      }
      if (it->second.wait == AutoMatchWaitCondition::kShortBackoff &&
          it->second.backoff_deadline != 0 &&
          now >= it->second.backoff_deadline) {
        it = entries_.erase(it);
        continue;
      }
      ++it;
    }
    return ready;
  }

  void Cancel(const std::string &remote_id) { entries_.erase(remote_id); }

  void CancelAll() { entries_.clear(); }

  bool HasPending(const std::string &remote_id) const {
    return entries_.find(remote_id) != entries_.end();
  }

  const DeferredAutoMatchEntry *Peek(const std::string &remote_id) const {
    const auto it = entries_.find(remote_id);
    return it == entries_.end() ? nullptr : &it->second;
  }

  bool Empty() const { return entries_.empty(); }
  size_t Size() const { return entries_.size(); }

  const std::map<std::string, DeferredAutoMatchEntry> &Entries() const {
    return entries_;
  }

 private:
  std::map<std::string, DeferredAutoMatchEntry> entries_;
};

// Controller-side pending timeout (10s) and bounded event/backoff retry policy
// for auto-match resolution. Keeps compatibility with older hosts while adding
// zero redundant retries when a newer host proactively pushes active=true.
struct AutoMatchClientRetryState {
  static constexpr uint64_t kPendingTimeoutMs = 10000;
  static constexpr uint64_t kMinRetryCooldownMs = 1000;
  static constexpr uint64_t kLocalRetryBackoffBaseMs = 1000;
  static constexpr uint64_t kLocalRetryBackoffMaxMs = 8000;
  static constexpr uint32_t kMaxAutoRetries = 6;
  static constexpr uint32_t kMaxLocalRetries = 5;

  uint64_t last_handled_host_info_gen = 0;
  uint64_t last_retry_tick = 0;
  uint64_t next_backoff_tick = 0;
  uint64_t failure_tick = 0;
  uint32_t retry_count = 0;
  uint32_t local_retry_count = 0;
  bool has_retried = false;
  bool waiting_privacy_off = false;
  bool privacy_was_active_after_failure = false;

  void Reset() {
    last_handled_host_info_gen = 0;
    last_retry_tick = 0;
    next_backoff_tick = 0;
    failure_tick = 0;
    retry_count = 0;
    local_retry_count = 0;
    has_retried = false;
    waiting_privacy_off = false;
    privacy_was_active_after_failure = false;
  }

  void OnSucceeded() {
    next_backoff_tick = 0;
    failure_tick = 0;
    retry_count = 0;
    local_retry_count = 0;
    has_retried = false;
    waiting_privacy_off = false;
    privacy_was_active_after_failure = false;
  }

  void OnFailure(std::string_view reason, uint64_t current_host_info_gen,
                 bool privacy_known_active, uint64_t now) {
    last_handled_host_info_gen = current_host_info_gen;
    failure_tick = now;
    waiting_privacy_off =
        (reason == "privacy_display_active" ||
         reason == "privacy_display_transitioning" ||
         reason == "display_publication_deferred");
    privacy_was_active_after_failure =
        waiting_privacy_off && privacy_known_active;

    if (reason == "local_display_unavailable" || reason == "send_failed" ||
        reason == "timeout") {
      const uint32_t shift = local_retry_count < 3 ? local_retry_count : 3;
      const uint64_t raw_delay = kLocalRetryBackoffBaseMs << shift;
      const uint64_t delay = raw_delay < kLocalRetryBackoffMaxMs
                                 ? raw_delay
                                 : kLocalRetryBackoffMaxMs;
      next_backoff_tick = now + delay;
    } else {
      next_backoff_tick = 0;
    }
  }

  bool CheckPendingTimeout(bool &pending, bool &failed, std::string &reason,
                           uint64_t request_tick,
                           uint64_t current_host_info_gen,
                           bool privacy_known_active, uint64_t now) {
    if (!pending || request_tick == 0 || now < request_tick ||
        (now - request_tick) < kPendingTimeoutMs) {
      return false;
    }
    pending = false;
    failed = true;
    reason = "timeout";
    OnFailure(reason, current_host_info_gen, privacy_known_active, now);
    return true;
  }

  bool ShouldRetry(bool pending, bool active, bool failed,
                   std::string_view reason, uint64_t current_host_info_gen,
                   bool privacy_known_active, bool privacy_known_off,
                   uint64_t now) {
    if (pending || active || !failed) return false;
    if (!IsRecoverableAutoMatchReason(reason)) return false;
    if (retry_count >= kMaxAutoRetries) return false;

    if (waiting_privacy_off && privacy_known_active) {
      privacy_was_active_after_failure = true;
    }

    const bool cooldown_elapsed =
        !has_retried ||
        (now >= last_retry_tick &&
         (now - last_retry_tick) >= kMinRetryCooldownMs);

    if (waiting_privacy_off && privacy_known_off) {
      const bool edge_ready =
          privacy_was_active_after_failure ||
          (now >= failure_tick &&
           (now - failure_tick) >= kMinRetryCooldownMs);
      if (edge_ready && cooldown_elapsed) {
        waiting_privacy_off = false;
        privacy_was_active_after_failure = false;
        last_handled_host_info_gen = current_host_info_gen;
        last_retry_tick = now;
        has_retried = true;
        ++retry_count;
        return true;
      }
    }

    if (current_host_info_gen > last_handled_host_info_gen) {
      if (reason == "privacy_display_active" && privacy_known_active) {
        last_handled_host_info_gen = current_host_info_gen;
        return false;
      }
      if (cooldown_elapsed) {
        last_handled_host_info_gen = current_host_info_gen;
        last_retry_tick = now;
        has_retried = true;
        ++retry_count;
        return true;
      }
      return false;
    }

    if ((reason == "local_display_unavailable" || reason == "send_failed" ||
         reason == "timeout") &&
        local_retry_count < kMaxLocalRetries && next_backoff_tick != 0 &&
        now >= next_backoff_tick && cooldown_elapsed) {
      next_backoff_tick = 0;
      last_handled_host_info_gen = current_host_info_gen;
      last_retry_tick = now;
      has_retried = true;
      ++local_retry_count;
      ++retry_count;
      return true;
    }

    return false;
  }
};

} // namespace crossdesk

#endif
