/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include "features/devices/port_forwarding_window.h"

#include <SDL3/SDL_clipboard.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <optional>
#include <string_view>

extern unsigned char fa_solid_900_ttf[];
extern unsigned int fa_solid_900_ttf_len;

#include "application/window_presentation.h"
#include "features/devices/port_forward_ssh_launcher.h"
#include "localization.h"
#include "ui/model_update.h"
#include "ui/ui_localization.h"
#include "ui/ui_theme.h"

#if defined(__APPLE__)
#include "platform/window_drag.h"
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "platform/windows/gui/stream_titlebar.h"
#endif

namespace crossdesk {
namespace {

slint::SharedString UiText(std::string_view value) {
  return slint::SharedString(value);
}

std::string TrimWhitespace(std::string_view input) {
  std::size_t begin = 0;
  while (begin < input.size() &&
         std::isspace(static_cast<unsigned char>(input[begin]))) {
    ++begin;
  }
  std::size_t end = input.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(input[end - 1]))) {
    --end;
  }
  return std::string(input.substr(begin, end - begin));
}

std::optional<uint16_t> ParseStrictPort(std::string_view text,
                                        bool allow_zero) {
  const std::string trimmed = TrimWhitespace(text);
  if (trimmed.empty()) {
    return allow_zero ? std::optional<uint16_t>(0) : std::nullopt;
  }
  int value = -1;
  const auto parsed = std::from_chars(trimmed.data(),
                                      trimmed.data() + trimmed.size(), value);
  if (parsed.ec != std::errc{} ||
      parsed.ptr != trimmed.data() + trimmed.size()) {
    return std::nullopt;
  }
  const int min_port = allow_zero ? 0 : 1;
  if (value < min_port || value > 65535) return std::nullopt;
  return static_cast<uint16_t>(value);
}

std::string FormatTransferBytes(uint64_t bytes) {
  const char* units[] = {"B", "KB", "MB", "GB", "TB"};
  double value = static_cast<double>(bytes);
  int unit = 0;
  while (value >= 1024.0 && unit < 4) {
    value /= 1024.0;
    ++unit;
  }
  char text[64];
  std::snprintf(text, sizeof(text), unit ? "%.1f %s" : "%.0f %s", value,
                units[unit]);
  return text;
}

}  // namespace

PortForwardingWindow::PortForwardingWindow(PortForwardRuntime& runtime,
                                           std::string remote_id,
                                           std::string device_key, int language)
    : runtime_(runtime),
      remote_id_(std::move(remote_id)),
      device_key_(std::move(device_key)),
      language_(localization::detail::ClampLanguageIndex(language)) {
  window_->window().window_handle().register_font_from_data(
      fa_solid_900_ttf, fa_solid_900_ttf_len);
  window_->window().set_size(slint::LogicalSize({760, 520}));
  UpdateLocalization(language_);
  window_->set_rules(rules_model_);
  window_->set_draft_remote_host("127.0.0.1");

  window_->on_add_rule([this](slint::SharedString label,
                              slint::SharedString local_port,
                              slint::SharedString remote_host,
                              slint::SharedString remote_port,
                              slint::SharedString ssh_user, bool auto_start) {
    HandleAddRule(std::string(label), std::string(local_port),
                  std::string(remote_host), std::string(remote_port),
                  std::string(ssh_user), auto_start);
  });
  window_->on_toggle_rule([this](slint::SharedString id, bool enabled) {
    HandleToggleRule(std::string(id), enabled);
  });
  window_->on_delete_rule([this](slint::SharedString id) {
    HandleDeleteRule(std::string(id));
  });
  window_->on_copy_rule_command([this](slint::SharedString id) {
    return HandleCopyRuleCommand(std::string(id));
  });
  window_->on_open_ssh_terminal([this](slint::SharedString id) {
    HandleOpenSshTerminal(std::string(id));
  });
  window_->on_open_desktop([this] {
    if (on_open_desktop_) on_open_desktop_();
  });
  window_->on_open_file_transfer([this] {
    if (on_open_file_transfer_) on_open_file_transfer_();
  });
  window_->window().on_close_requested([this] {
    show_pending_ = false;
    window_->hide();
    if (on_closed_) on_closed_();
    return slint::CloseRequestResponse::KeepWindowShown;
  });

  RefreshRules(/*force=*/true);
}

void PortForwardingWindow::Show() {
  if (Visible()) {
    window_->window().set_minimized(false);
    return;
  }
  show_pending_ = true;
  ShowWhenReady();
}

