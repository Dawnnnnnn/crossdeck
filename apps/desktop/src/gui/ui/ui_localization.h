/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _UI_LOCALIZATION_H_
#define _UI_LOCALIZATION_H_

#include <slint.h>

#include <string>

#include "../../config_center/slint_backend_preference.h"
#include "../../privacy/privacy_screen_mode.h"
#include "../runtime/connection_mode_classifier.h"
#include "crossdesk_ui.h"
#include "localization.h"

namespace crossdesk::ui_localization {

inline slint::SharedString Text(const std::string& value) {
  return slint::SharedString(value);
}

inline const std::string& ConnectionModeLabel(
    gui_detail::ConnectionModeKind kind, int language_index) {
  const int language =
      localization::detail::ClampLanguageIndex(language_index);
  switch (kind) {
    case gui_detail::ConnectionModeKind::LanDirect:
      return localization::Literal("LAN 直连", language);
    case gui_detail::ConnectionModeKind::VirtualLanDirect:
      return localization::Literal("虚拟内网直连", language);
    case gui_detail::ConnectionModeKind::Ipv6Direct:
      return localization::Literal("IPv6 直连", language);
    case gui_detail::ConnectionModeKind::Ipv6DirectTcp:
      return localization::Literal("IPv6 直连 (TCP)", language);
    case gui_detail::ConnectionModeKind::PublicDirect:
      return localization::Literal("公网直连", language);
    case gui_detail::ConnectionModeKind::PublicDirectIp:
      return localization::Literal("公网直连 (IP)", language);
    case gui_detail::ConnectionModeKind::PublicDirectTcp:
      return localization::Literal("公网直连 (TCP)", language);
    case gui_detail::ConnectionModeKind::RelayUdp:
      return localization::Literal("UDP 中继", language);
    case gui_detail::ConnectionModeKind::RelayTcp:
      return localization::Literal("TCP 中继", language);
    case gui_detail::ConnectionModeKind::RelayTls:
      return localization::Literal("TLS 中继", language);
    case gui_detail::ConnectionModeKind::RelayPeer:
      return localization::Literal("中继 (对端)", language);
    case gui_detail::ConnectionModeKind::RelayUnknown:
      return localization::Literal("中继", language);
    case gui_detail::ConnectionModeKind::Unknown:
    default:
      return localization::Literal("未知", language);
  }
}

template <typename Component>
void ApplyServerStrings(const Component& component, int language_index) {
  const int language = localization::detail::ClampLanguageIndex(language_index);
  auto& strings = component->template global<ui::ServerStrings>();
  const auto& badge = localization::Literal("被控中 · {0} 台", language);
  const auto count = badge.find("{0}");
  strings.set_controlled_prefix(Text(badge.substr(0, count)));
  strings.set_controlled_suffix(Text(count == std::string::npos ? "" : badge.substr(count + 3)));
  strings.set_heading(Text(localization::server_heading[language]));
  strings.set_connected(Text(localization::server_connected[language]));
  strings.set_send_file(Text(localization::server_send_file[language]));
  strings.set_disconnect(Text(localization::server_disconnect[language]));
  strings.set_disconnect_one(Text(localization::disconnect[language]));
  strings.set_disconnect_all(Text(localization::server_disconnect_all[language]));
  strings.set_confirm_disconnect(Text(localization::server_confirm_disconnect[language]));
  strings.set_cancel(Text(localization::cancel[language]));
}

inline int ApplyMainWindowStrings(
    const slint::ComponentHandle<ui::MainWindow>& window,
    int language_index) {
  const int language =
      localization::detail::ClampLanguageIndex(language_index);
  auto& gallery = window->global<ui::GalleryStrings>();
  gallery.set_language(language);
  const auto& retry = localization::Literal("请在 {0} 秒后重试", language);
  const auto split = retry.find("{0}");
  gallery.set_retry_prefix(Text(retry.substr(0, split)));
  gallery.set_retry_suffix(Text(split == std::string::npos ? "" : retry.substr(split + 3)));
  std::vector<slint::SharedString> literals;
  for (const auto* key : localization::detail::kSlintLiterals)
    literals.push_back(Text(localization::Literal(key, language)));
  gallery.set_texts(std::make_shared<slint::VectorModel<slint::SharedString>>(literals));
  std::vector<slint::SharedString> languages;
  for (const auto& option : localization::GetSupportedLanguages())
    languages.push_back(Text(option.display_name));
  languages.push_back(Text(localization::Literal("跟随系统", language)));
  window->set_language_options(std::make_shared<slint::VectorModel<slint::SharedString>>(languages));
  window->set_theme_options(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector{Text(localization::Literal("跟随系统主题", language)),
                  Text(localization::Literal("亮色", language)),
                  Text(localization::Literal("暗色", language))}));
  window->set_codec_options(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector{Text(localization::Literal("自动（推荐）", language)),
                  Text("H.265"),
                  Text("H.264"),
                  Text("AV1")}));
  window->set_update_mode_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::vector{
          Text(localization::Literal("后台下载并提醒", language)),
          Text(localization::Literal("空闲时自动安装", language)),
          Text(localization::Literal("仅手动检查", language))}));
  window->set_turn_mode_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::vector{
          Text(localization::Literal("自动（优先 P2P 直连）", language)),
          Text(localization::Literal("仅 P2P 直连", language)),
          Text(localization::Literal("强制中继（自动协议）", language)),
          Text(localization::Literal("强制 UDP 中继", language)),
          Text(localization::Literal("强制 TCP 中继", language))}));
  window->set_key_mapping_preset_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::vector{
          Text(localization::Literal("原始按键", language)),
          Text(localization::Literal("快捷键习惯", language)),
          Text(localization::Literal("物理位置", language))}));
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  std::vector<slint::SharedString> backends{
      Text(localization::Literal("自动", language)),
      SlintBackendName(SlintBackendPreference::gpu),
      SlintBackendName(SlintBackendPreference::software)};
  window->set_slint_backend_options(std::make_shared<slint::VectorModel<slint::SharedString>>(backends));
