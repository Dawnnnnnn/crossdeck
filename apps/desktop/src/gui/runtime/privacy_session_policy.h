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
// File-transfer-only controllers neither trigger nor block privacy screen.
class PrivacySessionPolicy {
 public:
  // Web controllers render through the browser and expose no privacy UI.
  static bool IsWebController(const std::string& remote_id) {
    return remote_id.find("web") != std::string::npos;
  }

  bool Connected(const std::string& remote_id, bool automatic_privacy) {
    const auto early_ft = early_file_only_.find(remote_id);
    if (early_ft != early_file_only_.end()) {
      if (early_ft->second) file_only_.insert(remote_id);
      else file_only_.erase(remote_id);
      early_file_only_.erase(early_ft);
    }
    const auto [entry, inserted] = controllers_.try_emplace(remote_id, false);
    if (inserted && !file_only_.contains(remote_id) && InteractiveCount() == 1 &&
        automatic_privacy && !IsWebController(remote_id)) {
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

  void RememberFileTransferOnly(const std::string& remote_id, bool file_only) {
    early_file_only_[remote_id] = file_only;
  }

  bool SetFileTransferOnly(const std::string& remote_id, bool file_only,
                           bool automatic_privacy) {
    const auto entry = controllers_.find(remote_id);
    if (entry == controllers_.end()) {
      early_file_only_[remote_id] = file_only;
      return false;
    }
    if (file_only) {
      file_only_.insert(remote_id);
      if (automatic_controller_ == remote_id) automatic_controller_.clear();
      return false;
    }
    const bool was_file_only = file_only_.erase(remote_id) > 0;
    if (was_file_only && automatic_privacy && !IsWebController(remote_id) &&
        InteractiveCount() == 1) {
      if (entry->second) {
        automatic_controller_.clear();
        return CanEnable();
      }
      automatic_controller_ = remote_id;
    }
    return false;
  }

  bool IsFileTransferOnly(const std::string& remote_id) const {
    return file_only_.contains(remote_id);
  }

  bool HasInteractiveControllers() const {
    return InteractiveCount() > 0;
  }

  void Disconnected(const std::string& remote_id) {
    controllers_.erase(remote_id);
    early_support_.erase(remote_id);
    file_only_.erase(remote_id);
    early_file_only_.erase(remote_id);
    if (automatic_controller_ == remote_id) automatic_controller_.clear();
  }

  // Consume automatic activation once, on the first interactive controller's
  // host info. Repeated metadata or a later join must not undo an explicit exit.
  bool SetSupported(const std::string& remote_id, bool supported) {
    const auto entry = controllers_.find(remote_id);
    if (entry == controllers_.end()) return false;
    entry->second = supported && !IsWebController(remote_id);
    if (file_only_.contains(remote_id) || automatic_controller_ != remote_id)
      return false;
    automatic_controller_.clear();
    return CanEnable();
  }

  bool Supports(const std::string& remote_id) const {
    if (file_only_.contains(remote_id)) return false;
    const auto entry = controllers_.find(remote_id);
    return entry != controllers_.end() && entry->second;
  }

  bool CanEnable() const {
    bool has_interactive = false;
    for (const auto& [id, supported] : controllers_) {
      if (file_only_.contains(id)) continue;
      has_interactive = true;
      if (!supported) return false;
    }
    return has_interactive;
  }

 private:
  std::size_t InteractiveCount() const {
    std::size_t count = 0;
    for (const auto& [id, _] : controllers_) {
      if (!file_only_.contains(id)) ++count;
    }
    return count;
  }

  std::unordered_map<std::string, bool> controllers_;
  std::unordered_map<std::string, bool> early_support_;
  std::unordered_set<std::string> file_only_;
  std::unordered_map<std::string, bool> early_file_only_;
  std::string automatic_controller_;
};

}  // namespace crossdesk

#endif
