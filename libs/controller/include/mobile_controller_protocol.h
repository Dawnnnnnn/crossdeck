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

namespace crossdesk::mobile_controller {
inline std::string PrivacyMessage(int flag, bool block_local_input) {
  if (flag < 0 || flag > 3) return {};
  RemoteAction action{};
  action.type = privacy_command;
  action.pc = {static_cast<PrivacyCommandFlag>(flag), block_local_input};
  return action.to_json();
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