void PortForwardingWindow::Hide() {
  show_pending_ = false;
  window_->hide();
}

void PortForwardingWindow::SetTheme(ThemePreference preference) {
  ui_theme::Apply(window_, preference);
#if defined(_WIN32)
  ConfigureWindowsNativeTitlebar(window_);
#endif
}

void PortForwardingWindow::UpdateLocalization(int language) {
  language_ = ui_localization::ApplyPortForwardingWindowStrings(window_, language);
  RefreshRules(/*force=*/true);
}

void PortForwardingWindow::SetCopyWithoutSyncCallback(
    std::function<bool(std::string)> callback) {
  copy_without_sync_ = std::move(callback);
}

void PortForwardingWindow::SetOpenDesktopCallback(
    std::function<void()> callback) {
  on_open_desktop_ = std::move(callback);
}

void PortForwardingWindow::SetOpenFileTransferCallback(
    std::function<void()> callback) {
  on_open_file_transfer_ = std::move(callback);
}

void PortForwardingWindow::SetClosedCallback(std::function<void()> callback) {
  on_closed_ = std::move(callback);
}

void PortForwardingWindow::ShowWhenReady() {
  if (!show_pending_ || !NativeWindowReady(window_->window())) return;
#if defined(__APPLE__)
  if (!ConfigureOpaqueWindowChrome(window_->window().appkit_view())) return;
#elif defined(_WIN32)
  ConfigureWindowsNativeTitlebar(window_);
#endif
  auto& window = window_->window();
  if (!window.is_fullscreen() && !window.is_maximized()) {
    const auto display = window_work_area::DisplayOf(window);
    if (const auto area = window_work_area::Query(display, window.scale_factor())) {
      auto size = window_work_area::CurrentSize(window);
      if (size.width <= 0 || size.height <= 0) size = {760, 520};
      fit_.Remember(display, *area);
      fit_.Fit(window_, *area, size, &window);
    }
  }
  show_pending_ = false;
  window_->show();
}

bool PortForwardingWindow::Tick(const PortForwardWindowSnapshot& snapshot) {
  if (!snapshot.exists) {
    show_pending_ = false;
    window_->set_connected(false);
    window_->hide();
    return false;
  }

  connected_ = snapshot.connected;
  host_supported_ = snapshot.host_supported;
  host_policy_allowed_ = snapshot.host_policy_allowed;
  allow_lan_targets_ = snapshot.allow_lan_targets;

  window_->set_connected(snapshot.connected);
  window_->set_host_supported(snapshot.host_supported);
  window_->set_host_policy_allowed(snapshot.host_policy_allowed);
  window_->set_allow_lan_targets(snapshot.allow_lan_targets);
  window_->set_can_open_desktop(snapshot.can_open_desktop);
  window_->set_can_open_file_transfer(snapshot.can_open_file_transfer);
  window_->set_link_direct(snapshot.link_direct);
  const auto badge = UiText(snapshot.link_badge);
  if (window_->get_link_badge() != badge) window_->set_link_badge(badge);
  const auto peer = UiText(snapshot.peer_name);
  if (window_->get_peer_name() != peer) window_->set_peer_name(peer);

  ShowWhenReady();

  auto& window = window_->window();
  if (Visible() && !window.is_fullscreen() && !window.is_maximized()) {
    if (const auto area = fit_.Changed(window)) {
      fit_.Fit(window_, *area, window_work_area::CurrentSize(window));
    }
  }

  RefreshRules(/*force=*/false);
  return true;
}