#endif
  auto& trust = window->global<ui::TrustStrings>();
  trust.set_pairing_required(Text(localization::trust_pairing_required[language]));
  trust.set_title(Text(localization::Literal("可信设备", language)));
  trust.set_only(Text(localization::Literal("仅允许可信设备控制", language)));
  trust.set_manage(Text(localization::Literal("管理可信设备", language)));
  trust.set_copy(Text(localization::Literal("复制配对信息", language)));
  trust.set_import_title(Text(localization::Literal("添加可信设备", language)));
  trust.set_add(Text(localization::Literal("添加", language)));
  trust.set_placeholder(Text(localization::Literal("粘贴控制端的配对信息", language)));
  trust.set_confirm(Text(localization::Literal("请核对控制端指纹。", language)));
  trust.set_saved(Text(localization::Literal("已信任的设备", language)));
  trust.set_sharing(Text(localization::Literal("本机配对信息", language)));
  trust.set_show_fingerprint(Text(localization::Literal("查看指纹", language)));
  trust.set_hide_fingerprint(Text(localization::Literal("收起指纹", language)));
  trust.set_empty(Text(localization::Literal("暂无可信设备", language)));
  trust.set_candidates(Text(localization::Literal("可添加的已连接设备", language)));
  trust.set_trust(Text(localization::Literal("信任此设备", language)));
  trust.set_remove(Text(localization::Literal("移除信任", language)));
  trust.set_close(Text(localization::message_close[language]));
  auto& feedback = window->global<ui::FeedbackStrings>();
  feedback.set_title(Text(localization::Literal("反馈与建议", language)));
  feedback.set_copy_current(Text(localization::Literal("复制诊断 ID", language)));
  feedback.set_copy_failure(Text(localization::Literal("复制最近故障信息", language)));
  feedback.set_copied(Text(localization::Literal("已复制到剪贴板", language)));
  feedback.set_copy_failed(Text(localization::Literal("复制失败，请重试", language)));
  feedback.set_github(Text(localization::Literal("前往 GitHub 反馈", language)));
  feedback.set_github_hint(Text(localization::Literal("报告问题或提出功能建议。", language)));
  feedback.set_export(Text(localization::Literal("导出诊断日志", language)));
  feedback.set_export_hint(Text(localization::Literal("将 CrossDesk、MiniRTC 日志和基本版本信息保存为 ZIP 文件。", language)));
  feedback.set_exporting(Text(localization::Literal("正在导出…", language)));
  feedback.set_attachment_hint(Text(localization::Literal("请在 GitHub Issue 中附上导出的 ZIP 日志包，便于排查问题。", language)));
  feedback.set_close(Text(localization::message_close[language]));
  auto& strings = window->global<ui::UiStrings>();
  strings.set_built_in_microphone(Text(localization::built_in_microphone[language]));
  strings.set_receive_microphone(Text(localization::receive_microphone[language]));
  strings.set_microphone_setup_description(Text(localization::microphone_setup_description[language]));
  strings.set_microphone_restart_description(Text(localization::microphone_restart_description[language]));
  strings.set_microphone_package_description(Text(localization::microphone_package_description[language]));
  strings.set_system_permissions(Text(localization::system_permissions[language]));
  strings.set_manage_system_permissions(Text(localization::manage_system_permissions[language]));
  strings.set_permission_migration_running(Text(localization::permission_migration_running[language]));
  strings.set_permission_migration_failed(Text(localization::permission_migration_failed[language]));
  strings.set_retry_permission_migration(Text(localization::retry_permission_migration[language]));
  strings.set_permission_later(Text(localization::permission_later[language]));
  strings.set_window_minimize(Text(localization::window_minimize[language]));
  strings.set_window_maximize(Text(localization::window_maximize[language]));
  strings.set_window_restore(Text(localization::window_restore[language]));
  strings.set_window_close(Text(localization::window_close[language]));
  strings.set_save(Text(localization::save[language]));
  strings.set_copyright(Text(localization::copyright_notice[language]));
  strings.set_license(Text(localization::license_notice[language]));
  auto& messages = window->global<ui::MessageStrings>();
  messages.set_messages(Text(localization::messages[language]));
  messages.set_unread(Text(localization::message_unread[language]));
  messages.set_read(Text(localization::message_read[language]));
  messages.set_read_all(Text(localization::message_read_all[language]));
  messages.set_empty(Text(localization::message_empty[language]));
  messages.set_select_message(Text(localization::message_select[language]));
  messages.set_retry(Text(localization::Literal("重试", language)));
  messages.set_loading(Text(localization::message_loading[language]));
  messages.set_read_save_error(Text(localization::message_read_save_error[language]));
  messages.set_close(Text(localization::message_close[language]));
  messages.set_delete_message(Text(localization::message_delete[language]));
  messages.set_delete_title(Text(localization::message_delete_title[language]));
  messages.set_delete_confirmation(Text(localization::message_delete_confirmation[language]));
  messages.set_delete_error(Text(localization::message_delete_error[language]));
  messages.set_cancel(Text(localization::cancel[language]));

  strings.set_local_desktop(Text(localization::local_desktop[language]));
  strings.set_remote_desktop(Text(localization::remote_desktop[language]));
  strings.set_view_only(Text(localization::Literal("仅观看", language)));
  strings.set_recent_connections(
      Text(localization::recent_connections[language]));
  strings.set_local_id(Text(localization::local_id[language]));
  strings.set_device_name(Text(localization::device_name[language]));
  strings.set_remote_id(Text(localization::remote_id[language]));
  strings.set_online(Text(localization::online[language]));
  strings.set_offline(Text(localization::offline[language]));
  strings.set_password(Text(localization::password[language]));
  strings.set_refresh_password(Text(localization::refresh_password[language]));
  strings.set_copied(
      Text(localization::local_id_copied_to_clipboard[language]));
  strings.set_connect(Text(localization::connect[language]));
  strings.set_remote_app(Text(localization::Literal("应用远控", language)));
  strings.set_file_transfer(Text(localization::Literal("文件传输", language)));
  strings.set_port_forwarding(Text(localization::Literal("端口转发", language)));
  strings.set_remote_update_check(Text(localization::Literal("检查 / 远程升级", language)));
  strings.set_remote_update_desktop_only(Text(localization::Literal("远程升级仅支持 Windows、macOS 与 Linux 桌面被控端。", language)));
  strings.set_remote_update_upgrade_now(Text(localization::Literal("立即远程升级", language)));
  strings.set_remote_update_open_desktop(Text(localization::Literal("打开远控桌面以确认授权", language)));
  strings.set_remote_update_retry(Text(localization::Literal("重试", language)));
  strings.set_extended_display_connect(Text(localization::Literal("作为拓展屏连接", language)));
  strings.set_extended_display_windows_only(Text(localization::Literal("当前拓展屏模式仅支持 Windows 宿主机。", language)));
  strings.set_extended_display_placement(Text(localization::Literal("相对主机位置", language)));
  strings.set_extended_display_left(Text(localization::Literal("左侧", language)));
  strings.set_extended_display_right(Text(localization::Literal("右侧", language)));
  strings.set_extended_display_top(Text(localization::Literal("上方", language)));
  strings.set_extended_display_bottom(Text(localization::Literal("下方", language)));
  strings.set_extended_display_host_screen(Text(localization::Literal("主屏", language)));
  strings.set_extended_display_secondary_screen(Text(localization::Literal("拓展屏", language)));
  strings.set_extended_display_resolution(Text(localization::resolution[language]));
  strings.set_extended_display_custom_width(Text(localization::Literal("宽度", language)));
  strings.set_extended_display_custom_height(Text(localization::Literal("高度", language)));
  strings.set_extended_display_custom_resolution_hint(Text(localization::Literal("范围：320–4096 × 240–4096（偶数像素）", language)));
  strings.set_extended_display_hidpi_hint(Text(localization::Literal("高分屏推荐选用本机原生分辨率并调整缩放比例（如 150%–200%），兼顾锐利清晰与更大视野。", language)));
  strings.set_extended_display_dpi(Text(localization::Literal("缩放比例 (DPI)", language)));
  strings.set_extended_display_reset_position(Text(localization::Literal("重置为自动贴边", language)));
  strings.set_extended_display_refresh_rate(Text(localization::Literal("刷新率", language)));
  strings.set_extended_display_allow_input(Text(localization::Literal("允许本机键鼠反向操控拓展屏", language)));
  strings.set_extended_display_allow_input_hint(Text(localization::Literal("关闭后仅作为副屏显示（仍完整呈现宿主机鼠标指针）。", language)));
  strings.set_extended_display_start(Text(localization::Literal("连接拓展屏", language)));
  strings.set_extended_display_share_entry(Text(localization::Literal("拓展屏", language)));
  strings.set_extended_display_share_tooltip(Text(localization::Literal("添加拓展屏 / 拓展屏分享", language)));
  strings.set_extended_display_share_title(Text(localization::Literal("本机拓展屏分享", language)));
  strings.set_extended_display_share_subtitle(Text(localization::Literal("将另一台电脑或 Android 平板变成这台设备的无线拓展屏。", language)));
  strings.set_extended_display_share_steps_title(Text(localization::Literal("两步接入拓展屏", language)));
  strings.set_extended_display_share_step_1(Text(localization::Literal("在另一台电脑或 Android 平板上打开 CrossDeck，使用上方本机 ID 与访问密码连接本机。", language)));
  strings.set_extended_display_share_step_2(Text(localization::Literal("在对方设备首页卡片的三点菜单（⋯）中点击「作为拓展屏连接」即可扩展本机桌面。", language)));
  strings.set_extended_display_share_refresh(Text(localization::Literal("刷新状态", language)));
  strings.set_extended_display_share_temp_password(Text(localization::Literal("生成临时密码", language)));
  strings.set_open_remote_desktop(Text(localization::Literal("打开远程桌面", language)));
  strings.set_send_file(Text(localization::Literal("发送文件", language)));
  strings.set_port_forward_mode_label(Text(localization::Literal("端口转发", language)));
  strings.set_port_forward_mode_hint(Text(localization::Literal(
      "允许已鉴权的控制端通过安全 TCP 隧道访问本机端口服务。", language)));
  strings.set_port_forward_mode_disabled(Text(localization::Literal("未开启", language)));
  strings.set_port_forward_mode_loopback(Text(localization::Literal("仅本机 (127.0.0.1)", language)));
  strings.set_port_forward_mode_lan(Text(localization::Literal("本机与局域网", language)));
  strings.set_port_forward_lan_warning(Text(localization::Literal(
      "局域网模式允许远端控制端访问本机所在局域网内的其他设备，请仅在需要时开启。", language)));
  window->set_port_forward_mode_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::vector{
          Text(localization::Literal("未开启", language)),
          Text(localization::Literal("仅本机 (127.0.0.1)", language)),
          Text(localization::Literal("本机与局域网", language))}));
  strings.set_remote_shell_mode_label(
      Text(localization::Literal("远程终端（CLI Shell）", language)));
  strings.set_remote_shell_mode_hint(Text(localization::Literal(
      "允许已鉴权的控制端通过加密通道打开本机原生终端（Bash / zsh / PowerShell），默认禁用。",
      language)));
  strings.set_remote_shell_mode_disabled(
      Text(localization::Literal("禁用（默认）", language)));
  strings.set_remote_shell_mode_prompt(
      Text(localization::Literal("连接时确认", language)));
  strings.set_remote_shell_mode_enabled(
      Text(localization::Literal("允许", language)));
  strings.set_remote_shell_allow_warning(Text(localization::Literal(
      "允许模式将无需逐次确认即可向已鉴权控制端开放本机命令行权限，请仅在受信任环境开启。",
      language)));
  strings.set_remote_shell_active_sessions_label(
      Text(localization::Literal("当前活跃远程终端会话", language)));
  window->set_remote_shell_mode_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::vector{
          Text(localization::Literal("禁用（默认）", language)),
          Text(localization::Literal("连接时确认", language)),
          Text(localization::Literal("允许", language))}));
  strings.set_settings(Text(localization::settings[language]));
  strings.set_about(Text(localization::about[language]));
  strings.set_sponsorship_title(Text(localization::sponsorship_title[language]));
  strings.set_sponsor_via_afdian(Text(localization::sponsor_via_afdian[language]));
  strings.set_ok(Text(localization::ok[language]));
  strings.set_bitrate_warning(Text(localization::Literal(
      "读取本地配置时，以下无效的起始码率已回落到默认值。", language)));
  strings.set_cancel(Text(localization::cancel[language]));
  strings.set_new_password(Text(localization::new_password[language]));
  strings.set_invalid_password(Text(localization::password_format_invalid[language]));
  strings.set_edit_alias(
      Text(localization::input_connection_alias[language]));
  strings.set_delete_connection(
      Text(localization::delete_connection[language]));
  strings.set_confirm_delete(
      Text(localization::confirm_delete_connection[language]));
  strings.set_language(Text(localization::language[language]));
  strings.set_codec(Text(localization::video_encode_format[language]));
  strings.set_theme_mode(Text(localization::Literal("主题模式", language)));
  strings.set_slint_backend(Text(localization::slint_backend[language]));
  strings.set_slint_backend_hint(Text(localization::slint_backend_hint[language]));
  strings.set_desktop_rate_control(Text(localization::desktop_rate_control[language]));
  strings.set_desktop_rate_control_hint(Text(localization::desktop_rate_control_hint[language]));
  strings.set_use_remote_cursor(Text(localization::use_remote_cursor[language]));
  strings.set_clipboard_sync(Text(localization::clipboard_sync[language]));
  strings.set_clipboard_sync_hint(Text(localization::clipboard_sync_hint[language]));
  strings.set_pause_video_when_minimized(
      Text(localization::pause_video_when_minimized[language]));
  strings.set_pause_video_when_minimized_hint(
      Text(localization::pause_video_when_minimized_hint[language]));
  strings.set_roughtime(Text(localization::roughtime[language]));
  strings.set_force_relay(Text(localization::force_relay[language]));
  strings.set_proxy_credential_hint(Text(localization::proxy_credential_hint[language]));
  strings.set_proxy_host_pending(Text(localization::proxy_host_pending[language]));
  strings.set_network_proxy(Text(localization::network_proxy[language]));
  strings.set_proxy_off(Text(localization::proxy_off[language]));
  strings.set_proxy_system(Text(localization::proxy_system[language]));
  strings.set_proxy_manual(Text(localization::proxy_manual[language]));
  strings.set_proxy_legacy(Text(localization::proxy_legacy[language]));
  strings.set_proxy_user(Text(localization::proxy_user[language]));
  strings.set_proxy_password(Text(localization::proxy_password[language]));
  strings.set_proxy_check(Text(localization::proxy_check[language]));
  strings.set_proxy_address(Text(localization::proxy_address[language]));
  strings.set_signaling_proxy_label(Text(localization::signaling_proxy[language]));
  strings.set_signaling_proxy_hint(Text(localization::signaling_proxy_hint[language]));
  strings.set_signal_server_label(Text(localization::signal_server_label[language]));
  strings.set_server_manage(Text(localization::server_manage[language]));
  strings.set_server_name(Text(localization::server_name[language]));
  strings.set_server_add(Text(localization::server_add[language]));
  strings.set_server_remove(Text(localization::server_remove[language]));
  strings.set_server_keep(Text(localization::server_keep[language]));
  strings.set_server_reuse(Text(localization::server_reuse[language]));
  strings.set_self_hosted(
      Text(localization::self_hosted_server_config[language]));
  strings.set_autostart(Text(localization::enable_autostart[language]));
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  strings.set_keep_awake(Text(localization::keep_awake[language]));
  strings.set_keep_awake_hint(Text(localization::keep_awake_hint[language]));
  window->set_keep_awake_options(std::make_shared<slint::VectorModel<slint::SharedString>>(
      std::vector{Text(localization::Literal("未开启", language)),
                  Text(localization::Literal("仅接通电源时", language)),
                  Text(localization::Literal("始终", language))}));
