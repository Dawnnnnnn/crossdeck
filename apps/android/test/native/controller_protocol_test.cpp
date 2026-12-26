#include "controller_protocol.h"
#include "../../../desktop/src/gui/runtime/connection_mode_classifier.h"
#include <gamepad_wire.h>
#include <web_clipboard_protocol.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include <preview_subscription.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

int main() {
  using namespace crossdesk;
  for (int quality = -1; quality <= 5; ++quality)
    for (int rate : {0, 24, 30, 60, 120, 144})
      for (int preference = -1; preference <= 3; ++preference) {
        const auto message = android_controller::VideoSettingsMessage(quality, rate, preference, UINT32_MAX);
        const bool valid = quality >= kMinVideoQuality && quality <= kMaxVideoQuality &&
                           (rate == 30 || rate == 60 || rate == 120 || rate == 144) &&
                           preference >= 0 && preference <= 2;
        assert(message.empty() != valid);
        if (!valid) continue;
        // Decode the actual Android outgoing message with the desktop's wire parser.
        RemoteAction desktop{};
        assert(desktop.from_json(message) && desktop.type == video_settings);
        assert(desktop.vs.quality == quality && desktop.vs.frame_rate == rate && desktop.vs.preference == preference);
        assert(desktop.vs.request_id == UINT32_MAX && !desktop.vs.accepted);
        desktop.type = video_settings_status; desktop.vs.accepted = true;
        RemoteAction reply{}; assert(reply.from_json(desktop.to_json()));
        assert(reply.type == video_settings_status && reply.vs.accepted && reply.vs.request_id == UINT32_MAX);
      }

  // 5-tier video quality legacy-host clamping & HostInfo capability negotiation.
  {
    for (int quality = -1; quality <= 5; ++quality) {
      const bool in_range = quality >= kMinVideoQuality && quality <= kMaxVideoQuality;
      const auto legacy_msg =
          android_controller::VideoSettingsMessage(quality, 60, 1, 101u, false);
      const auto extended_msg =
          android_controller::VideoSettingsMessage(quality, 60, 1, 102u, true);
      assert(legacy_msg.empty() != in_range);
      assert(extended_msg.empty() != in_range);
      if (!in_range) continue;

      RemoteAction legacy_decoded{};
      assert(legacy_decoded.from_json(legacy_msg) && legacy_decoded.type == video_settings);
      assert(legacy_decoded.vs.quality ==
             (quality > kLegacyMaxVideoQuality ? kLegacyMaxVideoQuality : quality));
      assert(legacy_decoded.vs.request_id == 101u);

      RemoteAction extended_decoded{};
      assert(extended_decoded.from_json(extended_msg) && extended_decoded.type == video_settings);
      assert(extended_decoded.vs.quality == quality);
      assert(extended_decoded.vs.request_id == 102u);
    }

    RemoteAction modern_host =
        MakeHostInformation("Modern-PC", {}, true, "1.7.13-31", HostPlatform::Windows);
    modern_host.i.supports_video_settings = true;
    modern_host.i.supports_extended_video_quality = true;
    const std::string modern_host_json = modern_host.to_json();
    FreeRemoteAction(modern_host);
    assert(nlohmann::json::parse(modern_host_json)
               .at("host_info")
               .at("supports_extended_video_quality") == true);
    RemoteAction parsed_modern_host{};
    assert(parsed_modern_host.from_json(modern_host_json));
    assert(parsed_modern_host.type == ControlType::host_infomation);
    assert(parsed_modern_host.i.supports_extended_video_quality);
    FreeRemoteAction(parsed_modern_host);

    const std::string legacy_host_json =
        R"({"type":3,"host_info":{"host_name":"Legacy-PC","platform":"windows","supports_video_settings":true,"display_num":0,"displays":[]}})";
    RemoteAction parsed_legacy_host{};
    assert(parsed_legacy_host.from_json(legacy_host_json));
    assert(parsed_legacy_host.type == ControlType::host_infomation);
    assert(parsed_legacy_host.i.supports_video_settings);
    assert(!parsed_legacy_host.i.supports_extended_video_quality);
    FreeRemoteAction(parsed_legacy_host);
  }
  MiniRtcNetTrafficStats stats{};
  stats.video_inbound_stats.bitrate = 8'000'000; stats.video_inbound_stats.loss_rate = .02f;
  stats.audio_inbound_stats.bitrate = 64'000; stats.audio_outbound_stats.bitrate = 128'000;
  stats.data_inbound_stats.bitrate = 2000; stats.data_outbound_stats.bitrate = 3000;
  stats.total_inbound_stats.bitrate = UINT32_MAX; stats.total_outbound_stats.bitrate = 131'000;
  stats.total_inbound_stats.loss_rate = 1.2f; stats.rtt_ms = 40; stats.srtp_active = true;
  auto json = android_controller::NetworkReport(stats, MiniRtcTraversalRelay);
  assert(json.at("mode") == 1 && json.at("srtp") == true && json.at("rtt") == 40);
  assert(json.at("video").at("inbound") == 8'000'000 && json.at("audio").at("outbound") == 128'000);
  assert(json.at("data").at("inbound") == 2000 && json.at("data").at("outbound") == 3000);
  assert(json.at("total").at("inbound").get<uint32_t>() == UINT32_MAX);
  assert(std::abs(json.at("total").at("loss").get<double>() - 1.2) < .001);
  stats.rtt_ms = -1; stats.srtp_active = false;
  json = android_controller::NetworkReport(stats, MiniRtcTraversalUnknown);
  assert(json.at("mode") == 2 && json.at("srtp") == false && json.at("rtt") == -1);
  for (bool mute : {true, false}) {
    const auto message = android_controller::HostAudioCommandMessage(mute, 17);
    assert(!message.empty());
    RemoteAction desktop{};
    assert(desktop.from_json(message) && desktop.type == host_audio_command);
    assert(desktop.hac.mute_local_output == mute && desktop.hac.request_id == 17);
  }

  // Physical gamepad state wire round-trip (all 4 slots, XInput axes & triggers, unplug reset).
  for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
    RemoteAction outgoing{};
    outgoing.type = ControlType::gamepad_state;
    outgoing.gamepad.slot = slot;
    outgoing.gamepad.connected = true;
    outgoing.gamepad.sequence = 100u + slot;
    outgoing.gamepad.buttons =
        GamepadButton::kA | GamepadButton::kB | GamepadButton::kX | GamepadButton::kY |
        GamepadButton::kLeftShoulder | GamepadButton::kRightShoulder |
        GamepadButton::kLeftThumb | GamepadButton::kRightThumb |
        GamepadButton::kStart | GamepadButton::kBack | GamepadButton::kGuide |
        GamepadButton::kDpadUp | GamepadButton::kDpadRight;
    outgoing.gamepad.left_x = -32768;
    outgoing.gamepad.left_y = 32767;   // XInput up (+32767)
    outgoing.gamepad.right_x = 16384;
    outgoing.gamepad.right_y = -16384; // XInput down (-16384)
    outgoing.gamepad.left_trigger = 255;
    outgoing.gamepad.right_trigger = 128;

    const std::string wire = outgoing.to_json();
    assert(!wire.empty());
    RemoteAction parsed{};
    assert(parsed.from_json(wire));
    assert(parsed.type == ControlType::gamepad_state);
    assert(parsed.gamepad == outgoing.gamepad);

    // Neutral disconnect/reset frame.
    RemoteAction reset{};
    reset.type = ControlType::gamepad_state;
    reset.gamepad = MakeNeutralGamepadState(slot, false, 101u + slot);
    RemoteAction parsed_reset{};
    assert(parsed_reset.from_json(reset.to_json()));
    assert(parsed_reset.type == ControlType::gamepad_state);
    assert(!parsed_reset.gamepad.connected);
    assert(parsed_reset.gamepad.buttons == 0);
    assert(parsed_reset.gamepad.left_x == 0 && parsed_reset.gamepad.left_y == 0);
    assert(parsed_reset.gamepad.right_x == 0 && parsed_reset.gamepad.right_y == 0);
    assert(parsed_reset.gamepad.left_trigger == 0 && parsed_reset.gamepad.right_trigger == 0);
  }

  // Reject out-of-range gamepad slot payloads.
  {
    RemoteAction invalid_slot{};
    assert(!invalid_slot.from_json(
        R"({"type":32,"gamepad_state":{"slot":4,"connected":true,"sequence":1,"buttons":0}})"));
    assert(!invalid_slot.from_json(
        R"({"type":32,"gamepad_state":{"slot":-1,"connected":true,"sequence":1,"buttons":0}})"));
  }

  // Gamepad rumble round-trip + duration clamping (<= 5000ms) + stop packet.
  {
    RemoteAction rumble{};
    rumble.type = ControlType::gamepad_rumble;
    rumble.rumble = {2, 240, 120, 9999};
    RemoteAction decoded{};
    assert(decoded.from_json(rumble.to_json()));
    assert(decoded.type == ControlType::gamepad_rumble);
    assert(decoded.rumble.slot == 2);
    assert(decoded.rumble.large_motor == 240);
    assert(decoded.rumble.small_motor == 120);
    assert(decoded.rumble.duration_ms == kMaxGamepadRumbleDurationMs);
    assert(!IsGamepadRumbleStop(decoded.rumble));

    RemoteAction stop{};
    stop.type = ControlType::gamepad_rumble;
    stop.rumble = {2, 0, 0, 0};
    RemoteAction decoded_stop{};
    assert(decoded_stop.from_json(stop.to_json()));
    assert(decoded_stop.type == ControlType::gamepad_rumble);
    assert(IsGamepadRumbleStop(decoded_stop.rumble));

    RemoteAction bad_rumble{};
    assert(!bad_rumble.from_json(
        R"({"type":33,"gamepad_rumble":{"slot":4,"large_motor":100,"small_motor":100,"duration_ms":200}})"));
  }

  // Gamepad host status round-trip + invalid mask rejection.
  {
    RemoteAction status{};
    status.type = ControlType::gamepad_host_status;
    status.gamepad_status.supported = true;
    status.gamepad_status.driver_status = kGamepadDriverStatusReady;
    status.gamepad_status.active_slots = 0x05;
    status.gamepad_status.reason = "";
    RemoteAction decoded{};
    assert(decoded.from_json(status.to_json()));
    assert(decoded.type == ControlType::gamepad_host_status);
    assert(decoded.gamepad_status == status.gamepad_status);

    RemoteAction bad_status{};
    assert(!bad_status.from_json(
        R"({"type":34,"gamepad_host_status":{"supported":true,"driver_status":"ready","active_slots":16}})"));
  }

  // HostInfo gamepad capability negotiation and legacy peer backward compatibility.
  {
    RemoteAction modern = MakeHostInformation("Gaming-PC", {}, false, "1.7.13-26", HostPlatform::Windows);
    modern.i.supports_gamepad = true;
    modern.i.gamepad_max_slots = kMaxGamepadSlots;
    std::strncpy(modern.i.gamepad_driver_status, kGamepadDriverStatusReady,
                 sizeof(modern.i.gamepad_driver_status) - 1);
    const std::string modern_json = modern.to_json();
    FreeRemoteAction(modern);

    RemoteAction decoded_modern{};
    assert(decoded_modern.from_json(modern_json));
    assert(decoded_modern.type == ControlType::host_infomation);
    assert(decoded_modern.i.supports_gamepad);
    assert(decoded_modern.i.gamepad_max_slots == kMaxGamepadSlots);
    assert(std::string(decoded_modern.i.gamepad_driver_status) == kGamepadDriverStatusReady);
    FreeRemoteAction(decoded_modern);

    // Legacy host_info without gamepad fields safely defaults to unsupported.
    const std::string legacy_json =
        R"({"type":3,"host_info":{"host_name":"Legacy-PC","platform":"windows","display_num":0,"displays":[]}})";
    RemoteAction decoded_legacy{};
    assert(decoded_legacy.from_json(legacy_json));
    assert(decoded_legacy.type == ControlType::host_infomation);
    assert(!decoded_legacy.i.supports_gamepad);
    assert(decoded_legacy.i.gamepad_max_slots == 0);
    assert(decoded_legacy.i.gamepad_driver_status[0] == '\0');
    FreeRemoteAction(decoded_legacy);
  }

  // Android Y-axis inversion & float conversion consistency checks.
  assert(InvertGamepadAxis(static_cast<int16_t>(-32768)) == 32767);
  assert(InvertGamepadAxis(static_cast<int16_t>(32767)) == -32767);
  assert(FloatToGamepadAxis(1.0f) == 32767);
  assert(FloatToGamepadAxis(-1.0f) == -32768);
  assert(FloatToGamepadAxis(0.0f) == 0);
  assert(FloatToGamepadTrigger(1.0f) == 255);
  assert(FloatToGamepadTrigger(0.0f) == 0);

  // P0-A: Lock workstation command round-trip.
  {
    const auto msg = mobile_controller::LockWorkstationMessage();
    assert(!msg.empty());
    RemoteAction parsed{};
    assert(parsed.from_json(msg));
    assert(parsed.type == ControlType::service_command);
    assert(parsed.c.flag == ServiceCommandFlag::lock_workstation);
  }

  // P0-B: Extended NetworkReport diagnostic fields + bounded C-string safety.
  {
    MiniRtcNetTrafficStats diag{};
    diag.rtt_ms = 18.5;
    diag.srtp_active = true;
    std::strncpy(diag.local_endpoint, "192.168.1.10:50000", sizeof(diag.local_endpoint) - 1);
    std::strncpy(diag.remote_endpoint, "192.168.1.20:50001", sizeof(diag.remote_endpoint) - 1);
    std::strncpy(diag.local_candidate_type, "host", sizeof(diag.local_candidate_type) - 1);
    std::strncpy(diag.remote_candidate_type, "host", sizeof(diag.remote_candidate_type) - 1);
    std::strncpy(diag.p2p_transport, "UDP", sizeof(diag.p2p_transport) - 1);
    std::strncpy(diag.local_nat_type, "cone", sizeof(diag.local_nat_type) - 1);
    std::strncpy(diag.remote_nat_type, "linear-symmetric", sizeof(diag.remote_nat_type) - 1);
    diag.local_nat_step = 1;
    diag.remote_nat_step = 2;
    std::strncpy(diag.local_nat_filter, "port-restricted", sizeof(diag.local_nat_filter) - 1);
    std::strncpy(diag.tcp_nat_type, "cone", sizeof(diag.tcp_nat_type) - 1);
    std::strncpy(diag.punch_strategy, "birthday", sizeof(diag.punch_strategy) - 1);
    std::strncpy(diag.punch_stage, "succeeded", sizeof(diag.punch_stage) - 1);
    diag.punch_epoch = 3;
    diag.punch_elapsed_ms = 145;
    diag.punch_firewall_blocked = true;
    std::strncpy(diag.port_mapping_protocol, "PCP", sizeof(diag.port_mapping_protocol) - 1);
    std::strncpy(diag.port_mapping_endpoint, "203.0.113.5:41234", sizeof(diag.port_mapping_endpoint) - 1);
    diag.port_mapping_injected = true;
    diag.port_mapping_renew_count = 4;
    diag.route_degrade_count = 2;
    std::strncpy(diag.route_degrade_reason, "high_loss", sizeof(diag.route_degrade_reason) - 1);
    diag.route_preference = MiniRtcRouteForceRelayUdp;
    diag.multi_egress_ip_count = 2;
    diag.captive_portal_detected = true;
    diag.path_mtu = 1420;
    diag.roam_rebind_count = 5;

    const auto report = mobile_controller::NetworkReport(diag, MiniRtcTraversalP2P);
    assert(report.at("mode") == 0 && report.at("srtp") == true);
    assert(report.at("localNatType") == "cone");
    assert(report.at("remoteNatType") == "linear-symmetric");
    assert(report.at("localNatStep") == 1 && report.at("remoteNatStep") == 2);
    assert(report.at("localNatFilter") == "port-restricted");
    assert(report.at("tcpNatType") == "cone");
    assert(report.at("punchStrategy") == "birthday");
    assert(report.at("punchStage") == "succeeded");
    assert(report.at("punchEpoch") == 3 && report.at("punchElapsedMs") == 145);
    assert(report.at("punchFirewallBlocked") == true);
    assert(report.at("portMappingProtocol") == "PCP");
    assert(report.at("portMappingEndpoint") == "203.0.113.5:41234");
    assert(report.at("portMappingInjected") == true);
    assert(report.at("portMappingRenewCount") == 4);
    assert(report.at("routeDegradeCount") == 2);
    assert(report.at("routeDegradeReason") == "high_loss");
    assert(report.at("routePreference") == static_cast<int>(MiniRtcRouteForceRelayUdp));
    assert(report.at("multiEgressIpCount") == 2);
    assert(report.at("captivePortalDetected") == true);
    assert(report.at("pathMtu") == 1420);
    assert(report.at("roamRebindCount") == 5);

    // Default stats report keeps automatic route preference and read-only relay metadata intact.
    MiniRtcNetTrafficStats auto_relay{};
    auto_relay.rtt_ms = 42.0;
    auto_relay.srtp_active = true;
    std::strncpy(auto_relay.relay_protocol, "UDP", sizeof(auto_relay.relay_protocol) - 1);
    const auto auto_relay_report = mobile_controller::NetworkReport(auto_relay, MiniRtcTraversalRelay);
    assert(auto_relay_report.at("mode") == 1);
    assert(auto_relay_report.at("routePreference") == static_cast<int>(MiniRtcRouteAuto));
    assert(auto_relay_report.at("relayProtocol") == "UDP");

    // Verify all 13 fine-grained connection mode keys and direct classification.
    auto check_mode = [](MiniRtcTraversalMode mode, const char* local_ep, const char* remote_ep,
                         const char* local_cand, const char* remote_cand, const char* relay_proto,
                         const char* p2p_trans, bool direct_ip, const char* target,
                         const char* expected_key, bool expected_direct) {
      MiniRtcNetTrafficStats s{};
      if (local_ep) std::strncpy(s.local_endpoint, local_ep, sizeof(s.local_endpoint) - 1);
      if (remote_ep) std::strncpy(s.remote_endpoint, remote_ep, sizeof(s.remote_endpoint) - 1);
      if (local_cand) std::strncpy(s.local_candidate_type, local_cand, sizeof(s.local_candidate_type) - 1);
      if (remote_cand) std::strncpy(s.remote_candidate_type, remote_cand, sizeof(s.remote_candidate_type) - 1);
      if (relay_proto) std::strncpy(s.relay_protocol, relay_proto, sizeof(s.relay_protocol) - 1);
      if (p2p_trans) std::strncpy(s.p2p_transport, p2p_trans, sizeof(s.p2p_transport) - 1);
      const auto kind = gui_detail::ClassifyConnectionMode(
          mode, s, direct_ip, target ? std::string_view(target) : std::string_view{});
      assert(gui_detail::ConnectionModeKey(kind) == expected_key);
      assert(gui_detail::IsDirectConnectionMode(kind) == expected_direct);
    };
    check_mode(MiniRtcTraversalP2P, "192.168.1.2:5000", "192.168.1.3:5001", "host", "host", "", "UDP", false, "", "lan_direct", true);
    check_mode(MiniRtcTraversalP2P, "100.64.0.2:5000", "100.64.0.3:5001", "host", "host", "", "UDP", false, "", "virtual_lan_direct", true);
    check_mode(MiniRtcTraversalP2P, "[2001:db8::1]:5000", "[2001:db8::2]:5001", "host", "host", "", "UDP", false, "", "ipv6_direct", true);
    check_mode(MiniRtcTraversalP2P, "[2001:db8::1]:5000", "[2001:db8::2]:5001", "host", "host", "", "TCP", false, "", "ipv6_direct_tcp", true);
    check_mode(MiniRtcTraversalP2P, "198.51.100.2:5000", "203.0.113.3:5001", "srflx", "srflx", "", "UDP", false, "", "public_direct", true);
    check_mode(MiniRtcTraversalP2P, "", "", "", "", "", "UDP", true, "203.0.113.3:9099", "public_direct_ip", true);
    check_mode(MiniRtcTraversalP2P, "198.51.100.2:5000", "203.0.113.3:5001", "srflx", "srflx", "", "TCP", false, "", "public_direct_tcp", true);
    check_mode(MiniRtcTraversalRelay, "", "", "relay", "host", "UDP", "", false, "", "relay_udp", false);
    check_mode(MiniRtcTraversalRelay, "", "", "relay", "host", "TCP", "", false, "", "relay_tcp", false);
    check_mode(MiniRtcTraversalRelay, "", "", "relay", "host", "TLS", "", false, "", "relay_tls", false);
    check_mode(MiniRtcTraversalRelay, "", "", "srflx", "relay", "", "", false, "", "relay_peer", false);
    check_mode(MiniRtcTraversalRelay, "", "", "", "", "", "", false, "", "relay_unknown", false);
    check_mode(MiniRtcTraversalUnknown, "", "", "", "", "", "", false, "", "unknown", false);
  }

  // P0-D: Remote Windows DPI query & set round-trip + validation.
  {
    const auto q = mobile_controller::DisplayDpiQueryMessage(1, "\\\\.\\DISPLAY2", 0);
    assert(!q.empty());
    RemoteAction parsed_q{};
    assert(parsed_q.from_json(q));
    assert(parsed_q.type == ControlType::display_dpi_command);
    assert(parsed_q.display_dpi_cmd.action == DisplayDpiCommandAction::query);
    assert(parsed_q.display_dpi_cmd.display_id == 1);
    assert(parsed_q.display_dpi_cmd.display_key == "\\\\.\\DISPLAY2");
    assert(parsed_q.display_dpi_cmd.dpi_percent == 0);
    assert(parsed_q.display_dpi_cmd.request_id == 0);

    const auto s = mobile_controller::DisplayDpiSetMessage(0, "disp-0", 175, 42);
    assert(!s.empty());
    RemoteAction parsed_s{};
    assert(parsed_s.from_json(s));
    assert(parsed_s.type == ControlType::display_dpi_command);
    assert(parsed_s.display_dpi_cmd.action == DisplayDpiCommandAction::set);
    assert(parsed_s.display_dpi_cmd.display_id == 0);
    assert(parsed_s.display_dpi_cmd.display_key == "disp-0");
    assert(parsed_s.display_dpi_cmd.dpi_percent == 175);
    assert(parsed_s.display_dpi_cmd.request_id == 42);

    assert(mobile_controller::DisplayDpiQueryMessage(-1, "", 1).empty());
    assert(mobile_controller::DisplayDpiQueryMessage(kMaxResolutionDisplays, "", 1).empty());
    assert(mobile_controller::DisplayDpiQueryMessage(0, std::string(1025, 'a'), 1).empty());
    assert(mobile_controller::DisplayDpiSetMessage(0, "disp", 75, 1).empty());
    assert(mobile_controller::DisplayDpiSetMessage(0, "disp", 325, 1).empty());
    assert(mobile_controller::DisplayDpiSetMessage(0, std::string("a\0b", 3), 150, 1).empty());
  }

  // P0-E: Zero-Trust remote update command round-trip + validation.
  {
    for (RemoteUpdateAction act : {RemoteUpdateAction::check_only, RemoteUpdateAction::start_upgrade}) {
      const auto msg = mobile_controller::RemoteUpdateCommandMessage(act, 99);
      assert(!msg.empty());
      RemoteAction parsed{};
      assert(parsed.from_json(msg));
      assert(parsed.type == ControlType::remote_update_command);
      assert(parsed.remote_update_cmd.action == act);
      assert(parsed.remote_update_cmd.request_id == 99);
    }
    assert(mobile_controller::RemoteUpdateCommandMessage(static_cast<RemoteUpdateAction>(9), 1).empty());
  }

  // P1: Auto-match resolution & virtual display command round-trip + validation.
  {
    const auto on_msg = mobile_controller::AutoMatchResolutionMessage(true, 2560, 1600, true, 77);
    assert(!on_msg.empty());
    RemoteAction parsed_on{};
    assert(parsed_on.from_json(on_msg));
    assert(parsed_on.type == ControlType::auto_match_resolution_command);
    assert(parsed_on.amr.enabled);
    assert(parsed_on.amr.target_width == 2560 && parsed_on.amr.target_height == 1600);
    assert(parsed_on.amr.allow_virtual_display);
    assert(parsed_on.amr.request_id == 77);

    const auto off_msg = mobile_controller::AutoMatchResolutionMessage(false, 2560, 1600, false, 78);
    assert(!off_msg.empty());
    RemoteAction parsed_off{};
    assert(parsed_off.from_json(off_msg));
    assert(parsed_off.type == ControlType::auto_match_resolution_command);
    assert(!parsed_off.amr.enabled);
    assert(parsed_off.amr.target_width == 0 && parsed_off.amr.target_height == 0);
    assert(!parsed_off.amr.allow_virtual_display);
    assert(parsed_off.amr.request_id == 78);

    assert(mobile_controller::AutoMatchResolutionMessage(true, 0, 1080, true, 1).empty());
    assert(mobile_controller::AutoMatchResolutionMessage(true, 40000, 1080, true, 1).empty());
  }

  // P1: 4 MiB chunked clipboard text round-trip & limit checks.
  {
    constexpr size_t kMaxChunked = 4 * 1024 * 1024;
    // Multi-byte UTF-8 payload crossing multiple 16 KiB chunk boundaries (> 256 KiB).
    std::string large_text;
    const std::string unit = "CrossDeck剪贴板😀";
    while (large_text.size() < 300 * 1024) large_text += unit;
    std::vector<std::string> frames;
    assert(web_clipboard::SendText(
        large_text, 0, web_clipboard::kChunkBytes,
        [&](const std::string& frame) {
          assert(frame.size() <= web_clipboard::kChunkBytes);
          frames.push_back(frame);
          return true;
        },
        kMaxChunked));
    assert(frames.size() > 16);
    web_clipboard::Assembler assembler;
    std::string reassembled;
    for (size_t i = 0; i < frames.size(); ++i) {
      const auto out = assembler.ReceiveText(frames[i], kMaxChunked);
      if (i + 1 < frames.size()) {
        assert(out.empty());
      } else {
        reassembled = out;
      }
    }
    assert(reassembled == large_text);

    // Exact 4 MiB boundary passes; 4 MiB + 1 byte is rejected.
    std::string max_text(kMaxChunked, 'x');
    assert(web_clipboard::ValidText(max_text, kMaxChunked));
    std::string too_large(kMaxChunked + 1, 'x');
    assert(!web_clipboard::ValidText(too_large, kMaxChunked));
    assert(!web_clipboard::SendText(
        too_large, 0, web_clipboard::kChunkBytes,
        [](const std::string&) { return true; }, kMaxChunked));
  }

  // Issue #12: Headless remote_update_only & extended_display_only ready handshakes.
  {
    const auto ru_msg = mobile_controller::ReadyHostInfoMessage(
        "1.7.13-29", R"([{"display_key":"main","width":1920,"height":1080}])",
        /*tunnel_only=*/false, /*file_transfer_only=*/false,
        /*remote_update_only=*/true, /*extended_display_only=*/false);
    assert(!ru_msg.empty());
    RemoteAction parsed_ru{};
    assert(parsed_ru.from_json(ru_msg));
    assert(parsed_ru.type == ControlType::host_infomation);
    assert(parsed_ru.i.platform == HostPlatform::Android);
    assert(parsed_ru.i.file_transfer_only);
    assert(parsed_ru.i.remote_update_only);
    assert(!parsed_ru.i.tunnel_only);
    assert(!parsed_ru.i.extended_display_only);
    assert(parsed_ru.preferred_display_resolutions.empty());
    FreeRemoteAction(parsed_ru);

    // extended_display_only must NOT set file_transfer_only so Display1 video flows.
    const auto ext_msg = mobile_controller::ReadyHostInfoMessage(
        "1.7.13-29", R"([{"display_key":"main","width":1920,"height":1080}])",
        /*tunnel_only=*/false, /*file_transfer_only=*/false,
        /*remote_update_only=*/false, /*extended_display_only=*/true);
    assert(!ext_msg.empty());
    RemoteAction parsed_ext{};
    assert(parsed_ext.from_json(ext_msg));
    assert(parsed_ext.type == ControlType::host_infomation);
    assert(parsed_ext.i.extended_display_only);
    assert(!parsed_ext.i.file_transfer_only);
    assert(!parsed_ext.i.tunnel_only);
    assert(!parsed_ext.i.remote_update_only);
    assert(parsed_ext.preferred_display_resolutions.empty());
    FreeRemoteAction(parsed_ext);

    // HostInfo capability advertisement round-trip.
    RemoteAction host_caps = MakeHostInformation(
        "Win-Desktop", {}, true, "1.7.13-29", HostPlatform::Windows);
    host_caps.i.supports_headless_remote_update = true;
    host_caps.i.supports_extended_display = true;
    host_caps.i.extended_display_driver_ready = true;
    host_caps.i.extended_display_max_count = 2;
    const std::string host_caps_json = host_caps.to_json();
    FreeRemoteAction(host_caps);
    RemoteAction parsed_caps{};
    assert(parsed_caps.from_json(host_caps_json));
    assert(parsed_caps.i.supports_headless_remote_update);
    assert(parsed_caps.i.supports_extended_display);
    assert(parsed_caps.i.extended_display_driver_ready);
    assert(parsed_caps.i.extended_display_max_count == 2);
    FreeRemoteAction(parsed_caps);
  }

  // Issue #12: Legacy headless remote-update promote + paused/interactive preview subscription.
  {
    const auto promote_msg =
        mobile_controller::PromoteHeadlessForLegacyUpdateHostInfoMessage("1.7.13-29");
    assert(!promote_msg.empty());
    const auto promote_json = nlohmann::json::parse(promote_msg);
    assert(promote_json.at("host_info").at("file_transfer_only") == false);
    assert(promote_json.at("host_info").at("tunnel_only") == false);
    assert(promote_json.at("host_info").at("remote_update_only") == false);
    RemoteAction parsed_promote{};
    assert(parsed_promote.from_json(promote_msg));
    assert(parsed_promote.type == ControlType::host_infomation);
    assert(!parsed_promote.i.file_transfer_only);
    assert(!parsed_promote.i.tunnel_only);
    assert(!parsed_promote.i.remote_update_only);
    FreeRemoteAction(parsed_promote);

    assert(mobile_controller::PausedPreviewSubscriptionMessage(0).empty());
    const auto paused_msg = mobile_controller::PausedPreviewSubscriptionMessage(1);
    assert(!paused_msg.empty());
    const auto paused_sub = PreviewSubscription::Parse(nlohmann::json::parse(paused_msg));
    assert(paused_sub.has_value());
    assert(paused_sub->request_id == 1);
    assert(paused_sub->fps == 0);
    assert(!paused_sub->audio);

    assert(mobile_controller::InteractivePreviewSubscriptionMessage(0).empty());
    const auto resume_msg = mobile_controller::InteractivePreviewSubscriptionMessage(2, true);
    assert(!resume_msg.empty());
    const auto resume_sub = PreviewSubscription::Parse(nlohmann::json::parse(resume_msg));
    assert(resume_sub.has_value());
    assert(resume_sub->request_id == 2);
    assert(resume_sub->fps == 60);
    assert(resume_sub->audio);
    assert(resume_sub->IsNewerThan(*paused_sub));
  }

  // Issue #12: Extended display command normalization, rejection, and status round-trip.
  {
    // Odd dimensions, out-of-range refresh rate, invalid request_id chars are normalized cleanly.
    const auto start_msg = mobile_controller::ExtendedDisplayCommandMessage(
        static_cast<int>(ExtendedDisplayAction::start), "req-1!@#_ok",
        static_cast<int>(ExtendedDisplayPlacement::left), 2559, 1599, 115, 148, true);
    assert(!start_msg.empty());
    RemoteAction parsed_start{};
    assert(parsed_start.from_json(start_msg));
    assert(parsed_start.type == ControlType::extended_display_command);
    assert(parsed_start.extended_display_cmd.action == ExtendedDisplayAction::start);
    assert(parsed_start.extended_display_cmd.request_id == "req-1_ok");
    assert(parsed_start.extended_display_cmd.placement == ExtendedDisplayPlacement::left);
    assert(parsed_start.extended_display_cmd.width == 2558);
    assert(parsed_start.extended_display_cmd.height == 1598);
    assert(parsed_start.extended_display_cmd.refresh_rate == 120);
    assert(parsed_start.extended_display_cmd.dpi_percent == 150);
    assert(parsed_start.extended_display_cmd.allow_input);

    // Stop command zeroes dimensions/refresh/dpi cleanly.
    const auto stop_msg = mobile_controller::ExtendedDisplayCommandMessage(
        static_cast<int>(ExtendedDisplayAction::stop), "stop-1",
        static_cast<int>(ExtendedDisplayPlacement::right), 1920, 1080, 60, 100, false);
    assert(!stop_msg.empty());
    RemoteAction parsed_stop{};
    assert(parsed_stop.from_json(stop_msg));
    assert(parsed_stop.type == ControlType::extended_display_command);
    assert(parsed_stop.extended_display_cmd.action == ExtendedDisplayAction::stop);
    assert(parsed_stop.extended_display_cmd.width == 0);
    assert(parsed_stop.extended_display_cmd.height == 0);
    assert(parsed_stop.extended_display_cmd.refresh_rate == 0);
    assert(parsed_stop.extended_display_cmd.dpi_percent == 0);

    // Install driver & update layout commands round-trip.
    const auto install_msg = mobile_controller::ExtendedDisplayCommandMessage(
        static_cast<int>(ExtendedDisplayAction::install_driver), "drv-1",
        static_cast<int>(ExtendedDisplayPlacement::top), 0, 0, 0, 0, false);
    assert(!install_msg.empty());
    RemoteAction parsed_install{};
    assert(parsed_install.from_json(install_msg));
    assert(parsed_install.extended_display_cmd.action == ExtendedDisplayAction::install_driver);

    const auto update_msg = mobile_controller::ExtendedDisplayCommandMessage(
        static_cast<int>(ExtendedDisplayAction::update_layout), "upd-2",
        static_cast<int>(ExtendedDisplayPlacement::bottom), 2560, 1440, 90, 0, false);
    assert(!update_msg.empty());
    RemoteAction parsed_update{};
    assert(parsed_update.from_json(update_msg));
    assert(parsed_update.extended_display_cmd.action == ExtendedDisplayAction::update_layout);
    assert(parsed_update.extended_display_cmd.placement == ExtendedDisplayPlacement::bottom);
    assert(parsed_update.extended_display_cmd.width == 2560);
    assert(parsed_update.extended_display_cmd.height == 1440);
    assert(parsed_update.extended_display_cmd.refresh_rate == 90);
    assert(!parsed_update.extended_display_cmd.allow_input);

    // Out-of-range action or placement rejected.
    assert(mobile_controller::ExtendedDisplayCommandMessage(-1, "x", 1, 1920, 1080, 60, 0, true).empty());
    assert(mobile_controller::ExtendedDisplayCommandMessage(99, "x", 1, 1920, 1080, 60, 0, true).empty());
    assert(mobile_controller::ExtendedDisplayCommandMessage(1, "x", -1, 1920, 1080, 60, 0, true).empty());
    assert(mobile_controller::ExtendedDisplayCommandMessage(1, "x", 9, 1920, 1080, 60, 0, true).empty());

    // ExtendedDisplayStatus round-trip (negative left coordinate + dpi_percent).
    RemoteAction status{};
    status.type = ControlType::extended_display_status;
    status.extended_display_st.state = ExtendedDisplayState::active;
    status.extended_display_st.request_id = "req-1_ok";
    status.extended_display_st.placement = ExtendedDisplayPlacement::left;
    status.extended_display_st.applied_width = 2560;
    status.extended_display_st.applied_height = 1600;
    status.extended_display_st.refresh_rate = 120;
    status.extended_display_st.dpi_percent = 150;
    status.extended_display_st.left = -2560;
    status.extended_display_st.top = 180;
    status.extended_display_st.right = 0;
    status.extended_display_st.bottom = 1780;
    status.extended_display_st.allow_input = true;
    status.extended_display_st.reason = "";
    const std::string status_json = status.to_json();
    assert(!status_json.empty());
    const auto status_parsed_json = nlohmann::json::parse(status_json);
    assert(status_parsed_json.at("extended_display_status").at("dpi_percent") == 150);
    RemoteAction decoded_status{};
    assert(decoded_status.from_json(status_json));
    assert(decoded_status.type == ControlType::extended_display_status);
    assert(decoded_status.extended_display_st == status.extended_display_st);
    assert(decoded_status.extended_display_st.dpi_percent == 150);

    // Legacy status without dpi_percent defaults cleanly to 0 and omits wire key.
    status.extended_display_st.dpi_percent = 0;
    const std::string legacy_status_json = status.to_json();
    assert(!nlohmann::json::parse(legacy_status_json)
                .at("extended_display_status")
                .contains("dpi_percent"));
    RemoteAction decoded_legacy_status{};
    assert(decoded_legacy_status.from_json(legacy_status_json));
    assert(decoded_legacy_status.extended_display_st.dpi_percent == 0);

    // Out-of-range status dpi_percent rejected.
    {
      RemoteAction bad_dpi{};
      assert(!bad_dpi.from_json(
          R"({"type":36,"extended_display_status":{"state":"active","placement":"right","applied_width":1920,"applied_height":1080,"refresh_rate":60,"dpi_percent":99,"left":1920,"top":0,"right":3840,"bottom":1080,"allow_input":true}})"));
      assert(!bad_dpi.from_json(
          R"({"type":36,"extended_display_status":{"state":"active","placement":"right","applied_width":1920,"applied_height":1080,"refresh_rate":60,"dpi_percent":325,"left":1920,"top":0,"right":3840,"bottom":1080,"allow_input":true}})"));
    }

    // Issue #12 (v1.7.13-30): Custom position coordinates & DPI scales round-trip + clamping.
    {
      // Default 8-arg call omits custom_left/custom_top.
      const auto no_pos_json = nlohmann::json::parse(start_msg);
      assert(!no_pos_json.at("extended_display_command").contains("custom_left"));
      assert(!no_pos_json.at("extended_display_command").contains("custom_top"));
      assert(!parsed_start.extended_display_cmd.has_custom_position);
      assert(parsed_start.extended_display_cmd.custom_left == 0);
      assert(parsed_start.extended_display_cmd.custom_top == 0);

      // Start with staggered custom position preserves exact (left, top).
      const auto custom_start = mobile_controller::ExtendedDisplayCommandMessage(
          static_cast<int>(ExtendedDisplayAction::start), "stagger-1",
          static_cast<int>(ExtendedDisplayPlacement::right), 2048, 1280, 90, 175, true,
          true, 2560, -240);
      assert(!custom_start.empty());
      const auto custom_start_json = nlohmann::json::parse(custom_start);
      assert(custom_start_json.at("extended_display_command").at("custom_left") == 2560);
      assert(custom_start_json.at("extended_display_command").at("custom_top") == -240);
      assert(custom_start_json.at("extended_display_command").at("dpi_percent") == 175);
      RemoteAction parsed_custom{};
      assert(parsed_custom.from_json(custom_start));
      assert(parsed_custom.extended_display_cmd.has_custom_position);
      assert(parsed_custom.extended_display_cmd.custom_left == 2560);
      assert(parsed_custom.extended_display_cmd.custom_top == -240);
      assert(parsed_custom.extended_display_cmd.width == 2048);
      assert(parsed_custom.extended_display_cmd.height == 1280);
      assert(parsed_custom.extended_display_cmd.dpi_percent == 175);

      // Update layout clamps extreme custom coords into [-32768, 32768].
      const auto clamped_update = mobile_controller::ExtendedDisplayCommandMessage(
          static_cast<int>(ExtendedDisplayAction::update_layout), "clamp-1",
          static_cast<int>(ExtendedDisplayPlacement::left), 1920, 1080, 60, 225, false,
          true, -99999, 88888);
      assert(!clamped_update.empty());
      RemoteAction parsed_clamped{};
      assert(parsed_clamped.from_json(clamped_update));
      assert(parsed_clamped.extended_display_cmd.has_custom_position);
      assert(parsed_clamped.extended_display_cmd.custom_left == kMinExtendedDisplayCustomCoord);
      assert(parsed_clamped.extended_display_cmd.custom_top == kMaxExtendedDisplayCustomCoord);
      assert(parsed_clamped.extended_display_cmd.dpi_percent == 225);
      assert(!parsed_clamped.extended_display_cmd.allow_input);

      // has_custom_position=false discards non-zero custom coords on wire.
      const auto ignored_coords = mobile_controller::ExtendedDisplayCommandMessage(
          static_cast<int>(ExtendedDisplayAction::start), "no-custom",
          static_cast<int>(ExtendedDisplayPlacement::top), 1920, 1080, 60, 0, true,
          false, 1234, -567);
      assert(!ignored_coords.empty());
      const auto ignored_json = nlohmann::json::parse(ignored_coords);
      assert(!ignored_json.at("extended_display_command").contains("custom_left"));
      assert(!ignored_json.at("extended_display_command").contains("custom_top"));
      RemoteAction parsed_ignored{};
      assert(parsed_ignored.from_json(ignored_coords));
      assert(!parsed_ignored.extended_display_cmd.has_custom_position);
      assert(parsed_ignored.extended_display_cmd.custom_left == 0);
      assert(parsed_ignored.extended_display_cmd.custom_top == 0);

      // Non-geometry commands (stop/query/install_driver) clear custom position cleanly.
      for (ExtendedDisplayAction act : {ExtendedDisplayAction::stop,
                                        ExtendedDisplayAction::query,
                                        ExtendedDisplayAction::install_driver}) {
        const auto non_geom = mobile_controller::ExtendedDisplayCommandMessage(
            static_cast<int>(act), "ng-1",
            static_cast<int>(ExtendedDisplayPlacement::bottom), 1920, 1080, 60, 200, true,
            true, 100, 200);
        assert(!non_geom.empty());
        const auto ng_json = nlohmann::json::parse(non_geom);
        assert(!ng_json.at("extended_display_command").contains("custom_left"));
        assert(!ng_json.at("extended_display_command").contains("custom_top"));
        RemoteAction parsed_ng{};
        assert(parsed_ng.from_json(non_geom));
        assert(!parsed_ng.extended_display_cmd.has_custom_position);
        assert(parsed_ng.extended_display_cmd.dpi_percent == 0);
      }

      // All supported DPI scales round-trip cleanly.
      for (int scale : kExtendedDisplayDpiScales) {
        const auto dpi_msg = mobile_controller::ExtendedDisplayCommandMessage(
            static_cast<int>(ExtendedDisplayAction::start), "dpi-test",
            static_cast<int>(ExtendedDisplayPlacement::right), 1920, 1080, 60, scale, true,
            false, 0, 0);
        assert(!dpi_msg.empty());
        RemoteAction parsed_dpi{};
        assert(parsed_dpi.from_json(dpi_msg));
        assert(parsed_dpi.extended_display_cmd.dpi_percent == scale);
      }

      // Half-present custom position or out-of-range custom coords rejected by parser.
      RemoteAction bad_cmd{};
      assert(!bad_cmd.from_json(
          R"({"type":35,"extended_display_command":{"action":"start","placement":"right","width":1920,"height":1080,"refresh_rate":60,"dpi_percent":100,"allow_input":true,"custom_left":1920}})"));
      assert(!bad_cmd.from_json(
          R"({"type":35,"extended_display_command":{"action":"start","placement":"right","width":1920,"height":1080,"refresh_rate":60,"dpi_percent":100,"allow_input":true,"custom_left":40000,"custom_top":0}})"));
    }
  }

  // 3A: PrivacyCommandFlag::query (flag=0) & enable/disable/lock wire round-trip.
  {
    const auto query_msg = android_controller::PrivacyMessage(
        static_cast<int>(PrivacyCommandFlag::query), false);
    assert(!query_msg.empty());
    RemoteAction parsed_query{};
    assert(parsed_query.from_json(query_msg));
    assert(parsed_query.type == ControlType::privacy_command);
    assert(parsed_query.pc.flag == PrivacyCommandFlag::query);
    assert(!parsed_query.pc.block_local_input);

    for (PrivacyCommandFlag flag : {PrivacyCommandFlag::enable,
                                    PrivacyCommandFlag::disable,
                                    PrivacyCommandFlag::lock}) {
      const auto msg = android_controller::PrivacyMessage(static_cast<int>(flag), true);
      assert(!msg.empty());
      RemoteAction parsed{};
      assert(parsed.from_json(msg));
      assert(parsed.type == ControlType::privacy_command);
      assert(parsed.pc.flag == flag);
      assert(parsed.pc.block_local_input);
    }
    assert(android_controller::PrivacyMessage(-1, false).empty());
    assert(android_controller::PrivacyMessage(4, false).empty());

    // Authoritative PrivacyStatus wire round-trip (deterministic sync without 5s expiry).
    RemoteAction ps{};
    ps.type = ControlType::privacy_status;
    ps.ps = {};
    ps.ps.state = PrivacyState::on;
    ps.ps.supported = true;
    ps.ps.input_block_supported = true;
    ps.ps.overlay_active = true;
    ps.ps.input_blocked = true;
    ps.ps.remote_paused = false;
    ps.ps.revision = 7u;
    ps.ps.local_unlock_revision = 2u;
    ps.ps.lock_screen_supported = true;
    RemoteAction parsed_ps{};
    assert(parsed_ps.from_json(ps.to_json()));
    assert(parsed_ps.type == ControlType::privacy_status);
    assert(parsed_ps.ps.state == PrivacyState::on);
    assert(parsed_ps.ps.supported && parsed_ps.ps.overlay_active);
    assert(parsed_ps.ps.revision == 7u && parsed_ps.ps.local_unlock_revision == 2u);
    assert(parsed_ps.ps.lock_screen_supported);
  }

  // 2A: ScreenLockStatus wire JSON contract (ControlType::screen_lock_status = 37).
  {
    const nlohmann::json wire = {
        {"type", 37},
        {"screen_lock_status", {
            {"locked", true},
            {"unlockable", true},
            {"password_supported", true},
            {"pin_supported", true},
            {"default_mode", 1},
            {"cooldown_remaining_ms", 15000},
            {"revision", 3},
            {"platform", "windows"},
            {"reason", ""},
        }},
    };
    const auto parsed = nlohmann::json::parse(wire.dump());
    assert(parsed.at("type") == 37);
    const auto& st = parsed.at("screen_lock_status");
    assert(st.at("locked") == true && st.at("unlockable") == true);
    assert(st.at("password_supported") == true && st.at("pin_supported") == true);
    assert(st.at("default_mode") == 1 && st.at("cooldown_remaining_ms") == 15000);
    assert(st.at("revision") == 3 && st.at("platform") == "windows");
    assert(st.at("reason") == "");
  }
}
