#include "controller_protocol.h"
#include <gamepad_wire.h>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

int main() {
  using namespace crossdesk;
  for (int quality = -1; quality <= 3; ++quality)
    for (int rate : {0, 24, 30, 60, 120})
      for (int preference = -1; preference <= 3; ++preference) {
        const auto message = android_controller::VideoSettingsMessage(quality, rate, preference, UINT32_MAX);
        const bool valid = quality >= 0 && quality <= 2 && (rate == 30 || rate == 60 || rate == 120) && preference >= 0 && preference <= 2;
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
}