#endif
  strings.set_daemon(Text(localization::enable_daemon[language]));
  strings.set_auto_download_updates(Text(localization::auto_download_updates[language]));
#ifdef _WIN32
  strings.set_auto_download_updates_hint(Text(localization::windows_auto_download_updates_hint[language]));
#else
  strings.set_auto_download_updates_hint(Text(localization::auto_download_updates_hint[language]));
#endif
  strings.set_auto_install_updates(Text(localization::auto_install_updates[language]));
  strings.set_auto_install_updates_hint(Text(localization::auto_install_updates_hint[language]));
  strings.set_update_mirror(Text(localization::Literal("更新下载源", language)));
  strings.set_update_mirror_hint(Text(localization::Literal(
      "选择检查与下载 GitHub 更新的来源。自动优选会优先直连，失败时自动回退至内置加速源。",
      language)));
  strings.set_update_mirror_auto(Text(localization::Literal("自动优选", language)));
  strings.set_update_mirror_direct(Text(localization::Literal("直连 GitHub", language)));
  window->set_update_mirror_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::vector{
          Text(localization::Literal("自动优选", language)),
          Text(localization::Literal("直连 GitHub", language)),
          Text("gh-proxy.com"),
          Text("gh-proxy.org"),
          Text("hk.gh-proxy.org"),
          Text("ghproxy.icu"),
          Text("wget.la")}));
  strings.set_save_remote_previews(Text(localization::save_remote_previews[language]));
  strings.set_unknown_platform(Text(localization::unknown_platform[language]));
  strings.set_privacy_local_unlock(Text(localization::privacy_local_unlock[language]));
  strings.set_auto_virtual_display(Text(localization::auto_virtual_display[language]));
  strings.set_immersive_fullscreen(Text(localization::immersive_fullscreen[language]));
  strings.set_immersive_fullscreen_hint(Text(localization::immersive_fullscreen_hint[language]));