void PortForwardingWindow::HandleAddRule(const std::string& label,
                                         const std::string& local_port,
                                         const std::string& remote_host,
                                         const std::string& remote_port,
                                         const std::string& ssh_user,
                                         bool auto_start) {
  if (!connected_ || !host_supported_ || !host_policy_allowed_) return;

  const auto parsed_local = ParseStrictPort(local_port, /*allow_zero=*/true);
  if (!parsed_local) {
    window_->set_form_error(
        UiText(localization::Literal("端口范围须为 1–65535", language_)));
    return;
  }
  const auto parsed_remote = ParseStrictPort(remote_port, /*allow_zero=*/false);
  if (!parsed_remote) {
    window_->set_form_error(
        UiText(localization::Literal("端口范围须为 1–65535", language_)));
    return;
  }

  const std::string trimmed_label = TrimWhitespace(label);
  if (!IsValidPortForwardRuleLabel(trimmed_label)) {
    window_->set_form_error(
        UiText(localization::Literal("保存失败，请重试", language_)));
    return;
  }

  std::string target_host =
      allow_lan_targets_ ? TrimWhitespace(remote_host) : std::string("127.0.0.1");
  if (target_host.empty()) target_host = "127.0.0.1";
  if (!IsValidPortForwardRemoteHost(target_host)) {
    window_->set_form_error(
        UiText(localization::Literal("无效的远端主机地址", language_)));
    return;
  }

  const std::string trimmed_user = TrimWhitespace(ssh_user);
  if (!IsValidPortForwardSshUser(trimmed_user)) {
    window_->set_form_error(
        UiText(localization::Literal("无效的 SSH 用户名", language_)));
    return;
  }

  PortForwardSavedRule rule{};
  rule.label = trimmed_label;
  rule.local_port = *parsed_local;
  rule.remote_host = target_host;
  rule.remote_port = *parsed_remote;
  rule.ssh_user = trimmed_user;
  rule.auto_start = auto_start;

  std::string error_code;
  if (!runtime_.AddAndStartRule(remote_id_, device_key_, std::move(rule),
                                allow_lan_targets_, &error_code)) {
    window_->set_form_error(UiText(LocalizedError(error_code)));
    RefreshRules(/*force=*/true);
    return;
  }

  window_->set_form_error("");
  window_->set_notice("");
  window_->set_notice_error(false);
  window_->set_draft_label("");
  window_->set_draft_local_port("");
  window_->set_draft_remote_port("");
  window_->set_draft_ssh_user("");
  if (!allow_lan_targets_) {
    window_->set_draft_remote_host("127.0.0.1");
  }
  RefreshRules(/*force=*/true);
}

void PortForwardingWindow::HandleToggleRule(const std::string& rule_id,
                                            bool enable) {
  if (rule_id.empty()) return;
  if (!enable) {
    runtime_.StopRule(remote_id_, rule_id);
    window_->set_notice("");
    window_->set_notice_error(false);
    RefreshRules(/*force=*/true);
    return;
  }
  if (!connected_ || !host_supported_ || !host_policy_allowed_) return;
  std::string error_code;
  if (!runtime_.StartRule(remote_id_, device_key_, rule_id, allow_lan_targets_,
                          &error_code)) {
    window_->set_notice(UiText(LocalizedError(error_code)));
    window_->set_notice_error(true);
  } else {
    window_->set_notice("");
    window_->set_notice_error(false);
  }
  RefreshRules(/*force=*/true);
}

void PortForwardingWindow::HandleDeleteRule(const std::string& rule_id) {
  if (rule_id.empty()) return;
  runtime_.RemoveRule(remote_id_, device_key_, rule_id);
  RefreshRules(/*force=*/true);
}

bool PortForwardingWindow::CopyTextLocalOnly(const std::string& text) const {
  if (text.empty()) return false;
  if (copy_without_sync_) {
    return copy_without_sync_(text);
  }
  return SDL_SetClipboardText(text.c_str());
}

bool PortForwardingWindow::HandleCopyRuleCommand(const std::string& rule_id) {
  const auto it = std::find_if(
      cached_rules_.begin(), cached_rules_.end(),
      [&](const PortForwardRuleView& item) { return item.saved.id == rule_id; });
  if (it == cached_rules_.end()) return false;
  const int effective_port = it->bound_local_port > 0
                                 ? static_cast<int>(it->bound_local_port)
                                 : static_cast<int>(it->saved.local_port);
  const bool is_ssh = port_forward_ui::IsSshPortForwardRule(
      it->saved.remote_port, it->saved.ssh_user);
  const auto text = port_forward_ui::BuildPortForwardCopyText(
      effective_port, is_ssh, it->saved.ssh_user);
  if (!text) return false;
  return CopyTextLocalOnly(*text);
}

