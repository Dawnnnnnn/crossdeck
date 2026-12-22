/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PRIVACY_SESSION_POLICY_H_
#define _PRIVACY_SESSION_POLICY_H_

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace crossdesk {

// Guarded by GuiRuntime's connection_status_mutex_. Privacy covers the local
// displays, so every interactive controller must explicitly support its controls.
// No-screen-only (file-transfer-only, tunnel-only, or remote-update-only) and
// extended-display-only controllers neither trigger nor block desktop privacy
// admission; while an extended virtual display is mounted, privacy screen is
// mutually excluded so the two modes never coexist.
class PrivacySessionPolicy {
 public:
  // Web controllers render through the browser and expose no privacy UI.
  static bool IsWebController(const std::string& remote_id) {
    return remote_id.find("web") != std::string::npos;
  }

  bool Connected(const std::string& remote_id, bool automatic_privacy) {
    const auto early_ns = early_no_screen_.find(remote_id);
    if (early_ns != early_no_screen_.end()) {
      if (early_ns->second) no_screen_only_.insert(remote_id);
      else no_screen_only_.erase(remote_id);
      early_no_screen_.erase(early_ns);
    }
    const auto early_ru = early_remote_update_only_.find(remote_id);
    if (early_ru != early_remote_update_only_.end()) {
      if (early_ru->second) {
        remote_update_only_.insert(remote_id);
        no_screen_only_.insert(remote_id);
      } else {
        remote_update_only_.erase(remote_id);
      }
      early_remote_update_only_.erase(early_ru);
    }
    const auto early_ra = early_remote_app_only_.find(remote_id);
    if (early_ra != early_remote_app_only_.end()) {
      if (early_ra->second) remote_app_only_.insert(remote_id);
      else remote_app_only_.erase(remote_id);
      early_remote_app_only_.erase(early_ra);
    }
    const auto early_ed = early_extended_display_only_.find(remote_id);
    if (early_ed != early_extended_display_only_.end()) {
      if (early_ed->second) extended_display_only_.insert(remote_id);
      else extended_display_only_.erase(remote_id);
      early_extended_display_only_.erase(early_ed);
    }
    const auto [entry, inserted] = controllers_.try_emplace(remote_id, false);
    if (inserted && !IsExcludedFromDesktopPrivacy(remote_id) &&
        InteractiveCount() == 1 && automatic_privacy &&
        !IsWebController(remote_id)) {
      automatic_controller_ = remote_id;
    }
    const auto early = early_support_.find(remote_id);
    if (early == early_support_.end()) return false;
    const bool supported = early->second;
    early_support_.erase(early);
    return SetSupported(remote_id, supported);
  }

  // Only transport-authenticated metadata from a connecting session is cached
  // by the caller. It grants no control until Connected admits that session.
  void RememberSupport(const std::string& remote_id, bool supported) {
    early_support_[remote_id] = supported;
  }

  void RememberNoScreenOnly(const std::string& remote_id, bool no_screen_only) {
    early_no_screen_[remote_id] = no_screen_only;
    if (!no_screen_only) {
      early_remote_update_only_.erase(remote_id);
    }
  }

  bool SetNoScreenOnly(const std::string& remote_id, bool no_screen_only,
                       bool automatic_privacy) {
    const auto entry = controllers_.find(remote_id);
    if (entry == controllers_.end()) {
      RememberNoScreenOnly(remote_id, no_screen_only);
      return false;
    }
    if (no_screen_only) {
      no_screen_only_.insert(remote_id);
      if (automatic_controller_ == remote_id) automatic_controller_.clear();
      return false;
    }
    const bool was_no_screen = no_screen_only_.erase(remote_id) > 0;
    remote_update_only_.erase(remote_id);
    early_remote_update_only_.erase(remote_id);
    if (was_no_screen && !extended_display_only_.contains(remote_id) &&
        automatic_privacy && !IsWebController(remote_id) &&
        InteractiveCount() == 1) {
      if (entry->second) {
        automatic_controller_.clear();
        return CanEnable();
      }
      automatic_controller_ = remote_id;
    }
    return false;
  }

  bool IsNoScreenOnly(const std::string& remote_id) const {
    return no_screen_only_.contains(remote_id);
  }

  void RememberRemoteUpdateOnly(const std::string& remote_id,
                                bool remote_update_only) {
    early_remote_update_only_[remote_id] = remote_update_only;
    if (remote_update_only) {
      early_no_screen_[remote_id] = true;
    }
  }

  void SetRemoteUpdateOnly(const std::string& remote_id,
                           bool remote_update_only) {
    if (!controllers_.contains(remote_id)) {
      RememberRemoteUpdateOnly(remote_id, remote_update_only);
      return;
    }
    if (remote_update_only) {
      remote_update_only_.insert(remote_id);
      no_screen_only_.insert(remote_id);
      if (automatic_controller_ == remote_id) automatic_controller_.clear();
    } else {
      remote_update_only_.erase(remote_id);
    }
  }

  bool IsRemoteUpdateOnly(const std::string& remote_id) const {
    return remote_update_only_.contains(remote_id);
  }

  void RememberExtendedDisplayOnly(const std::string& remote_id,
                                   bool extended_display_only) {
    early_extended_display_only_[remote_id] = extended_display_only;
  }

  bool SetExtendedDisplayOnly(const std::string& remote_id,
                              bool extended_display_only,
                              bool automatic_privacy = false) {
    const auto entry = controllers_.find(remote_id);
    if (entry == controllers_.end()) {
      early_extended_display_only_[remote_id] = extended_display_only;
      return false;
    }
    if (extended_display_only) {
      extended_display_only_.insert(remote_id);
      if (automatic_controller_ == remote_id) automatic_controller_.clear();
      return false;
    }
    const bool was_ext = extended_display_only_.erase(remote_id) > 0;
    if (was_ext && !no_screen_only_.contains(remote_id) && automatic_privacy &&
        !IsWebController(remote_id) && InteractiveCount() == 1) {
      if (entry->second) {
        automatic_controller_.clear();
        return CanEnable();
      }
      automatic_controller_ = remote_id;
    }
    return false;
  }

  bool IsExtendedDisplayOnly(const std::string& remote_id) const {
    return extended_display_only_.contains(remote_id);
  }

  // Tracks active (including grace-period) extended virtual display ownership.
  // While any extended display is mounted on the host, privacy screen cannot
  // be enabled so the two display-virtualization modes never conflict.
  void SetExtendedDisplayActive(const std::string& remote_id, bool active) {
    if (active && !remote_id.empty()) {
      extended_display_active_.insert(remote_id);
    } else {
      extended_display_active_.erase(remote_id);
    }
  }

  bool IsExtendedDisplayActive(const std::string& remote_id) const {
    return extended_display_active_.contains(remote_id);
  }

  bool HasActiveExtendedDisplay() const {
    return !extended_display_active_.empty();
  }

  void RememberRemoteAppOnly(const std::string& remote_id,
                             bool remote_app_only) {
    early_remote_app_only_[remote_id] = remote_app_only;
  }

  void SetRemoteAppOnly(const std::string& remote_id, bool remote_app_only) {
    if (!controllers_.contains(remote_id)) {
      early_remote_app_only_[remote_id] = remote_app_only;
      return;
    }
    if (remote_app_only) remote_app_only_.insert(remote_id);
    else remote_app_only_.erase(remote_id);
  }

  bool IsRemoteAppOnly(const std::string& remote_id) const {
    return remote_app_only_.contains(remote_id);
  }

  void SetRemoteAppActive(const std::string& remote_id, bool active) {
    if (active && controllers_.contains(remote_id) &&
        !IsExcludedFromDesktopPrivacy(remote_id)) {
      remote_app_active_.insert(remote_id);
    } else {
      remote_app_active_.erase(remote_id);
    }
  }

  bool IsRemoteAppActive(const std::string& remote_id) const {
    return remote_app_active_.contains(remote_id);
  }

  bool HasActiveRemoteAppControllers() const {
    return !remote_app_active_.empty();
  }

  bool AllowsRemoteApp(const std::string& remote_id, bool privacy_remote_paused,
                       bool privacy_input_blocked, bool screen_locked) const {
    // privacy_input_blocked locks host-local physical input while privacy
    // screen is active; authorized remote sessions remain permitted.
    (void)privacy_input_blocked;
    if (screen_locked || privacy_remote_paused) {
      return false;
    }
    if (IsExcludedFromDesktopPrivacy(remote_id)) return false;
    return controllers_.contains(remote_id);
  }

  // Backward-compatible aliases.
  void RememberFileTransferOnly(const std::string& remote_id, bool file_only) {
    RememberNoScreenOnly(remote_id, file_only);
  }

  bool SetFileTransferOnly(const std::string& remote_id, bool file_only,
                           bool automatic_privacy) {
    return SetNoScreenOnly(remote_id, file_only, automatic_privacy);
  }

  bool IsFileTransferOnly(const std::string& remote_id) const {
    return IsNoScreenOnly(remote_id);
  }

  bool HasInteractiveControllers() const {
    return InteractiveCount() > 0;
  }

  void Disconnected(const std::string& remote_id) {
    controllers_.erase(remote_id);
    early_support_.erase(remote_id);
    no_screen_only_.erase(remote_id);
    early_no_screen_.erase(remote_id);
    remote_update_only_.erase(remote_id);
    early_remote_update_only_.erase(remote_id);
    extended_display_only_.erase(remote_id);
    early_extended_display_only_.erase(remote_id);
    remote_app_only_.erase(remote_id);
    early_remote_app_only_.erase(remote_id);
    remote_app_active_.erase(remote_id);
    if (automatic_controller_ == remote_id) automatic_controller_.clear();
  }

  // Consume automatic activation once, on the first interactive controller's
  // host info. Repeated metadata or a later join must not undo an explicit exit.
  bool SetSupported(const std::string& remote_id, bool supported) {
    const auto entry = controllers_.find(remote_id);
    if (entry == controllers_.end()) return false;
    entry->second = supported && !IsWebController(remote_id);
    if (IsExcludedFromDesktopPrivacy(remote_id) ||
        automatic_controller_ != remote_id)
      return false;
    automatic_controller_.clear();
    return CanEnable();
  }

  bool Supports(const std::string& remote_id) const {
    if (IsExcludedFromDesktopPrivacy(remote_id)) return false;
    const auto entry = controllers_.find(remote_id);
    return entry != controllers_.end() && entry->second;
  }

  bool CanEnable() const {
    if (!extended_display_active_.empty()) return false;
    bool has_interactive = false;
    for (const auto& [id, supported] : controllers_) {
      if (IsExcludedFromDesktopPrivacy(id)) continue;
      has_interactive = true;
      if (!supported) return false;
    }
    return has_interactive;
  }

 private:
  bool IsExcludedFromDesktopPrivacy(const std::string& remote_id) const {
    return no_screen_only_.contains(remote_id) ||
           extended_display_only_.contains(remote_id);
  }

  std::size_t InteractiveCount() const {
    std::size_t count = 0;
    for (const auto& [id, _] : controllers_) {
      if (!IsExcludedFromDesktopPrivacy(id)) ++count;
    }
    return count;
  }

  std::unordered_map<std::string, bool> controllers_;
  std::unordered_map<std::string, bool> early_support_;
  std::unordered_set<std::string> no_screen_only_;
  std::unordered_map<std::string, bool> early_no_screen_;
  std::unordered_set<std::string> remote_update_only_;
  std::unordered_map<std::string, bool> early_remote_update_only_;
  std::unordered_set<std::string> extended_display_only_;
  std::unordered_map<std::string, bool> early_extended_display_only_;
  std::unordered_set<std::string> extended_display_active_;
  std::unordered_set<std::string> remote_app_only_;
  std::unordered_map<std::string, bool> early_remote_app_only_;
  std::unordered_set<std::string> remote_app_active_;
  std::string automatic_controller_;
};

}  // namespace crossdesk

#endif