#if defined(_WIN32) || defined(__APPLE__)
  strings.set_privacy_mode(Text(localization::Literal("隐私屏模式", language)));
  std::vector<slint::SharedString> privacy_modes;
  std::vector<bool> privacy_modes_enabled;
  std::vector<slint::SharedString> privacy_unified{
      Text(localization::Literal("关闭", language))};
  std::vector<bool> privacy_unified_enabled{true};
  for (auto mode : kPrivacyScreenModes) {
    const bool supported = IsPrivacyScreenModeSupported(mode);
    privacy_modes_enabled.push_back(supported);
    privacy_unified_enabled.push_back(supported);
    switch (mode) {
      case PrivacyScreenMode::cover:
        privacy_modes.emplace_back(localization::Literal("隐私提示画面", language));
        privacy_unified.emplace_back(localization::Literal("隐私提示画面", language));
        break;
      case PrivacyScreenMode::black:
        privacy_modes.emplace_back(localization::Literal("纯黑画面", language));
        privacy_unified.emplace_back(localization::Literal("纯黑画面", language));
        break;
      case PrivacyScreenMode::display_off:
        privacy_modes.emplace_back(localization::Literal("关闭实体显示器", language));
        privacy_unified.emplace_back(localization::Literal("关闭实体显示器", language));
        break;
    }
  }
  window->set_privacy_mode_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(privacy_modes)));
  window->set_privacy_modes_enabled(
      std::make_shared<slint::VectorModel<bool>>(std::move(privacy_modes_enabled)));
  window->set_privacy_unified_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(privacy_unified)));
  window->set_privacy_unified_enabled(
      std::make_shared<slint::VectorModel<bool>>(std::move(privacy_unified_enabled)));
#else
  window->set_privacy_unified_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(std::vector{
          Text(localization::Literal("关闭", language)),
          Text(localization::Literal("隐私提示画面", language))}));
  window->set_privacy_unified_enabled(
      std::make_shared<slint::VectorModel<bool>>(std::vector{true, true}));
