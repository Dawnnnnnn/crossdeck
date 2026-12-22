/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DISCONNECT_LOCK_POLICY_H_
#define _DISCONNECT_LOCK_POLICY_H_

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace crossdesk {

// Guarded by GuiRuntime's connection_status_mutex_. Only incoming interactive
// sessions that reached Connected can request a lock; no-screen-only
// (file-transfer-only, tunnel-only, or remote-update-only) and
// extended-display-only controllers neither trigger automatic lock nor block
// another controller's lock.
class DisconnectLockPolicy {
 public:
  using Clock = std::chrono::steady_clock;
  enum class Request { none, lock, lock_and_sleep_displays };

  void Connected(const std::string& remote_id) {
    bool excluded = false;
    if (const auto early = early_no_screen_.find(remote_id);
        early != early_no_screen_.end()) {
      const bool no_screen = early->second;
      early_no_screen_.erase(early);
      if (no_screen) {
        no_screen_controllers_.insert(remote_id);
        excluded = true;
      }
    }
    if (const auto early_ru = early_remote_update_.find(remote_id);
        early_ru != early_remote_update_.end()) {
      const bool remote_update = early_ru->second;
      early_remote_update_.erase(early_ru);
      if (remote_update) {
        remote_update_controllers_.insert(remote_id);
        no_screen_controllers_.insert(remote_id);
        excluded = true;
      }
    }
    if (const auto early_ext = early_extended_display_.find(remote_id);
        early_ext != early_extended_display_.end()) {
      const bool ext_only = early_ext->second;
      early_extended_display_.erase(early_ext);
      if (ext_only) {
        extended_display_controllers_.insert(remote_id);
        excluded = true;
      }
    }
    if (excluded || no_screen_controllers_.contains(remote_id) ||
        extended_display_controllers_.contains(remote_id)) {
      return;
    }
    if (!controllers_.insert(remote_id).second) return;
    pending_ = Request::none;
    sleep_.reset();
  }

  void SetNoScreenOnly(const std::string& remote_id, bool no_screen_only) {
    if (no_screen_only) {
      if (controllers_.erase(remote_id) ||
          no_screen_controllers_.contains(remote_id) ||
          extended_display_controllers_.contains(remote_id)) {
        no_screen_controllers_.insert(remote_id);
      } else {
        early_no_screen_[remote_id] = true;
      }
      return;
    }
    early_no_screen_.erase(remote_id);
    early_remote_update_.erase(remote_id);
    remote_update_controllers_.erase(remote_id);
    if (no_screen_controllers_.erase(remote_id) &&
        !extended_display_controllers_.contains(remote_id)) {
      controllers_.insert(remote_id);
      pending_ = Request::none;
      sleep_.reset();
    }
  }

  bool IsNoScreenOnly(const std::string& id) const {
    return no_screen_controllers_.contains(id);
  }

  void SetRemoteUpdateOnly(const std::string& remote_id,
                           bool remote_update_only) {
    if (remote_update_only) {
      if (controllers_.erase(remote_id) ||
          no_screen_controllers_.contains(remote_id) ||
          extended_display_controllers_.contains(remote_id)) {
        remote_update_controllers_.insert(remote_id);
        no_screen_controllers_.insert(remote_id);
      } else {
        early_remote_update_[remote_id] = true;
        early_no_screen_[remote_id] = true;
      }
      return;
    }
    early_remote_update_.erase(remote_id);
    remote_update_controllers_.erase(remote_id);
  }

  bool IsRemoteUpdateOnly(const std::string& id) const {
    return remote_update_controllers_.contains(id);
  }

  void SetExtendedDisplayOnly(const std::string& remote_id,
                              bool extended_display_only) {
    if (extended_display_only) {
      if (controllers_.erase(remote_id) ||
          no_screen_controllers_.contains(remote_id) ||
          extended_display_controllers_.contains(remote_id)) {
        extended_display_controllers_.insert(remote_id);
      } else {
        early_extended_display_[remote_id] = true;
      }
      return;
    }
    early_extended_display_.erase(remote_id);
    if (extended_display_controllers_.erase(remote_id) &&
        !no_screen_controllers_.contains(remote_id)) {
      controllers_.insert(remote_id);
      pending_ = Request::none;
      sleep_.reset();
    }
  }

  bool IsExtendedDisplayOnly(const std::string& id) const {
    return extended_display_controllers_.contains(id);
  }

  // Backward-compatible aliases for callers and tests referring to file-only mode.
  void SetFileTransferOnly(const std::string& remote_id, bool file_only) {
    SetNoScreenOnly(remote_id, file_only);
  }

  bool IsFileTransferOnly(const std::string& id) const {
    return IsNoScreenOnly(id);
  }

  bool HasInteractiveControllers() const { return !controllers_.empty(); }

  void Disconnected(const std::string& remote_id, bool enabled, bool displays_off = false) {
    early_no_screen_.erase(remote_id);
    early_remote_update_.erase(remote_id);
    early_extended_display_.erase(remote_id);
    no_screen_controllers_.erase(remote_id);
    remote_update_controllers_.erase(remote_id);
    extended_display_controllers_.erase(remote_id);
    if (controllers_.erase(remote_id) && controllers_.empty() && enabled)
      pending_ = displays_off ? Request::lock_and_sleep_displays : Request::lock;
  }

  bool HasMultipleControllers() const { return controllers_.size() > 1; }
  bool IsOnlyController(const std::string& id) const {
    return controllers_.size() == 1 && controllers_.contains(id);
  }

  Request TakeRequest(bool enabled) {
    const auto request = std::exchange(pending_, Request::none);
    return enabled && controllers_.empty() ? request : Request::none;
  }

  // Manual lock acceptance precedes disconnect. Never act on a late close
  // or let a pending display request follow a controller into a new session.
  void ScheduleDisplaySleep(Clock::time_point now = Clock::now()) {
    sleep_ = DisplaySleep{now + std::chrono::seconds(10)};
  }

  bool DisplaySleepPending() const { return sleep_.has_value(); }

  bool ShouldCheckDisplaySleep(Clock::time_point now = Clock::now()) {
    if (sleep_ && now >= sleep_->deadline) sleep_.reset();
    if (!sleep_ || !controllers_.empty() || now < sleep_->next_check) return false;
    sleep_->next_check = now + (sleep_->holding_isolation ? std::chrono::milliseconds(250)
                                                       : std::chrono::milliseconds(100));
    return true;
  }

  bool TakeDisplaySleep(bool locked, bool ready, uint32_t last_input,
                        Clock::time_point now = Clock::now()) {
    if (!sleep_ || sleep_->holding_isolation || !controllers_.empty()) return false;
    if (now >= sleep_->deadline ||
        (sleep_->last_input && (!locked || last_input != *sleep_->last_input))) {
      sleep_.reset();
      return false;
    }
    if (!locked) return false;
    sleep_->last_input = last_input;
    // Let the lock settle and the sharing power request clear.
    if (!ready) {
      sleep_->ready_at.reset();
      return false;
    }
    if (!sleep_->ready_at) sleep_->ready_at = now + std::chrono::milliseconds(500);
    if (now < *sleep_->ready_at) return false;
    sleep_.reset();
    return true;
  }

  // The guard keeps the physical paths detached while the locked console is idle.
  void HoldDisplayIsolation(uint32_t last_input) {
    sleep_ = DisplaySleep{Clock::time_point::max()};
    sleep_->last_input = last_input;
    sleep_->holding_isolation = true;
  }

  bool HoldingDisplayIsolation() const { return sleep_ && sleep_->holding_isolation; }

  bool CanKeepDisplayIsolation(bool locked, uint32_t last_input) const {
    return HoldingDisplayIsolation() && locked && sleep_->last_input == last_input;
  }

  void CancelDisplaySleep() { sleep_.reset(); }

 private:
  struct DisplaySleep {
    Clock::time_point deadline, next_check{};
    std::optional<uint32_t> last_input;
    std::optional<Clock::time_point> ready_at;
    bool holding_isolation = false;
  };
  std::unordered_set<std::string> controllers_;
  std::unordered_set<std::string> no_screen_controllers_;
  std::unordered_map<std::string, bool> early_no_screen_;
  std::unordered_set<std::string> remote_update_controllers_;
  std::unordered_map<std::string, bool> early_remote_update_;
  std::unordered_set<std::string> extended_display_controllers_;
  std::unordered_map<std::string, bool> early_extended_display_;
  Request pending_ = Request::none;
  std::optional<DisplaySleep> sleep_;
};

// Controller side. The session mutex serializes replies, disconnects and the UI.
struct DisconnectLockRequest {
  using Clock = std::chrono::steady_clock;
  uint32_t id = 0;
  Clock::time_point deadline;
  std::optional<bool> result;

  void Begin(uint32_t request, Clock::time_point now = Clock::now()) {
    id = request;
    deadline = now + std::chrono::seconds(10);
    result.reset();
  }

  void Complete(uint32_t request, bool accepted, Clock::time_point now = Clock::now()) {
    if (id && id == request && !result.has_value() && now < deadline) result = accepted;
  }

  std::optional<bool> TakeResult(Clock::time_point now = Clock::now()) {
    if (!id || (!result.has_value() && now < deadline)) return std::nullopt;
    id = 0;
    return std::exchange(result, std::nullopt).value_or(false);
  }
};

}  // namespace crossdesk

#endif
