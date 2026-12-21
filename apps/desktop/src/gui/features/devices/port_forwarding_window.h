/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _PORT_FORWARDING_WINDOW_H_
#define _PORT_FORWARDING_WINDOW_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "application/window_work_area.h"
#include "config_center/theme_preference.h"
#include "crossdesk_ui.h"
#include "runtime/port_forward_runtime.h"

namespace crossdesk {

struct PortForwardWindowSnapshot {
  bool exists = false;
  bool connected = false;
  bool host_supported = false;
  bool host_policy_allowed = false;
  bool allow_lan_targets = false;
  bool can_open_desktop = false;
  bool can_open_file_transfer = false;
  bool link_direct = true;
  std::string link_badge;
  std::string peer_name;
};

class PortForwardingWindow {
 public:
  PortForwardingWindow(PortForwardRuntime& runtime, std::string remote_id,
                       std::string device_key, int language);

  void Show();
  void Hide();
  void SetTheme(ThemePreference preference);
  void UpdateLocalization(int language);
  void SetCopyWithoutSyncCallback(std::function<bool(std::string)> callback);
  void SetOpenDesktopCallback(std::function<void()> callback);
  void SetOpenFileTransferCallback(std::function<void()> callback);
  void SetClosedCallback(std::function<void()> callback);

  // Syncs live connection/capability/rule status. Returns false when the
  // session no longer exists and the owner should discard this window.
  bool Tick(const PortForwardWindowSnapshot& snapshot);
  bool Visible() const { return window_->window().is_visible(); }

 private:
  void ShowWhenReady();
  void HandleAddRule(const std::string& label, const std::string& local_port,
                     const std::string& remote_host,
                     const std::string& remote_port,
                     const std::string& ssh_user, bool auto_start);
  void HandleToggleRule(const std::string& rule_id, bool enable);
  void HandleDeleteRule(const std::string& rule_id);
  bool HandleCopyRuleCommand(const std::string& rule_id);
  void HandleOpenSshTerminal(const std::string& rule_id);
  void RefreshRules(bool force = false);
  bool CopyTextLocalOnly(const std::string& text) const;
  std::string LocalizedError(const std::string& code) const;

  PortForwardRuntime& runtime_;
  std::string remote_id_;
  std::string device_key_;
  int language_ = 0;
  bool show_pending_ = false;
  bool connected_ = false;
  bool host_supported_ = false;
  bool host_policy_allowed_ = false;
  bool allow_lan_targets_ = false;
  uint64_t last_status_revision_ = UINT64_MAX;
  std::chrono::steady_clock::time_point next_metrics_refresh_{};

  window_work_area::WindowFit fit_;
  slint::ComponentHandle<ui::PortForwardingWindow> window_ =
      ui::PortForwardingWindow::create();
  std::shared_ptr<slint::VectorModel<ui::PortForwardRuleEntry>> rules_model_ =
      std::make_shared<slint::VectorModel<ui::PortForwardRuleEntry>>();
  std::vector<PortForwardRuleView> cached_rules_;

  std::function<bool(std::string)> copy_without_sync_;
  std::function<void()> on_open_desktop_;
  std::function<void()> on_open_file_transfer_;
  std::function<void()> on_closed_;
};

}  // namespace crossdesk

#endif  // _PORT_FORWARDING_WINDOW_H_