#endif
  strings.set_mute_local_audio(Text(localization::mute_local_audio[language]));
  strings.set_capture_all_audio_outputs(Text(localization::capture_all_audio_outputs[language]));
  strings.set_capture_all_audio_outputs_hint(Text(localization::capture_all_audio_outputs_hint[language]));
  strings.set_privacy_on_connect(Text(localization::privacy_on_connect[language]));
  strings.set_lock_on_disconnect(Text(localization::lock_on_disconnect[language]));
  strings.set_file_save_path(
      Text(localization::file_transfer_save_path[language]));
  strings.set_default_desktop(Text(localization::default_desktop[language]));
  strings.set_server_host(
      Text(localization::self_hosted_server_address[language]));
  strings.set_server_port(
      Text(localization::self_hosted_server_port[language]));
  strings.set_version(Text(localization::version[language]));
  strings.set_signal_connected(Text(localization::signal_connected[language]));
  strings.set_signal_checking(Text(localization::signal_checking[language]));
  strings.set_signal_disconnected(
      Text(localization::signal_disconnected[language]));
  strings.set_tls_error(Text(localization::signal_tls_cert_error[language]));
  strings.set_register_device(Text(localization::register_device[language]));
  strings.set_confirm_register_device(Text(localization::confirm_register_device[language]));
  strings.set_identity_rejected(Text(localization::identity_rejected[language]));
  strings.set_signal_reconnect(
      Text(localization::signal_reconnect[language]));
  strings.set_signal_reconnecting(
      Text(localization::signal_reconnecting[language]));
  strings.set_server_upgrading(Text(localization::server_upgrading[language]));
  strings.set_update_available(
      Text(localization::new_version_available[language]));
  strings.set_new_version(Text(localization::new_version[language]));
  strings.set_install_new_version(Text(localization::install_new_version[language]));
  strings.set_check_for_updates(Text(localization::check_for_updates[language]));
  strings.set_checking_for_updates(
      Text(localization::checking_for_updates[language]));
  strings.set_up_to_date(Text(localization::up_to_date[language]));
  strings.set_update_check_failed(
      Text(localization::update_check_failed[language]));
  strings.set_update_check_certificate_error(
      Text(localization::update_check_certificate_error[language]));
  strings.set_release_notes(Text(localization::release_notes[language]));
  strings.set_view_release_notes(Text(localization::view_release_notes[language]));
  strings.set_download(Text(localization::manual_download[language]));
  strings.set_install_update(Text(localization::install_update[language]));
  strings.set_retry_update(Text(localization::retry_update[language]));
  strings.set_install_update_confirm(
      Text(localization::install_update_confirm[language]));
  strings.set_input_password(Text(localization::input_password[language]));
  strings.set_reinput_password(Text(localization::reinput_password[language]));
  strings.set_remember_password(
      Text(localization::remember_password[language]));
  strings.set_validate_password(
      Text(localization::validate_password[language]));
  strings.set_request_permissions(
      Text(localization::request_permissions[language]));
  strings.set_permission_required(
      Text(localization::permission_required_message[language]));
  strings.set_screen_recording_permission(
      Text(localization::screen_recording_permission[language]));
  strings.set_accessibility_permission(
      Text(localization::accessibility_permission[language]));
  strings.set_wayland_notice_title(
      Text(localization::wayland_notice_title[language]));
  strings.set_wayland_notice_subtitle(
      Text(localization::wayland_notice_subtitle[language]));
  strings.set_wayland_permission_title(
      Text(localization::wayland_permission_title[language]));
  strings.set_wayland_notice_message(
      Text(localization::wayland_notice_message[language]));
  strings.set_wayland_recommendation_title(
      Text(localization::wayland_recommendation_title[language]));
  strings.set_wayland_recommendation_message(
      Text(localization::wayland_recommendation_message[language]));
  strings.set_wayland_notice_acknowledge(
      Text(localization::wayland_notice_acknowledge[language]));
  strings.set_service_setup_title(
      Text(localization::windows_service_setup_title[language]));
  strings.set_service_setup_message(
      Text(localization::windows_service_setup_message[language]));
  strings.set_service_settings_label(
      Text(localization::windows_service_settings_label[language]));
  strings.set_install_service(
      Text(localization::install_windows_service[language]));
  strings.set_service_installed(
      Text(localization::windows_service_installed[language]));
  strings.set_repair_service(
      Text(localization::repair_windows_service[language]));
  strings.set_service_repair_title(
      Text(localization::windows_service_repair_title[language]));
  strings.set_service_repair_message(
      Text(localization::windows_service_repair_message[language]));
  strings.set_do_not_remind(
      Text(localization::do_not_remind_again[language]));
  strings.set_notification(Text(localization::notification[language]));
  strings.set_service_suppressed_message(
      Text(localization::windows_service_prompt_suppressed_message[language]));
  strings.set_self_hosted_settings(
      Text(localization::self_hosted_server_settings[language]));
  strings.set_access_website(Text(localization::access_website[language]));
  strings.set_release_date_label(Text(localization::release_date[language]));
  strings.set_later(Text(localization::cancel[language]));
  strings.set_settings_nav_general(Text(localization::Literal("常规", language)));
  strings.set_settings_nav_host_security(Text(localization::Literal("被控与安全", language)));
  strings.set_settings_nav_control_shortcuts(Text(localization::Literal("操控与快捷键", language)));
  strings.set_settings_nav_advanced(Text(localization::Literal("高级设置", language)));
  strings.set_settings_group_appearance(Text(localization::Literal("外观与语言", language)));
  strings.set_settings_group_daily(Text(localization::Literal("常规协作与系统", language)));
  strings.set_settings_group_host_protection(Text(localization::Literal("被控端行为与隐私", language)));
  strings.set_settings_group_host_access(Text(localization::Literal("预览与可信访问", language)));
  strings.set_settings_group_key_mapping(Text(localization::Literal("跨端键位映射", language)));
  strings.set_settings_group_shortcuts(Text(localization::Literal("功能快捷键", language)));
  strings.set_settings_group_adv_video(Text(localization::Literal("视频与编码", language)));
  strings.set_settings_group_adv_network(Text(localization::Literal("网络与自建服务器", language)));
  strings.set_settings_group_adv_tunnel(Text(localization::Literal("安全隧道与外设", language)));
  strings.set_settings_group_adv_diagnostics(Text(localization::Literal("更新源与诊断", language)));
  strings.set_update_mode_label(Text(localization::Literal("软件更新方式", language)));
  strings.set_update_mode_hint(Text(localization::Literal("选择检测到新版本时的自动下载与安装策略。", language)));
  strings.set_privacy_unified_label(Text(localization::Literal("被控隐私屏", language)));
  strings.set_privacy_unified_hint(Text(localization::Literal("设备被远程控制时自动遮蔽本地屏幕，防止旁人窥视。", language)));
  strings.set_clear_previews(Text(localization::Literal("清除预览图", language)));
  strings.set_clear_previews_done(Text(localization::Literal("已清除全部连接预览图", language)));
  strings.set_key_mapping_default_label(Text(localization::Literal("默认映射方案", language)));
  strings.set_key_mapping_default_hint(Text(localization::Literal("用于新建跨平台远程连接；单台设备仍可在会话内单独覆盖。", language)));
  strings.set_shortcuts_hint(Text(localization::Literal("点击右侧按键框后按下组合键即可修改（按 Esc 取消，按 Backspace 清除）。老板键可一键隐藏或恢复全部窗口。", language)));
  strings.set_shortcut_recording_prompt(Text(localization::Literal("请按下组合键…", language)));
  strings.set_shortcut_unbound(Text(localization::Literal("未设置", language)));
  strings.set_shortcut_clear(Text(localization::Literal("清除", language)));
  strings.set_shortcut_reset_all(Text(localization::Literal("恢复默认快捷键", language)));
  strings.set_shortcut_conflict_hint(Text(localization::Literal("该快捷键与其他动作冲突", language)));
  strings.set_codec_auto(Text(localization::Literal("自动（推荐）", language)));
  strings.set_turn_mode_label(Text(localization::Literal("中继转发策略", language)));
  strings.set_turn_mode_hint(Text(localization::Literal("默认自动优先 P2P 直连并在失败时自动回退中继；仅在严苛防火墙或排障时手动切换。", language)));
  strings.set_roughtime_auto_hint(Text(localization::Literal("日常保持关闭即可；仅在检测到 TLS 证书时间异常时会自动校验，可在此手动常开。", language)));
  strings.set_allow_remote_update_label(Text(localization::Literal("允许控制端发起远程升级", language)));
  strings.set_allow_remote_update_hint(Text(localization::Literal("允许已通过身份校验的控制端检查并触发本机客户端更新。", language)));
  strings.set_reset_device_memories_label(Text(localization::Literal("重置所有设备显示与操控记忆", language)));
  strings.set_reset_device_memories_action(Text(localization::Literal("一键重置", language)));
  strings.set_reset_device_memories_done(Text(localization::Literal("已重置所有设备的画质、分辨率、窗口与操控记忆", language)));
  strings.set_gallery_settings_title(Text(localization::Literal("桌面墙画质与带宽设置", language)));
  return language;
}

