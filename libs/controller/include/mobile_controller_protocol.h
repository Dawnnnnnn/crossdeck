/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-02
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MOBILE_CONTROLLER_PROTOCOL_H_
#define _MOBILE_CONTROLLER_PROTOCOL_H_

#include <minirtc.h>
#include <nlohmann/json.hpp>
#include <remote_action.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <string_view>

namespace crossdesk::mobile_controller {
inline std::string PrivacyMessage(int flag, bool block_local_input) {
  if (flag < 0 || flag > 3) return {};
  RemoteAction action{};
  action.type = privacy_command;
  action.pc = {static_cast<PrivacyCommandFlag>(flag), block_local_input};
  return action.to_json();
}
inline std::string PrivacyQueryMessage() {
  return PrivacyMessage(static_cast<int>(PrivacyCommandFlag::query), false);
}
inline std::string SecureAttentionMessage() {
  RemoteAction action{};
  action.type = service_command;
  action.c.flag = send_sas;
  return action.to_json();
}
inline std::string LockWorkstationMessage() {
  RemoteAction action{};
  action.type = service_command;
  action.c.flag = lock_workstation;
  return action.to_json();
}
// A position-free pointer packet. (dx, dy) are host display pixels and only
// travel with MouseFlag::move. Returns empty for values the host would reject.
inline std::string RelativeMouseMessage(int flag, float dx, float dy, int wheel) {
  if (flag < 0 || flag > static_cast<int>(MouseFlag::wheel_horizontal) ||
      !std::isfinite(dx) || !std::isfinite(dy)) return {};
  RemoteAction action{};
  action.type = mouse;
  action.m = {};
  action.m.s = wheel;
  action.m.flag = static_cast<MouseFlag>(flag);
  action.m.relative = true;
  if (action.m.flag == MouseFlag::move) {
    action.m.dx = dx;
    action.m.dy = dy;
  }
  return action.to_json();
}
inline std::string VideoSettingsMessage(int quality, int frame_rate, int preference,
                                        uint32_t request_id) {
  RemoteAction action{};
  action.type = video_settings;
  action.vs = VideoSettings{};
  action.vs.quality = quality;
  action.vs.frame_rate = frame_rate;
  action.vs.preference = preference;
  action.vs.request_id = request_id;
  return action.to_json();
}
inline std::string VideoSettingsMessage(int quality, int frame_rate, int preference,
                                        uint32_t request_id,
                                        bool host_supports_extended_video_quality) {
  if (quality < kMinVideoQuality || quality > kMaxVideoQuality) return {};
  const int clamped_quality = static_cast<int>(ClampVideoQualityForHost(
      static_cast<uint8_t>(quality), host_supports_extended_video_quality));
  return VideoSettingsMessage(clamped_quality, frame_rate, preference, request_id);
}

inline std::string DisconnectLockMessage(uint32_t request_id) {
  if (!request_id) return {};
  RemoteAction action{};
  action.type = disconnect_lock_request;
  action.lock_request_id = request_id;
  return action.to_json();
}
inline std::string DisplayResolutionMessage(int display_id, const std::string& display_key,
                                            int width, int height, uint32_t request_id) {
  RemoteAction action{};
  action.type = display_resolution;
  action.resolution_change = {display_id, display_key, {width, height}, request_id, false};
  return action.to_json();
}
inline std::string HostAudioCommandMessage(bool mute_local_output, uint32_t request_id) {
  RemoteAction action{};
  action.type = host_audio_command;
  action.hac = {mute_local_output, request_id};
  return action.to_json();
}
inline std::string AutoMatchResolutionMessage(bool enabled, int target_width, int target_height,
                                              bool allow_virtual_display, uint32_t request_id) {
  if (enabled && !ValidDisplayResolution({target_width, target_height})) return {};
  RemoteAction action{};
  action.type = ControlType::auto_match_resolution_command;
  action.amr = {enabled, enabled ? target_width : 0, enabled ? target_height : 0,
                allow_virtual_display, request_id};
  return action.to_json();
}
inline std::string DisplayDpiQueryMessage(int display_id, const std::string& display_key,
                                          uint32_t request_id = 0) {
  if (display_id < 0 || display_id >= kMaxResolutionDisplays ||
      display_key.size() > 1024 || display_key.find('\0') != std::string::npos) {
    return {};
  }
  RemoteAction action{};
  action.type = ControlType::display_dpi_command;
  action.display_dpi_cmd = {DisplayDpiCommandAction::query, display_id, display_key, 0, request_id};
  return action.to_json();
}
inline std::string DisplayDpiSetMessage(int display_id, const std::string& display_key,
                                        int dpi_percent, uint32_t request_id) {
  if (display_id < 0 || display_id >= kMaxResolutionDisplays ||
      display_key.size() > 1024 || display_key.find('\0') != std::string::npos ||
      dpi_percent < kMinWireDisplayDpiPercent || dpi_percent > kMaxWireDisplayDpiPercent) {
    return {};
  }
  RemoteAction action{};
  action.type = ControlType::display_dpi_command;
  action.display_dpi_cmd = {DisplayDpiCommandAction::set, display_id, display_key, dpi_percent,
                            request_id};
  return action.to_json();
}
inline std::string RemoteUpdateCommandMessage(RemoteUpdateAction update_action,
                                              uint32_t request_id) {
  if (update_action != RemoteUpdateAction::check_only &&
      update_action != RemoteUpdateAction::start_upgrade) {
    return {};
  }
  RemoteAction action{};
  action.type = ControlType::remote_update_command;
  action.remote_update_cmd = {update_action, request_id};
  return action.to_json();
}
inline std::string ReadyHostInfoMessage(
    const std::string& app_version,
    std::string_view preferred_display_resolutions_json,
    bool tunnel_only,
    bool file_transfer_only,
    bool remote_update_only,
    bool extended_display_only,
    const std::string& host_name = "CrossDesk Android",
    HostPlatform platform = HostPlatform::Android) {
  auto action = MakeHostInformation(host_name, {}, true, app_version, platform);
  action.i.supports_video_codec_status = true;
  action.i.supports_cursor_image = true;
  const bool no_screen_only =
      tunnel_only || file_transfer_only || remote_update_only;
  if (no_screen_only) {
    action.i.file_transfer_only = true;
    action.i.tunnel_only = tunnel_only;
    action.i.remote_update_only = remote_update_only;
  } else if (extended_display_only) {
    action.i.extended_display_only = true;
  } else if (!preferred_display_resolutions_json.empty()) {
    ParseDisplayResolutionPreferences(
        std::string(preferred_display_resolutions_json),
        action.preferred_display_resolutions);
  }
  const std::string encoded = action.to_json();
  FreeRemoteAction(action);
  return encoded;
}
inline std::string PromoteHeadlessForLegacyUpdateHostInfoMessage(
    const std::string& app_version,
    const std::string& host_name = "CrossDesk Android",
    HostPlatform platform = HostPlatform::Android) {
  auto action = MakeHostInformation(host_name, {}, true, app_version, platform);
  action.i.supports_video_codec_status = true;
  action.i.supports_cursor_image = true;
  action.i.file_transfer_only = false;
  action.i.tunnel_only = false;
  action.i.remote_update_only = false;
  action.i.extended_display_only = false;
  auto parsed = nlohmann::json::parse(action.to_json(), nullptr, false);
  FreeRemoteAction(action);
  if (!parsed.is_object() || !parsed.contains("host_info") ||
      !parsed["host_info"].is_object()) {
    return {};
  }
  parsed["host_info"]["file_transfer_only"] = false;
  parsed["host_info"]["tunnel_only"] = false;
  parsed["host_info"]["remote_update_only"] = false;
  return parsed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}
inline std::string PausedPreviewSubscriptionMessage(uint32_t request_id) {
  if (request_id == 0) return {};
  const nlohmann::json value = {
      {"type", "deskhub_preview"},
      {"version", 1},
      {"request_id", request_id},
      {"fps", 0},
      {"quality", 0},
      {"frame_rate", 30},
      {"preference", 0},
      {"audio", false},
  };
  return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}
inline std::string InteractivePreviewSubscriptionMessage(uint32_t request_id,
                                                         bool audio = true) {
  if (request_id == 0) return {};
  const nlohmann::json value = {
      {"type", "deskhub_preview"},
      {"version", 1},
      {"request_id", request_id},
      {"fps", 60},
      {"quality", 1},
      {"frame_rate", 30},
      {"preference", 1},
      {"audio", audio},
  };
  return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}
inline std::string ExtendedDisplayCommandMessage(
    int action_value, const std::string& request_id, int placement_value,
    int width, int height, int refresh_rate, int dpi_percent, bool allow_input,
    bool has_custom_position = false, int custom_left = 0, int custom_top = 0) {
  if (!ValidExtendedDisplayAction(static_cast<int64_t>(action_value)) ||
      !ValidExtendedDisplayPlacement(static_cast<int64_t>(placement_value))) {
    return {};
  }
  ExtendedDisplayCommand raw{};
  raw.action = static_cast<ExtendedDisplayAction>(action_value);
  raw.request_id = request_id;
  raw.placement = static_cast<ExtendedDisplayPlacement>(placement_value);
  raw.width = width;
  raw.height = height;
  raw.refresh_rate = refresh_rate;
  raw.dpi_percent = dpi_percent;
  raw.allow_input = allow_input;
  raw.has_custom_position = has_custom_position;
  raw.custom_left = custom_left;
  raw.custom_top = custom_top;

  RemoteAction action{};
  action.type = ControlType::extended_display_command;
  action.extended_display_cmd = NormalizeExtendedDisplayCommand(raw);
  return action.to_json();
}

inline nlohmann::json NetworkReport(const MiniRtcNetTrafficStats& stats, MiniRtcTraversalMode mode) {
  const auto bounded = [](const char* text, size_t capacity) {
    return std::string(text, strnlen(text, capacity));
  };
  const auto traffic = [](const MiniRtcInboundStats& in, const MiniRtcOutboundStats& out) {
    return nlohmann::json{{"inbound", in.bitrate}, {"outbound", out.bitrate}, {"loss", in.loss_rate}};
  };
  return {{"rtt", stats.rtt_ms}, {"mode", mode}, {"srtp", stats.srtp_active},
    {"relayProtocol", bounded(stats.relay_protocol, sizeof(stats.relay_protocol))},
    {"p2pTransport", bounded(stats.p2p_transport, sizeof(stats.p2p_transport))},
    {"localEndpoint", bounded(stats.local_endpoint, sizeof(stats.local_endpoint))},
    {"remoteEndpoint", bounded(stats.remote_endpoint, sizeof(stats.remote_endpoint))},
    {"localCandidateType", bounded(stats.local_candidate_type, sizeof(stats.local_candidate_type))},
    {"remoteCandidateType", bounded(stats.remote_candidate_type, sizeof(stats.remote_candidate_type))},
    {"decoder", bounded(stats.video_decoder, sizeof(stats.video_decoder))},
    {"video", traffic(stats.video_inbound_stats, stats.video_outbound_stats)},
    {"audio", traffic(stats.audio_inbound_stats, stats.audio_outbound_stats)},
    {"data", traffic(stats.data_inbound_stats, stats.data_outbound_stats)},
    {"total", traffic(stats.total_inbound_stats, stats.total_outbound_stats)},
    {"localNatType", bounded(stats.local_nat_type, sizeof(stats.local_nat_type))},
    {"remoteNatType", bounded(stats.remote_nat_type, sizeof(stats.remote_nat_type))},
    {"localNatStep", stats.local_nat_step},
    {"remoteNatStep", stats.remote_nat_step},
    {"localNatFilter", bounded(stats.local_nat_filter, sizeof(stats.local_nat_filter))},
    {"tcpNatType", bounded(stats.tcp_nat_type, sizeof(stats.tcp_nat_type))},
    {"punchStrategy", bounded(stats.punch_strategy, sizeof(stats.punch_strategy))},
    {"punchStage", bounded(stats.punch_stage, sizeof(stats.punch_stage))},
    {"punchEpoch", stats.punch_epoch},
    {"punchElapsedMs", stats.punch_elapsed_ms},
    {"punchFirewallBlocked", stats.punch_firewall_blocked},
    {"portMappingProtocol", bounded(stats.port_mapping_protocol, sizeof(stats.port_mapping_protocol))},
    {"portMappingEndpoint", bounded(stats.port_mapping_endpoint, sizeof(stats.port_mapping_endpoint))},
    {"portMappingInjected", stats.port_mapping_injected},
    {"portMappingRenewCount", stats.port_mapping_renew_count},
    {"routeDegradeCount", stats.route_degrade_count},
    {"routeDegradeReason", bounded(stats.route_degrade_reason, sizeof(stats.route_degrade_reason))},
    {"routePreference", static_cast<int>(stats.route_preference)},
    {"multiEgressIpCount", stats.multi_egress_ip_count},
    {"captivePortalDetected", stats.captive_portal_detected},
    {"pathMtu", stats.path_mtu},
    {"roamRebindCount", stats.roam_rebind_count}};
}
}  // namespace crossdesk::mobile_controller

#endif