void PortForwardingWindow::HandleOpenSshTerminal(const std::string& rule_id) {
  if (!connected_ || !host_supported_ || !host_policy_allowed_) return;
  const auto it = std::find_if(
      cached_rules_.begin(), cached_rules_.end(),
      [&](const PortForwardRuleView& item) { return item.saved.id == rule_id; });
  if (it == cached_rules_.end()) return;
  if (it->state != 1 || it->bound_local_port == 0) return;

  const int bound_port = static_cast<int>(it->bound_local_port);
  if (!port_forward_ui::IsValidPortNumber(bound_port) ||
      !IsValidPortForwardSshUser(it->saved.ssh_user)) {
    window_->set_notice(
        UiText(localization::Literal("无效的 SSH 用户名", language_)));
    window_->set_notice_error(true);
    return;
  }

  if (port_forward_ui::LaunchSshTerminal(bound_port, it->saved.ssh_user)) {
    window_->set_notice("");
    window_->set_notice_error(false);
    return;
  }

  // Fallback: copy validated SSH command to local clipboard without remote sync.
  const auto command = port_forward_ui::BuildPortForwardCopyText(
      bound_port, /*is_ssh=*/true, it->saved.ssh_user);
  if (command && CopyTextLocalOnly(*command)) {
    window_->set_notice(UiText(
        localization::Literal("未检测到可用终端，已复制 SSH 命令", language_)));
    window_->set_notice_error(false);
  } else {
    window_->set_notice(
        UiText(localization::Literal("保存失败，请重试", language_)));
    window_->set_notice_error(true);
  }
}

void PortForwardingWindow::RefreshRules(bool force) {
  const auto now = std::chrono::steady_clock::now();
  const uint64_t rev = runtime_.StatusRevision();
  const bool metrics_due = now >= next_metrics_refresh_;
  if (!force && rev == last_status_revision_ && !metrics_due) {
    return;
  }
  last_status_revision_ = rev;
  next_metrics_refresh_ = now + std::chrono::milliseconds(500);

  cached_rules_ = runtime_.GetClientRules(remote_id_, device_key_);
  std::vector<ui::PortForwardRuleEntry> rows;
  rows.reserve(cached_rules_.size());

  for (const auto& rule : cached_rules_) {
    ui::PortForwardRuleEntry entry{};
    entry.id = UiText(rule.saved.id);
    entry.label = UiText(rule.saved.label);
    entry.local_port = static_cast<int>(rule.saved.local_port);
    entry.bound_port = static_cast<int>(rule.bound_local_port);
    entry.remote_host = UiText(rule.saved.remote_host);
    entry.remote_port = static_cast<int>(rule.saved.remote_port);
    entry.ssh_user = UiText(rule.saved.ssh_user);
    entry.auto_start = rule.saved.auto_start;
    entry.enabled = rule.enabled;
    entry.status = static_cast<int>(rule.state);
    entry.active_connections = static_cast<int>(rule.active_connections);
    if (rule.bytes_sent > 0 || rule.bytes_received > 0 ||
        rule.active_connections > 0) {
      entry.bytes_sent_text = UiText(FormatTransferBytes(rule.bytes_sent));
      entry.bytes_received_text =
          UiText(FormatTransferBytes(rule.bytes_received));
    }
    if (rule.state == 2 ||
        (rule.state == 1 && rule.last_error != port_forward::ErrorCode::Ok)) {
      const std::string code = PortForwardRuntime::MapEngineErrorCode(
          rule.last_error, rule.error_message, /*bind_error=*/rule.state == 2);
      entry.error_text = UiText(LocalizedError(code));
    }
    const bool is_ssh = port_forward_ui::IsSshPortForwardRule(
        rule.saved.remote_port, rule.saved.ssh_user);
    entry.is_ssh = is_ssh;
#if defined(_WIN32) || defined(__APPLE__) || \
    (defined(__linux__) && !defined(__OHOS__))
    entry.can_open_terminal = is_ssh;
#else
    entry.can_open_terminal = false;
#endif
    rows.push_back(std::move(entry));
  }

  ui::UpdateModelRows(*rules_model_, std::move(rows));
}

std::string PortForwardingWindow::LocalizedError(
    const std::string& code) const {
  if (code == "port_in_use") {
    return localization::Literal("本地端口已被占用", language_);
  }
  if (code == "policy_denied") {
    return localization::Literal("被控端已关闭端口转发功能。", language_);
  }
  if (code == "target_forbidden") {
    return localization::Literal("远端拒绝访问该目标地址", language_);
  }
  if (code == "limit_exceeded") {
    return localization::Literal("已达到单设备规则数量上限", language_);
  }
  if (code == "save_failed" || code == "invalid_device" ||
      code == "not_found") {
    return localization::Literal("保存失败，请重试", language_);
  }
  if (code == "invalid_rule") {
    return localization::Literal("无效的远端主机地址", language_);
  }
  if (code == "connect_refused" || code == "connect_timeout") {
    return localization::Literal("无法连接目标端口", language_);
  }
  if (code == "protocol_error" || code == "engine_unavailable") {
    return localization::Literal("连接失败", language_);
  }
  return code;
}

}  // namespace crossdesk