template <typename Window>
inline int ApplyStreamWindowStrings(
    const slint::ComponentHandle<Window>& window, int language_index) {
  const int language =
      localization::detail::ClampLanguageIndex(language_index);
  auto& strings = window->template global<ui::StreamStrings>();
  strings.set_window_minimize(Text(localization::window_minimize[language]));
  strings.set_window_maximize(Text(localization::window_maximize[language]));
  strings.set_window_restore(Text(localization::window_restore[language]));
  strings.set_window_close(Text(localization::window_close[language]));
  strings.set_remote_update_title(Text(localization::remote_update_title[language]));
  strings.set_remote_update(Text(localization::remote_update[language]));
  strings.set_remote_update_dismiss(Text(localization::remote_update_dismiss[language]));
  strings.set_remote_dpi(Text(localization::Literal("缩放比例 (DPI)", language)));
  strings.set_remote_update_action(Text(localization::Literal("远程升级被控端", language)));
  strings.set_remote_update_check_button(Text(localization::Literal("检查被控端更新", language)));
  strings.set_remote_update_upgrade_now(Text(localization::Literal("立即远程升级", language)));
  strings.set_remote_update_confirm_title(Text(localization::Literal("确认远程升级被控端", language)));
  strings.set_remote_update_confirm_start(Text(localization::Literal("开始升级", language)));
  strings.set_remote_update_cancel_reconnect(Text(localization::Literal("取消重连", language)));
  strings.set_open_display_window(Text(localization::Literal("在独立窗口中打开", language)));
  strings.set_cannot_open_display_window(Text(localization::Literal("无法将此屏幕分离为独立窗口。", language)));
  strings.set_display_window_quality_hint(Text(localization::Literal("同时显示多路画面可能会影响画质体验。", language)));
  strings.set_privacy_unlocked_title(Text(localization::privacy_unlocked_title[language]));
  strings.set_privacy_unlocked_message(Text(localization::privacy_unlocked_message[language]));
  strings.set_privacy_unlock_confirm(Text(localization::privacy_unlock_confirm[language]));
  strings.set_privacy_unlock_lock(Text(localization::privacy_unlock_lock[language]));
  strings.set_privacy_enable(Text(localization::privacy_enable[language]));
  strings.set_privacy_disable(Text(localization::privacy_disable[language]));
  strings.set_view_only(Text(localization::Literal("仅观看", language)));
  strings.set_view_only_notice(Text(localization::Literal("当前处于仅观看模式", language)));
  strings.set_enable_view_only(Text(localization::Literal("开启仅观看", language)));
  strings.set_send_shortcut(Text(localization::send_shortcut[language]));
  strings.set_resume_control(Text(localization::Literal("恢复控制", language)));
  strings.set_settings(Text(localization::settings[language]));
  strings.set_game_mode(Text(localization::Literal("游戏模式", language)));
#ifdef __APPLE__
  constexpr auto exit_shortcut = "Control+Option+Return";
#else
  constexpr auto exit_shortcut = "Ctrl+Alt+Enter";
#endif
  strings.set_exit_game_mode(Text(localization::Literal("退出游戏模式", language) + " (" + exit_shortcut + ")"));
  auto exit_hint = localization::Literal("按 {0} 退出游戏模式", language);
  if (const auto pos = exit_hint.find("{0}"); pos != std::string::npos)
    exit_hint.replace(pos, 3, exit_shortcut);
  strings.set_game_mode_exit_hint(Text(exit_hint));
  strings.set_mouse_sensitivity(Text(localization::mouse_sensitivity[language]));
  strings.set_game_mouse_sensitivity(
      Text(localization::game_mouse_sensitivity[language]));
  strings.set_game_mouse_always_lock(
      Text(localization::Literal("始终锁定游戏鼠标", language)));
  strings.set_game_mouse_always_lock_hint(Text(localization::Literal(
      "开启后全程使用相对锁定（适合自绘指针的游戏）；关闭则按远端指针显隐智能切换。",
      language)));
  strings.set_gamepad_passthrough(
      Text(localization::Literal("游戏手柄透传", language)));
  strings.set_gamepad_rumble(
      Text(localization::Literal("手柄震动反馈", language)));
  strings.set_wheel_sensitivity(Text(localization::wheel_sensitivity[language]));
  strings.set_true_color_444(
      Text(localization::Literal("真彩模式 (4:4:4)", language)));
  strings.set_hdr_10bit(
      Text(localization::Literal("HDR 10-bit", language)));
  strings.set_render_sharpness(
      Text(localization::Literal("画面锐化", language)));
  strings.set_sharpness_off(
      Text(localization::Literal("关", language)));
  strings.set_sharpness_standard(
      Text(localization::Literal("标准", language)));
  strings.set_sharpness_text_enhance(
      Text(localization::Literal("文字增强", language)));
  strings.set_render_scale_mode(
      Text(localization::Literal("显示缩放", language)));
  strings.set_scale_mode_fit(
      Text(localization::Literal("铺满", language)));
  strings.set_scale_mode_integer(
      Text(localization::Literal("整数倍", language)));
  strings.set_scale_mode_original(
      Text(localization::Literal("1:1 原始", language)));
  strings.set_auto_match_resolution(
      Text(localization::Literal("自动匹配本机分辨率", language)));
  strings.set_keyboard(Text(localization::Literal("键盘", language)));
  auto& mapping = window->template global<ui::MappingStrings>();
  mapping.set_title(Text(localization::Literal("按键映射", language)));
  mapping.set_source(Text(localization::Literal("本地按键", language)));
  mapping.set_target(Text(localization::Literal("远端按键", language)));
  mapping.set_scheme(Text(localization::Literal("映射方案", language)));
  mapping.set_plain(Text(localization::Literal("原始按键", language)));
  mapping.set_shortcuts(Text(localization::Literal("快捷键习惯", language)));
  mapping.set_physical(Text(localization::Literal("物理位置", language)));
  mapping.set_custom(Text(localization::Literal("自定义", language)));
  mapping.set_reset(Text(localization::Literal("恢复默认", language)));
  mapping.set_save(Text(localization::Literal("保存", language)));
  mapping.set_cancel(Text(localization::Literal("取消", language)));
  mapping.set_device(Text(localization::Literal("仅此设备", language)));
  mapping.set_notice(Text(localization::Literal("部分快捷键可能只在本机生效，远端不会响应。", language)));
  strings.set_invert_wheel(Text(localization::invert_wheel[language]));
  strings.set_global_keyboard_hook(Text(localization::Literal("转发系统快捷键（全局键盘钩子）", language)));
  strings.set_local_ime(Text(localization::Literal("本机输入法", language)));
  strings.set_video_settings_unavailable(
      Text(localization::video_settings_unavailable[language]));
  strings.set_video_quality(Text(localization::video_quality[language]));
  strings.set_frame_rate(Text(localization::video_frame_rate[language]));
  strings.set_remote_resolution(Text(localization::resolution[language]));
  strings.set_adaptation_policy(
      Text(localization::video_adaptation_policy[language]));
  strings.set_quality_low(Text(localization::Literal("低 (4M)", language)));
  strings.set_quality_medium(Text(localization::Literal("中 (10M)", language)));
  strings.set_quality_high(Text(localization::Literal("高 (20M)", language)));
  strings.set_quality_ultra(Text(localization::Literal("超清 (35M)", language)));
  strings.set_quality_original(Text(localization::Literal("原画 (50M)", language)));
  strings.set_priority_frame_rate(
      Text(localization::video_priority_frame_rate[language]));
  strings.set_priority_quality(
      Text(localization::video_priority_quality[language]));
  strings.set_priority_balanced(
      Text(localization::video_priority_balanced[language]));
  strings.set_audio(Text(localization::audio_capture[language]));
  strings.set_receive_remote_audio(Text(localization::Literal("接收远程声音", language)));
  strings.set_host_local_audio(Text(localization::Literal("被控端外放声音", language)));
  strings.set_host_local_audio_on(Text(localization::Literal("被控端外放已开启", language)));
  strings.set_host_local_audio_muted(Text(localization::Literal("被控端已静音", language)));
  strings.set_host_audio_mute_failed(Text(localization::Literal("切换被控端外放声音失败", language)));
  strings.set_clipboard_enable(Text(localization::clipboard_enable[language]));
  strings.set_clipboard_disable(Text(localization::clipboard_disable[language]));
  strings.set_clipboard_global_off(Text(localization::Literal("请先在设置中开启剪贴板同步", language)));
  strings.set_mute(Text(localization::mute[language]));
  strings.set_select_file(Text(localization::select_file[language]));
  strings.set_port_forwarding(Text(localization::Literal("端口转发", language)));
  strings.set_show_stats(
      Text(localization::show_net_traffic_stats[language]));
  strings.set_hide_stats(
      Text(localization::hide_net_traffic_stats[language]));
  strings.set_fullscreen(Text(localization::fullscreen[language]));
  strings.set_fullscreen_window(Text(localization::Literal("全屏显示此窗口", language)));
  strings.set_exit_fullscreen(Text(localization::exit_fullscreen[language]));
  strings.set_disconnect(Text(localization::disconnect[language]));
  strings.set_confirm_disconnect(
      Text(localization::stream_confirm_disconnect[language]));
  strings.set_automatic_lock_description(Text(localization::stream_automatic_lock[language]));
  strings.set_lock_remote(Text(localization::lock_remote[language]));
  strings.set_lock_and_disconnect(Text(localization::stream_lock_and_disconnect[language]));
  strings.set_other_controllers(Text(localization::stream_other_controllers[language]));
  strings.set_requesting_lock(Text(localization::stream_requesting_lock[language]));
  strings.set_lock_unconfirmed(Text(localization::stream_lock_unconfirmed[language]));
  strings.set_disconnect_description(
      Text(localization::stream_disconnect_description[language]));
  strings.set_cancel(Text(localization::cancel[language]));
  strings.set_file_transfer(
      Text(localization::file_transfer_progress[language]));
  strings.set_expand_control(Text(localization::expand_control_bar[language]));
  strings.set_collapse_control(
      Text(localization::collapse_control_bar[language]));
  strings.set_stats_in(Text(localization::in[language]));
  strings.set_stats_out(Text(localization::out[language]));
  strings.set_stats_loss_rate(Text(localization::loss_rate[language]));
  strings.set_display_fps_label(Text(localization::Literal("显示帧率", language)));
  strings.set_decode_fps_label(Text(localization::Literal("解码帧率", language)));
  strings.set_target_fps_label(Text(localization::Literal("目标帧率", language)));
  strings.set_stats_resolution(Text(localization::resolution[language]));
  strings.set_stats_video_latency(Text(localization::video_latency[language]));
  strings.set_stats_connection_latency(Text(localization::connection_latency[language]));
  strings.set_stats_connection_mode(
      Text(localization::connection_mode[language]));
  strings.set_stats_local_endpoint(Text(localization::Literal("本端地址", language)));
  strings.set_stats_remote_endpoint(Text(localization::Literal("对端地址", language)));
  strings.set_stats_controller(Text(localization::Literal("控制端", language)));
  strings.set_stats_host(Text(localization::Literal("被控端", language)));
  strings.set_stats_capture(Text(localization::Literal("采集方式", language)));
  strings.set_stats_encoder(Text(localization::remote_video_encoder[language]));
  strings.set_stats_decoder(Text(localization::local_video_decoder[language]));
  strings.set_stats_encryption(
      Text(localization::transport_encryption[language]));
  strings.set_stats_encryption_enabled(
      Text(localization::transport_encryption_enabled[language]));
  strings.set_stats_encryption_disabled(
      Text(localization::transport_encryption_disabled[language]));
  strings.set_stats_nat(Text("NAT"));
  strings.set_stats_punch(Text(localization::Literal("打洞", language)));
  strings.set_stats_port_mapping_label(
      Text(localization::Literal("端口映射", language)));
  strings.set_stats_degrade(Text(localization::Literal("自动降级", language)));
  strings.set_stats_firewall_blocked(
      Text(localization::Literal("防火墙拦截", language)));
  strings.set_stats_route_auto_optimizing(
      Text(localization::stats_route_auto_optimizing[language]));
#ifdef __APPLE__
  constexpr auto hud_shortcut = "Control+Option+H";
#else
  constexpr auto hud_shortcut = "Ctrl+Alt+H";
#endif
  strings.set_game_hud_label(
      Text(localization::Literal("全屏状态浮窗", language) + " (" + hud_shortcut + ")"));
  strings.set_game_hud_off(Text(localization::Literal("关", language)));
  strings.set_game_hud_translucent(Text(localization::Literal("半透明", language)));
  strings.set_game_hud_transparent(Text(localization::Literal("全透明", language)));
  strings.set_game_hud_video_label(Text(localization::Literal("画面", language)));
  strings.set_game_hud_rtt_label(Text(localization::Literal("网络", language)));
  strings.set_game_hud_fps_label(Text(localization::Literal("FPS", language)));
  strings.set_game_hud_bitrate_label(Text(localization::Literal("码率", language)));
  strings.set_remote_app_mode(Text(localization::Literal("应用模式", language)));
  strings.set_remote_app_switch(Text(localization::Literal("切换应用", language)));
  strings.set_remote_app_exit(Text(localization::Literal("切回全桌面", language)));
  strings.set_remote_app_picker_title(Text(localization::Literal("选择远端应用窗口", language)));
  strings.set_remote_app_refresh(Text(localization::Literal("刷新", language)));
  strings.set_remote_app_loading(Text(localization::Literal("正在获取远端窗口列表…", language)));
  strings.set_remote_app_empty(Text(localization::Literal("暂无可选择的远端应用窗口", language)));
  strings.set_remote_app_minimized(Text(localization::Literal("已最小化", language)));
  strings.set_remote_app_current(Text(localization::Literal("当前", language)));
  strings.set_remote_app_seamless(Text(localization::Literal("无边框无缝模式", language)));
  strings.set_remote_app_show_titlebar(Text(localization::Literal("切换标准顶栏", language)));
  strings.set_remote_app_enter_seamless(Text(localization::Literal("切换无缝模式", language)));
  strings.set_remote_app_move_window(Text(localization::Literal("拖动窗口", language)));
  strings.set_remote_app_open_new_window(Text(localization::Literal("在新窗口打开", language)));
  strings.set_remote_app_close_window(Text(localization::Literal("关闭应用窗口", language)));
  strings.set_extended_display_badge(Text(localization::Literal("拓展屏", language)));
  strings.set_extended_display_left(Text(localization::Literal("左", language)));
  strings.set_extended_display_right(Text(localization::Literal("右", language)));
  strings.set_extended_display_top(Text(localization::Literal("上", language)));
  strings.set_extended_display_bottom(Text(localization::Literal("下", language)));
  strings.set_extended_display_input_on(Text(localization::Literal("允许操控", language)));
  strings.set_extended_display_input_off(Text(localization::Literal("仅显示", language)));
  strings.set_extended_display_install_driver(Text(localization::Literal("一键在宿主机安装虚拟屏驱动", language)));
  strings.set_extended_display_retry(Text(localization::Literal("重试", language)));
  strings.set_extended_display_disconnect(Text(localization::Literal("断开拓展屏", language)));
  strings.set_bar_display(Text(localization::Literal("显示 / 多屏", language)));
  strings.set_bar_picture(Text(localization::Literal("画面与画质", language)));
  strings.set_bar_control(Text(localization::Literal("操控与快捷键", language)));
  strings.set_bar_more(Text(localization::Literal("更多", language)));
  strings.set_tab_picture(Text(localization::Literal("画面", language)));
  strings.set_tab_control(Text(localization::Literal("操控", language)));
  strings.set_tab_connection(Text(localization::Literal("连接与诊断", language)));
  strings.set_quality_preset_title(Text(localization::Literal("画质场景", language)));
  strings.set_quality_preset_custom(Text(localization::Literal("自定义", language)));
  strings.set_preset_smart_title(Text(localization::Literal("智能均衡", language)));
  strings.set_preset_smart_desc(Text(localization::Literal("推荐 · 清晰流畅平衡", language)));
  strings.set_preset_office_title(Text(localization::Literal("办公文字", language)));
  strings.set_preset_office_desc(Text(localization::Literal("4:4:4 · 锐利文字", language)));
  strings.set_preset_cinema_title(Text(localization::Literal("影视原画", language)));
  strings.set_preset_cinema_desc(Text(localization::Literal("高码率 · HDR", language)));
  strings.set_preset_esports_title(Text(localization::Literal("极速电竞", language)));
  strings.set_preset_esports_desc(Text(localization::Literal("高帧率 · 低延迟", language)));
  strings.set_advanced_video_section(Text(localization::Literal("高级画质参数", language)));
  strings.set_quick_shortcuts_section(Text(localization::Literal("快捷组合键", language)));
  strings.set_gaming_peripherals_section(Text(localization::Literal("游戏与外设", language)));
  strings.set_sensitivity_section(Text(localization::Literal("灵敏度微调", language)));
  strings.set_network_diag_section(Text(localization::Literal("专业链路诊断", language)));
  strings.set_floating_stats_card(Text(localization::Literal("浮动网络监控卡", language)));
  strings.set_hide_floating_ball_fs(Text(localization::Literal("全屏时隐藏悬浮球", language)));
  strings.set_hide_floating_ball_fs_hint(Text(localization::Literal("鼠标停靠边缘 0.6 秒或按快捷键即可唤出", language)));
  strings.set_color_conflict_title(Text(localization::Literal("切换色彩模式？", language)));
  strings.set_color_conflict_to_hdr(Text(localization::Literal("HDR 10-bit 与真彩模式 (4:4:4) 不可同时开启。是否立即关闭 4:4:4 并开启 HDR 10-bit？", language)));
  strings.set_color_conflict_to_444(Text(localization::Literal("真彩模式 (4:4:4) 与 HDR 10-bit 不可同时开启。是否立即关闭 HDR 10-bit 并开启真彩模式 (4:4:4)？", language)));
  strings.set_color_conflict_switch(Text(localization::Literal("一键切换", language)));
  strings.set_reconnect_retry_now(Text(localization::Literal("立即重试", language)));
  strings.set_remote_lock_title(Text(localization::Literal("检测到远端已锁屏", language)));
  strings.set_remote_lock_unlock(Text(localization::Literal("一键解锁", language)));
  strings.set_remote_lock_unlocking(Text(localization::Literal("解锁中…", language)));
  strings.set_remote_lock_dismiss(Text(localization::Literal("关闭", language)));
  strings.set_file_drop_hint(Text(localization::Literal("松开即可发送至远端窗口或默认接收目录", language)));
  return language;
}

inline int ApplyPortForwardingWindowStrings(
    const slint::ComponentHandle<ui::PortForwardingWindow>& window,
    int language_index) {
  const int language =
      localization::detail::ClampLanguageIndex(language_index);
  ui::PortForwardingStrings strings{};
  strings.title = Text(localization::Literal("端口转发", language));
  strings.open_desktop = Text(localization::Literal("打开远程桌面", language));
  strings.open_file_transfer = Text(localization::Literal("文件传输", language));
  strings.presets_label = Text(localization::Literal("常用预设", language));
  strings.preset_ssh = Text("SSH (22)");
  strings.preset_rdp = Text("RDP (3389)");
  strings.preset_http = Text("HTTP (80)");
  strings.preset_https = Text("HTTPS (443)");
  strings.preset_web = Text("Web (8080)");
  strings.local_port_label = Text(localization::Literal("本地端口", language));
  strings.local_port_placeholder = Text(localization::Literal("自动 (0)", language));
  strings.remote_host_label = Text(localization::Literal("远端主机", language));
  strings.remote_port_label = Text(localization::Literal("远端端口", language));
  strings.rule_name_label = Text(localization::Literal("备注（可选）", language));
  strings.rule_name_placeholder = Text(localization::Literal("例如 SSH", language));
  strings.ssh_user_label = Text(localization::Literal("SSH 用户名（可选）", language));
  strings.ssh_user_placeholder = Text(localization::Literal("例如 root", language));
  strings.auto_start_label = Text(localization::Literal("连接时自动启动", language));
  strings.add_and_start = Text(localization::Literal("添加并启动", language));
  strings.loopback_bind_hint = Text(localization::Literal("本地监听仅绑定 127.0.0.1。", language));
  strings.lan_targets_disabled_hint =
      Text(localization::Literal("远端当前仅允许转发至本机 127.0.0.1。", language));
  strings.status_listening = Text(localization::Literal("监听中", language));
  strings.status_stopped = Text(localization::Literal("已停止", language));
  strings.status_error = Text(localization::Literal("异常", language));
  strings.connections_suffix = Text(localization::Literal("活跃连接", language));
  strings.copy_ssh = Text(localization::Literal("复制 SSH", language));
  strings.copy_address = Text(localization::Literal("复制地址", language));
  strings.copied = Text(localization::Literal("已复制", language));
  strings.open_terminal = Text(localization::Literal("打开终端", language));
  strings.start_rule = Text(localization::Literal("启动", language));
  strings.stop_rule = Text(localization::Literal("停止", language));
  strings.delete_rule = Text(localization::Literal("删除", language));
  strings.empty_title = Text(localization::Literal("暂无端口转发规则", language));
  strings.empty_hint = Text(localization::Literal(
      "点击上方预设或填写本地与远端端口即可开始转发。", language));
  strings.policy_disabled_notice =
      Text(localization::Literal("被控端已关闭端口转发功能。", language));
  strings.unsupported_notice =
      Text(localization::Literal("当前远端版本不支持端口转发。", language));
  strings.disconnected_notice =
      Text(localization::Literal("连接已断开，请重新连接以继续端口转发。", language));
  strings.rules_section_title = Text(localization::Literal("转发规则", language));
  window->set_strings(strings);
  return language;
}

}  // namespace crossdesk::ui_localization


#endif
