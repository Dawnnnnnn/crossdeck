#include <cstring>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>

#include <app_version.h>
#include <bounded_json.h>
#include <display_stream_id.h>
#include <file_transfer_format.h>
#include <port_forward_protocol.h>
#include <preview_subscription.h>
#include <remote_action.h>
#include <remote_app_protocol.h>
#include <shell_protocol.h>
#include <stream_names.h>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << message << '\n';
  return false;
}

}  // namespace

int main() {
  bool ok = true;

  ok &= Expect(static_cast<int>(crossdesk::ControlType::invalid) == -1 &&
                   static_cast<int>(crossdesk::ControlType::mouse) == 0 &&
                   static_cast<int>(crossdesk::ControlType::keyboard) == 1 &&
                   static_cast<int>(crossdesk::ControlType::audio_capture) == 2 &&
                   static_cast<int>(crossdesk::ControlType::host_infomation) == 3 &&
                   static_cast<int>(crossdesk::ControlType::display_id) == 4 &&
                   static_cast<int>(crossdesk::ControlType::service_status) == 5 &&
                   static_cast<int>(crossdesk::ControlType::service_command) == 6 &&
                   static_cast<int>(crossdesk::ControlType::keyboard_state) == 7 &&
                   static_cast<int>(crossdesk::ControlType::cursor_state) == 8 &&
                   static_cast<int>(crossdesk::ControlType::privacy_command) == 9 &&
                   static_cast<int>(crossdesk::ControlType::privacy_status) == 10 &&
                   static_cast<int>(crossdesk::ControlType::cursor_image) == 20 &&
                   static_cast<int>(crossdesk::ControlType::disconnect_lock_request) == 22 &&
                   static_cast<int>(crossdesk::ControlType::disconnect_lock_result) == 23 &&
                   static_cast<int>(crossdesk::ControlType::host_audio_command) == 24 &&
                   static_cast<int>(crossdesk::ControlType::host_audio_status) == 25 &&
                   static_cast<int>(crossdesk::ControlType::auto_match_resolution_command) == 26 &&
                   static_cast<int>(crossdesk::ControlType::auto_match_resolution_status) == 27 &&
                   static_cast<int>(crossdesk::ControlType::display_dpi_command) == 28 &&
                   static_cast<int>(crossdesk::ControlType::display_dpi_status) == 29 &&
                   static_cast<int>(crossdesk::ControlType::remote_update_command) == 30 &&
                   static_cast<int>(crossdesk::ControlType::remote_update_status) == 31 &&
                   static_cast<int>(crossdesk::ControlType::gamepad_state) == 32 &&
                   static_cast<int>(crossdesk::ControlType::gamepad_rumble) == 33 &&
                   static_cast<int>(crossdesk::ControlType::gamepad_host_status) == 34 &&
                   static_cast<int>(crossdesk::ControlType::extended_display_command) == 35 &&
                   static_cast<int>(crossdesk::ControlType::extended_display_status) == 36 &&
                   static_cast<int>(crossdesk::ControlType::screen_lock_status) == 37,
               "ControlType wire values changed");
  ok &= Expect(static_cast<int>(crossdesk::RemoteCursorShape::default_cursor) ==
                       0 &&
                   static_cast<int>(crossdesk::RemoteCursorShape::pointer) == 3 &&
                   static_cast<int>(crossdesk::RemoteCursorShape::nwse_resize) ==
                       28,
               "remote cursor wire values changed");
  ok &= Expect(sizeof(crossdesk::FileChunkHeader) == 31 &&
                   sizeof(crossdesk::FileTransferAck) == 28,
               "file transfer wire structure size changed");

  crossdesk::RemoteAction unset_action{};
  ok &= Expect(unset_action.type == crossdesk::ControlType::invalid,
               "default RemoteAction should be invalid");
  ok &= Expect(unset_action.to_json().empty(),
               "invalid RemoteAction should not be serialized");

  crossdesk::RemoteAction parsed_invalid{};
  ok &= Expect(!parsed_invalid.from_json("{\"type\":-1}"),
               "invalid RemoteAction JSON should be rejected");

  crossdesk::RemoteAction unknown_action{};
  unknown_action.type = static_cast<crossdesk::ControlType>(999);
  ok &= Expect(unknown_action.to_json().empty(),
               "unknown RemoteAction type should not be serialized");

  crossdesk::RemoteAction mouse{};
  mouse.type = crossdesk::ControlType::mouse;
  mouse.m = {0.25f, 0.75f, -1, crossdesk::MouseFlag::wheel_vertical};
  crossdesk::RemoteAction parsed_mouse{};
  ok &= Expect(parsed_mouse.from_json(mouse.to_json()),
               "mouse JSON should decode");
  ok &= Expect(parsed_mouse.type == crossdesk::ControlType::mouse &&
                   parsed_mouse.m.x == mouse.m.x &&
                   parsed_mouse.m.y == mouse.m.y &&
                   parsed_mouse.m.s == mouse.m.s &&
                   parsed_mouse.m.flag == mouse.m.flag,
               "mouse JSON round trip changed fields");

  crossdesk::RemoteAction cursor{};
  cursor.type = crossdesk::ControlType::cursor_state;
  cursor.cs = {42, true, crossdesk::RemoteCursorShape::pointer,
               true, 0.25f, 0.75f, 0.001f, -0.002f, 1, true,
               crossdesk::CursorRenderMode::separate,
               crossdesk::CursorHiddenReason::unspecified, UINT64_MAX};
  crossdesk::RemoteAction parsed_cursor{};
  ok &= Expect(parsed_cursor.from_json(cursor.to_json()) &&
                   parsed_cursor.type == crossdesk::ControlType::cursor_state &&
                   parsed_cursor.cs.seq == cursor.cs.seq &&
                   parsed_cursor.cs.visible == cursor.cs.visible &&
                   parsed_cursor.cs.shape == cursor.cs.shape &&
                   parsed_cursor.cs.position_valid &&
                   parsed_cursor.cs.x == cursor.cs.x &&
                   parsed_cursor.cs.y == cursor.cs.y &&
                   parsed_cursor.cs.visual_offset_x ==
                       cursor.cs.visual_offset_x &&
                   parsed_cursor.cs.visual_offset_y ==
                       cursor.cs.visual_offset_y &&
                   parsed_cursor.cs.display_id == cursor.cs.display_id &&
                   parsed_cursor.cs.position_update &&
                   parsed_cursor.cs.image_id == UINT64_MAX,
               "cursor state JSON round trip changed position fields");

  crossdesk::RemoteAction legacy_cursor{};
  ok &= Expect(legacy_cursor.from_json(
                   "{\"type\":8,\"cursor_state\":{\"seq\":1,"
                   "\"visible\":true,\"shape\":0}}") &&
                   !legacy_cursor.cs.position_valid &&
                   legacy_cursor.cs.position_update &&
                   legacy_cursor.cs.display_id == -1 &&
                   legacy_cursor.cs.image_id == 0,
               "legacy cursor state JSON should remain compatible");

  crossdesk::RemoteAction shape_only_cursor{};
  shape_only_cursor.type = crossdesk::ControlType::cursor_state;
  shape_only_cursor.cs = cursor.cs;
  shape_only_cursor.cs.position_update = false;
  crossdesk::RemoteAction parsed_shape_only_cursor{};
  ok &= Expect(parsed_shape_only_cursor.from_json(
                   shape_only_cursor.to_json()) &&
                   !parsed_shape_only_cursor.cs.position_update &&
                   parsed_shape_only_cursor.cs.shape == cursor.cs.shape,
               "shape-only cursor state should preserve update semantics");

  crossdesk::RemoteAction image{};
  image.type = crossdesk::ControlType::cursor_image;
  image.cursor_bitmap = {UINT64_MAX, 32, 24, 6, 24, 1.5f, "aGVsbG8="};
  crossdesk::RemoteAction parsed_image{};
  ok &= Expect(parsed_image.from_json(image.to_json()) &&
                   parsed_image.type == crossdesk::ControlType::cursor_image &&
                   parsed_image.cursor_bitmap.image_id == UINT64_MAX &&
                   parsed_image.cursor_bitmap.width == 32 &&
                   parsed_image.cursor_bitmap.height == 24 &&
                   parsed_image.cursor_bitmap.hotspot_x == 6 &&
                   parsed_image.cursor_bitmap.hotspot_y == 24 &&
                   parsed_image.cursor_bitmap.scale_factor == 1.5f &&
                   parsed_image.cursor_bitmap.data == "aGVsbG8=",
               "cursor image wire metadata changed during round trip");
  ok &= Expect(parsed_image.from_json(
                   R"({"type":20,"image_id":18446744073709551615,"width":32,"height":24,"hotspot_x":-1,"hotspot_y":25,"encoding":"png","data":"AAAA"})") &&
                   parsed_image.cursor_bitmap.image_id == UINT64_MAX &&
                   parsed_image.cursor_bitmap.hotspot_x == 0 &&
                   parsed_image.cursor_bitmap.hotspot_y == 24 &&
                   parsed_image.cursor_bitmap.scale_factor == 1.0f,
               "cursor image numeric ID, optional scale or hotspot bounds changed");
  ok &= Expect(!parsed_image.from_json(
                   R"({"type":20,"image_id":"18446744073709551616","width":32,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"png","data":"AAAA"})") &&
                   !parsed_image.from_json(
                   R"({"type":20,"image_id":"0","width":32,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"png","data":"AAAA"})") &&
                   !parsed_image.from_json(
                   R"({"type":20,"image_id":"1","width":257,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"png","data":"AAAA"})") &&
                   !parsed_image.from_json(
                   R"({"type":20,"image_id":"1","width":32,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"gif","data":"AAAA"})"),
               "invalid cursor image metadata must be rejected");
  image.cursor_bitmap.data.assign(crossdesk::kMaxCursorImageBase64 + 1, 'A');
  ok &= Expect(image.to_json().empty(), "oversize cursor image must not be sent");
  const auto oversized_image =
      std::string(R"({"type":20,"image_id":"1","width":32,"height":24,"hotspot_x":0,"hotspot_y":0,"encoding":"png","data":")") +
      image.cursor_bitmap.data + R"("})";
  ok &= Expect(!parsed_image.from_json(oversized_image),
               "oversize cursor image must not be accepted");

  crossdesk::RemoteAction command{};
  command.type = crossdesk::ControlType::service_command;
  command.c.flag = crossdesk::ServiceCommandFlag::send_sas;
  crossdesk::RemoteAction parsed_command{};
  ok &= Expect(parsed_command.from_json(command.to_json()) &&
                   parsed_command.type ==
                       crossdesk::ControlType::service_command &&
                   parsed_command.c.flag ==
                       crossdesk::ServiceCommandFlag::send_sas,
               "service command JSON round trip failed");

  char display_name[] = "Built-in Display";
  char* display_names[] = {display_name};
  int left[] = {0};
  int top[] = {0};
  int right[] = {2560};
  int bottom[] = {1600};
  crossdesk::RemoteAction host{};
  host.type = crossdesk::ControlType::host_infomation;
  std::strcpy(host.i.host_name, "Test Mac");
  std::strcpy(host.i.app_version, "1.5.3-2-20260928");
  host.i.platform = crossdesk::HostPlatform::MacOS;
  host.i.host_name_size = std::strlen(host.i.host_name);
  host.i.display_list = display_names;
  host.i.display_num = 1;
  host.i.left = left;
  host.i.top = top;
  host.i.right = right;
  host.i.bottom = bottom;
  crossdesk::RemoteAction parsed_host{};
  ok &= Expect(parsed_host.from_json(host.to_json()) &&
                   parsed_host.i.display_num == 1 &&
                   std::string(parsed_host.i.host_name) == "Test Mac" &&
                   std::string(parsed_host.i.app_version) == "1.5.3-2-20260928" &&
                   parsed_host.i.platform == crossdesk::HostPlatform::MacOS &&
                   std::string(parsed_host.i.display_list[0]) ==
                       "Built-in Display" &&
                   parsed_host.i.right[0] == 2560 &&
                   parsed_host.i.bottom[0] == 1600,
               "host information JSON round trip failed");
  crossdesk::FreeRemoteAction(parsed_host);

  auto advertised = crossdesk::MakeHostInformation("Host", {}, true,
                                                   "1.5.3-20260928");
  advertised.i.supports_cursor_image = true;
  advertised.i.supports_separate_display_cursor = true;
  advertised.i.uses_wayland_pointer = true;
  advertised.i.file_transfer_only = true;
  const auto advertised_json = advertised.to_json();
  ok &= Expect(advertised_json.find("\"file_transfer_only\":true") != std::string::npos &&
                   parsed_host.from_json(advertised_json) &&
                   std::string(parsed_host.i.app_version) == "1.5.3-20260928" &&
                   parsed_host.i.supports_cursor_image && parsed_host.i.supports_separate_display_cursor &&
                   parsed_host.i.uses_wayland_pointer &&
                   parsed_host.i.file_transfer_only,
               "host information should advertise cursor images, Wayland pointer, and file_transfer_only");
  crossdesk::FreeRemoteAction(parsed_host);
  advertised.i.file_transfer_only = false;
  const auto desktop_json = advertised.to_json();
  ok &= Expect(desktop_json.find("file_transfer_only") == std::string::npos &&
                   parsed_host.from_json(desktop_json) &&
                   !parsed_host.i.file_transfer_only,
               "default desktop host information should omit file_transfer_only and decode false");
  crossdesk::FreeRemoteAction(parsed_host);
  crossdesk::FreeRemoteAction(advertised);

  for (const auto& ft_field : std::vector<std::string>{
           "", ",\"file_transfer_only\":false", ",\"file_transfer_only\":null",
           ",\"file_transfer_only\":123", ",\"file_transfer_only\":\"true\"",
           ",\"file_transfer_only\":[]", ",\"file_transfer_only\":{}"}) {
    const auto message =
        "{\"type\":3,\"host_info\":{\"host_name\":\"Legacy\","
        "\"display_num\":0,\"displays\":[]" + ft_field + "}}";
    parsed_host.i.file_transfer_only = true;
    ok &= Expect(parsed_host.from_json(message) &&
                     !parsed_host.i.file_transfer_only,
                 "missing or malformed file_transfer_only must default safely to false");
    crossdesk::FreeRemoteAction(parsed_host);
  }

  // The platform is optional metadata, not a requirement for connecting.
  for (const auto& platform : std::vector<std::string>{
           "windows", "linux", "macos", "ios", "android", "harmonyos", "unknown"}) {
    advertised = crossdesk::MakeHostInformation(
        "Host", {}, true, "1.5.3-20260928",
        crossdesk::ParseHostPlatform(platform));
    const auto message = advertised.to_json();
    ok &= Expect(message.find("\"platform\":\"" + platform + "\"") !=
                     std::string::npos,
                 "host factory must advertise the canonical platform string");
    ok &= Expect(parsed_host.from_json(message) &&
                     crossdesk::HostPlatformName(parsed_host.i.platform) == platform,
                 "host platform must survive a JSON round trip");
    crossdesk::FreeRemoteAction(parsed_host);
    crossdesk::FreeRemoteAction(advertised);
  }

  for (const auto& platform_field : std::vector<std::string>{
           "", ",\"platform\":null", ",\"platform\":123", ",\"platform\":true",
           ",\"platform\":[]", ",\"platform\":{}", ",\"platform\":\"\"",
           ",\"platform\":\"future-os\"", ",\"platform\":\"windows\\u0000extra\"",
           ",\"platform\":\"" + std::string(256, 'x') + "\""}) {
    const auto message =
        "{\"type\":3,\"host_info\":{\"host_name\":\"Legacy\","
        "\"display_num\":1,\"displays\":[{\"name\":\"Screen\",\"left\":0,"
        "\"top\":0,\"right\":1920,\"bottom\":1080}]" + platform_field + "}}";
    parsed_host.i.platform = crossdesk::HostPlatform::Windows;
    ok &= Expect(parsed_host.from_json(message) &&
                     parsed_host.i.platform == crossdesk::HostPlatform::Unknown &&
                     !parsed_host.i.supports_cursor_image && !parsed_host.i.supports_separate_display_cursor &&
                     !parsed_host.i.uses_wayland_pointer &&
                     std::string(parsed_host.i.host_name) == "Legacy" &&
                     parsed_host.i.display_num == 1 &&
                     parsed_host.i.right[0] == 1920 && parsed_host.i.bottom[0] == 1080,
                 "missing or invalid platform must be unknown without losing host info");
    crossdesk::FreeRemoteAction(parsed_host);
  }
  advertised = crossdesk::MakeHostInformation("Legacy", {}, false);
  crossdesk::RemoteAction subscription{}, decoded_subscription{};
  subscription.type = crossdesk::ControlType::display_windows;
  subscription.window_displays = {1};
  for (bool separate : {true, false}) {
    subscription.separate_display_cursor = separate;
    ok &= Expect(decoded_subscription.from_json(subscription.to_json()) &&
                     decoded_subscription.window_displays == subscription.window_displays &&
                     decoded_subscription.separate_display_cursor == separate,
                 "display subscription must preserve separate and legacy cursor modes");
  }
  ok &= Expect(advertised.i.platform == crossdesk::HostPlatform::Unknown &&
                   advertised.to_json().find("\"platform\":\"unknown\"") !=
                       std::string::npos,
               "unspecified platform must be advertised as unknown");
  crossdesk::FreeRemoteAction(advertised);

  // Missing and malformed optional versions must not break legacy host info.
  for (const auto& version_field : std::vector<std::string>{
           "", ",\"app_version\":null", ",\"app_version\":123",
           ",\"app_version\":\"\"",
           ",\"app_version\":\"1.5.3\\u0000unexpected\"",
           ",\"app_version\":\"" + std::string(64, '1') + "\""}) {
    const auto message =
        "{\"type\":3,\"host_info\":{\"host_name\":\"Legacy\","
        "\"display_num\":0,\"displays\":[]" + version_field + "}}";
    ok &= Expect(parsed_host.from_json(message) &&
                     parsed_host.i.app_version[0] == '\0',
                 "unknown optional app version should remain empty");
    crossdesk::FreeRemoteAction(parsed_host);
  }
  advertised = crossdesk::MakeHostInformation("Host", {}, false,
                                              std::string(64, '1'));
  ok &= Expect(advertised.i.app_version[0] == '\0',
               "oversized app version must not be truncated");
  crossdesk::FreeRemoteAction(advertised);

  const std::string name = "example.txt";
  const std::string payload = "CrossDesk wire";
  const auto encoded = crossdesk::EncodeFileChunk(
      17, 0, payload.size(), payload.data(),
      static_cast<uint32_t>(payload.size()), &name, true, true);
  crossdesk::FileChunkView chunk;
  ok &= Expect(crossdesk::DecodeFileChunk(
                   encoded.data(), encoded.size(), &chunk),
               "file chunk should decode");
  ok &= Expect(chunk.header.file_id == 17 && chunk.file_name == name &&
                   chunk.payload_size == payload.size() &&
                   std::memcmp(chunk.payload, payload.data(), payload.size()) ==
                       0,
               "file chunk round trip changed fields");
  ok &= Expect(!crossdesk::DecodeFileChunk(
                   encoded.data(), encoded.size() - 1, &chunk),
               "truncated file chunk should be rejected");
  ok &= Expect(crossdesk::EncodeFileChunk(
                   17, payload.size() + 1, payload.size(), nullptr, 0, nullptr,
                   false, false)
                   .empty(),
               "file chunk offset beyond total size should be rejected");
  ok &= Expect(crossdesk::EncodeFileChunk(
                   17, payload.size(), payload.size(), payload.data(), 1,
                   nullptr, false, false)
                   .empty(),
               "file chunk payload beyond remaining size should be rejected");
  ok &= Expect(crossdesk::EncodeFileChunk(
                   17, 0, 1, nullptr, 1, nullptr, false, false)
                   .empty(),
               "non-empty file chunk with null payload should be rejected");
  const std::string oversized_name(
      static_cast<std::size_t>(std::numeric_limits<uint16_t>::max()) + 1,
      'x');
  ok &= Expect(crossdesk::EncodeFileChunk(
                   17, 0, 0, nullptr, 0, &oversized_name, true, true)
                   .empty(),
               "oversized file name should be rejected");

  crossdesk::FileTransferAck ack{};
  ack.magic = crossdesk::kFileAckMagic;
  ack.file_id = 17;
  ack.acked_offset = payload.size();
  ack.total_size = payload.size();
  ack.flags = 1;
  const auto encoded_ack = crossdesk::EncodeFileTransferAck(ack);
  crossdesk::FileTransferAck decoded_ack{};
  ok &= Expect(crossdesk::DecodeFileTransferAck(
                   encoded_ack.data(), encoded_ack.size(), &decoded_ack) &&
                   decoded_ack.file_id == ack.file_id &&
                   decoded_ack.acked_offset == ack.acked_offset &&
                   decoded_ack.flags == ack.flags,
               "file acknowledgement round trip failed");
  ok &= Expect(!crossdesk::DecodeFileTransferAck(
                   encoded_ack.data(), encoded_ack.size() - 1, &decoded_ack),
               "short file acknowledgement should be rejected");
  auto invalid_ack = encoded_ack;
  crossdesk::FileTransferAck invalid_ack_value = ack;
  invalid_ack_value.acked_offset = invalid_ack_value.total_size + 1;
  invalid_ack =
      crossdesk::EncodeFileTransferAck(invalid_ack_value);
  ok &= Expect(!crossdesk::DecodeFileTransferAck(
                   invalid_ack.data(), invalid_ack.size(), &decoded_ack),
               "file acknowledgement beyond total size should be rejected");

  ok &= Expect(std::string(crossdesk::kControlStream) ==
                       "control_data" &&
                   std::string(crossdesk::kFileFeedbackStream) ==
                       "file_feedback" &&
                   std::string(crossdesk::kTunnelStream) == "tunnel",
               "stream names changed");
  ok &= Expect(crossdesk::MakeDisplayStreamId(0) == "Display1" &&
                   crossdesk::MakeDisplayStreamId(2) == "Display3" &&
                   crossdesk::IsRegisteredDisplayStreamId("Display2", 2) &&
                   !crossdesk::IsRegisteredDisplayStreamId("Display3", 2),
               "display stream identifiers changed");
  ok &= Expect(crossdesk::ResolveDisplayStreamId(nullptr, 1) == "Display1" &&
                   crossdesk::ResolveDisplayStreamId("invalid", 3, 1) ==
                       "Display2",
               "display stream fallback changed");

  // Bounded JSON depth checks prevent stack overflow on deeply nested payloads.
  {
    const std::string depth_32 = std::string(32, '[') + std::string(32, ']');
    const std::string depth_33 = std::string(33, '[') + std::string(33, ']');
    const std::string huge_nested = std::string(200000, '[') + std::string(200000, ']');
    const std::string escaped_braces =
        R"({"k":"{{{{[[[[\"}}]]\\\\","v":[1,2,3]})";
    ok &= Expect(crossdesk::WithinJsonDepth(depth_32),
                 "depth-32 JSON should be accepted");
    ok &= Expect(!crossdesk::WithinJsonDepth(depth_33),
                 "depth-33 JSON should be rejected");
    ok &= Expect(!crossdesk::WithinJsonDepth(huge_nested),
                 "huge deeply nested JSON should be rejected without stack overflow");
    ok &= Expect(crossdesk::ParseBoundedJson(huge_nested, 512 * 1024).is_null(),
                 "ParseBoundedJson must reject huge deeply nested JSON");
    const auto parsed_escaped = crossdesk::ParseBoundedJson(escaped_braces, 4096);
    ok &= Expect(parsed_escaped.is_object() &&
                     parsed_escaped.contains("k") &&
                     parsed_escaped["v"].is_array() &&
                     parsed_escaped["v"].size() == 3,
                 "ParseBoundedJson must skip braces/brackets inside escaped strings");
    ok &= Expect(!crossdesk::WithinJsonDepth(R"({"unclosed":"abc)"),
                 "unclosed JSON string should be rejected");
    ok &= Expect(!parsed_host.from_json(depth_33),
                 "RemoteAction::from_json must reject deeply nested JSON");

    auto make_host_displays_json = [](std::size_t count, std::size_t modes_count) {
      std::string s = R"({"type":3,"host_info":{"host_name":"Host","display_num":)" +
                      std::to_string(count) + R"(,"displays":[)";
      for (std::size_t i = 0; i < count; ++i) {
        if (i) s += ',';
        s += R"({"name":"Screen)" + std::to_string(i) +
             R"(","left":0,"top":0,"right":1920,"bottom":1080)";
        if (modes_count > 0) {
          s += R"(,"modes":[)";
          for (std::size_t m = 0; m < modes_count; ++m) {
            if (m) s += ',';
            s += R"({"width":1920,"height":1080})";
          }
          s += "]";
        }
        s += "}";
      }
      s += "]}}";
      return s;
    };
    ok &= Expect(parsed_host.from_json(make_host_displays_json(32, 0)) &&
                     parsed_host.i.display_num == 32,
                 "host info with 32 displays should be accepted");
    crossdesk::FreeRemoteAction(parsed_host);
    ok &= Expect(!parsed_host.from_json(make_host_displays_json(33, 0)),
                 "host info with more than 32 displays must be rejected");
    ok &= Expect(!parsed_host.from_json(make_host_displays_json(1, 257)),
                 "host info display with more than 256 modes must be rejected");
  }

  // Port-forwarding HostInfo capability fields: default omission, round-trip,
  // and legacy/malformed safety.
  {
    auto pf_host = crossdesk::MakeHostInformation("TunnelHost", {}, false);
    const auto default_json = pf_host.to_json();
    ok &= Expect(default_json.find("tunnel_only") == std::string::npos &&
                     default_json.find("supports_port_forward") == std::string::npos &&
                     default_json.find("port_forward_allowed") == std::string::npos &&
                     default_json.find("port_forward_lan_allowed") == std::string::npos &&
                     default_json.find("port_forward_version") == std::string::npos,
                 "default HostInfo must omit optional port-forward fields");

    pf_host.i.tunnel_only = true;
    pf_host.i.supports_port_forward = true;
    pf_host.i.port_forward_allowed = true;
    pf_host.i.port_forward_lan_allowed = true;
    pf_host.i.port_forward_version = 1;
    const auto full_json = pf_host.to_json();
    crossdesk::RemoteAction decoded{};
    ok &= Expect(decoded.from_json(full_json) &&
                     decoded.i.tunnel_only &&
                     decoded.i.supports_port_forward &&
                     decoded.i.port_forward_allowed &&
                     decoded.i.port_forward_lan_allowed &&
                     decoded.i.port_forward_version == 1,
                 "HostInfo port-forward fields must survive JSON round trip");
    crossdesk::FreeRemoteAction(decoded);
    crossdesk::FreeRemoteAction(pf_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"tunnel_only":null,"supports_port_forward":"true","port_forward_allowed":1,"port_forward_lan_allowed":[],"port_forward_version":"1")",
             R"(,"port_forward_version":-5)",
             R"(,"port_forward_version":0)",
             R"(,"port_forward_version":9999999999999999999)",
             R"(,"port_forward_version":true)"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.tunnel_only = true;
      legacy.i.supports_port_forward = true;
      legacy.i.port_forward_allowed = true;
      legacy.i.port_forward_lan_allowed = true;
      legacy.i.port_forward_version = 7;
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.tunnel_only &&
                       !legacy.i.supports_port_forward &&
                       !legacy.i.port_forward_allowed &&
                       !legacy.i.port_forward_lan_allowed &&
                       legacy.i.port_forward_version == 0,
                   "missing or malformed port-forward HostInfo fields must default safely");
      crossdesk::FreeRemoteAction(legacy);
    }
  }

  // Port-forwarding binary framing: valid round-trips and malformed rejection.
  {
    namespace pf = crossdesk::port_forward;

    ok &= Expect(pf::ParsePortForwardMode("disabled") == pf::PortForwardMode::Disabled &&
                     pf::ParsePortForwardMode("off") == pf::PortForwardMode::Disabled &&
                     pf::ParsePortForwardMode("loopback_only") == pf::PortForwardMode::LoopbackOnly &&
                     pf::ParsePortForwardMode("loopback") == pf::PortForwardMode::LoopbackOnly &&
                     pf::ParsePortForwardMode("lan") == pf::PortForwardMode::Lan &&
                     !pf::ParsePortForwardMode("any").has_value(),
                 "PortForwardMode parsing mismatch");

    pf::OpenRequest req{pf::AddressType::Loopback, 22, "127.0.0.1",
                        pf::kDefaultStreamWindowBytes};
    const auto open_wire = pf::EncodeOpen(1, req);
    pf::FrameView view{};
    pf::OpenRequest decoded_req{};
    ok &= Expect(open_wire.size() == pf::kFrameHeaderSize + 5 + 9 &&
                     pf::DecodeFrame(open_wire.data(), open_wire.size(), &view) &&
                     view.header.type == pf::FrameType::Open &&
                     view.header.stream_id == 1 &&
                     pf::DecodeOpen(view, &decoded_req) &&
                     decoded_req.addr_type == pf::AddressType::Loopback &&
                     decoded_req.port == 22 &&
                     decoded_req.host == "127.0.0.1" &&
                     decoded_req.initial_window == pf::kDefaultStreamWindowBytes,
                 "OPEN frame round trip failed");

    const auto ack_ok = pf::EncodeOpenAckOk(1, pf::kDefaultStreamWindowBytes);
    ok &= Expect(ack_ok.size() == pf::kFrameHeaderSize &&
                     pf::DecodeFrame(ack_ok.data(), ack_ok.size(), &view) &&
                     view.header.type == pf::FrameType::OpenAck &&
                     view.header.flags == 0 &&
                     view.header.arg == pf::kDefaultStreamWindowBytes,
                 "OPEN_ACK ok frame round trip failed");

    const auto ack_err = pf::EncodeOpenAckError(3, pf::ErrorCode::TargetForbidden);
    ok &= Expect(ack_err.size() == pf::kFrameHeaderSize &&
                     pf::DecodeFrame(ack_err.data(), ack_err.size(), &view) &&
                     view.header.type == pf::FrameType::OpenAck &&
                     view.header.flags == pf::kOpenAckFlagFailed &&
                     view.header.arg == static_cast<uint32_t>(pf::ErrorCode::TargetForbidden),
                 "OPEN_ACK error frame round trip failed");

    const std::string max_chunk(pf::kMaxPayloadBytes, 'Z');
    const auto data_wire = pf::EncodeData(5, max_chunk.data(), max_chunk.size());
    ok &= Expect(data_wire.size() == pf::kFrameHeaderSize + pf::kMaxPayloadBytes &&
                     pf::DecodeFrame(data_wire.data(), data_wire.size(), &view) &&
                     view.header.type == pf::FrameType::Data &&
                     view.header.stream_id == 5 &&
                     view.payload_size == pf::kMaxPayloadBytes &&
                     std::memcmp(view.payload, max_chunk.data(), max_chunk.size()) == 0,
                 "max-size DATA frame round trip failed");
    ok &= Expect(pf::EncodeData(5, max_chunk.data(), pf::kMaxPayloadBytes + 1).empty() &&
                     pf::EncodeData(5, nullptr, 0).empty() &&
                     pf::EncodeData(0, "a", 1).empty(),
                 "invalid DATA frame arguments must be rejected");

    const auto win_wire = pf::EncodeWindowUpdate(5, 65536);
    ok &= Expect(pf::DecodeFrame(win_wire.data(), win_wire.size(), &view) &&
                     view.header.type == pf::FrameType::WindowUpdate &&
                     view.header.arg == 65536,
                 "WINDOW_UPDATE round trip failed");
    ok &= Expect(pf::EncodeWindowUpdate(5, 0).empty() &&
                     pf::EncodeWindowUpdate(5, pf::kMaxStreamWindowBytes + 1).empty(),
                 "out-of-range WINDOW_UPDATE must be rejected");

    const auto hc_wire = pf::EncodeHalfClose(7);
    const auto cl_wire = pf::EncodeClose(7, pf::ErrorCode::Ok);
    const auto rs_wire = pf::EncodeReset(7, pf::ErrorCode::ProtocolError);
    ok &= Expect(pf::DecodeFrame(hc_wire.data(), hc_wire.size(), &view) &&
                     view.header.type == pf::FrameType::HalfClose &&
                     pf::DecodeFrame(cl_wire.data(), cl_wire.size(), &view) &&
                     view.header.type == pf::FrameType::Close &&
                     pf::DecodeFrame(rs_wire.data(), rs_wire.size(), &view) &&
                     view.header.type == pf::FrameType::Reset &&
                     view.header.arg == static_cast<uint32_t>(pf::ErrorCode::ProtocolError),
                 "HALF_CLOSE / CLOSE / RESET round trip failed");

    // Malformed frames: bad magic, bad version, truncated, trailing bytes, oversized length.
    auto bad_magic = hc_wire;
    bad_magic[0] = 'X';
    ok &= Expect(!pf::DecodeFrame(bad_magic.data(), bad_magic.size(), &view),
                 "bad magic must be rejected");
    auto bad_ver = hc_wire;
    bad_ver[2] = 2;
    ok &= Expect(!pf::DecodeFrame(bad_ver.data(), bad_ver.size(), &view),
                 "unsupported version must be rejected");
    ok &= Expect(!pf::DecodeFrame(hc_wire.data(), hc_wire.size() - 1, &view),
                 "truncated header must be rejected");
    auto trailing = hc_wire;
    trailing.push_back('\0');
    ok &= Expect(!pf::DecodeFrame(trailing.data(), trailing.size(), &view),
                 "trailing garbage bytes must be rejected");
    auto bad_payload_len = data_wire;
    bad_payload_len[10] = static_cast<char>(0x01);
    bad_payload_len[11] = static_cast<char>(0x40);  // 16385 > 16384
    ok &= Expect(!pf::DecodeFrame(bad_payload_len.data(), bad_payload_len.size(), &view),
                 "payload_len > 16384 must be rejected");

    pf::OpenRequest bad_port_req{pf::AddressType::Loopback, 0, "127.0.0.1",
                                 pf::kDefaultStreamWindowBytes};
    ok &= Expect(pf::EncodeOpen(1, bad_port_req).empty(),
                 "OPEN with port 0 must be rejected");
  }

  // SSRF, DNS-rebinding, IPv4-mapped IPv6, metadata and LoopbackOnly validation.
  {
    namespace pf = crossdesk::port_forward;
    const std::vector<uint16_t> reserved{21116, 48000};

    // Disabled rejects everything.
    ok &= Expect(pf::ValidateTargetRequest(pf::PortForwardMode::Disabled, "127.0.0.1", 22).error ==
                     pf::ErrorCode::PolicyDenied,
                 "Disabled mode must return PolicyDenied");

    // LoopbackOnly accepts literal 127.0.0.1, ::1, [::1], localhost (no DNS).
    {
      const auto r1 = pf::ValidateTargetRequest(pf::PortForwardMode::LoopbackOnly, "127.0.0.1", 22, reserved);
      const auto r2 = pf::ValidateTargetRequest(pf::PortForwardMode::LoopbackOnly, "::1", 22, reserved);
      const auto r3 = pf::ValidateTargetRequest(pf::PortForwardMode::LoopbackOnly, "[::1]", 22, reserved);
      const auto r4 = pf::ValidateTargetRequest(pf::PortForwardMode::LoopbackOnly, "LOCALHOST", 22, reserved);
      ok &= Expect(r1.error == pf::ErrorCode::Ok && !r1.needs_dns && r1.resolved_ips == std::vector<std::string>{"127.0.0.1"} &&
                       r2.error == pf::ErrorCode::Ok && !r2.needs_dns && r2.resolved_ips == std::vector<std::string>{"::1"} &&
                       r3.error == pf::ErrorCode::Ok && !r3.needs_dns && r3.resolved_ips == std::vector<std::string>{"::1"} &&
                       r4.error == pf::ErrorCode::Ok && !r4.needs_dns &&
                       r4.resolved_ips == (std::vector<std::string>{"127.0.0.1", "::1"}),
                   "LoopbackOnly must accept literal loopback and hard-map localhost without DNS");
    }

    // LoopbackOnly rejects port 0, reserved loopback ports, non-canonical loopback, LAN, DNS, and IPv4-mapped IPv6.
    for (const auto& forbidden_host : std::vector<std::string>{
             "127.0.0.2", "0.0.0.0", "::", "::ffff:127.0.0.1", "::ffff:169.254.169.254",
             "192.168.1.1", "10.0.0.1", "169.254.169.254", "example.com", "localhost.localdomain",
             "0177.0.0.1", "0x7f000001", "2130706433", "127.1"}) {
      ok &= Expect(pf::ValidateTargetRequest(pf::PortForwardMode::LoopbackOnly, forbidden_host, 22, reserved).error ==
                       pf::ErrorCode::TargetForbidden,
                   "LoopbackOnly must reject non-literal loopback / DNS / ambiguous IP targets");
    }
    ok &= Expect(pf::ValidateTargetRequest(pf::PortForwardMode::LoopbackOnly, "127.0.0.1", 0, reserved).error ==
                     pf::ErrorCode::TargetForbidden &&
                 pf::ValidateTargetRequest(pf::PortForwardMode::LoopbackOnly, "127.0.0.1", 21116, reserved).error ==
                     pf::ErrorCode::TargetForbidden &&
                 pf::ValidateTargetRequest(pf::PortForwardMode::LoopbackOnly, "localhost", 48000, reserved).error ==
                     pf::ErrorCode::TargetForbidden,
                 "LoopbackOnly must reject port 0 and reserved loopback ports");

    // Lan mode: allow private RFC1918 / ULA / CGNAT / loopback, unwrap ::ffff:*,
    // and permanently block metadata, link-local, unspecified, multicast, broadcast, and public IPs.
    for (const auto& allowed_lan : std::vector<std::string>{
             "127.0.0.1", "::1", "10.0.0.5", "172.16.0.1", "172.31.255.254",
             "192.168.1.100", "100.64.0.1", "fd12:3456:789a::1",
             "::ffff:192.168.1.100", "::ffff:10.0.0.5"}) {
      std::string canonical;
      ok &= Expect(pf::ValidateResolvedIp(pf::PortForwardMode::Lan, allowed_lan, 22, reserved, &canonical) ==
                       pf::ErrorCode::Ok && !canonical.empty(),
                   "Lan mode should allow valid loopback/private targets");
    }
    // IPv4-mapped loopback must still obey reserved loopback port exclusion.
    ok &= Expect(pf::ValidateResolvedIp(pf::PortForwardMode::Lan, "::ffff:127.0.0.1", 21116, reserved) ==
                     pf::ErrorCode::TargetForbidden,
                 "IPv4-mapped loopback must respect reserved loopback port exclusion");

    for (const auto& forbidden_lan : std::vector<std::string>{
             "169.254.169.254", "169.254.0.1", "::ffff:169.254.169.254",
             "::ffff:a9fe:a9fe", "0:0:0:0:0:ffff:a9fe:a9fe",
             "100.100.100.200", "::ffff:100.100.100.200",
             "fe80::1", "fe80::1%eth0", "febf::1", "fd00:ec2::254",
             "0.0.0.0", "0.1.2.3", "::", "::ffff:0.0.0.0",
             "224.0.0.1", "239.255.255.250", "240.0.0.1", "255.255.255.255",
             "ff02::1", "64:ff9b::169.254.169.254", "2002:a9fe:a9fe::1",
             "8.8.8.8", "1.1.1.1", "2001:4860:4860::8888",
             "0177.0.0.1", "0x7f000001", "2130706433"}) {
      ok &= Expect(pf::ValidateResolvedIp(pf::PortForwardMode::Lan, forbidden_lan, 22, reserved) ==
                       pf::ErrorCode::TargetForbidden,
                   "Lan mode must permanently block metadata, link-local, special, and public IPs");
    }

    // Lan hostname triggers needs_dns=true; ambiguous numeric hostnames are rejected before DNS.
    const auto dns_req = pf::ValidateTargetRequest(pf::PortForwardMode::Lan, "db.internal.local", 5432, reserved);
    ok &= Expect(dns_req.error == pf::ErrorCode::Ok && dns_req.needs_dns && dns_req.resolved_ips.empty(),
                 "Lan mode valid hostname must defer to DNS+IP validation");
    ok &= Expect(pf::ValidateTargetRequest(pf::PortForwardMode::Lan, "0x7f000001", 22, reserved).error ==
                     pf::ErrorCode::TargetForbidden &&
                 pf::ValidateTargetRequest(pf::PortForwardMode::Lan, "0177.0.0.1", 22, reserved).error ==
                     pf::ErrorCode::TargetForbidden &&
                 pf::ValidateTargetRequest(pf::PortForwardMode::Lan, "2130706433", 22, reserved).error ==
                     pf::ErrorCode::TargetForbidden,
                 "Lan mode must reject ambiguous octal/hex/integer numeric hostnames");

    // Local bind address enforcement: loopback only.
    std::string bind_ip;
    ok &= Expect(pf::IsAllowedLocalBindHost("", &bind_ip) && bind_ip == "127.0.0.1" &&
                     pf::IsAllowedLocalBindHost("127.0.0.1", &bind_ip) && bind_ip == "127.0.0.1" &&
                     pf::IsAllowedLocalBindHost("::1", &bind_ip) && bind_ip == "::1" &&
                     !pf::IsAllowedLocalBindHost("0.0.0.0") &&
                     !pf::IsAllowedLocalBindHost("::") &&
                     !pf::IsAllowedLocalBindHost("192.168.1.5"),
                 "local bind address check must strictly enforce loopback only");
  }

  // RemoteApp HostInfo backward-compatible capability fields.
  {
    auto ra_host = crossdesk::MakeHostInformation("AppHost", {}, false);
    const auto default_json = ra_host.to_json();
    ok &= Expect(default_json.find("supports_remote_app") == std::string::npos &&
                     default_json.find("remote_app_only") == std::string::npos &&
                     default_json.find("remote_app_version") == std::string::npos,
                 "default HostInfo must omit optional RemoteApp fields");

    ra_host.i.supports_remote_app = true;
    ra_host.i.remote_app_only = true;
    ra_host.i.remote_app_version = crossdesk::kRemoteAppProtocolVersion;
    const auto full_json = ra_host.to_json();
    crossdesk::RemoteAction decoded{};
    ok &= Expect(decoded.from_json(full_json) &&
                     decoded.i.supports_remote_app &&
                     decoded.i.remote_app_only &&
                     decoded.i.remote_app_version == crossdesk::kRemoteAppProtocolVersion,
                 "HostInfo RemoteApp fields must survive JSON round trip");
    crossdesk::FreeRemoteAction(decoded);
    crossdesk::FreeRemoteAction(ra_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"supports_remote_app":null,"remote_app_only":"true","remote_app_version":"1")",
             R"(,"supports_remote_app":1,"remote_app_only":[],"remote_app_version":-1)",
             R"(,"supports_remote_app":{},"remote_app_only":false,"remote_app_version":0)",
             R"(,"remote_app_version":9999999999999999999)",
             R"(,"remote_app_version":true)"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.supports_remote_app = true;
      legacy.i.remote_app_only = true;
      legacy.i.remote_app_version = 9;
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.supports_remote_app &&
                       !legacy.i.remote_app_only &&
                       legacy.i.remote_app_version == 0,
                   "missing or malformed RemoteApp HostInfo fields must default safely");
      crossdesk::FreeRemoteAction(legacy);
    }
  }

  // RemoteApp control-stream JSON protocol codec & strict bounds validation.
  {
    const auto list_req = crossdesk::MakeListWindowsRequest(42, 0);
    const auto list_wire = crossdesk::EncodeRemoteAppMessage(list_req);
    crossdesk::RemoteAppMessage decoded{};
    ok &= Expect(crossdesk::IsRemoteAppJsonPayload(list_wire) &&
                     crossdesk::DecodeRemoteAppMessage(list_wire, &decoded) &&
                     decoded == list_req,
                 "list_windows round trip failed");

    const uint64_t high_hwnd = 0x00007FF01234ABCDULL;
    const auto select_req = crossdesk::MakeSelectWindowRequest(high_hwnd, 43, 0);
    const auto select_wire = crossdesk::EncodeRemoteAppMessage(select_req);
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(select_wire, &decoded) &&
                     decoded == select_req && decoded.window_id == high_hwnd,
                 "select_window 64-bit window_id round trip failed");

    // String-encoded window_id should also decode cleanly for web compatibility.
    const std::string string_id_msg =
        R"({"type":"remote_app","version":1,"action":"select_window","request_id":9,"slot":0,"window_id":"18446744073709551615"})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(string_id_msg, &decoded) &&
                     decoded.action == crossdesk::RemoteAppAction::SelectWindow &&
                     decoded.window_id == UINT64_MAX &&
                     decoded.request_id == 9,
                 "string-encoded uint64 window_id must decode");

    for (const auto& req : std::vector<crossdesk::RemoteAppMessage>{
             crossdesk::MakeExitRemoteAppRequest(44, 0),
             crossdesk::MakeRestoreWindowRequest(1001, 45, 0),
             crossdesk::MakeFocusWindowRequest(1002, 46, 0),
             crossdesk::MakeCloseWindowRequest(1003, 47, 0)}) {
      const auto wire = crossdesk::EncodeRemoteAppMessage(req);
      ok &= Expect(!wire.empty() &&
                       crossdesk::DecodeRemoteAppMessage(wire, &decoded) &&
                       decoded == req,
                   "RemoteApp control request round trip failed");
    }

    crossdesk::RemoteAppWindowInfo w1{};
    w1.window_id = 0x102030;
    w1.title = "Editor — 测试文档.cpp";
    w1.app_name = "Code.exe";
    w1.pid = 4242;
    w1.left = -1920;
    w1.top = 120;
    w1.width = 1440;
    w1.height = 900;
    w1.minimized = false;
    w1.active = true;
    w1.topmost = true;
    w1.elevated = false;

    crossdesk::RemoteAppWindowInfo w2{};
    w2.window_id = 0x405060;
    w2.title = "Terminal";
    w2.app_name = "xterm";
    w2.pid = 777;
    w2.left = 0;
    w2.top = 0;
    w2.width = 800;
    w2.height = 600;
    w2.minimized = true;
    w2.active = false;
    w2.elevated = true;

    const auto list_resp = crossdesk::MakeWindowListResponse({w1, w2}, 42, 0);
    const auto list_resp_wire = crossdesk::EncodeRemoteAppMessage(list_resp);
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(list_resp_wire, &decoded) &&
                     decoded == list_resp &&
                     decoded.windows.size() == 2 &&
                     decoded.windows[0].left == -1920 &&
                     decoded.windows[0].topmost &&
                     decoded.windows[1].minimized &&
                     decoded.windows[1].elevated,
                 "window_list round trip failed");

    crossdesk::RemoteAppState st{};
    st.active = true;
    st.slot = 0;
    st.window_id = w1.window_id;
    st.title = w1.title;
    st.app_name = w1.app_name;
    st.left = w1.left;
    st.top = w1.top;
    st.width = w1.width;
    st.height = w1.height;
    st.closed = false;
    st.minimized = false;
    st.reason = "active";
    const auto state_evt = crossdesk::MakeWindowStateEvent(st, 50, true);
    const auto state_wire = crossdesk::EncodeRemoteAppMessage(state_evt);
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(state_wire, &decoded) &&
                     decoded == state_evt,
                 "window_state active event round trip failed");

    st.closed = true;
    st.minimized = false;
    st.reason = "window_closed";
    const auto closed_evt = crossdesk::MakeWindowStateEvent(st, 51, true);
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(
                     crossdesk::EncodeRemoteAppMessage(closed_evt), &decoded) &&
                     decoded == closed_evt && decoded.state.closed,
                 "window_state closed event round trip failed");

    // UTF-8 boundary-safe sanitization must strip control chars and never split multibyte UTF-8.
    const std::string dirty = std::string("Hi\0\x01\t\n中文字体\xFF\xFE", 20);
    const std::string sanitized = crossdesk::SanitizeRemoteAppText(dirty, 8);
    // "Hi  中" = 4 ASCII bytes + 3 bytes of '中' = 7 bytes; next char '文' (3 bytes) would exceed 8.
    ok &= Expect(sanitized == "Hi  中",
                 "SanitizeRemoteAppText must strip control/invalid bytes and cut on UTF-8 boundary");

    // Strict rejection of malformed/out-of-bounds/hostile RemoteApp JSON messages.
    for (const auto& invalid_json : std::vector<std::string>{
             "",
             "not-json",
             std::string(33, '[') + std::string(33, ']'),
             R"({"type":"other","version":1,"action":"list_windows"})",
             R"({"type":"remote_app","version":2,"action":"list_windows"})",
             R"({"type":"remote_app","version":1,"action":"unknown_cmd"})",
             R"({"type":"remote_app","version":1,"action":"list_windows","slot":-1})",
             R"({"type":"remote_app","version":1,"action":"list_windows","slot":16})",
             R"({"type":"remote_app","version":1,"action":"select_window"})",
             R"({"type":"remote_app","version":1,"action":"select_window","window_id":0})",
             R"({"type":"remote_app","version":1,"action":"select_window","window_id":-5})",
             R"({"type":"remote_app","version":1,"action":"select_window","window_id":"abc"})",
             R"({"type":"remote_app","version":1,"action":"window_list","windows":{}})",
             R"({"type":"remote_app","version":1,"action":"window_list","windows":[{"window_id":0,"left":0,"top":0,"width":100,"height":100}]})",
             R"({"type":"remote_app","version":1,"action":"window_list","windows":[{"window_id":1,"left":-40000,"top":0,"width":100,"height":100}]})",
             R"({"type":"remote_app","version":1,"action":"window_list","windows":[{"window_id":1,"left":0,"top":0,"width":20000,"height":100}]})",
             R"({"type":"remote_app","version":1,"action":"window_list","windows":[{"window_id":1,"left":0,"top":0,"width":-1,"height":100}]})",
             R"({"type":"remote_app","version":1,"action":"window_list","windows":[{"window_id":1,"title":")" + std::string(257, 'A') + R"(","left":0,"top":0,"width":100,"height":100}]})",
             R"({"type":"remote_app","version":1,"action":"window_list","windows":[{"window_id":1,"app_name":")" + std::string(129, 'B') + R"(","left":0,"top":0,"width":100,"height":100}]})",
             R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":0}})",
             R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":1,"window_id":5}})",
             R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":5,"closed":true,"minimized":true}})"}) {
      ok &= Expect(!crossdesk::DecodeRemoteAppMessage(invalid_json, &decoded),
                   "malformed or out-of-bounds RemoteApp message must be rejected");
    }

    // Window count upper bound: 128 accepted, 129 rejected on both encode and decode.
    std::vector<crossdesk::RemoteAppWindowInfo> many_windows;
    many_windows.reserve(crossdesk::kMaxRemoteAppWindows + 1);
    for (std::size_t idx = 0; idx < crossdesk::kMaxRemoteAppWindows; ++idx) {
      crossdesk::RemoteAppWindowInfo item{};
      item.window_id = idx + 1;
      item.title = "W" + std::to_string(idx);
      item.app_name = "app";
      item.width = 640;
      item.height = 480;
      many_windows.push_back(item);
    }
    const auto max_wire = crossdesk::EncodeRemoteAppMessage(
        crossdesk::MakeWindowListResponse(many_windows, 1, 0));
    ok &= Expect(!max_wire.empty() &&
                     crossdesk::DecodeRemoteAppMessage(max_wire, &decoded) &&
                     decoded.windows.size() == crossdesk::kMaxRemoteAppWindows,
                 "128 windows should encode and decode within bounds");
    crossdesk::RemoteAppWindowInfo extra{};
    extra.window_id = 999;
    extra.title = "Overflow";
    extra.width = 640;
    extra.height = 480;
    many_windows.push_back(extra);
    ok &= Expect(crossdesk::EncodeRemoteAppMessage(
                     crossdesk::MakeWindowListResponse(many_windows, 1, 0))
                     .empty(),
                 "129 windows must be rejected on encode");

    // Oversized raw payload (> kMaxRemoteAppMessageBytes) must be rejected.
    const std::string huge_msg =
        R"({"type":"remote_app","version":1,"action":"list_windows","pad":")" +
        std::string(crossdesk::kMaxRemoteAppMessageBytes + 16, 'x') + R"("})";
    ok &= Expect(!crossdesk::IsRemoteAppJsonPayload(huge_msg) &&
                     !crossdesk::DecodeRemoteAppMessage(huge_msg, &decoded),
                 "oversized RemoteApp payload must be rejected");
  }

  // Host audio mute command / status / HostInfo backward-compatible wire tests.
  {
    crossdesk::RemoteAction cmd{};
    cmd.type = crossdesk::ControlType::host_audio_command;
    cmd.hac = {true, 42};
    crossdesk::RemoteAction decoded_cmd{};
    ok &= Expect(decoded_cmd.from_json(cmd.to_json()) &&
                     decoded_cmd.type == crossdesk::ControlType::host_audio_command &&
                     decoded_cmd.hac.mute_local_output &&
                     decoded_cmd.hac.request_id == 42,
                 "host_audio_command round trip failed");

    cmd.hac = {false, UINT32_MAX};
    ok &= Expect(decoded_cmd.from_json(cmd.to_json()) &&
                     !decoded_cmd.hac.mute_local_output &&
                     decoded_cmd.hac.request_id == UINT32_MAX,
                 "host_audio_command max request_id round trip failed");

    ok &= Expect(decoded_cmd.from_json(
                     R"({"type":24,"host_audio_command":{"mute_local_output":true}})") &&
                     decoded_cmd.hac.mute_local_output &&
                     decoded_cmd.hac.request_id == 0,
                 "host_audio_command missing request_id should default to 0");

    for (const auto& bad_cmd : std::vector<std::string>{
             R"({"type":24})",
             R"({"type":24,"host_audio_command":null})",
             R"({"type":24,"host_audio_command":{}})",
             R"({"type":24,"host_audio_command":{"mute_local_output":1}})",
             R"({"type":24,"host_audio_command":{"mute_local_output":"true"}})",
             R"({"type":24,"host_audio_command":{"mute_local_output":true,"request_id":-1}})",
             R"({"type":24,"host_audio_command":{"mute_local_output":true,"request_id":4294967296}})",
             R"({"type":24,"host_audio_command":{"mute_local_output":true,"request_id":"1"}})",
             R"({"type":24,"host_audio_command":{"mute_local_output":true,"request_id":true}})"}) {
      ok &= Expect(!decoded_cmd.from_json(bad_cmd),
                   "malformed host_audio_command must be rejected");
    }

    crossdesk::RemoteAction status{};
    status.type = crossdesk::ControlType::host_audio_status;
    status.has = {true, true, 7, false, ""};
    crossdesk::RemoteAction decoded_status{};
    ok &= Expect(decoded_status.from_json(status.to_json()) &&
                     decoded_status.type == crossdesk::ControlType::host_audio_status &&
                     decoded_status.has.supported &&
                     decoded_status.has.muted &&
                     decoded_status.has.revision == 7 &&
                     !decoded_status.has.failed &&
                     std::string(decoded_status.has.reason).empty(),
                 "host_audio_status round trip failed");

    status.has = {true, false, UINT32_MAX, true, ""};
    std::strcpy(status.has.reason, "mute_local_audio_failed");
    ok &= Expect(decoded_status.from_json(status.to_json()) &&
                     decoded_status.has.supported &&
                     !decoded_status.has.muted &&
                     decoded_status.has.revision == UINT32_MAX &&
                     decoded_status.has.failed &&
                     std::string(decoded_status.has.reason) == "mute_local_audio_failed",
                 "host_audio_status failed payload round trip failed");

    // Boundary truncation for ASCII and multibyte UTF-8 reason strings.
    const std::string long_ascii(200, 'A');
    ok &= Expect(decoded_status.from_json(
                     std::string(R"({"type":25,"host_audio_status":{"supported":true,"muted":false,"revision":3,"failed":true,"reason":")") +
                     long_ascii + R"("}})") &&
                     std::strlen(decoded_status.has.reason) == sizeof(decoded_status.has.reason) - 1 &&
                     std::string(decoded_status.has.reason) == std::string(127, 'A'),
                 "oversized ASCII host_audio_status reason must truncate safely to 127 bytes");

    // 43 * 3 = 129 bytes of UTF-8 '音'; truncating to <= 127 bytes must stop at 42 * 3 = 126 bytes.
    std::string long_utf8;
    for (int i = 0; i < 43; ++i) long_utf8 += "音";
    ok &= Expect(decoded_status.from_json(
                     std::string(R"({"type":25,"host_audio_status":{"supported":true,"muted":false,"revision":4,"failed":true,"reason":")") +
                     long_utf8 + R"("}})") &&
                     std::strlen(decoded_status.has.reason) == 126,
                 "oversized UTF-8 host_audio_status reason must truncate at UTF-8 character boundary");

    // Embedded NUL stops truncation cleanly without leaking bytes after NUL.
    ok &= Expect(decoded_status.from_json(
                     R"({"type":25,"host_audio_status":{"supported":false,"muted":false,"revision":5,"failed":true,"reason":"err\u0000tail"}})") &&
                     std::string(decoded_status.has.reason) == "err",
                 "embedded NUL in host_audio_status reason must terminate safely");

    // Omitted optional fields default safely.
    ok &= Expect(decoded_status.from_json(
                     R"({"type":25,"host_audio_status":{"supported":true,"muted":true}})") &&
                     decoded_status.has.supported &&
                     decoded_status.has.muted &&
                     decoded_status.has.revision == 0 &&
                     !decoded_status.has.failed &&
                     decoded_status.has.reason[0] == '\0',
                 "host_audio_status omitted optional fields should default safely");

    // Malformed / oversized / invalid host_audio_status rejected.
    const std::string huge_reason(4097, 'x');
    for (const auto& bad_status : std::vector<std::string>{
             R"({"type":25})",
             R"({"type":25,"host_audio_status":null})",
             R"({"type":25,"host_audio_status":{"supported":true}})",
             R"({"type":25,"host_audio_status":{"supported":"true","muted":false}})",
             R"({"type":25,"host_audio_status":{"supported":true,"muted":1}})",
             R"({"type":25,"host_audio_status":{"supported":true,"muted":false,"failed":"no"}})",
             R"({"type":25,"host_audio_status":{"supported":true,"muted":false,"revision":-1}})",
             R"({"type":25,"host_audio_status":{"supported":true,"muted":false,"revision":4294967296}})",
             R"({"type":25,"host_audio_status":{"supported":true,"muted":false,"reason":123}})",
             std::string(R"({"type":25,"host_audio_status":{"supported":true,"muted":false,"reason":")") +
                 huge_reason + R"("}})"}) {
      ok &= Expect(!decoded_status.from_json(bad_status),
                   "malformed host_audio_status must be rejected");
    }

    // HostInfo remote host audio mute capability & legacy default compatibility.
    auto ha_host = crossdesk::MakeHostInformation("AudioHost", {}, false);
    ok &= Expect(!ha_host.i.supports_remote_host_audio_mute &&
                     !ha_host.i.host_local_audio_muted,
                 "MakeHostInformation must zero-initialize host audio mute fields");
    const auto ha_default_json = ha_host.to_json();
    ok &= Expect(ha_default_json.find("supports_remote_host_audio_mute") == std::string::npos &&
                     ha_default_json.find("host_local_audio_muted") == std::string::npos,
                 "default HostInfo must omit false host audio mute fields");

    ha_host.i.supports_remote_host_audio_mute = true;
    ha_host.i.host_local_audio_muted = false;
    crossdesk::RemoteAction ha_decoded{};
    ok &= Expect(ha_decoded.from_json(ha_host.to_json()) &&
                     ha_decoded.i.supports_remote_host_audio_mute &&
                     !ha_decoded.i.host_local_audio_muted,
                 "HostInfo host audio capability (unmuted) round trip failed");
    crossdesk::FreeRemoteAction(ha_decoded);

    ha_host.i.host_local_audio_muted = true;
    ok &= Expect(ha_decoded.from_json(ha_host.to_json()) &&
                     ha_decoded.i.supports_remote_host_audio_mute &&
                     ha_decoded.i.host_local_audio_muted,
                 "HostInfo host audio capability (muted) round trip failed");
    crossdesk::FreeRemoteAction(ha_decoded);
    crossdesk::FreeRemoteAction(ha_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"supports_remote_host_audio_mute":false,"host_local_audio_muted":false)",
             R"(,"supports_remote_host_audio_mute":null,"host_local_audio_muted":null)",
             R"(,"supports_remote_host_audio_mute":1,"host_local_audio_muted":"true")",
             R"(,"supports_remote_host_audio_mute":[],"host_local_audio_muted":{})"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.supports_remote_host_audio_mute = true;
      legacy.i.host_local_audio_muted = true;
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.supports_remote_host_audio_mute &&
                       !legacy.i.host_local_audio_muted,
                   "missing or malformed host audio HostInfo fields must default safely to false");
      crossdesk::FreeRemoteAction(legacy);
    }
  }

  // Remote DPI and Zero-Trust remote update HostInfo capabilities + commands/statuses.
  {
    auto cap_host = crossdesk::MakeHostInformation("DpiUpdateHost", {}, false, "1.7.13-25");
    ok &= Expect(!cap_host.i.supports_remote_dpi &&
                     !cap_host.i.remote_update_supported &&
                     !cap_host.i.remote_update_silent_capable &&
                     !cap_host.i.remote_update_requires_local_auth &&
                     cap_host.i.remote_update_current_version[0] == '\0',
                 "MakeHostInformation must default DPI and remote update fields safely");
    const auto default_json = cap_host.to_json();
    ok &= Expect(default_json.find("supports_remote_dpi") == std::string::npos &&
                     default_json.find("remote_update_supported") == std::string::npos &&
                     default_json.find("remote_update_silent_capable") == std::string::npos &&
                     default_json.find("remote_update_requires_local_auth") == std::string::npos &&
                     default_json.find("remote_update_current_version") == std::string::npos,
                 "default HostInfo must omit false/empty DPI and remote update fields");

    cap_host.i.supports_remote_dpi = true;
    cap_host.i.remote_update_supported = true;
    cap_host.i.remote_update_silent_capable = true;
    cap_host.i.remote_update_requires_local_auth = false;
    std::strcpy(cap_host.i.remote_update_current_version, "1.7.13-25");
    crossdesk::RemoteAction cap_decoded{};
    ok &= Expect(cap_decoded.from_json(cap_host.to_json()) &&
                     cap_decoded.i.supports_remote_dpi &&
                     cap_decoded.i.remote_update_supported &&
                     cap_decoded.i.remote_update_silent_capable &&
                     !cap_decoded.i.remote_update_requires_local_auth &&
                     std::string(cap_decoded.i.remote_update_current_version) == "1.7.13-25",
                 "HostInfo DPI & remote update fields must survive round trip");
    crossdesk::FreeRemoteAction(cap_decoded);

    cap_host.i.remote_update_silent_capable = false;
    cap_host.i.remote_update_requires_local_auth = true;
    ok &= Expect(cap_decoded.from_json(cap_host.to_json()) &&
                     !cap_decoded.i.remote_update_silent_capable &&
                     cap_decoded.i.remote_update_requires_local_auth,
                 "HostInfo remote_update_requires_local_auth must survive round trip");
    crossdesk::FreeRemoteAction(cap_decoded);
    crossdesk::FreeRemoteAction(cap_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"supports_remote_dpi":null,"remote_update_supported":"true","remote_update_silent_capable":1,"remote_update_requires_local_auth":[],"remote_update_current_version":123)",
             R"(,"remote_update_current_version":"1.7.13\u0000bad")",
             R"(,"remote_update_current_version":"bad version with spaces")",
             R"(,"remote_update_current_version":")" + std::string(64, '1') + R"(")"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.supports_remote_dpi = true;
      legacy.i.remote_update_supported = true;
      legacy.i.remote_update_silent_capable = true;
      legacy.i.remote_update_requires_local_auth = true;
      std::strcpy(legacy.i.remote_update_current_version, "stale");
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.supports_remote_dpi &&
                       !legacy.i.remote_update_supported &&
                       !legacy.i.remote_update_silent_capable &&
                       !legacy.i.remote_update_requires_local_auth &&
                       legacy.i.remote_update_current_version[0] == '\0',
                   "missing or malformed DPI/update HostInfo fields must default safely");
      crossdesk::FreeRemoteAction(legacy);
    }

    // display_dpi_command round trip & bounds validation.
    crossdesk::RemoteAction dpi_query{};
    dpi_query.type = crossdesk::ControlType::display_dpi_command;
    dpi_query.display_dpi_cmd = {crossdesk::DisplayDpiCommandAction::query, 1,
                                 "\\\\.\\DISPLAY2|MONITOR\\DEL", 0, 11};
    crossdesk::RemoteAction dpi_decoded{};
    ok &= Expect(dpi_decoded.from_json(dpi_query.to_json()) &&
                     dpi_decoded.type == crossdesk::ControlType::display_dpi_command &&
                     dpi_decoded.display_dpi_cmd.action == crossdesk::DisplayDpiCommandAction::query &&
                     dpi_decoded.display_dpi_cmd.display_id == 1 &&
                     dpi_decoded.display_dpi_cmd.display_key == "\\\\.\\DISPLAY2|MONITOR\\DEL" &&
                     dpi_decoded.display_dpi_cmd.dpi_percent == 0 &&
                     dpi_decoded.display_dpi_cmd.request_id == 11,
                 "display_dpi_command query round trip failed");

    crossdesk::RemoteAction dpi_set{};
    dpi_set.type = crossdesk::ControlType::display_dpi_command;
    dpi_set.display_dpi_cmd = {crossdesk::DisplayDpiCommandAction::set, 0,
                               "disp0", 150, 12};
    ok &= Expect(dpi_decoded.from_json(dpi_set.to_json()) &&
                     dpi_decoded.display_dpi_cmd.action == crossdesk::DisplayDpiCommandAction::set &&
                     dpi_decoded.display_dpi_cmd.dpi_percent == 150 &&
                     dpi_decoded.display_dpi_cmd.request_id == 12,
                 "display_dpi_command set round trip failed");

    // Out-of-range DPI percent rejected on encode & decode.
    dpi_set.display_dpi_cmd.dpi_percent = 75;
    ok &= Expect(dpi_set.to_json().empty(), "DPI percent below 100 must not encode");
    dpi_set.display_dpi_cmd.dpi_percent = 350;
    ok &= Expect(dpi_set.to_json().empty(), "DPI percent above 300 must not encode");
    for (const auto& bad_dpi_cmd : std::vector<std::string>{
             R"({"type":28})",
             R"({"type":28,"display_dpi_command":{}})",
             R"({"type":28,"display_dpi_command":{"action":"unknown","display_id":0}})",
             R"({"type":28,"display_dpi_command":{"action":"set","display_id":0}})",
             R"({"type":28,"display_dpi_command":{"action":"set","display_id":0,"dpi_percent":50}})",
             R"({"type":28,"display_dpi_command":{"action":"set","display_id":0,"dpi_percent":400}})",
             R"({"type":28,"display_dpi_command":{"action":"query","display_id":-1}})",
             R"({"type":28,"display_dpi_command":{"action":"query","display_id":32}})",
             R"({"type":28,"display_dpi_command":{"action":"query","display_id":0,"request_id":-1}})"}) {
      ok &= Expect(!dpi_decoded.from_json(bad_dpi_cmd),
                   "malformed display_dpi_command must be rejected");
    }

    // display_dpi_status round trip & validation.
    crossdesk::RemoteAction dpi_st{};
    dpi_st.type = crossdesk::ControlType::display_dpi_status;
    dpi_st.display_dpi_st = {0, "disp0", true, 150, 125, {100, 125, 150, 175, 200},
                             12, true, false, ""};
    ok &= Expect(dpi_decoded.from_json(dpi_st.to_json()) &&
                     dpi_decoded.type == crossdesk::ControlType::display_dpi_status &&
                     dpi_decoded.display_dpi_st.display_id == 0 &&
                     dpi_decoded.display_dpi_st.display_key == "disp0" &&
                     dpi_decoded.display_dpi_st.supported &&
                     dpi_decoded.display_dpi_st.current_dpi_percent == 150 &&
                     dpi_decoded.display_dpi_st.recommended_dpi_percent == 125 &&
                     dpi_decoded.display_dpi_st.supported_dpi_scales ==
                         (std::vector<int>{100, 125, 150, 175, 200}) &&
                     dpi_decoded.display_dpi_st.request_id == 12 &&
                     dpi_decoded.display_dpi_st.accepted &&
                     !dpi_decoded.display_dpi_st.failed,
                 "display_dpi_status round trip failed");

    for (const auto& bad_dpi_st : std::vector<std::string>{
             R"({"type":29})",
             R"({"type":29,"display_dpi_status":{}})",
             R"({"type":29,"display_dpi_status":{"supported":"yes"}})",
             R"({"type":29,"display_dpi_status":{"supported":true,"supported_dpi_scales":[50]}})",
             R"({"type":29,"display_dpi_status":{"supported":true,"supported_dpi_scales":[350]}})",
             R"({"type":29,"display_dpi_status":{"supported":true,"current_dpi_percent":50}})",
             R"({"type":29,"display_dpi_status":{"supported":true,"display_id":32}})"}) {
      ok &= Expect(!dpi_decoded.from_json(bad_dpi_st),
                   "malformed display_dpi_status must be rejected");
    }

    // Zero-Trust remote_update_command round trip & URL/path injection rejection.
    crossdesk::RemoteAction ru_cmd{};
    ru_cmd.type = crossdesk::ControlType::remote_update_command;
    ru_cmd.remote_update_cmd = {crossdesk::RemoteUpdateAction::check_only, 21};
    crossdesk::RemoteAction ru_decoded{};
    ok &= Expect(ru_decoded.from_json(ru_cmd.to_json()) &&
                     ru_decoded.type == crossdesk::ControlType::remote_update_command &&
                     ru_decoded.remote_update_cmd.action == crossdesk::RemoteUpdateAction::check_only &&
                     ru_decoded.remote_update_cmd.request_id == 21,
                 "remote_update_command check_only round trip failed");

    ru_cmd.remote_update_cmd = {crossdesk::RemoteUpdateAction::start_upgrade, 22};
    const auto ru_start_json = ru_cmd.to_json();
    ok &= Expect(ru_start_json.find("url") == std::string::npos &&
                     ru_decoded.from_json(ru_start_json) &&
                     ru_decoded.remote_update_cmd.action == crossdesk::RemoteUpdateAction::start_upgrade &&
                     ru_decoded.remote_update_cmd.request_id == 22,
                 "remote_update_command start_upgrade round trip failed");

    for (const auto& hostile_cmd : std::vector<std::string>{
             R"({"type":30})",
             R"({"type":30,"remote_update_command":{}})",
             R"({"type":30,"remote_update_command":{"action":"download_custom"}})",
             R"({"type":30,"remote_update_command":{"action":"start_upgrade","url":"https://evil.example/a.exe"}})",
             R"({"type":30,"remote_update_command":{"action":"start_upgrade","download_url":"https://evil.example/a.exe"}})",
             R"({"type":30,"remote_update_command":{"action":"start_upgrade","package_path":"C:\\evil.exe"}})",
             R"({"type":30,"remote_update_command":{"action":"start_upgrade","command":"calc.exe"}})",
             R"({"type":30,"remote_update_command":{"action":"start_upgrade","request_id":-1}})"}) {
      ok &= Expect(!ru_decoded.from_json(hostile_cmd),
                   "Zero-Trust remote_update_command must reject URL/path/malformed payloads");
    }

    // remote_update_status round trip across all stages + bounds protection.
    for (const auto stage : {crossdesk::RemoteUpdateStage::idle,
                             crossdesk::RemoteUpdateStage::checking,
                             crossdesk::RemoteUpdateStage::up_to_date,
                             crossdesk::RemoteUpdateStage::available,
                             crossdesk::RemoteUpdateStage::downloading,
                             crossdesk::RemoteUpdateStage::verifying,
                             crossdesk::RemoteUpdateStage::ready_for_auth,
                             crossdesk::RemoteUpdateStage::installing,
                             crossdesk::RemoteUpdateStage::restarting,
                             crossdesk::RemoteUpdateStage::failed}) {
      crossdesk::RemoteAction ru_st{};
      ru_st.type = crossdesk::ControlType::remote_update_status;
      ru_st.remote_update_st = {stage, 30, "1.7.13-26", 68, 30, true, false, "ok"};
      ok &= Expect(ru_decoded.from_json(ru_st.to_json()) &&
                       ru_decoded.type == crossdesk::ControlType::remote_update_status &&
                       ru_decoded.remote_update_st.stage == stage &&
                       ru_decoded.remote_update_st.request_id == 30 &&
                       ru_decoded.remote_update_st.latest_version == "1.7.13-26" &&
                       ru_decoded.remote_update_st.download_percent == 68 &&
                       ru_decoded.remote_update_st.estimated_restart_seconds == 30 &&
                       ru_decoded.remote_update_st.silent_capable &&
                       !ru_decoded.remote_update_st.requires_local_auth &&
                       ru_decoded.remote_update_st.reason == "ok",
                   "remote_update_status stage round trip failed");
    }

    for (const auto& bad_ru_st : std::vector<std::string>{
             R"({"type":31})",
             R"({"type":31,"remote_update_status":{}})",
             R"({"type":31,"remote_update_status":{"stage":"bogus"}})",
             R"({"type":31,"remote_update_status":{"stage":99}})",
             R"({"type":31,"remote_update_status":{"stage":"downloading","download_percent":101}})",
             R"({"type":31,"remote_update_status":{"stage":"downloading","download_percent":-1}})",
             R"({"type":31,"remote_update_status":{"stage":"restarting","estimated_restart_seconds":999}})",
             R"({"type":31,"remote_update_status":{"stage":"checking","latest_version":"bad ver"}})"}) {
      ok &= Expect(!ru_decoded.from_json(bad_ru_st),
                   "malformed remote_update_status must be rejected");
    }
  }

  // Physical gamepad passthrough protocol (HostInfo + ControlType 32/33/34).
  {
    ok &= Expect(crossdesk::kMaxGamepadSlots == 4 &&
                     crossdesk::kGamepadActiveSlotsMask == 0x0Fu &&
                     crossdesk::kMaxGamepadRumbleDurationMs == 5000 &&
                     crossdesk::GamepadButton::kDpadUp == 0x0001u &&
                     crossdesk::GamepadButton::kDpadDown == 0x0002u &&
                     crossdesk::GamepadButton::kDpadLeft == 0x0004u &&
                     crossdesk::GamepadButton::kDpadRight == 0x0008u &&
                     crossdesk::GamepadButton::kStart == 0x0010u &&
                     crossdesk::GamepadButton::kBack == 0x0020u &&
                     crossdesk::GamepadButton::kLeftThumb == 0x0040u &&
                     crossdesk::GamepadButton::kRightThumb == 0x0080u &&
                     crossdesk::GamepadButton::kLeftShoulder == 0x0100u &&
                     crossdesk::GamepadButton::kRightShoulder == 0x0200u &&
                     crossdesk::GamepadButton::kGuide == 0x0400u &&
                     crossdesk::GamepadButton::kA == 0x1000u &&
                     crossdesk::GamepadButton::kB == 0x2000u &&
                     crossdesk::GamepadButton::kX == 0x4000u &&
                     crossdesk::GamepadButton::kY == 0x8000u &&
                     crossdesk::GamepadButton::kKnownMask == 0xF7FFu,
                 "gamepad XInput button bitmasks or constants changed");

    ok &= Expect(crossdesk::InvertGamepadAxis(INT16_MIN) == INT16_MAX &&
                     crossdesk::InvertGamepadAxis(INT16_MAX) == -32767 &&
                     crossdesk::InvertGamepadAxis(0) == 0 &&
                     crossdesk::InvertGamepadAxis(-1234) == 1234 &&
                     crossdesk::FloatToGamepadAxis(1.0f) == 32767 &&
                     crossdesk::FloatToGamepadAxis(-1.0f) == -32768 &&
                     crossdesk::FloatToGamepadAxis(0.0f) == 0 &&
                     crossdesk::FloatToGamepadAxis(std::numeric_limits<float>::quiet_NaN()) == 0 &&
                     crossdesk::FloatToGamepadTrigger(0.0f) == 0 &&
                     crossdesk::FloatToGamepadTrigger(-0.5f) == 0 &&
                     crossdesk::FloatToGamepadTrigger(1.0f) == 255 &&
                     crossdesk::FloatToGamepadTrigger(2.0f) == 255 &&
                     crossdesk::IsNewerGamepadSequence(2, 1) &&
                     !crossdesk::IsNewerGamepadSequence(1, 1) &&
                     !crossdesk::IsNewerGamepadSequence(1, 2) &&
                     crossdesk::IsNewerGamepadSequence(0, UINT32_MAX) &&
                     !crossdesk::IsNewerGamepadSequence(UINT32_MAX, 0),
                 "gamepad wire helper utilities failed");

    // HostInfo optional gamepad capabilities: default omission, round trip, and legacy safety.
    auto gp_host = crossdesk::MakeHostInformation("GamepadHost", {}, false, "1.7.13-26");
    ok &= Expect(!gp_host.i.supports_gamepad &&
                     gp_host.i.gamepad_max_slots == 0 &&
                     gp_host.i.gamepad_driver_status[0] == '\0',
                 "MakeHostInformation must default gamepad fields safely");
    const auto gp_default_json = gp_host.to_json();
    ok &= Expect(gp_default_json.find("supports_gamepad") == std::string::npos &&
                     gp_default_json.find("gamepad_max_slots") == std::string::npos &&
                     gp_default_json.find("gamepad_driver_status") == std::string::npos,
                 "default HostInfo must omit false/zero/empty gamepad fields");

    gp_host.i.supports_gamepad = true;
    gp_host.i.gamepad_max_slots = 4;
    std::strcpy(gp_host.i.gamepad_driver_status, crossdesk::kGamepadDriverStatusReady);
    crossdesk::RemoteAction gp_host_decoded{};
    ok &= Expect(gp_host_decoded.from_json(gp_host.to_json()) &&
                     gp_host_decoded.i.supports_gamepad &&
                     gp_host_decoded.i.gamepad_max_slots == 4 &&
                     std::string(gp_host_decoded.i.gamepad_driver_status) == "ready",
                 "HostInfo gamepad ready capability round trip failed");
    crossdesk::FreeRemoteAction(gp_host_decoded);

    gp_host.i.supports_gamepad = false;
    gp_host.i.gamepad_max_slots = 0;
    std::strcpy(gp_host.i.gamepad_driver_status, crossdesk::kGamepadDriverStatusMissing);
    ok &= Expect(gp_host_decoded.from_json(gp_host.to_json()) &&
                     !gp_host_decoded.i.supports_gamepad &&
                     gp_host_decoded.i.gamepad_max_slots == 0 &&
                     std::string(gp_host_decoded.i.gamepad_driver_status) == "driver_missing",
                 "HostInfo gamepad driver_missing status round trip failed");
    crossdesk::FreeRemoteAction(gp_host_decoded);
    crossdesk::FreeRemoteAction(gp_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"supports_gamepad":null,"gamepad_max_slots":"4","gamepad_driver_status":123)",
             R"(,"supports_gamepad":1,"gamepad_max_slots":-1,"gamepad_driver_status":"bad status!")",
             R"(,"gamepad_max_slots":5,"gamepad_driver_status":"ready\u0000evil")",
             R"(,"gamepad_max_slots":9999999999999999999,"gamepad_driver_status":")" +
                 std::string(40, 'a') + R"(")",
             R"(,"gamepad_max_slots":true,"gamepad_driver_status":[])"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.supports_gamepad = true;
      legacy.i.gamepad_max_slots = 4;
      std::strcpy(legacy.i.gamepad_driver_status, "stale");
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.supports_gamepad &&
                       legacy.i.gamepad_max_slots == 0 &&
                       legacy.i.gamepad_driver_status[0] == '\0',
                   "missing or malformed HostInfo gamepad fields must default safely");
      crossdesk::FreeRemoteAction(legacy);
    }

    // ControlType::gamepad_state (32) round trip & strict bounds validation.
    crossdesk::RemoteAction gp_state{};
    gp_state.type = crossdesk::ControlType::gamepad_state;
    gp_state.gamepad = {
        3,
        true,
        UINT32_MAX,
        crossdesk::GamepadButton::kA | crossdesk::GamepadButton::kGuide |
            crossdesk::GamepadButton::kLeftShoulder |
            crossdesk::GamepadButton::kDpadUp,
        INT16_MIN,
        INT16_MAX,
        -12345,
        23456,
        128,
        255};
    crossdesk::RemoteAction gp_decoded{};
    ok &= Expect(gp_decoded.from_json(gp_state.to_json()) &&
                     gp_decoded.type == crossdesk::ControlType::gamepad_state &&
                     gp_decoded.gamepad == gp_state.gamepad,
                 "gamepad_state full payload round trip failed");

    gp_state.gamepad = crossdesk::MakeNeutralGamepadState(0, false, 77);
    ok &= Expect(gp_decoded.from_json(gp_state.to_json()) &&
                     gp_decoded.gamepad == gp_state.gamepad &&
                     !gp_decoded.gamepad.connected &&
                     gp_decoded.gamepad.buttons == 0,
                 "gamepad_state neutral disconnect frame round trip failed");

    // Omitted optional numeric fields default cleanly to zero.
    ok &= Expect(gp_decoded.from_json(
                     R"({"type":32,"gamepad_state":{"slot":1,"connected":true}})") &&
                     gp_decoded.gamepad == crossdesk::MakeNeutralGamepadState(1, true, 0),
                 "gamepad_state minimal payload should default axes/buttons to zero");

    // Out-of-bounds slot rejected on encode.
    gp_state.gamepad.slot = crossdesk::kMaxGamepadSlots;
    ok &= Expect(gp_state.to_json().empty(),
                 "gamepad_state with slot >= 4 must not encode");

    for (const auto& bad_state : std::vector<std::string>{
             R"({"type":32})",
             R"({"type":32,"gamepad_state":null})",
             R"({"type":32,"gamepad_state":{"slot":0}})",
             R"({"type":32,"gamepad_state":{"connected":true}})",
             R"({"type":32,"gamepad_state":{"slot":-1,"connected":true}})",
             R"({"type":32,"gamepad_state":{"slot":4,"connected":true}})",
             R"({"type":32,"gamepad_state":{"slot":"0","connected":true}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":1}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"sequence":-1}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"sequence":4294967296}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"buttons":-1}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"buttons":4294967296}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"left_x":-32769}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"left_x":32768}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"left_y":1.5}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"right_x":"0"}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"right_y":true}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"left_trigger":-1}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"left_trigger":256}})",
             R"({"type":32,"gamepad_state":{"slot":0,"connected":true,"right_trigger":300}})"}) {
      ok &= Expect(!gp_decoded.from_json(bad_state),
                   "malformed or out-of-bounds gamepad_state must be rejected");
    }

    // ControlType::gamepad_rumble (33) round trip, duration clamping, & bounds validation.
    crossdesk::RemoteAction gp_rumble{};
    gp_rumble.type = crossdesk::ControlType::gamepad_rumble;
    gp_rumble.rumble = {2, 240, 120, 750};
    ok &= Expect(gp_decoded.from_json(gp_rumble.to_json()) &&
                     gp_decoded.type == crossdesk::ControlType::gamepad_rumble &&
                     gp_decoded.rumble == gp_rumble.rumble &&
                     !crossdesk::IsGamepadRumbleStop(gp_decoded.rumble),
                 "gamepad_rumble round trip failed");

    // Duration > 5000ms must clamp safely to 5000ms on both encode and decode.
    gp_rumble.rumble = {0, 255, 255, 12000};
    ok &= Expect(gp_decoded.from_json(gp_rumble.to_json()) &&
                     gp_decoded.rumble.duration_ms ==
                         crossdesk::kMaxGamepadRumbleDurationMs,
                 "gamepad_rumble encode must clamp duration_ms to 5000ms");
    ok &= Expect(gp_decoded.from_json(
                     R"({"type":33,"gamepad_rumble":{"slot":1,"large_motor":100,"small_motor":50,"duration_ms":60000}})") &&
                     gp_decoded.rumble.duration_ms ==
                         crossdesk::kMaxGamepadRumbleDurationMs,
                 "gamepad_rumble decode must clamp uint16 duration_ms to 5000ms");

    gp_rumble.rumble = {0, 0, 0, 0};
    ok &= Expect(gp_decoded.from_json(gp_rumble.to_json()) &&
                     crossdesk::IsGamepadRumbleStop(gp_decoded.rumble),
                 "gamepad_rumble zero stop frame round trip failed");

    gp_rumble.rumble.slot = 4;
    ok &= Expect(gp_rumble.to_json().empty(),
                 "gamepad_rumble with slot >= 4 must not encode");

    for (const auto& bad_rumble : std::vector<std::string>{
             R"({"type":33})",
             R"({"type":33,"gamepad_rumble":null})",
             R"({"type":33,"gamepad_rumble":{"slot":0,"large_motor":10}})",
             R"({"type":33,"gamepad_rumble":{"slot":-1,"large_motor":10,"small_motor":10,"duration_ms":100}})",
             R"({"type":33,"gamepad_rumble":{"slot":4,"large_motor":10,"small_motor":10,"duration_ms":100}})",
             R"({"type":33,"gamepad_rumble":{"slot":0,"large_motor":-1,"small_motor":10,"duration_ms":100}})",
             R"({"type":33,"gamepad_rumble":{"slot":0,"large_motor":256,"small_motor":10,"duration_ms":100}})",
             R"({"type":33,"gamepad_rumble":{"slot":0,"large_motor":10,"small_motor":256,"duration_ms":100}})",
             R"({"type":33,"gamepad_rumble":{"slot":0,"large_motor":10,"small_motor":10,"duration_ms":-1}})",
             R"({"type":33,"gamepad_rumble":{"slot":0,"large_motor":10,"small_motor":10,"duration_ms":65536}})",
             R"({"type":33,"gamepad_rumble":{"slot":0,"large_motor":"10","small_motor":10,"duration_ms":100}})"}) {
      ok &= Expect(!gp_decoded.from_json(bad_rumble),
                   "malformed or out-of-bounds gamepad_rumble must be rejected");
    }

    // ControlType::gamepad_host_status (34) round trip, UTF-8 truncation, & validation.
    crossdesk::RemoteAction gp_status{};
    gp_status.type = crossdesk::ControlType::gamepad_host_status;
    gp_status.gamepad_status = {true, crossdesk::kGamepadDriverStatusReady, 0x05u, "ok"};
    ok &= Expect(gp_decoded.from_json(gp_status.to_json()) &&
                     gp_decoded.type == crossdesk::ControlType::gamepad_host_status &&
                     gp_decoded.gamepad_status == gp_status.gamepad_status,
                 "gamepad_host_status round trip failed");

    for (const char* drv : {crossdesk::kGamepadDriverStatusReady,
                            crossdesk::kGamepadDriverStatusMissing,
                            crossdesk::kGamepadDriverStatusPermissionDenied,
                            crossdesk::kGamepadDriverStatusUnsupported}) {
      gp_status.gamepad_status = {drv == std::string("ready"), drv, 0, ""};
      ok &= Expect(crossdesk::IsKnownGamepadDriverStatus(drv) &&
                       gp_decoded.from_json(gp_status.to_json()) &&
                       gp_decoded.gamepad_status.driver_status == drv,
                   "canonical gamepad driver_status round trip failed");
    }

    // Oversized UTF-8 reason truncates cleanly on character boundary (<= 127 bytes).
    std::string long_gp_reason;
    for (int i = 0; i < 45; ++i) long_gp_reason += "柄";  // 135 bytes
    ok &= Expect(gp_decoded.from_json(
                     std::string(R"({"type":34,"gamepad_host_status":{"supported":false,"driver_status":"driver_missing","active_slots":0,"reason":")") +
                     long_gp_reason + R"("}})") &&
                     gp_decoded.gamepad_status.reason.size() == 126,
                 "oversized UTF-8 gamepad_host_status reason must truncate on UTF-8 boundary");

    gp_status.gamepad_status = {true, "ready", 0x10u, ""};
    ok &= Expect(gp_status.to_json().empty(),
                 "gamepad_host_status with active_slots > 0x0F must not encode");
    gp_status.gamepad_status = {false, "INVALID SPACE", 0, ""};
    ok &= Expect(gp_status.to_json().empty(),
                 "gamepad_host_status with invalid driver_status must not encode");

    for (const auto& bad_status : std::vector<std::string>{
             R"({"type":34})",
             R"({"type":34,"gamepad_host_status":null})",
             R"({"type":34,"gamepad_host_status":{}})",
             R"({"type":34,"gamepad_host_status":{"supported":"true"}})",
             R"({"type":34,"gamepad_host_status":{"supported":true,"active_slots":-1}})",
             R"({"type":34,"gamepad_host_status":{"supported":true,"active_slots":16}})",
             R"({"type":34,"gamepad_host_status":{"supported":true,"driver_status":123}})",
             R"({"type":34,"gamepad_host_status":{"supported":false,"driver_status":"Bad Status!"}})",
             R"({"type":34,"gamepad_host_status":{"supported":false,"driver_status":")" +
                 std::string(32, 'a') + R"("}})",
             R"({"type":34,"gamepad_host_status":{"supported":false,"reason":123}})",
             R"({"type":34,"gamepad_host_status":{"supported":false,"reason":")" +
                 std::string(4097, 'x') + R"("}})"}) {
      ok &= Expect(!gp_decoded.from_json(bad_status),
                   "malformed or out-of-bounds gamepad_host_status must be rejected");
    }
  }

  // Multi-RemoteApp stream IDs, HostInfo capabilities, remote_app_slot routing,
  // and ResizeWindow / multi-slot protocol extensions.
  {
    ok &= Expect(crossdesk::kMaxRemoteAppSlots == 4 &&
                     crossdesk::MakeRemoteAppStreamId(0) == "Display1" &&
                     crossdesk::MakeRemoteAppStreamId(1) == "RemoteApp2" &&
                     crossdesk::MakeRemoteAppStreamId(2) == "RemoteApp3" &&
                     crossdesk::MakeRemoteAppStreamId(3) == "RemoteApp4" &&
                     crossdesk::MakeRemoteAppStreamId(-1).empty() &&
                     crossdesk::MakeRemoteAppStreamId(4).empty(),
                 "MakeRemoteAppStreamId slot mapping mismatch");

    int parsed_slot = -1;
    ok &= Expect(crossdesk::ParseRemoteAppStreamSlot("RemoteApp2", &parsed_slot) &&
                     parsed_slot == 1 &&
                     crossdesk::ParseRemoteAppStreamSlot("RemoteApp3", &parsed_slot) &&
                     parsed_slot == 2 &&
                     crossdesk::ParseRemoteAppStreamSlot("RemoteApp4", &parsed_slot) &&
                     parsed_slot == 3 &&
                     crossdesk::IsRemoteAppSecondaryStreamId("RemoteApp4") &&
                     crossdesk::IsRemoteAppStreamPrefix("RemoteApp2") &&
                     !crossdesk::IsRemoteAppStreamPrefix("Display1"),
                 "ParseRemoteAppStreamSlot failed on valid secondary streams");

    for (const char* bad_stream :
         {"", "Display1", "Display2", "RemoteApp", "RemoteApp0", "RemoteApp1",
          "RemoteApp02", "RemoteApp5", "RemoteApp-1", "RemoteApp2x", "RemoteApp999999999999"}) {
      parsed_slot = 99;
      ok &= Expect(!crossdesk::ParseRemoteAppStreamSlot(bad_stream, &parsed_slot) &&
                       parsed_slot == 99 &&
                       !crossdesk::IsRemoteAppSecondaryStreamId(bad_stream),
                   "ParseRemoteAppStreamSlot must reject invalid or primary stream IDs");
    }

    // HostInfo multi-RemoteApp and resize capability fields.
    auto multi_host = crossdesk::MakeHostInformation("MultiAppHost", {}, false);
    ok &= Expect(!multi_host.i.supports_multi_remote_app &&
                     multi_host.i.remote_app_max_slots == 0 &&
                     !multi_host.i.supports_remote_app_resize,
                 "MakeHostInformation must default multi-RemoteApp fields to false/0");
    const auto default_host_json = multi_host.to_json();
    ok &= Expect(default_host_json.find("supports_multi_remote_app") == std::string::npos &&
                     default_host_json.find("remote_app_max_slots") == std::string::npos &&
                     default_host_json.find("supports_remote_app_resize") == std::string::npos,
                 "default HostInfo must omit optional multi-RemoteApp fields");

    multi_host.i.supports_remote_app = true;
    multi_host.i.remote_app_version = crossdesk::kRemoteAppProtocolVersion;
    multi_host.i.supports_multi_remote_app = true;
    multi_host.i.remote_app_max_slots = crossdesk::kMaxRemoteAppSlots;
    multi_host.i.supports_remote_app_resize = true;
    crossdesk::RemoteAction decoded_host{};
    ok &= Expect(decoded_host.from_json(multi_host.to_json()) &&
                     decoded_host.i.supports_multi_remote_app &&
                     decoded_host.i.remote_app_max_slots == 4 &&
                     decoded_host.i.supports_remote_app_resize,
                 "HostInfo multi-RemoteApp and resize capabilities must round trip");
    crossdesk::FreeRemoteAction(decoded_host);
    crossdesk::FreeRemoteAction(multi_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"supports_multi_remote_app":null,"remote_app_max_slots":"4","supports_remote_app_resize":1)",
             R"(,"supports_multi_remote_app":"true","remote_app_max_slots":-1,"supports_remote_app_resize":[])",
             R"(,"remote_app_max_slots":0,"supports_remote_app_resize":false)",
             R"(,"remote_app_max_slots":17)",
             R"(,"remote_app_max_slots":9999999999999999999)",
             R"(,"remote_app_max_slots":true)"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.supports_multi_remote_app = true;
      legacy.i.remote_app_max_slots = 4;
      legacy.i.supports_remote_app_resize = true;
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.supports_multi_remote_app &&
                       legacy.i.remote_app_max_slots == 0 &&
                       !legacy.i.supports_remote_app_resize,
                   "missing or malformed multi-RemoteApp HostInfo fields must default safely");
      crossdesk::FreeRemoteAction(legacy);
    }

    // RemoteAction::remote_app_slot on mouse and cursor_state without polluting mouse_display.
    crossdesk::RemoteAction ra_mouse{};
    ra_mouse.type = crossdesk::ControlType::mouse;
    ra_mouse.m = {0.4f, 0.6f, 0, crossdesk::MouseFlag::left_down, false, 0.0f, 0.0f, 0};
    const auto legacy_mouse_json = ra_mouse.to_json();
    ok &= Expect(legacy_mouse_json.find("remote_app_slot") == std::string::npos &&
                     legacy_mouse_json.find("\"display\"") == std::string::npos,
                 "default mouse JSON must omit remote_app_slot and display");

    ra_mouse.remote_app_slot = 2;
    const auto slot_mouse_json = ra_mouse.to_json();
    crossdesk::RemoteAction parsed_ra_mouse{};
    ok &= Expect(slot_mouse_json.find("\"remote_app_slot\":2") != std::string::npos &&
                     slot_mouse_json.find("\"display\"") == std::string::npos &&
                     parsed_ra_mouse.from_json(slot_mouse_json) &&
                     parsed_ra_mouse.remote_app_slot == 2 &&
                     parsed_ra_mouse.mouse_display == -1,
                 "mouse remote_app_slot must round trip without polluting mouse_display");

    // Reusing the same RemoteAction object for a legacy mouse packet must reset remote_app_slot to -1.
    ok &= Expect(parsed_ra_mouse.from_json(legacy_mouse_json) &&
                     parsed_ra_mouse.remote_app_slot == -1 &&
                     parsed_ra_mouse.mouse_display == -1,
                 "legacy mouse decode must reset remote_app_slot to -1");

    ra_mouse.remote_app_slot = 16;
    ok &= Expect(ra_mouse.to_json().empty(), "mouse remote_app_slot > 15 must not encode");
    ra_mouse.remote_app_slot = 1;
    ra_mouse.m.relative = true;
    ok &= Expect(ra_mouse.to_json().empty(), "relative mouse with remote_app_slot must not encode");

    for (const auto& bad_mouse : std::vector<std::string>{
             R"({"type":0,"mouse":{"x":0.5,"y":0.5,"s":0,"flag":0,"remote_app_slot":-1}})",
             R"({"type":0,"mouse":{"x":0.5,"y":0.5,"s":0,"flag":0,"remote_app_slot":16}})",
             R"({"type":0,"mouse":{"x":0.5,"y":0.5,"s":0,"flag":0,"remote_app_slot":"1"}})",
             R"({"type":0,"mouse":{"x":0.5,"y":0.5,"s":0,"flag":0,"relative":true,"remote_app_slot":0}})"}) {
      ok &= Expect(!parsed_ra_mouse.from_json(bad_mouse),
                   "malformed mouse remote_app_slot must be rejected");
    }

    crossdesk::RemoteAction ra_cursor{};
    ra_cursor.type = crossdesk::ControlType::cursor_state;
    ra_cursor.cs = {7, true, crossdesk::RemoteCursorShape::pointer,
                    true, 0.3f, 0.7f, 0.0f, 0.0f, 0, true,
                    crossdesk::CursorRenderMode::separate,
                    crossdesk::CursorHiddenReason::unspecified, 0};
    ok &= Expect(ra_cursor.to_json().find("remote_app_slot") == std::string::npos,
                 "default cursor_state must omit remote_app_slot");
    ra_cursor.remote_app_slot = 3;
    const auto slot_cursor_json = ra_cursor.to_json();
    crossdesk::RemoteAction parsed_ra_cursor{};
    ok &= Expect(slot_cursor_json.find("\"remote_app_slot\":3") != std::string::npos &&
                     parsed_ra_cursor.from_json(slot_cursor_json) &&
                     parsed_ra_cursor.remote_app_slot == 3,
                 "cursor_state remote_app_slot must round trip");
    ok &= Expect(parsed_ra_cursor.from_json(
                     R"({"type":8,"cursor_state":{"seq":8,"visible":true,"shape":0}})") &&
                     parsed_ra_cursor.remote_app_slot == -1,
                 "legacy cursor_state without remote_app_slot must default to -1");
    ra_cursor.remote_app_slot = 16;
    ok &= Expect(ra_cursor.to_json().empty(), "cursor_state remote_app_slot > 15 must not encode");
    ok &= Expect(!parsed_ra_cursor.from_json(
                     R"({"type":8,"cursor_state":{"seq":9,"visible":true,"shape":0,"remote_app_slot":-1}})") &&
                     !parsed_ra_cursor.from_json(
                     R"({"type":8,"cursor_state":{"seq":9,"visible":true,"shape":0,"remote_app_slot":16}})"),
                 "out-of-bounds cursor_state remote_app_slot must be rejected");

    // RemoteAppProtocol: ResizeWindow, multi-slot Select/Focus/Exit(all), and bounds rejection.
    crossdesk::RemoteAppMessage ra_decoded{};
    const auto resize_req = crossdesk::MakeResizeWindowRequest(0xABCD1234ULL, 1024, 768, 88, 2);
    const auto resize_wire = crossdesk::EncodeRemoteAppMessage(resize_req);
    ok &= Expect(!resize_wire.empty() &&
                     resize_wire.find("\"action\":\"resize_window\"") != std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(resize_wire, &ra_decoded) &&
                     ra_decoded == resize_req &&
                     ra_decoded.slot == 2 &&
                     ra_decoded.window_id == 0xABCD1234ULL &&
                     ra_decoded.width == 1024 &&
                     ra_decoded.height == 768,
                 "resize_window round trip failed");

    const auto exit_slot_req = crossdesk::MakeExitRemoteAppRequest(89, 1, false);
    const auto exit_slot_wire = crossdesk::EncodeRemoteAppMessage(exit_slot_req);
    ok &= Expect(exit_slot_wire.find("\"all\"") == std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(exit_slot_wire, &ra_decoded) &&
                     ra_decoded == exit_slot_req &&
                     ra_decoded.slot == 1 && !ra_decoded.exit_all,
                 "single-slot exit_remote_app must omit all flag and round trip");

    const auto exit_all_req = crossdesk::MakeExitRemoteAppRequest(90, 0, true);
    const auto exit_all_wire = crossdesk::EncodeRemoteAppMessage(exit_all_req);
    ok &= Expect(exit_all_wire.find("\"all\":true") != std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(exit_all_wire, &ra_decoded) &&
                     ra_decoded == exit_all_req && ra_decoded.exit_all,
                 "exit_remote_app with exit_all=true must round trip");

    // Multi-slot focus/select/state round trips (slots 1..3).
    for (int slot = 0; slot < crossdesk::kMaxRemoteAppSlots; ++slot) {
      const auto sel = crossdesk::MakeSelectWindowRequest(1000u + static_cast<uint64_t>(slot), 100u + static_cast<uint32_t>(slot), slot);
      const auto foc = crossdesk::MakeFocusWindowRequest(1000u + static_cast<uint64_t>(slot), 200u + static_cast<uint32_t>(slot), slot);
      crossdesk::RemoteAppState st{};
      st.active = true;
      st.slot = slot;
      st.window_id = 1000u + static_cast<uint64_t>(slot);
      st.title = "App Slot " + std::to_string(slot);
      st.width = 800;
      st.height = 600;
      const auto evt = crossdesk::MakeWindowStateEvent(st, 300u + static_cast<uint32_t>(slot));
      for (const auto& m : {sel, foc, evt}) {
        const auto w = crossdesk::EncodeRemoteAppMessage(m);
        ok &= Expect(!w.empty() &&
                         crossdesk::DecodeRemoteAppMessage(w, &ra_decoded) &&
                         ra_decoded == m && ra_decoded.slot == slot,
                     "multi-slot RemoteApp message round trip failed");
      }
    }

    // Invalid ResizeWindow payloads rejected on encode and decode.
    ok &= Expect(crossdesk::EncodeRemoteAppMessage(
                     crossdesk::MakeResizeWindowRequest(0, 800, 600, 1, 0)).empty() &&
                 crossdesk::EncodeRemoteAppMessage(
                     crossdesk::MakeResizeWindowRequest(1, 50, 600, 1, 0)).empty() &&
                 crossdesk::EncodeRemoteAppMessage(
                     crossdesk::MakeResizeWindowRequest(1, 800, 40, 1, 0)).empty() &&
                 crossdesk::EncodeRemoteAppMessage(
                     crossdesk::MakeResizeWindowRequest(1, 20000, 600, 1, 0)).empty() &&
                 crossdesk::EncodeRemoteAppMessage(
                     crossdesk::MakeResizeWindowRequest(1, 800, 600, 1, 16)).empty(),
                 "invalid resize_window messages must not encode");

    for (const auto& bad_resize : std::vector<std::string>{
             R"({"type":"remote_app","version":1,"action":"resize_window","slot":0,"window_id":1})",
             R"({"type":"remote_app","version":1,"action":"resize_window","slot":0,"window_id":0,"width":800,"height":600})",
             R"({"type":"remote_app","version":1,"action":"resize_window","slot":0,"window_id":1,"width":119,"height":600})",
             R"({"type":"remote_app","version":1,"action":"resize_window","slot":0,"window_id":1,"width":800,"height":79})",
             R"({"type":"remote_app","version":1,"action":"resize_window","slot":0,"window_id":1,"width":16385,"height":600})",
             R"({"type":"remote_app","version":1,"action":"resize_window","slot":0,"window_id":1,"width":"800","height":600})",
             R"({"type":"remote_app","version":1,"action":"exit_remote_app","slot":0,"all":"true"})"}) {
      ok &= Expect(!crossdesk::DecodeRemoteAppMessage(bad_resize, &ra_decoded),
                   "malformed resize_window or exit_remote_app must be rejected");
    }
  }

  // HDR 10-bit HostInfo capability fields and VideoSettings extensions:
  // default omission, full round-trip, UTF-8 truncation, and legacy/malformed safety.
  {
    auto hdr_host = crossdesk::MakeHostInformation("HdrHost", {}, false);
    ok &= Expect(!hdr_host.i.supports_hdr10_encode &&
                     !hdr_host.i.supports_hdr10_decode &&
                     !hdr_host.i.host_display_hdr_active,
                 "MakeHostInformation must default HDR10 fields to false");
    const auto default_hdr_json = hdr_host.to_json();
    ok &= Expect(default_hdr_json.find("supports_hdr10_encode") == std::string::npos &&
                     default_hdr_json.find("supports_hdr10_decode") == std::string::npos &&
                     default_hdr_json.find("host_display_hdr_active") == std::string::npos,
                 "default HostInfo must omit false HDR10 fields");

    hdr_host.i.supports_hdr10_encode = true;
    hdr_host.i.supports_hdr10_decode = true;
    hdr_host.i.host_display_hdr_active = true;
    const auto full_hdr_json = hdr_host.to_json();
    crossdesk::RemoteAction decoded_hdr_host{};
    ok &= Expect(full_hdr_json.find("\"supports_hdr10_encode\":true") != std::string::npos &&
                     full_hdr_json.find("\"supports_hdr10_decode\":true") != std::string::npos &&
                     full_hdr_json.find("\"host_display_hdr_active\":true") != std::string::npos &&
                     decoded_hdr_host.from_json(full_hdr_json) &&
                     decoded_hdr_host.i.supports_hdr10_encode &&
                     decoded_hdr_host.i.supports_hdr10_decode &&
                     decoded_hdr_host.i.host_display_hdr_active,
                 "HostInfo HDR10 fields must survive JSON round trip");
    crossdesk::FreeRemoteAction(decoded_hdr_host);
    crossdesk::FreeRemoteAction(hdr_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"supports_hdr10_encode":false,"supports_hdr10_decode":false,"host_display_hdr_active":false)",
             R"(,"supports_hdr10_encode":null,"supports_hdr10_decode":"true","host_display_hdr_active":1)",
             R"(,"supports_hdr10_encode":[],"supports_hdr10_decode":{},"host_display_hdr_active":"yes")"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.supports_hdr10_encode = true;
      legacy.i.supports_hdr10_decode = true;
      legacy.i.host_display_hdr_active = true;
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.supports_hdr10_encode &&
                       !legacy.i.supports_hdr10_decode &&
                       !legacy.i.host_display_hdr_active,
                   "missing or malformed HostInfo HDR10 fields must default safely to false");
      crossdesk::FreeRemoteAction(legacy);
    }

    // VideoSettings request: default omits hdr_10bit and hdr_reason.
    crossdesk::RemoteAction vs_req{};
    vs_req.type = crossdesk::ControlType::video_settings;
    vs_req.vs = crossdesk::VideoSettings{};
    vs_req.vs.quality = 2;
    vs_req.vs.frame_rate = 60;
    vs_req.vs.preference = 1;
    vs_req.vs.request_id = 7;
    const auto default_vs_json = vs_req.to_json();
    ok &= Expect(!default_vs_json.empty() &&
                     default_vs_json.find("chroma_444") == std::string::npos &&
                     default_vs_json.find("hdr_10bit") == std::string::npos &&
                     default_vs_json.find("hdr_reason") == std::string::npos,
                 "default VideoSettings must omit chroma_444, hdr_10bit, and hdr_reason");

    // Request with hdr_10bit=true round trips; hdr_reason is omitted on requests.
    vs_req.vs.hdr_10bit = true;
    std::strcpy(vs_req.vs.hdr_reason, "ignored_on_request");
    const auto hdr_req_json = vs_req.to_json();
    crossdesk::RemoteAction vs_decoded{};
    ok &= Expect(hdr_req_json.find("\"hdr_10bit\":true") != std::string::npos &&
                     hdr_req_json.find("hdr_reason") == std::string::npos &&
                     vs_decoded.from_json(hdr_req_json) &&
                     vs_decoded.type == crossdesk::ControlType::video_settings &&
                     vs_decoded.vs.hdr_10bit &&
                     !vs_decoded.vs.chroma_444 &&
                     vs_decoded.vs.hdr_reason[0] == '\0',
                 "video_settings hdr_10bit request round trip failed");

    // video_settings_status with hdr_reason round trips and resets stale fields on reuse.
    for (const char* reason : {crossdesk::kHdrReasonHostDisplaySdr,
                               crossdesk::kHdrReasonCodecUnsupported,
                               crossdesk::kHdrReasonChroma444Conflict,
                               crossdesk::kHdrReasonEncoderInitFailed,
                               crossdesk::kHdrReasonHardwareAccelOff}) {
      crossdesk::RemoteAction vs_status{};
      vs_status.type = crossdesk::ControlType::video_settings_status;
      vs_status.vs = crossdesk::VideoSettings{};
      vs_status.vs.quality = 2;
      vs_status.vs.frame_rate = 120;
      vs_status.vs.preference = 1;
      vs_status.vs.request_id = 11;
      vs_status.vs.accepted = true;
      std::strcpy(vs_status.vs.hdr_reason, reason);
      const auto status_json = vs_status.to_json();
      ok &= Expect(status_json.find("hdr_10bit") == std::string::npos &&
                       status_json.find(std::string("\"hdr_reason\":\"") + reason + "\"") !=
                           std::string::npos &&
                       vs_decoded.from_json(status_json) &&
                       vs_decoded.type == crossdesk::ControlType::video_settings_status &&
                       vs_decoded.vs.accepted &&
                       !vs_decoded.vs.hdr_10bit &&
                       std::string(vs_decoded.vs.hdr_reason) == reason,
                   "video_settings_status hdr_reason round trip failed");
    }

    // Reusing vs_decoded with a legacy video_settings_status clears hdr_10bit and hdr_reason.
    vs_decoded.vs.hdr_10bit = true;
    std::strcpy(vs_decoded.vs.hdr_reason, "stale_reason");
    ok &= Expect(vs_decoded.from_json(
                     R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":1,"request_id":12,"accepted":true}})") &&
                     !vs_decoded.vs.hdr_10bit &&
                     !vs_decoded.vs.chroma_444 &&
                     vs_decoded.vs.hdr_reason[0] == '\0',
                 "legacy video_settings_status must reset hdr_10bit and hdr_reason");

    // Malformed optional HDR fields in video_settings_status default safely without rejecting packet.
    for (const auto& bad_vs : std::vector<std::string>{
             R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":1,"request_id":13,"accepted":true,"hdr_10bit":"true","hdr_reason":123}})",
             R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":1,"request_id":14,"accepted":true,"hdr_10bit":null,"hdr_reason":null}})",
             R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":1,"request_id":15,"accepted":true,"hdr_10bit":1,"hdr_reason":[]}})",
             std::string(R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":1,"request_id":16,"accepted":true,"hdr_reason":")") +
                 std::string(4097, 'x') + R"("}})"}) {
      vs_decoded.vs.hdr_10bit = true;
      std::strcpy(vs_decoded.vs.hdr_reason, "stale");
      ok &= Expect(vs_decoded.from_json(bad_vs) &&
                       !vs_decoded.vs.hdr_10bit &&
                       vs_decoded.vs.hdr_reason[0] == '\0',
                   "malformed optional VideoSettings HDR fields must default safely");
    }

    // Oversized UTF-8 hdr_reason truncates cleanly on character boundary (<= 63 bytes).
    std::string long_hdr_reason;
    for (int i = 0; i < 25; ++i) long_hdr_reason += "色";  // 75 bytes
    ok &= Expect(vs_decoded.from_json(
                     std::string(R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":1,"request_id":17,"accepted":true,"hdr_reason":")") +
                     long_hdr_reason + R"("}})") &&
                     std::strlen(vs_decoded.vs.hdr_reason) == 63,
                 "oversized UTF-8 hdr_reason must truncate cleanly to 63 bytes on UTF-8 boundary");

    // Embedded NUL in hdr_reason is truncated safely.
    ok &= Expect(vs_decoded.from_json(
                     R"({"type":12,"video_settings":{"quality":2,"frame_rate":60,"preference":1,"request_id":18,"accepted":true,"hdr_reason":"host_display_sdr\u0000tail"}})") &&
                     std::string(vs_decoded.vs.hdr_reason) == "host_display_sdr",
                 "embedded NUL in hdr_reason must truncate cleanly");

    // Non-NUL-terminated 64-byte hdr_reason buffer serializes safely within 63 bytes.
    crossdesk::RemoteAction unterminated_vs{};
    unterminated_vs.type = crossdesk::ControlType::video_settings_status;
    unterminated_vs.vs = crossdesk::VideoSettings{};
    unterminated_vs.vs.quality = 2;
    unterminated_vs.vs.frame_rate = 60;
    unterminated_vs.vs.preference = 1;
    unterminated_vs.vs.request_id = 19;
    unterminated_vs.vs.accepted = true;
    std::memset(unterminated_vs.vs.hdr_reason, 'a', sizeof(unterminated_vs.vs.hdr_reason));
    ok &= Expect(vs_decoded.from_json(unterminated_vs.to_json()) &&
                     std::strlen(vs_decoded.vs.hdr_reason) == 63,
                 "non-NUL-terminated hdr_reason must serialize safely up to 63 bytes");
  }

  // Headless remote-update & Extended Display HostInfo capability fields:
  // default omission, full round-trip, and legacy/malformed safety.
  {
    auto ext_host = crossdesk::MakeHostInformation("ExtHost", {}, false);
    ok &= Expect(!ext_host.i.remote_update_only &&
                     !ext_host.i.supports_headless_remote_update &&
                     !ext_host.i.supports_extended_display &&
                     !ext_host.i.extended_display_driver_ready &&
                     ext_host.i.extended_display_max_count == 0 &&
                     !ext_host.i.extended_display_only,
                 "MakeHostInformation must default extended-display and remote-update-only fields");
    const auto default_json = ext_host.to_json();
    ok &= Expect(default_json.find("remote_update_only") == std::string::npos &&
                     default_json.find("supports_headless_remote_update") == std::string::npos &&
                     default_json.find("supports_extended_display") == std::string::npos &&
                     default_json.find("extended_display_driver_ready") == std::string::npos &&
                     default_json.find("extended_display_max_count") == std::string::npos &&
                     default_json.find("extended_display_only") == std::string::npos,
                 "default HostInfo must omit false/zero remote-update and extended-display fields");

    ext_host.i.remote_update_only = true;
    ext_host.i.supports_headless_remote_update = true;
    ext_host.i.supports_extended_display = true;
    ext_host.i.extended_display_driver_ready = true;
    ext_host.i.extended_display_max_count = 1;
    ext_host.i.extended_display_only = true;
    const auto full_json = ext_host.to_json();
    crossdesk::RemoteAction decoded{};
    ok &= Expect(full_json.find("\"remote_update_only\":true") != std::string::npos &&
                     full_json.find("\"supports_headless_remote_update\":true") != std::string::npos &&
                     full_json.find("\"supports_extended_display\":true") != std::string::npos &&
                     full_json.find("\"extended_display_driver_ready\":true") != std::string::npos &&
                     full_json.find("\"extended_display_max_count\":1") != std::string::npos &&
                     full_json.find("\"extended_display_only\":true") != std::string::npos &&
                     decoded.from_json(full_json) &&
                     decoded.i.remote_update_only &&
                     decoded.i.supports_headless_remote_update &&
                     decoded.i.supports_extended_display &&
                     decoded.i.extended_display_driver_ready &&
                     decoded.i.extended_display_max_count == 1 &&
                     decoded.i.extended_display_only,
                 "HostInfo remote-update and extended-display fields must survive JSON round trip");
    crossdesk::FreeRemoteAction(decoded);
    crossdesk::FreeRemoteAction(ext_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"remote_update_only":null,"supports_headless_remote_update":"true","supports_extended_display":1,"extended_display_driver_ready":[],"extended_display_max_count":"1","extended_display_only":{})",
             R"(,"extended_display_max_count":-1)",
             R"(,"extended_display_max_count":0)",
             R"(,"extended_display_max_count":5)",
             R"(,"extended_display_max_count":9999999999999999999)",
             R"(,"extended_display_max_count":true)"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.remote_update_only = true;
      legacy.i.supports_headless_remote_update = true;
      legacy.i.supports_extended_display = true;
      legacy.i.extended_display_driver_ready = true;
      legacy.i.extended_display_max_count = 2;
      legacy.i.extended_display_only = true;
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.remote_update_only &&
                       !legacy.i.supports_headless_remote_update &&
                       !legacy.i.supports_extended_display &&
                       !legacy.i.extended_display_driver_ready &&
                       legacy.i.extended_display_max_count == 0 &&
                       !legacy.i.extended_display_only,
                   "missing or malformed HostInfo extended-display fields must default safely");
      crossdesk::FreeRemoteAction(legacy);
    }
  }

  // ExtendedDisplayCommand & ExtendedDisplayStatus normalization, wire
  // round-trip, backward compatibility, and out-of-bounds rejection.
  {
    int nw = 0, nh = 0;
    crossdesk::NormalizeExtendedDisplayResolution(0, 0, &nw, &nh);
    ok &= Expect(nw == 1920 && nh == 1080, "0x0 should normalize to 1920x1080");
    crossdesk::NormalizeExtendedDisplayResolution(100, 100, &nw, &nh);
    ok &= Expect(nw == 320 && nh == 240, "below-min resolution should clamp to 320x240");
    crossdesk::NormalizeExtendedDisplayResolution(5120, 2880, &nw, &nh);
    ok &= Expect(nw == 4096 && nh == 2880, "above-max width should clamp to 4096x2880");
    crossdesk::NormalizeExtendedDisplayResolution(5120, 5120, &nw, &nh);
    ok &= Expect(nw == 4096 && nh == 4096, "above-max resolution should clamp to 4096x4096");
    crossdesk::NormalizeExtendedDisplayResolution(2056, 1329, &nw, &nh);
    ok &= Expect(nw == 2056 && nh == 1328, "odd Retina scaled height should align down to 2056x1328");
    crossdesk::NormalizeExtendedDisplayResolution(1921, 1081, &nw, &nh);
    ok &= Expect(nw == 1920 && nh == 1080, "odd resolution should align down to even");
    crossdesk::NormalizeExtendedDisplayResolution(321, 241, &nw, &nh);
    ok &= Expect(nw == 320 && nh == 240, "odd min+1 resolution should align to 320x240");

    ok &= Expect(crossdesk::NormalizeExtendedDisplayRefreshRate(0) == 60 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(-10) == 60 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(24) == 30 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(30) == 30 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(45) == 30 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(59) == 60 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(75) == 60 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(85) == 90 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(105) == 90 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(120) == 120 &&
                     crossdesk::NormalizeExtendedDisplayRefreshRate(144) == 120,
                 "refresh rate normalization mismatch");

    ok &= Expect(crossdesk::NormalizeExtendedDisplayDpiPercent(0) == 0 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(-50) == 0 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(80) == 100 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(120) == 125 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(145) == 150 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(175) == 175 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(200) == 200 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(225) == 225 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(250) == 250 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(280) == 300 &&
                     crossdesk::NormalizeExtendedDisplayDpiPercent(500) == 300,
                 "DPI scale normalization mismatch");

    const std::string dirty_id =
        "req/1$@#\n" + std::string(100, 'a');
    const std::string clean_id =
        crossdesk::SanitizeExtendedDisplayRequestId(dirty_id);
    ok &= Expect(clean_id.size() == crossdesk::kMaxExtendedDisplayRequestIdBytes &&
                     clean_id.rfind("req1", 0) == 0 &&
                     crossdesk::ValidExtendedDisplayRequestId(clean_id),
                 "request_id sanitization must strip unsafe chars and truncate to 64 bytes");

    crossdesk::ExtendedDisplayCommand dirty_cmd{};
    dirty_cmd.action = crossdesk::ExtendedDisplayAction::start;
    dirty_cmd.request_id = "bad/id\t01";
    dirty_cmd.placement = crossdesk::ExtendedDisplayPlacement::left;
    dirty_cmd.width = 2561;
    dirty_cmd.height = 1441;
    dirty_cmd.refresh_rate = 144;
    dirty_cmd.dpi_percent = 148;
    dirty_cmd.allow_input = false;
    const auto norm_cmd = crossdesk::NormalizeExtendedDisplayCommand(dirty_cmd);
    ok &= Expect(crossdesk::ValidExtendedDisplayCommand(norm_cmd) &&
                     norm_cmd.request_id == "badid01" &&
                     norm_cmd.width == 2560 && norm_cmd.height == 1440 &&
                     norm_cmd.refresh_rate == 120 &&
                     norm_cmd.dpi_percent == 150 && !norm_cmd.allow_input,
                 "NormalizeExtendedDisplayCommand must produce a valid canonical command");

    // Round-trip all 5 actions and all 4 placements.
    for (int act = 0; act <= 4; ++act) {
      for (int pl = 0; pl <= 3; ++pl) {
        crossdesk::RemoteAction action{};
        action.type = crossdesk::ControlType::extended_display_command;
        action.extended_display_cmd.action =
            static_cast<crossdesk::ExtendedDisplayAction>(act);
        action.extended_display_cmd.request_id =
            "req-" + std::to_string(act) + "." + std::to_string(pl);
        action.extended_display_cmd.placement =
            static_cast<crossdesk::ExtendedDisplayPlacement>(pl);
        if (action.extended_display_cmd.action ==
                crossdesk::ExtendedDisplayAction::start ||
            action.extended_display_cmd.action ==
                crossdesk::ExtendedDisplayAction::update_layout) {
          action.extended_display_cmd.width = 2560;
          action.extended_display_cmd.height = 1600;
          action.extended_display_cmd.refresh_rate = 90;
          action.extended_display_cmd.dpi_percent = 125;
        }
        action.extended_display_cmd.allow_input = (pl % 2) == 0;
        const auto wire = action.to_json();
        crossdesk::RemoteAction decoded{};
        ok &= Expect(!wire.empty() && decoded.from_json(wire) &&
                         decoded.type ==
                             crossdesk::ControlType::extended_display_command &&
                         decoded.extended_display_cmd ==
                             action.extended_display_cmd,
                     "extended_display_command round trip failed");
      }
    }

    // Numeric enum decoding compatibility on command and status.
    crossdesk::RemoteAction parsed_ext{};
    ok &= Expect(parsed_ext.from_json(
                     R"({"type":35,"extended_display_command":{"action":1,"request_id":"num_1","placement":0,"width":1920,"height":1080,"refresh_rate":60,"dpi_percent":100,"allow_input":true}})") &&
                     parsed_ext.extended_display_cmd.action ==
                         crossdesk::ExtendedDisplayAction::start &&
                     parsed_ext.extended_display_cmd.placement ==
                         crossdesk::ExtendedDisplayPlacement::left &&
                     parsed_ext.extended_display_cmd.width == 1920 &&
                     parsed_ext.extended_display_cmd.height == 1080,
                 "numeric extended_display_command enum values should decode");

    // Round-trip all 7 ExtendedDisplayState values (including negative coords).
    for (int st_idx = 0; st_idx <= 6; ++st_idx) {
      crossdesk::RemoteAction st_action{};
      st_action.type = crossdesk::ControlType::extended_display_status;
      st_action.extended_display_st.state =
          static_cast<crossdesk::ExtendedDisplayState>(st_idx);
      st_action.extended_display_st.request_id = "st-" + std::to_string(st_idx);
      st_action.extended_display_st.placement =
          crossdesk::ExtendedDisplayPlacement::left;
      if (st_action.extended_display_st.state ==
          crossdesk::ExtendedDisplayState::active) {
        st_action.extended_display_st.applied_width = 1920;
        st_action.extended_display_st.applied_height = 1080;
        st_action.extended_display_st.refresh_rate = 120;
        st_action.extended_display_st.left = -1920;
        st_action.extended_display_st.top = -180;
        st_action.extended_display_st.right = 0;
        st_action.extended_display_st.bottom = 900;
        st_action.extended_display_st.allow_input = true;
      } else if (st_action.extended_display_st.state ==
                 crossdesk::ExtendedDisplayState::driver_missing) {
        st_action.extended_display_st.reason =
            crossdesk::kExtendedDisplayReasonDriverMissing;
      }
      const auto wire = st_action.to_json();
      crossdesk::RemoteAction decoded{};
      ok &= Expect(!wire.empty() && decoded.from_json(wire) &&
                       decoded.type ==
                           crossdesk::ControlType::extended_display_status &&
                       decoded.extended_display_st ==
                           st_action.extended_display_st,
                   "extended_display_status round trip failed");
    }

    // Oversized UTF-8 reason truncates cleanly on UTF-8 boundary (<= 127 bytes).
    std::string long_reason;
    for (int i = 0; i < 60; ++i) long_reason += "屏";  // 180 bytes
    ok &= Expect(parsed_ext.from_json(
                     std::string(R"({"type":36,"extended_display_status":{"state":"failed","reason":")") +
                     long_reason + R"("}})") &&
                     parsed_ext.extended_display_st.reason.size() == 126,
                 "oversized UTF-8 extended_display_status reason must truncate cleanly on UTF-8 boundary");

    // Malicious / out-of-bounds commands rejected on encode & decode.
    crossdesk::RemoteAction bad_cmd{};
    bad_cmd.type = crossdesk::ControlType::extended_display_command;
    bad_cmd.extended_display_cmd.action = crossdesk::ExtendedDisplayAction::start;
    bad_cmd.extended_display_cmd.width = 1921;  // odd
    bad_cmd.extended_display_cmd.height = 1080;
    bad_cmd.extended_display_cmd.refresh_rate = 60;
    ok &= Expect(bad_cmd.to_json().empty(), "odd width start command must not encode");
    bad_cmd.extended_display_cmd.width = 1920;
    bad_cmd.extended_display_cmd.refresh_rate = 144;
    ok &= Expect(bad_cmd.to_json().empty(), "unsupported refresh_rate must not encode");
    bad_cmd.extended_display_cmd.refresh_rate = 60;
    bad_cmd.extended_display_cmd.dpi_percent = 110;
    ok &= Expect(bad_cmd.to_json().empty(), "unsupported dpi_percent must not encode");
    bad_cmd.extended_display_cmd.dpi_percent = 100;
    bad_cmd.extended_display_cmd.request_id = "bad/char";
    ok &= Expect(bad_cmd.to_json().empty(), "unsafe request_id must not encode");

    for (const auto& bad_json : std::vector<std::string>{
             R"({"type":35,"extended_display_command":{"action":"unknown"}})",
             R"({"type":35,"extended_display_command":{"action":5}})",
             R"({"type":35,"extended_display_command":{"action":"start"}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":318,"height":240,"refresh_rate":60}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":4098,"height":2160,"refresh_rate":60}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":4098,"refresh_rate":60}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1921,"height":1080,"refresh_rate":60}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":75}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"dpi_percent":115}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"placement":"center"}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"placement":4}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"allow_input":"true"}})",
             R"({"type":35,"extended_display_command":{"action":"query","request_id":"bad space"}})",
             std::string(R"({"type":35,"extended_display_command":{"action":"query","request_id":")") +
                 std::string(65, 'a') + R"("}})",
             R"({"type":36,"extended_display_status":{"state":"invalid"}})",
             R"({"type":36,"extended_display_status":{"state":7}})",
             R"({"type":36,"extended_display_status":{"state":"active","applied_width":0,"applied_height":0}})",
             R"({"type":36,"extended_display_status":{"state":"active","applied_width":1920,"applied_height":1080,"left":100,"top":0,"right":50,"bottom":1080}})",
             R"({"type":36,"extended_display_status":{"state":"active","applied_width":1920,"applied_height":1080,"left":-70000,"top":0,"right":-68080,"bottom":1080}})",
             R"({"type":36,"extended_display_status":{"state":"active","applied_width":1920,"applied_height":1080,"refresh_rate":144,"left":0,"top":0,"right":1920,"bottom":1080}})",
             std::string(R"({"type":36,"extended_display_status":{"state":"failed","reason":")") +
                 std::string(4097, 'x') + R"("}})"}) {
      ok &= Expect(!parsed_ext.from_json(bad_json),
                   "malformed or out-of-bounds extended display wire message must be rejected");
    }

    // High-resolution / Retina / portrait 4K / 4096x4096 command & status round trips.
    for (const auto& dim : std::vector<std::pair<int, int>>{
             {3456, 2234}, {3024, 1964}, {3840, 2400}, {2160, 3840}, {4096, 4096}}) {
      ok &= Expect(crossdesk::ValidExtendedDisplayResolution(dim.first, dim.second),
                   "high-res extended display dimension must validate");
      crossdesk::RemoteAction hi_cmd{};
      hi_cmd.type = crossdesk::ControlType::extended_display_command;
      hi_cmd.extended_display_cmd.action = crossdesk::ExtendedDisplayAction::start;
      hi_cmd.extended_display_cmd.request_id = "hires-1";
      hi_cmd.extended_display_cmd.placement =
          crossdesk::ExtendedDisplayPlacement::right;
      hi_cmd.extended_display_cmd.width = dim.first;
      hi_cmd.extended_display_cmd.height = dim.second;
      hi_cmd.extended_display_cmd.refresh_rate = 60;
      hi_cmd.extended_display_cmd.dpi_percent = 200;
      const std::string cmd_wire = hi_cmd.to_json();
      crossdesk::RemoteAction cmd_dec{};
      ok &= Expect(!cmd_wire.empty() && cmd_dec.from_json(cmd_wire) &&
                       cmd_dec.extended_display_cmd == hi_cmd.extended_display_cmd,
                   "high-res extended_display_command round trip failed");

      crossdesk::RemoteAction hi_st{};
      hi_st.type = crossdesk::ControlType::extended_display_status;
      hi_st.extended_display_st.state = crossdesk::ExtendedDisplayState::active;
      hi_st.extended_display_st.request_id = "hires-1";
      hi_st.extended_display_st.placement =
          crossdesk::ExtendedDisplayPlacement::right;
      hi_st.extended_display_st.applied_width = dim.first;
      hi_st.extended_display_st.applied_height = dim.second;
      hi_st.extended_display_st.refresh_rate = 60;
      hi_st.extended_display_st.dpi_percent = 200;
      hi_st.extended_display_st.left = 1920;
      hi_st.extended_display_st.top = 0;
      hi_st.extended_display_st.right = 1920 + dim.first;
      hi_st.extended_display_st.bottom = dim.second;
      hi_st.extended_display_st.allow_input = true;
      const std::string st_wire = hi_st.to_json();
      crossdesk::RemoteAction st_dec{};
      ok &= Expect(!st_wire.empty() && st_dec.from_json(st_wire) &&
                       st_dec.extended_display_st == hi_st.extended_display_st,
                   "high-res extended_display_status round trip failed");
    }

    // Legacy host (< 1.7.13-35) version boundary and proportional even clamping.
    for (const auto& legacy_ver : std::vector<std::string>{
             "1.7.13-34", "v1.7.13-34", "1.7.13-34-20261224", "1.7.13",
             "1.7.13-20261224", "1.7.12-99", "1.6.99-1", "0.9.5"}) {
      ok &= Expect(crossdesk::IsLegacyExtendedDisplayResolutionHostVersion(legacy_ver),
                   "versions strictly older than 1.7.13-35 must be classified as legacy");
    }
    for (const auto& modern_or_unknown : std::vector<std::string>{
             "1.7.13-35", "v1.7.13-35", "1.7.13-35-20261224", "1.7.13-36",
             "1.7.14", "1.7.14-0", "1.8.0", "2.0.0", "", "dev", "unknown", "1"}) {
      ok &= Expect(!crossdesk::IsLegacyExtendedDisplayResolutionHostVersion(modern_or_unknown),
                   "versions >= 1.7.13-35 or empty/unparseable must not be downgraded");
    }

    {
      int cw = 0;
      int ch = 0;
      const bool clamped_mbp = crossdesk::ClampExtendedDisplayResolutionForLegacyHost(
          3456, 2234, &cw, &ch);
      const double orig_aspect = 3456.0 / 2234.0;
      const double clamped_aspect = static_cast<double>(cw) / static_cast<double>(ch);
      ok &= Expect(clamped_mbp && cw <= 3840 && ch == 2160 && (cw % 2) == 0 &&
                       (ch % 2) == 0 && cw == 3342 &&
                       (orig_aspect - clamped_aspect) > -0.005 &&
                       (orig_aspect - clamped_aspect) < 0.005,
                   "3456x2234 legacy clamp must preserve aspect ratio and even pixels <= 3840x2160");

      ok &= Expect(crossdesk::ClampExtendedDisplayResolutionForLegacyHost(
                       3840, 2400, &cw, &ch) &&
                       cw == 3456 && ch == 2160,
                   "3840x2400 legacy clamp should scale to 3456x2160");
      ok &= Expect(crossdesk::ClampExtendedDisplayResolutionForLegacyHost(
                       2160, 3840, &cw, &ch) &&
                       cw == 1214 && ch == 2160 && (cw % 2) == 0,
                   "portrait 2160x3840 legacy clamp should scale to 1214x2160");
      ok &= Expect(crossdesk::ClampExtendedDisplayResolutionForLegacyHost(
                       4096, 4096, &cw, &ch) &&
                       cw == 2160 && ch == 2160,
                   "4096x4096 legacy clamp should scale to 2160x2160");
      ok &= Expect(crossdesk::ClampExtendedDisplayResolutionForLegacyHost(
                       4096, 2160, &cw, &ch) &&
                       cw == 3840 && ch == 2024,
                   "4096x2160 legacy clamp should scale to 3840x2024");
      ok &= Expect(!crossdesk::ClampExtendedDisplayResolutionForLegacyHost(
                       3840, 2160, &cw, &ch) &&
                       cw == 3840 && ch == 2160,
                   "3840x2160 must not be modified by legacy clamp");
      ok &= Expect(!crossdesk::ClampExtendedDisplayResolutionForLegacyHost(
                       3024, 1964, &cw, &ch) &&
                       cw == 3024 && ch == 1964,
                   "3024x1964 already fits legacy ceiling and must stay unchanged");
    }
  }

  // ComputeExtendedDisplayPosition: 4 placements, centering, negative coords,
  // multi-monitor non-overlap, and L-shaped layouts.
  {
    const std::vector<crossdesk::DisplayRect> single = {
        {0, 0, 1920, 1080, true}};
    const auto r_left = crossdesk::ComputeExtendedDisplayPosition(
        single, crossdesk::ExtendedDisplayPlacement::left, 1280, 720);
    const auto r_right = crossdesk::ComputeExtendedDisplayPosition(
        single, crossdesk::ExtendedDisplayPlacement::right, 1280, 720);
    const auto r_top = crossdesk::ComputeExtendedDisplayPosition(
        single, crossdesk::ExtendedDisplayPlacement::top, 1280, 720);
    const auto r_bottom = crossdesk::ComputeExtendedDisplayPosition(
        single, crossdesk::ExtendedDisplayPlacement::bottom, 1280, 720);

    ok &= Expect(r_left.left == -1280 && r_left.top == 180 &&
                     r_left.right == 0 && r_left.bottom == 900 &&
                     !crossdesk::DisplayRectsOverlap(r_left, single[0]),
                 "left placement must use negative left and center vertically");
    ok &= Expect(r_right.left == 1920 && r_right.top == 180 &&
                     r_right.right == 3200 && r_right.bottom == 900 &&
                     !crossdesk::DisplayRectsOverlap(r_right, single[0]),
                 "right placement must attach flush to primary right edge");
    ok &= Expect(r_top.left == 320 && r_top.top == -720 &&
                     r_top.right == 1600 && r_top.bottom == 0 &&
                     !crossdesk::DisplayRectsOverlap(r_top, single[0]),
                 "top placement must use negative top and center horizontally");
    ok &= Expect(r_bottom.left == 320 && r_bottom.top == 1080 &&
                     r_bottom.right == 1600 && r_bottom.bottom == 1800 &&
                     !crossdesk::DisplayRectsOverlap(r_bottom, single[0]),
                 "bottom placement must attach flush to primary bottom edge");

    // Multi-monitor: right edge already occupied -> slide past secondary.
    const std::vector<crossdesk::DisplayRect> dual_right = {
        {0, 0, 1920, 1080, true},
        {1920, 0, 3840, 1080, false}};
    const auto slid_right = crossdesk::ComputeExtendedDisplayPosition(
        dual_right, crossdesk::ExtendedDisplayPlacement::right, 1920, 1080);
    ok &= Expect(slid_right.left == 3840 && slid_right.top == 0 &&
                     slid_right.right == 5760 && slid_right.bottom == 1080 &&
                     !crossdesk::DisplayRectsOverlap(slid_right, dual_right[0]) &&
                     !crossdesk::DisplayRectsOverlap(slid_right, dual_right[1]),
                 "occupied right edge must slide past existing secondary display");

    // Multi-monitor: left edge already occupied with negative coordinates.
    const std::vector<crossdesk::DisplayRect> dual_left = {
        {0, 0, 2560, 1440, true},
        {-1920, 180, 0, 1260, false}};
    const auto slid_left = crossdesk::ComputeExtendedDisplayPosition(
        dual_left, crossdesk::ExtendedDisplayPlacement::left, 1600, 900);
    ok &= Expect(slid_left.left == -3520 && slid_left.right == -1920 &&
                     slid_left.top == 270 && slid_left.bottom == 1170 &&
                     !crossdesk::DisplayRectsOverlap(slid_left, dual_left[0]) &&
                     !crossdesk::DisplayRectsOverlap(slid_left, dual_left[1]),
                 "occupied negative left edge must slide further left without overlap");

    // Multi-monitor: top edge occupied -> slide above secondary (negative top).
    const std::vector<crossdesk::DisplayRect> dual_top = {
        {0, 0, 1920, 1080, true},
        {0, -1080, 1920, 0, false}};
    const auto slid_top = crossdesk::ComputeExtendedDisplayPosition(
        dual_top, crossdesk::ExtendedDisplayPlacement::top, 1280, 720);
    ok &= Expect(slid_top.left == 320 && slid_top.right == 1600 &&
                     slid_top.top == -1800 && slid_top.bottom == -1080 &&
                     !crossdesk::DisplayRectsOverlap(slid_top, dual_top[0]) &&
                     !crossdesk::DisplayRectsOverlap(slid_top, dual_top[1]),
                 "occupied top edge must slide above secondary display");

    // 4-monitor staggered layout: all 4 placements must never overlap any screen.
    const std::vector<crossdesk::DisplayRect> complex_layout = {
        {0, 0, 2560, 1440, true},
        {2560, 200, 4480, 1280, false},
        {-1920, -200, 0, 880, false},
        {300, -1080, 2220, 0, false},
        {400, 1440, 2320, 2520, false}};
    for (int pl = 0; pl <= 3; ++pl) {
      const auto placed = crossdesk::ComputeExtendedDisplayPosition(
          complex_layout,
          static_cast<crossdesk::ExtendedDisplayPlacement>(pl), 1920, 1080);
      ok &= Expect(placed.Width() == 1920 && placed.Height() == 1080 &&
                       !placed.is_primary,
                   "placed extended display must preserve requested dimensions");
      for (const auto& existing : complex_layout) {
        ok &= Expect(!crossdesk::DisplayRectsOverlap(placed, existing),
                     "placed extended display must never overlap any existing display");
      }
    }

    // Empty display list falls back to origin (0, 0).
    const auto fallback = crossdesk::ComputeExtendedDisplayPosition(
        {}, crossdesk::ExtendedDisplayPlacement::right, 1920, 1080);
    ok &= Expect(fallback.left == 0 && fallback.top == 0 &&
                     fallback.right == 1920 && fallback.bottom == 1080,
                 "empty display list should fall back to origin");
  }

  // ExtendedDisplayCommand optional custom_left/custom_top, ExtendedDisplayStatus
  // optional dpi_percent, backward-compatibility omission, paired/bounds checks,
  // ResolveExtendedDisplayTargetPosition, and InferExtendedDisplayPlacement.
  {
    // Default command omits custom_left/custom_top; legacy JSON decodes false.
    crossdesk::RemoteAction default_cmd{};
    default_cmd.type = crossdesk::ControlType::extended_display_command;
    default_cmd.extended_display_cmd.action =
        crossdesk::ExtendedDisplayAction::start;
    default_cmd.extended_display_cmd.request_id = "legacy-pos-0";
    default_cmd.extended_display_cmd.placement =
        crossdesk::ExtendedDisplayPlacement::right;
    default_cmd.extended_display_cmd.width = 1920;
    default_cmd.extended_display_cmd.height = 1080;
    default_cmd.extended_display_cmd.refresh_rate = 60;
    const std::string default_cmd_wire = default_cmd.to_json();
    crossdesk::RemoteAction decoded_cmd{};
    ok &= Expect(!default_cmd_wire.empty() &&
                     default_cmd_wire.find("custom_left") == std::string::npos &&
                     default_cmd_wire.find("custom_top") == std::string::npos &&
                     decoded_cmd.from_json(default_cmd_wire) &&
                     !decoded_cmd.extended_display_cmd.has_custom_position &&
                     decoded_cmd.extended_display_cmd.custom_left == 0 &&
                     decoded_cmd.extended_display_cmd.custom_top == 0,
                 "default extended_display_command must omit custom coordinates");

    // Custom staggered coordinates (including negative and boundary values) round trip.
    for (const auto& coords : std::vector<std::pair<int, int>>{
             {2560, 500}, {-1920, -240}, {0, -1080},
             {crossdesk::kMinExtendedDisplayCustomCoord,
              crossdesk::kMaxExtendedDisplayCustomCoord}}) {
      crossdesk::RemoteAction custom_cmd = default_cmd;
      custom_cmd.extended_display_cmd.has_custom_position = true;
      custom_cmd.extended_display_cmd.custom_left = coords.first;
      custom_cmd.extended_display_cmd.custom_top = coords.second;
      const std::string wire = custom_cmd.to_json();
      crossdesk::RemoteAction decoded{};
      ok &= Expect(!wire.empty() &&
                       wire.find("\"custom_left\":") != std::string::npos &&
                       wire.find("\"custom_top\":") != std::string::npos &&
                       decoded.from_json(wire) &&
                       decoded.extended_display_cmd ==
                           custom_cmd.extended_display_cmd,
                   "extended_display_command custom coordinates round trip failed");
    }

    // Normalization clamps out-of-range custom coords and clears them on query/stop.
    crossdesk::ExtendedDisplayCommand custom_norm{};
    custom_norm.action = crossdesk::ExtendedDisplayAction::update_layout;
    custom_norm.width = 1920;
    custom_norm.height = 1080;
    custom_norm.refresh_rate = 60;
    custom_norm.has_custom_position = true;
    custom_norm.custom_left = 50000;
    custom_norm.custom_top = -50000;
    const auto clamped_cmd =
        crossdesk::NormalizeExtendedDisplayCommand(custom_norm);
    ok &= Expect(clamped_cmd.has_custom_position &&
                     clamped_cmd.custom_left ==
                         crossdesk::kMaxExtendedDisplayCustomCoord &&
                     clamped_cmd.custom_top ==
                         crossdesk::kMinExtendedDisplayCustomCoord &&
                     crossdesk::ValidExtendedDisplayCommand(clamped_cmd),
                 "NormalizeExtendedDisplayCommand must clamp custom coordinates");
    custom_norm.action = crossdesk::ExtendedDisplayAction::stop;
    const auto cleared_cmd =
        crossdesk::NormalizeExtendedDisplayCommand(custom_norm);
    ok &= Expect(!cleared_cmd.has_custom_position &&
                     cleared_cmd.custom_left == 0 &&
                     cleared_cmd.custom_top == 0,
                 "non-geometry command normalization must clear custom coordinates");

    // Out-of-bounds custom coordinates rejected on encode.
    crossdesk::RemoteAction oob_cmd = default_cmd;
    oob_cmd.extended_display_cmd.has_custom_position = true;
    oob_cmd.extended_display_cmd.custom_left =
        crossdesk::kMaxExtendedDisplayCustomCoord + 1;
    oob_cmd.extended_display_cmd.custom_top = 0;
    ok &= Expect(oob_cmd.to_json().empty(),
                 "out-of-range custom_left must not encode");
    oob_cmd.extended_display_cmd.custom_left = 0;
    oob_cmd.extended_display_cmd.custom_top =
        crossdesk::kMinExtendedDisplayCustomCoord - 1;
    ok &= Expect(oob_cmd.to_json().empty(),
                 "out-of-range custom_top must not encode");

    // Default status omits dpi_percent; positive valid dpi_percent round trips.
    crossdesk::RemoteAction st_default{};
    st_default.type = crossdesk::ControlType::extended_display_status;
    st_default.extended_display_st.state = crossdesk::ExtendedDisplayState::active;
    st_default.extended_display_st.applied_width = 1920;
    st_default.extended_display_st.applied_height = 1080;
    st_default.extended_display_st.refresh_rate = 60;
    st_default.extended_display_st.left = 1920;
    st_default.extended_display_st.top = 0;
    st_default.extended_display_st.right = 3840;
    st_default.extended_display_st.bottom = 1080;
    const std::string st_default_wire = st_default.to_json();
    crossdesk::RemoteAction st_decoded{};
    ok &= Expect(!st_default_wire.empty() &&
                     st_default_wire.find("dpi_percent") == std::string::npos &&
                     st_decoded.from_json(st_default_wire) &&
                     st_decoded.extended_display_st.dpi_percent == 0,
                 "default extended_display_status must omit dpi_percent");

    for (int dpi : {100, 125, 150, 175, 200, 225, 250, 300}) {
      crossdesk::RemoteAction st_dpi = st_default;
      st_dpi.extended_display_st.dpi_percent = dpi;
      const std::string wire = st_dpi.to_json();
      ok &= Expect(!wire.empty() &&
                       wire.find("\"dpi_percent\":" + std::to_string(dpi)) !=
                           std::string::npos &&
                       st_decoded.from_json(wire) &&
                       st_decoded.extended_display_st ==
                           st_dpi.extended_display_st,
                   "extended_display_status dpi_percent round trip failed");
    }

    // Legacy status JSON without dpi_percent resets stale dpi_percent to 0.
    st_decoded.extended_display_st.dpi_percent = 175;
    ok &= Expect(st_decoded.from_json(
                     R"({"type":36,"extended_display_status":{"state":"active","placement":"right","applied_width":1920,"applied_height":1080,"refresh_rate":60,"left":1920,"top":0,"right":3840,"bottom":1080,"allow_input":true,"reason":""}})") &&
                     st_decoded.extended_display_st.dpi_percent == 0,
                 "legacy extended_display_status without dpi_percent must default to 0");

    // Invalid status dpi_percent rejected on encode.
    crossdesk::RemoteAction bad_st = st_default;
    bad_st.extended_display_st.dpi_percent = 50;
    ok &= Expect(bad_st.to_json().empty(),
                 "status dpi_percent below 100 must not encode");
    bad_st.extended_display_st.dpi_percent = 301;
    ok &= Expect(bad_st.to_json().empty(),
                 "status dpi_percent above 300 must not encode");

    // Paired validation & bounds checks on decode.
    crossdesk::RemoteAction bad_decoded{};
    for (const auto& bad_json : std::vector<std::string>{
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"custom_left":1920}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"custom_top":200}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"custom_left":"1920","custom_top":200}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"custom_left":1920,"custom_top":null}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"custom_left":32769,"custom_top":0}})",
             R"({"type":35,"extended_display_command":{"action":"start","width":1920,"height":1080,"refresh_rate":60,"custom_left":0,"custom_top":-32769}})",
             R"({"type":36,"extended_display_status":{"state":"active","applied_width":1920,"applied_height":1080,"refresh_rate":60,"dpi_percent":-1,"left":1920,"top":0,"right":3840,"bottom":1080}})",
             R"({"type":36,"extended_display_status":{"state":"active","applied_width":1920,"applied_height":1080,"refresh_rate":60,"dpi_percent":99,"left":1920,"top":0,"right":3840,"bottom":1080}})",
             R"({"type":36,"extended_display_status":{"state":"active","applied_width":1920,"applied_height":1080,"refresh_rate":60,"dpi_percent":301,"left":1920,"top":0,"right":3840,"bottom":1080}})",
             R"({"type":36,"extended_display_status":{"state":"active","applied_width":1920,"applied_height":1080,"refresh_rate":60,"dpi_percent":"150","left":1920,"top":0,"right":3840,"bottom":1080}})"}) {
      ok &= Expect(!bad_decoded.from_json(bad_json),
                   "malformed custom coords or status dpi_percent must be rejected");
    }

    // ResolveExtendedDisplayTargetPosition: exact stagger preserved when flush,
    // nearest-edge snap preserving stagger when detached, fallback when overlapping.
    const std::vector<crossdesk::DisplayRect> single_2k = {
        {0, 0, 2560, 1440, true}};
    const auto exact_stagger = crossdesk::ResolveExtendedDisplayTargetPosition(
        single_2k, crossdesk::ExtendedDisplayPlacement::right, 1920, 1080, true,
        2560, 500);
    ok &= Expect(exact_stagger.left == 2560 && exact_stagger.top == 500 &&
                     exact_stagger.right == 4480 &&
                     exact_stagger.bottom == 1580,
                 "flush staggered custom coordinates must be preserved verbatim");

    // Detached on the right (primary shrank from 2560 to 1920): snap X to 1920, keep Y=500.
    const std::vector<crossdesk::DisplayRect> single_fhd = {
        {0, 0, 1920, 1080, true}};
    const auto snapped_right = crossdesk::ResolveExtendedDisplayTargetPosition(
        single_fhd, crossdesk::ExtendedDisplayPlacement::right, 1920, 1080,
        true, 2560, 500);
    ok &= Expect(snapped_right.left == 1920 && snapped_right.top == 500 &&
                     snapped_right.right == 3840 &&
                     snapped_right.bottom == 1580 &&
                     crossdesk::DisplayRectsTouchEdge(snapped_right,
                                                      single_fhd[0]),
                 "detached right custom position must snap to edge preserving vertical stagger");

    // Detached on the left (virtual display shrank from 1920 to 1280): snap to -1280, keep Y=200.
    const auto snapped_left = crossdesk::ResolveExtendedDisplayTargetPosition(
        single_fhd, crossdesk::ExtendedDisplayPlacement::left, 1280, 720, true,
        -1920, 200);
    ok &= Expect(snapped_left.left == -1280 && snapped_left.top == 200 &&
                     snapped_left.right == 0 && snapped_left.bottom == 920 &&
                     crossdesk::DisplayRectsTouchEdge(snapped_left,
                                                      single_fhd[0]),
                 "detached left custom position must snap flush keeping vertical stagger");

    // Overlapping primary must fall back to ComputeExtendedDisplayPosition.
    const auto overlap_fallback =
        crossdesk::ResolveExtendedDisplayTargetPosition(
            single_fhd, crossdesk::ExtendedDisplayPlacement::left, 1280, 720,
            true, 500, 100);
    const auto expected_left = crossdesk::ComputeExtendedDisplayPosition(
        single_fhd, crossdesk::ExtendedDisplayPlacement::left, 1280, 720);
    ok &= Expect(overlap_fallback == expected_left,
                 "overlapping custom position must fall back to ComputeExtendedDisplayPosition");

    // Multi-monitor detached: snap past secondary without overlapping either screen.
    const std::vector<crossdesk::DisplayRect> dual = {
        {0, 0, 1920, 1080, true}, {1920, 0, 3840, 1080, false}};
    const auto snapped_dual = crossdesk::ResolveExtendedDisplayTargetPosition(
        dual, crossdesk::ExtendedDisplayPlacement::right, 1920, 1080, true,
        4400, 240);
    ok &= Expect(snapped_dual.left == 3840 && snapped_dual.top == 240 &&
                     !crossdesk::DisplayRectsOverlap(snapped_dual, dual[0]) &&
                     !crossdesk::DisplayRectsOverlap(snapped_dual, dual[1]),
                 "detached multi-monitor custom position must snap to outer neighbor");

    // InferExtendedDisplayPlacement: 4 sides + ultrawide top-right stagger.
    ok &= Expect(crossdesk::InferExtendedDisplayPlacement(
                     single_fhd, {-1920, 100, 0, 1180, false}) ==
                     crossdesk::ExtendedDisplayPlacement::left &&
                 crossdesk::InferExtendedDisplayPlacement(
                     single_fhd, {1920, 400, 3840, 1480, false}) ==
                     crossdesk::ExtendedDisplayPlacement::right &&
                 crossdesk::InferExtendedDisplayPlacement(
                     single_fhd, {200, -1080, 2120, 0, false}) ==
                     crossdesk::ExtendedDisplayPlacement::top &&
                 crossdesk::InferExtendedDisplayPlacement(
                     single_fhd, {200, 1080, 2120, 2160, false}) ==
                     crossdesk::ExtendedDisplayPlacement::bottom,
                 "InferExtendedDisplayPlacement 4-side detection mismatch");
    const std::vector<crossdesk::DisplayRect> ultrawide = {
        {0, 0, 3840, 1080, true}};
    ok &= Expect(crossdesk::InferExtendedDisplayPlacement(
                     ultrawide, {2560, -1080, 4480, 0, false}) ==
                     crossdesk::ExtendedDisplayPlacement::top,
                 "ultrawide top-right staggered virtual display must infer top");
  }

  // ExtendedDisplayRecoveryRecord JSON serialization, parsing, and rejection.
  {
    crossdesk::ExtendedDisplayRecoveryRecord rec{};
    rec.version = crossdesk::kExtendedDisplayRecoveryVersion;
    rec.owner_pid = (std::numeric_limits<uint32_t>::max)();
    rec.plugged_count = 1;
    rec.target_luid_high = (std::numeric_limits<int32_t>::min)();
    rec.target_luid_low = 0xDEADBEEFu;
    rec.target_id = 512u;
    rec.via_helper = true;

    const std::string encoded_rec =
        crossdesk::SerializeExtendedDisplayRecoveryRecord(rec);
    crossdesk::ExtendedDisplayRecoveryRecord parsed_rec{};
    ok &= Expect(crossdesk::ParseExtendedDisplayRecoveryRecord(encoded_rec,
                                                               &parsed_rec) &&
                     parsed_rec == rec && parsed_rec.HasTarget(),
                 "ExtendedDisplayRecoveryRecord round trip failed");

    // Pre-plug record without target identity (all target fields 0) is valid.
    crossdesk::ExtendedDisplayRecoveryRecord pre_plug{};
    pre_plug.owner_pid = 4321;
    pre_plug.plugged_count = 1;
    pre_plug.via_helper = false;
    ok &= Expect(!pre_plug.HasTarget() &&
                     crossdesk::ParseExtendedDisplayRecoveryRecord(
                         crossdesk::SerializeExtendedDisplayRecoveryRecord(
                             pre_plug),
                         &parsed_rec) &&
                     parsed_rec == pre_plug && !parsed_rec.HasTarget(),
                 "pre-plug ExtendedDisplayRecoveryRecord round trip failed");

    // Forward-compat unknown fields (including nested objects/arrays/escapes).
    const std::string with_extras =
        R"({"version":1,"owner_pid":777,"plugged_count":1,"future_obj":{"a":[1,true,null,"hi\"\\"]},"target_luid_high":-1,"target_luid_low":99,"target_id":3,"via_helper":true})";
    ok &= Expect(crossdesk::ParseExtendedDisplayRecoveryRecord(with_extras,
                                                               &parsed_rec) &&
                     parsed_rec.owner_pid == 777 &&
                     parsed_rec.plugged_count == 1 &&
                     parsed_rec.target_luid_high == -1 &&
                     parsed_rec.target_luid_low == 99 &&
                     parsed_rec.target_id == 3 && parsed_rec.via_helper,
                 "ExtendedDisplayRecoveryRecord must tolerate unknown future keys");

    // Malformed / out-of-range / deeply nested recovery records rejected.
    const std::string deep_extra =
        R"({"version":1,"owner_pid":1,"plugged_count":1,"deep":)" +
        std::string(33, '[') + std::string(33, ']') + "}";
    for (const auto& bad_rec : std::vector<std::string>{
             "", "{}", "[]",
             R"({"version":0,"owner_pid":1,"plugged_count":1})",
             R"({"version":2,"owner_pid":1,"plugged_count":1})",
             R"({"version":1,"plugged_count":1})",
             R"({"version":1,"owner_pid":1})",
             R"({"version":1,"owner_pid":-1,"plugged_count":1})",
             R"({"version":1,"owner_pid":4294967296,"plugged_count":1})",
             R"({"version":1,"owner_pid":1,"plugged_count":5})",
             R"({"version":1,"owner_pid":1,"plugged_count":-1})",
             R"({"version":1,"owner_pid":1,"plugged_count":1,"target_luid_high":2147483648})",
             R"({"version":1,"owner_pid":1,"plugged_count":1,"target_luid_low":-5})",
             R"({"version":1,"owner_pid":1,"plugged_count":1,"via_helper":1})",
             R"({"version":1,"owner_pid":"1","plugged_count":1})",
             R"({"version":1,"owner_pid":1,"plugged_count":1} trailing)",
             deep_extra,
             std::string(crossdesk::kMaxExtendedDisplayRecoveryJsonBytes + 1, ' ')}) {
      ok &= Expect(!crossdesk::ParseExtendedDisplayRecoveryRecord(bad_rec,
                                                                  &parsed_rec),
                   "malformed ExtendedDisplayRecoveryRecord must be rejected");
    }
  }

  // 5-tier video quality (0..4), HostInfo::supports_extended_video_quality,
  // and ClampVideoQualityForHost backward compatibility.
  {
    ok &= Expect(crossdesk::ClampVideoQualityForHost(0, false) == 0 &&
                     crossdesk::ClampVideoQualityForHost(1, false) == 1 &&
                     crossdesk::ClampVideoQualityForHost(2, false) == 2 &&
                     crossdesk::ClampVideoQualityForHost(3, false) == 2 &&
                     crossdesk::ClampVideoQualityForHost(4, false) == 2 &&
                     crossdesk::ClampVideoQualityForHost(255, false) == 2 &&
                     crossdesk::ClampVideoQualityForHost(0, true) == 0 &&
                     crossdesk::ClampVideoQualityForHost(2, true) == 2 &&
                     crossdesk::ClampVideoQualityForHost(3, true) == 3 &&
                     crossdesk::ClampVideoQualityForHost(4, true) == 4 &&
                     crossdesk::ClampVideoQualityForHost(5, true) == 4 &&
                     crossdesk::ClampVideoQualityForHost(255, true) == 4,
                 "ClampVideoQualityForHost must clamp legacy hosts to <=2 and extended hosts to <=4");

    // HostInfo::supports_extended_video_quality default omission, round trip, and malformed fallback.
    auto vq_host = crossdesk::MakeHostInformation("QualityHost", {}, false);
    const auto vq_default_json = vq_host.to_json();
    ok &= Expect(!vq_host.i.supports_extended_video_quality &&
                     vq_default_json.find("supports_extended_video_quality") ==
                         std::string::npos,
                 "default HostInfo must omit supports_extended_video_quality");

    vq_host.i.supports_extended_video_quality = true;
    const auto vq_full_json = vq_host.to_json();
    crossdesk::RemoteAction vq_decoded{};
    ok &= Expect(vq_full_json.find("\"supports_extended_video_quality\":true") !=
                         std::string::npos &&
                     vq_decoded.from_json(vq_full_json) &&
                     vq_decoded.i.supports_extended_video_quality,
                 "HostInfo::supports_extended_video_quality must round trip");
    crossdesk::FreeRemoteAction(vq_decoded);
    crossdesk::FreeRemoteAction(vq_host);

    for (const auto& bad : std::vector<std::string>{
             "",
             R"(,"supports_extended_video_quality":false)",
             R"(,"supports_extended_video_quality":null)",
             R"(,"supports_extended_video_quality":"true")",
             R"(,"supports_extended_video_quality":1)",
             R"(,"supports_extended_video_quality":[])"}) {
      const auto msg =
          R"({"type":3,"host_info":{"host_name":"Legacy","display_num":0,"displays":[])" +
          bad + "}}";
      crossdesk::RemoteAction legacy{};
      legacy.i.supports_extended_video_quality = true;
      ok &= Expect(legacy.from_json(msg) &&
                       !legacy.i.supports_extended_video_quality,
                   "missing or malformed supports_extended_video_quality must default to false");
      crossdesk::FreeRemoteAction(legacy);
    }

    // VideoSettings and video_settings_status accept quality 0..4 and reject <0 / >4.
    for (int q = 0; q <= 4; ++q) {
      crossdesk::RemoteAction req{};
      req.type = crossdesk::ControlType::video_settings;
      req.vs = {};
      req.vs.quality = q;
      req.vs.frame_rate = 60;
      req.vs.preference = 1;
      req.vs.request_id = static_cast<uint32_t>(100 + q);
      const auto wire = req.to_json();
      crossdesk::RemoteAction decoded{};
      ok &= Expect(crossdesk::ValidVideoSettings(req.vs) &&
                       !wire.empty() && decoded.from_json(wire) &&
                       decoded.type == crossdesk::ControlType::video_settings &&
                       decoded.vs.quality == q &&
                       decoded.vs.frame_rate == 60 &&
                       decoded.vs.preference == 1,
                   "5-tier video_settings round trip failed");

      req.type = crossdesk::ControlType::video_settings_status;
      req.vs.accepted = true;
      const auto st_wire = req.to_json();
      ok &= Expect(!st_wire.empty() && decoded.from_json(st_wire) &&
                       decoded.type == crossdesk::ControlType::video_settings_status &&
                       decoded.vs.quality == q && decoded.vs.accepted,
                   "5-tier video_settings_status round trip failed");
    }

    for (int bad_q : {-1, 5, 99}) {
      crossdesk::RemoteAction bad_req{};
      bad_req.type = crossdesk::ControlType::video_settings;
      bad_req.vs = {};
      bad_req.vs.quality = bad_q;
      bad_req.vs.frame_rate = 60;
      bad_req.vs.preference = 1;
      bad_req.vs.request_id = 200;
      ok &= Expect(!crossdesk::ValidVideoSettings(bad_req.vs) &&
                       bad_req.to_json().empty(),
                   "out-of-range video quality must not encode");
    }
    crossdesk::RemoteAction bad_vs_decoded{};
    for (const auto& bad_json : std::vector<std::string>{
             R"({"type":11,"video_settings":{"quality":-1,"frame_rate":60,"preference":1,"request_id":1}})",
             R"({"type":11,"video_settings":{"quality":5,"frame_rate":60,"preference":1,"request_id":2}})",
             R"({"type":12,"video_settings":{"quality":5,"frame_rate":60,"preference":1,"request_id":3,"accepted":true}})",
             R"({"type":11,"video_settings":{"quality":18446744073709551615,"frame_rate":60,"preference":1,"request_id":4}})"}) {
      ok &= Expect(!bad_vs_decoded.from_json(bad_json),
                   "out-of-range video_settings quality must be rejected on decode");
    }

    // PreviewSubscription accepts 5-tier quality 0..4 and rejects <0 / >4.
    for (int q = crossdesk::kMinVideoQuality; q <= crossdesk::kMaxVideoQuality; ++q) {
      auto sub = crossdesk::PreviewSubscription::Interactive(q, 60, 1, true);
      sub.request_id = static_cast<uint32_t>(300 + q);
      sub.version = 2;
      sub.width = 1920;
      sub.height = 1080;
      const auto parsed = crossdesk::PreviewSubscription::Parse(sub.ToJson());
      ok &= Expect(parsed.has_value() && parsed->quality == q &&
                       parsed->SameSettings(sub),
                   "PreviewSubscription must accept 5-tier video quality 0..4");
    }
    for (const auto& bad_sub_json : std::vector<std::string>{
             R"({"type":"deskhub_preview","version":1,"request_id":1,"fps":60,"quality":-1,"frame_rate":60,"preference":1})",
             R"({"type":"deskhub_preview","version":1,"request_id":2,"fps":60,"quality":5,"frame_rate":60,"preference":1})",
             R"({"type":"deskhub_preview","version":1,"request_id":3,"fps":60,"quality":18446744073709551615,"frame_rate":60,"preference":1})"}) {
      const auto parsed = crossdesk::PreviewSubscription::Parse(
          nlohmann::json::parse(bad_sub_json));
      ok &= Expect(!parsed.has_value(),
                   "PreviewSubscription must reject out-of-range quality");
    }
  }

  // RemoteApp maximized sync, MaximizeWindow, BeginLocalMove, and drag extrapolation.
  {
    // Optional maximized field on RemoteAppWindowInfo & RemoteAppState: omitted when false.
    crossdesk::RemoteAppWindowInfo win_normal{};
    win_normal.window_id = 0x1111;
    win_normal.title = "Normal";
    win_normal.app_name = "notepad.exe";
    win_normal.width = 800;
    win_normal.height = 600;
    const auto normal_list_wire = crossdesk::EncodeRemoteAppMessage(
        crossdesk::MakeWindowListResponse({win_normal}, 1, 0));
    crossdesk::RemoteAppMessage ra_decoded{};
    ok &= Expect(!normal_list_wire.empty() &&
                     normal_list_wire.find("\"maximized\"") == std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(normal_list_wire, &ra_decoded) &&
                     ra_decoded.windows.size() == 1 &&
                     !ra_decoded.windows[0].maximized,
                 "default RemoteAppWindowInfo must omit maximized and decode false");

    crossdesk::RemoteAppWindowInfo win_max = win_normal;
    win_max.window_id = 0x2222;
    win_max.maximized = true;
    const auto max_list_msg =
        crossdesk::MakeWindowListResponse({win_normal, win_max}, 2, 0);
    const auto max_list_wire = crossdesk::EncodeRemoteAppMessage(max_list_msg);
    ok &= Expect(!max_list_wire.empty() &&
                     max_list_wire.find("\"maximized\":true") != std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(max_list_wire, &ra_decoded) &&
                     ra_decoded == max_list_msg &&
                     !ra_decoded.windows[0].maximized &&
                     ra_decoded.windows[1].maximized,
                 "RemoteAppWindowInfo maximized=true must round trip");

    crossdesk::RemoteAppState st{};
    st.active = true;
    st.slot = 1;
    st.window_id = 0x3333;
    st.title = "Edge";
    st.app_name = "msedge.exe";
    st.width = 1920;
    st.height = 1040;
    const auto st_default_wire =
        crossdesk::EncodeRemoteAppMessage(crossdesk::MakeWindowStateEvent(st, 3));
    ok &= Expect(!st_default_wire.empty() &&
                     st_default_wire.find("\"maximized\"") == std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(st_default_wire, &ra_decoded) &&
                     !ra_decoded.state.maximized,
                 "default RemoteAppState must omit maximized and decode false");

    st.maximized = true;
    const auto st_max_evt = crossdesk::MakeWindowStateEvent(st, 4);
    const auto st_max_wire = crossdesk::EncodeRemoteAppMessage(st_max_evt);
    ok &= Expect(!st_max_wire.empty() &&
                     st_max_wire.find("\"maximized\":true") != std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(st_max_wire, &ra_decoded) &&
                     ra_decoded == st_max_evt &&
                     ra_decoded.state.maximized,
                 "RemoteAppState maximized=true must round trip");

    // Legacy JSON without maximized resets stale maximized=true back to false.
    const std::string legacy_state_json =
        R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":10,"width":800,"height":600}})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(legacy_state_json, &ra_decoded) &&
                     !ra_decoded.state.maximized,
                 "legacy window_state JSON without maximized must default to false");

    // X11 window can report both minimized and maximized simultaneously, while closed+maximized is invalid.
    crossdesk::RemoteAppState x11_min_max = st;
    x11_min_max.minimized = true;
    x11_min_max.maximized = true;
    ok &= Expect(crossdesk::ValidateRemoteAppState(x11_min_max),
                 "minimized+maximized state must remain valid for X11");
    crossdesk::RemoteAppState closed_max = st;
    closed_max.closed = true;
    closed_max.maximized = true;
    ok &= Expect(!crossdesk::ValidateRemoteAppState(closed_max) &&
                     crossdesk::EncodeRemoteAppMessage(
                         crossdesk::MakeWindowStateEvent(closed_max, 5))
                         .empty(),
                 "closed+maximized state must be rejected");

    // MaximizeWindow and BeginLocalMove wire round-trips and validation.
    const auto max_req =
        crossdesk::MakeMaximizeWindowRequest(0x00007FF0AABBCCDDULL, 91, 2);
    const auto max_wire = crossdesk::EncodeRemoteAppMessage(max_req);
    ok &= Expect(!max_wire.empty() &&
                     max_wire.find("\"action\":\"maximize_window\"") !=
                         std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(max_wire, &ra_decoded) &&
                     ra_decoded == max_req &&
                     ra_decoded.action == crossdesk::RemoteAppAction::MaximizeWindow &&
                     ra_decoded.slot == 2 &&
                     ra_decoded.window_id == 0x00007FF0AABBCCDDULL,
                 "maximize_window round trip failed");

    const auto move_evt =
        crossdesk::MakeBeginLocalMoveEvent(0x00007FF011223344ULL, 92, 1);
    const auto move_wire = crossdesk::EncodeRemoteAppMessage(move_evt);
    ok &= Expect(!move_wire.empty() &&
                     move_wire.find("\"action\":\"begin_local_move\"") !=
                         std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(move_wire, &ra_decoded) &&
                     ra_decoded == move_evt &&
                     ra_decoded.action == crossdesk::RemoteAppAction::BeginLocalMove &&
                     ra_decoded.slot == 1 &&
                     ra_decoded.window_id == 0x00007FF011223344ULL,
                 "begin_local_move round trip failed");

    // String-encoded window_id on begin_local_move & maximize_window.
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(
                     R"({"type":"remote_app","version":1,"action":"begin_local_move","slot":0,"window_id":"42"})",
                     &ra_decoded) &&
                     ra_decoded.action == crossdesk::RemoteAppAction::BeginLocalMove &&
                     ra_decoded.window_id == 42 &&
                     crossdesk::DecodeRemoteAppMessage(
                         R"({"type":"remote_app","version":1,"action":"maximize_window","slot":3,"window_id":"99"})",
                         &ra_decoded) &&
                     ra_decoded.action == crossdesk::RemoteAppAction::MaximizeWindow &&
                     ra_decoded.slot == 3 && ra_decoded.window_id == 99,
                 "string window_id must decode for maximize_window and begin_local_move");

    // Malformed maximized / maximize_window / begin_local_move must be rejected.
    for (const auto& bad_ra : std::vector<std::string>{
             R"({"type":"remote_app","version":1,"action":"maximize_window"})",
             R"({"type":"remote_app","version":1,"action":"maximize_window","window_id":0})",
             R"({"type":"remote_app","version":1,"action":"begin_local_move"})",
             R"({"type":"remote_app","version":1,"action":"begin_local_move","window_id":0})",
             R"({"type":"remote_app","version":1,"action":"window_list","windows":[{"window_id":1,"left":0,"top":0,"width":100,"height":100,"maximized":"true"}]})",
             R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":5,"maximized":1}})",
             R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":5,"closed":true,"maximized":true}})"}) {
      ok &= Expect(!crossdesk::DecodeRemoteAppMessage(bad_ra, &ra_decoded),
                   "malformed maximized / maximize_window / begin_local_move must be rejected");
    }

    // MapWindowNormalizedToScreen & RemoteAppDragAnchor extrapolation + virtual desktop clamp.
    crossdesk::RemoteAppFrameGeometry geom{};
    geom.window_bounds = {100, 100, 800, 600};
    geom.encoded_width = 800;
    geom.encoded_height = 600;
    const crossdesk::RemoteAppRect desktop_single{0, 0, 1920, 1080};
    const crossdesk::RemoteAppRect desktop_multi{-1920, 0, 3840, 1080};
    crossdesk::RemoteAppScreenPoint pt{};

    // Default call (allow_extrapolation=false) still strictly clamps to [0, 1].
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(-0.5f, 1.5f, geom, &pt) &&
                     pt.pixel_x == 100 && pt.pixel_y == 699,
                 "default MapWindowNormalizedToScreen must preserve [0, 1] clamping");

    // Extrapolation enabled within virtual desktop bounds (using exact binary fractions).
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(
                     -0.125f, -0.125f, geom, &pt, true, &desktop_single) &&
                     pt.pixel_x == 0 && pt.pixel_y == 25,
                 "extrapolated coordinates inside virtual desktop must map outside window rect");
    // Extrapolation beyond desktop bounds clamps cleanly to [left, right-1] x [top, bottom-1].
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(
                     -0.5f, -0.5f, geom, &pt, true, &desktop_single) &&
                     pt.pixel_x == 0 && pt.pixel_y == 0 &&
                     crossdesk::MapWindowNormalizedToScreen(
                         2.5f, 2.0f, geom, &pt, true, &desktop_single) &&
                     pt.pixel_x == 1919 && pt.pixel_y == 1079,
                 "extrapolated coordinates must clamp to virtual desktop bounds");

    // Multi-monitor negative left coordinates and [-2.0, 3.0] normalized ceiling.
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(
                     -1.0f, 0.5f, geom, &pt, true, &desktop_multi) &&
                     pt.pixel_x == -700 && pt.pixel_y == 400 &&
                     crossdesk::MapWindowNormalizedToScreen(
                         -5.0f, 5.0f, geom, &pt, true, &desktop_multi) &&
                     pt.pixel_x == -1500 && pt.pixel_y == 1079,
                 "extrapolation must honor [-2.0, 3.0] norm bounds and negative-origin multi-monitor desktop");

    // Extrapolation without virtual_desktop_bounds still enforces [-2.0, 3.0] & protocol coord bounds.
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(-5.0f, 5.0f, geom, &pt, true) &&
                     pt.pixel_x == -1500 && pt.pixel_y == 1900,
                 "extrapolation without virtual desktop rect must still bound norm to [-2.0, 3.0]");

    // RemoteAppDragAnchor extrapolates ONLY while anchored (button held) and clamps after release.
    crossdesk::RemoteAppDragAnchor anchor{};
    crossdesk::RemoteAppFrameGeometry live = geom;
    // Before button-down (hover), even with allow_extrapolation=true, stay inside window [0, 1].
    ok &= Expect(anchor.OnMove(-0.25f, -0.25f, live, &pt, true, &desktop_single) &&
                     pt.pixel_x == 100 && pt.pixel_y == 100,
                 "unanchored hover must remain clamped inside window bounds");
    // Button-down latches anchor geometry; subsequent drag moves extrapolate past top/left edge
    // and ignore live window origin jitter.
    ok &= Expect(anchor.OnButtonDown(1u, 0.5f, 0.0625f, live, &pt, true, &desktop_single) &&
                     anchor.IsAnchored() && pt.pixel_x == 500 && pt.pixel_y == 137,
                 "drag anchor button-down must latch origin");
    live.window_bounds.left = 20;
    live.window_bounds.top = 20;
    ok &= Expect(anchor.OnMove(-0.125f, -0.125f, live, &pt, true, &desktop_single) &&
                     pt.pixel_x == 0 && pt.pixel_y == 25,
                 "anchored drag move must extrapolate against anchor geometry");
    ok &= Expect(anchor.OnButtonUp(1u, 1.5f, 1.5f, live, &pt, true, &desktop_single) &&
                     !anchor.IsAnchored() && pt.pixel_x == 1300 && pt.pixel_y == 1000,
                 "anchored drag release must extrapolate against anchor geometry and unanchor");
    // After release, subsequent moves return to clamping against live window geometry.
    ok &= Expect(anchor.OnMove(-0.5f, -0.5f, live, &pt, true, &desktop_single) &&
                     pt.pixel_x == 20 && pt.pixel_y == 20,
                 "post-release moves must revert to live window clamping");

    // Extrapolated RemoteApp mouse wire packet survives JSON round-trip intact.
    crossdesk::RemoteAction ext_mouse{};
    ext_mouse.type = crossdesk::ControlType::mouse;
    ext_mouse.m = {-0.5f, 1.75f, 0, crossdesk::MouseFlag::move, false, 0.0f, 0.0f, 0};
    ext_mouse.remote_app_slot = 0;
    crossdesk::RemoteAction ext_mouse_decoded{};
    ok &= Expect(ext_mouse_decoded.from_json(ext_mouse.to_json()) &&
                     ext_mouse_decoded.m.x == -0.5f &&
                     ext_mouse_decoded.m.y == 1.75f &&
                     ext_mouse_decoded.remote_app_slot == 0,
                 "extrapolated RemoteApp mouse coordinates must round trip through wire JSON");
  }

  // RemoteApp popup state fields (has_popup, frame_offset_x/y): backward/forward
  // wire compatibility, omission when default, and negative/out-of-range sanitization.
  {
    crossdesk::RemoteAppState normal_st{};
    normal_st.active = true;
    normal_st.slot = 0;
    normal_st.window_id = 0x5555;
    normal_st.title = "Notepad";
    normal_st.app_name = "notepad.exe";
    normal_st.left = 200;
    normal_st.top = 120;
    normal_st.width = 800;
    normal_st.height = 600;
    const auto normal_wire = crossdesk::EncodeRemoteAppMessage(
        crossdesk::MakeWindowStateEvent(normal_st, 10));
    crossdesk::RemoteAppMessage decoded{};
    ok &= Expect(!normal_wire.empty() &&
                     normal_wire.find("has_popup") == std::string::npos &&
                     normal_wire.find("frame_offset_x") == std::string::npos &&
                     normal_wire.find("frame_offset_y") == std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(normal_wire, &decoded) &&
                     !decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 0 &&
                     decoded.state.frame_offset_y == 0,
                 "default RemoteAppState must omit popup/offset keys and decode to false/0/0");

    // Round-trip with has_popup=true and non-zero frame offsets.
    crossdesk::RemoteAppState popup_st = normal_st;
    popup_st.has_popup = true;
    popup_st.frame_offset_x = 160;
    popup_st.frame_offset_y = 48;
    const auto popup_evt = crossdesk::MakeWindowStateEvent(popup_st, 11);
    const auto popup_wire = crossdesk::EncodeRemoteAppMessage(popup_evt);
    ok &= Expect(!popup_wire.empty() &&
                     popup_wire.find("\"has_popup\":true") != std::string::npos &&
                     popup_wire.find("\"frame_offset_x\":160") != std::string::npos &&
                     popup_wire.find("\"frame_offset_y\":48") != std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(popup_wire, &decoded) &&
                     decoded == popup_evt &&
                     decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 160 &&
                     decoded.state.frame_offset_y == 48,
                 "RemoteAppState with has_popup and non-zero frame offsets must round trip");

    // has_popup=true with zero offsets emits only has_popup (omits zero offsets).
    crossdesk::RemoteAppState zero_off_popup = normal_st;
    zero_off_popup.has_popup = true;
    const auto zero_off_wire = crossdesk::EncodeRemoteAppMessage(
        crossdesk::MakeWindowStateEvent(zero_off_popup, 12));
    ok &= Expect(!zero_off_wire.empty() &&
                     zero_off_wire.find("\"has_popup\":true") != std::string::npos &&
                     zero_off_wire.find("frame_offset_x") == std::string::npos &&
                     zero_off_wire.find("frame_offset_y") == std::string::npos &&
                     crossdesk::DecodeRemoteAppMessage(zero_off_wire, &decoded) &&
                     decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 0 &&
                     decoded.state.frame_offset_y == 0,
                 "has_popup=true with zero offsets must omit zero offset fields");

    // Legacy -> New: missing optional popup fields reset stale fields on reused output.
    const std::string legacy_window_state =
        R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":21845,"left":200,"top":120,"width":800,"height":600}})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(legacy_window_state, &decoded) &&
                     !decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 0 &&
                     decoded.state.frame_offset_y == 0,
                 "legacy window_state JSON without popup fields must reset to false/0/0");

    // New -> Forward/Legacy compat: extra future keys alongside popup fields decode cleanly.
    const std::string future_window_state =
        R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":21845,"width":800,"height":600,"has_popup":true,"frame_offset_x":24,"frame_offset_y":12,"future_field":123}})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(future_window_state, &decoded) &&
                     decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 24 &&
                     decoded.state.frame_offset_y == 12,
                 "window_state with popup fields and unknown future keys must decode cleanly");

    // Negative and out-of-range offsets must be sanitized to [0, kMaxRemoteAppDimension].
    const std::string negative_offsets =
        R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":21845,"width":800,"height":600,"has_popup":true,"frame_offset_x":-42,"frame_offset_y":-999999}})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(negative_offsets, &decoded) &&
                     decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 0 &&
                     decoded.state.frame_offset_y == 0,
                 "negative frame offsets must be sanitized to 0");

    const std::string huge_offsets =
        R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":21845,"width":800,"height":600,"has_popup":true,"frame_offset_x":999999,"frame_offset_y":18446744073709551615}})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(huge_offsets, &decoded) &&
                     decoded.state.has_popup &&
                     decoded.state.frame_offset_x == crossdesk::kMaxRemoteAppDimension &&
                     decoded.state.frame_offset_y == crossdesk::kMaxRemoteAppDimension,
                 "oversized frame offsets must be clamped to kMaxRemoteAppDimension");

    // Malformed types for optional popup fields must default safely without dropping state.
    for (const auto& bad_popup : std::vector<std::string>{
             R"(,"has_popup":null,"frame_offset_x":null,"frame_offset_y":null)",
             R"(,"has_popup":"true","frame_offset_x":"12","frame_offset_y":[1])",
             R"(,"has_popup":1,"frame_offset_x":true,"frame_offset_y":3.5)",
             R"(,"has_popup":{},"frame_offset_x":{},"frame_offset_y":"-5")"}) {
      const std::string msg =
          R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":21845,"width":800,"height":600)" +
          bad_popup + "}}";
      decoded.state.has_popup = true;
      decoded.state.frame_offset_x = 77;
      decoded.state.frame_offset_y = 88;
      ok &= Expect(crossdesk::DecodeRemoteAppMessage(msg, &decoded) &&
                       !decoded.state.has_popup &&
                       decoded.state.frame_offset_x == 0 &&
                       decoded.state.frame_offset_y == 0,
                   "malformed optional popup fields must default safely to false/0/0");
    }

    // Closed state clears popup fields on decode.
    const std::string closed_popup =
        R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":false,"slot":0,"window_id":21845,"closed":true,"has_popup":true,"frame_offset_x":50,"frame_offset_y":30}})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(closed_popup, &decoded) &&
                     decoded.state.closed && !decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 0 &&
                     decoded.state.frame_offset_y == 0,
                 "closed window_state must sanitize popup fields to false/0/0");

    // Out-of-range C++ offsets must not pass ValidateRemoteAppState / EncodeRemoteAppMessage.
    crossdesk::RemoteAppState invalid_neg = normal_st;
    invalid_neg.frame_offset_x = -1;
    crossdesk::RemoteAppState invalid_big = normal_st;
    invalid_big.frame_offset_y = crossdesk::kMaxRemoteAppDimension + 1;
    ok &= Expect(!crossdesk::ValidateRemoteAppState(invalid_neg) &&
                     crossdesk::EncodeRemoteAppMessage(
                         crossdesk::MakeWindowStateEvent(invalid_neg, 13))
                         .empty() &&
                     !crossdesk::ValidateRemoteAppState(invalid_big) &&
                     crossdesk::EncodeRemoteAppMessage(
                         crossdesk::MakeWindowStateEvent(invalid_big, 14))
                         .empty(),
                 "out-of-range C++ frame offsets must fail validation and encoding");
  }

  // SEC-P2-03: RemoteAction::FromJson top-level size cap, finite mouse coordinates,
  // and strict enum/bounds validation for keyboard.flag, service_command.flag, and display_id.
  {
    crossdesk::RemoteAction action{};
    const std::string oversized_json =
        std::string(R"({"type":13,"text":")") + std::string(512 * 1024 + 1, 'A') + R"("})";
    ok &= Expect(!action.from_json(oversized_json),
                 "RemoteAction::from_json must reject payloads exceeding 512 KiB");

    // 1e300 is valid JSON double but overflows float to +inf.
    ok &= Expect(!action.from_json(R"({"type":0,"mouse":{"x":1e300,"y":0.5,"s":0,"flag":0}})"),
                 "mouse.x overflowing float to +inf must be rejected");
    ok &= Expect(!action.from_json(R"({"type":0,"mouse":{"x":0.5,"y":-1e300,"s":0,"flag":0}})"),
                 "mouse.y overflowing float to -inf must be rejected");
    ok &= Expect(!action.from_json(R"({"type":0,"mouse":{"x":"0.5","y":0.5,"s":0,"flag":0}})"),
                 "non-numeric mouse.x must be rejected");

    // keyboard.flag must be KeyFlag::key_down (0) or KeyFlag::key_up (1).
    ok &= Expect(action.from_json(R"({"type":1,"keyboard":{"key_value":65,"flag":0}})") &&
                     action.k.flag == crossdesk::KeyFlag::key_down,
                 "valid keyboard key_down should decode");
    ok &= Expect(action.from_json(R"({"type":1,"keyboard":{"key_value":65,"flag":1}})") &&
                     action.k.flag == crossdesk::KeyFlag::key_up,
                 "valid keyboard key_up should decode");
    ok &= Expect(!action.from_json(R"({"type":1,"keyboard":{"key_value":65,"flag":-1}})"),
                 "negative keyboard.flag must be rejected");
    ok &= Expect(!action.from_json(R"({"type":1,"keyboard":{"key_value":65,"flag":2}})"),
                 "out-of-range keyboard.flag must be rejected");
    ok &= Expect(!action.from_json(R"({"type":1,"keyboard":{"key_value":-1,"flag":0}})"),
                 "negative keyboard.key_value must be rejected");

    // service_command.flag must be send_sas (0) or lock_workstation (1).
    ok &= Expect(action.from_json(R"({"type":6,"service_command":{"flag":1}})") &&
                     action.c.flag == crossdesk::ServiceCommandFlag::lock_workstation,
                 "valid service_command lock_workstation should decode");
    ok &= Expect(!action.from_json(R"({"type":6,"service_command":{"flag":-1}})"),
                 "negative service_command.flag must be rejected");
    ok &= Expect(!action.from_json(R"({"type":6,"service_command":{"flag":2}})"),
                 "out-of-range service_command.flag must be rejected");

    // display_id must be in [0, kMaxResolutionDisplays - 1].
    ok &= Expect(action.from_json(R"({"type":4,"display_id":0})") && action.d == 0 &&
                     action.from_json(R"({"type":4,"display_id":31})") && action.d == 31,
                 "valid display_id bounds [0, 31] should decode");
    ok &= Expect(!action.from_json(R"({"type":4,"display_id":-1})"),
                 "negative display_id must be rejected");
    ok &= Expect(!action.from_json(R"({"type":4,"display_id":32})"),
                 "display_id >= kMaxResolutionDisplays must be rejected");
    ok &= Expect(!action.from_json(R"({"type":4,"display_id":999999999})"),
                 "huge display_id must be rejected");
  }

  // SEC-P1-13: RFC 8032 Ed25519 verification and mandatory Android/mobile update
  // manifest envelope verification in libs/wire.
  {
    // RFC 8032 Section 7.1 TEST 1 (empty message).
    const std::string rfc_pk1 =
        "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
    const std::string rfc_sig1 =
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b";
    ok &= Expect(crossdesk::VerifyEd25519SignatureHex("", rfc_sig1, rfc_pk1),
                 "RFC 8032 TEST 1 empty message signature must verify");
    ok &= Expect(!crossdesk::VerifyEd25519SignatureHex("x", rfc_sig1, rfc_pk1),
                 "RFC 8032 TEST 1 modified message must fail");
    std::string bad_sig1 = rfc_sig1;
    bad_sig1[0] = (bad_sig1[0] == 'e') ? 'f' : 'e';
    ok &= Expect(!crossdesk::VerifyEd25519SignatureHex("", bad_sig1, rfc_pk1),
                 "RFC 8032 TEST 1 bit-flipped signature must fail");

    // RFC 8032 Section 7.1 TEST 2 (1-byte message 0x72).
    const std::string rfc_pk2 =
        "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c";
    const std::string rfc_sig2 =
        "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
        "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00";
    const std::string msg2(1, '\x72');
    ok &= Expect(crossdesk::VerifyEd25519SignatureHex(msg2, rfc_sig2, rfc_pk2),
                 "RFC 8032 TEST 2 signature must verify");

    // Malleability check: non-canonical S >= L (top byte 0x10 and non-zero low bytes) must be rejected.
    std::string non_canonical_s = rfc_sig1;
    non_canonical_s.replace(64, 64,
        "edd3f55c1a631258d69cf7a2def9de1400000000000000000000000000000010");
    ok &= Expect(!crossdesk::VerifyEd25519SignatureHex("", non_canonical_s, rfc_pk1),
                 "Ed25519 signature with S == L must be rejected");

    // OpenSSL-generated Ed25519 test key and Android signed update manifests.
    const std::string test_pub =
        "cec08bc4b590d0b8b56bef80fc576fd832ee80cab013a90edfbcb7124e734d95";
    const std::string android_payload =
        R"({"filename":"crossdeck-android-arm64-v1.7.13-25-20261222.apk","platform":"android-arm64","schema":1,"sha256":"b11e84cc4ce67b8dbd650294d851a36590495ba47dde607680c322df5ac382ae","size":31629588,"url":"https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.13-25-20261222/crossdeck-android-arm64-v1.7.13-25-20261222.apk","version":"1.7.13-25-20261222"})";
    const std::string android_sig =
        "2b708fba21742d429692bc358f599b9d48d1442095abe9bf89dca3bff8086343"
        "06f5c31a59f5fb9541251951d59f9a10ed7e5da4a166281be08f6e355859d40d";

    const nlohmann::json signed_android_manifest = {
        {"downloads", {
            {"android-arm64", {
                {"url", "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.13-25-20261222/crossdeck-android-arm64-v1.7.13-25-20261222.apk"},
                {"filename", "crossdeck-android-arm64-v1.7.13-25-20261222.apk"},
                {"version", "1.7.13-25-20261222"},
                {"releaseDate", "2026-12-22"},
                {"size", 31629588},
                {"sha256", "b11e84cc4ce67b8dbd650294d851a36590495ba47dde607680c322df5ac382ae"},
                {"update", {{"payload", android_payload}, {"signature", android_sig}}}
            }}
        }}
    };
    const std::string signed_manifest_str = signed_android_manifest.dump();
    ok &= Expect(crossdesk::CheckPlatformAppUpdate(
                     "1.7.13-24", signed_manifest_str, "android-arm64", test_pub) ==
                     "1.7.13-25",
                 "signed Android manifest must return newer version");
    ok &= Expect(crossdesk::CheckPlatformAppUpdate(
                     "1.7.13-25", signed_manifest_str, "android-arm64", test_pub) == "",
                 "signed Android manifest at current version must return up-to-date empty string");

    // Mobile-specific tag prefix (android-v...) must also verify cleanly.
    const std::string mobile_tag_payload =
        R"({"filename":"crossdeck-android-arm64-v1.8.0-20261230.apk","platform":"android-arm64","schema":1,"sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","size":32000000,"url":"https://github.com/Dawnnnnnn/crossdeck/releases/download/android-v1.8.0-20261230/crossdeck-android-arm64-v1.8.0-20261230.apk","version":"1.8.0-20261230"})";
    const std::string mobile_tag_sig =
        "cfaf368a9dd723753c4ec447459bc753c561957bd6161057854a676a0a76e9c5"
        "c89e9395b2f646abe90af3befa4bd0296ddb9885591bfbad225e72a340f7060c";
    const nlohmann::json mobile_tag_manifest = {
        {"downloads", {
            {"android-arm64", {
                {"url", "https://github.com/Dawnnnnnn/crossdeck/releases/download/android-v1.8.0-20261230/crossdeck-android-arm64-v1.8.0-20261230.apk"},
                {"filename", "crossdeck-android-arm64-v1.8.0-20261230.apk"},
                {"version", "1.8.0-20261230"},
                {"size", 32000000},
                {"sha256", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
                {"update", {{"payload", mobile_tag_payload}, {"signature", mobile_tag_sig}}}
            }}
        }}
    };
    ok &= Expect(crossdesk::CheckPlatformAppUpdate(
                     "1.7.13-25", mobile_tag_manifest.dump(), "android-arm64", test_pub) == "1.8.0",
                 "signed Android manifest with android-v tag must verify");

    // Unsigned manifest MUST fail closed when a public key is provided.
    nlohmann::json unsigned_manifest = signed_android_manifest;
    unsigned_manifest["downloads"]["android-arm64"].erase("update");
    ok &= Expect(!crossdesk::CheckPlatformAppUpdate(
                     "1.7.13-24", unsigned_manifest.dump(), "android-arm64", test_pub)
                      .has_value(),
                 "unsigned Android manifest must be rejected when public key is set");
    // Legacy unsigned manifest compatibility when no public key is configured.
    ok &= Expect(crossdesk::CheckPlatformAppUpdate(
                     "1.7.13-24", unsigned_manifest.dump(), "android-arm64", "") ==
                     "1.7.13-25",
                 "unsigned manifest without verification key keeps legacy compatibility");

    // Tampered outer metadata (e.g., attacker swaps download URL or version) must fail closed.
    nlohmann::json tampered_url = signed_android_manifest;
    tampered_url["downloads"]["android-arm64"]["url"] =
        "https://evil.example/crossdeck-android-arm64-v1.7.13-25-20261222.apk";
    ok &= Expect(!crossdesk::CheckPlatformAppUpdate(
                     "1.7.13-24", tampered_url.dump(), "android-arm64", test_pub)
                      .has_value(),
                 "mismatched outer download URL must be rejected");

    nlohmann::json tampered_ver = signed_android_manifest;
    tampered_ver["downloads"]["android-arm64"]["version"] = "9.9.9-20261222";
    ok &= Expect(!crossdesk::CheckPlatformAppUpdate(
                     "1.7.13-24", tampered_ver.dump(), "android-arm64", test_pub)
                      .has_value(),
                 "mismatched outer version must be rejected");

    // Wrong public key or cross-platform replay must fail closed.
    ok &= Expect(!crossdesk::CheckPlatformAppUpdate(
                     "1.7.13-24", signed_manifest_str, "android-arm64", rfc_pk1)
                      .has_value(),
                 "manifest verified against wrong public key must be rejected");
    nlohmann::json replayed_platform = {
        {"downloads", {{"ios-arm64", signed_android_manifest["downloads"]["android-arm64"]}}}
    };
    ok &= Expect(!crossdesk::CheckPlatformAppUpdate(
                     "1.0.0", replayed_platform.dump(), "ios-arm64", test_pub)
                      .has_value(),
                 "cross-platform signed envelope replay must be rejected");

    // Deeply nested manifest JSON must be rejected without stack overflow.
    const std::string deep_manifest = std::string(100, '{') + std::string(100, '}');
    ok &= Expect(!crossdesk::CheckPlatformAppUpdate("1.0.0", deep_manifest, "android-arm64", test_pub)
                      .has_value() &&
                     !crossdesk::ParseVersionInfoJSON(deep_manifest).has_value(),
                 "deeply nested update manifest must be rejected");
  }

  // ScreenLockStatusAction (ControlType::screen_lock_status == 37) roundtrip & validation.
  {
    crossdesk::RemoteAction win_lock{};
    win_lock.type = crossdesk::ControlType::screen_lock_status;
    win_lock.screen_lock_st.locked = true;
    win_lock.screen_lock_st.unlockable = true;
    win_lock.screen_lock_st.password_supported = true;
    win_lock.screen_lock_st.pin_supported = true;
    win_lock.screen_lock_st.default_mode = 1;
    win_lock.screen_lock_st.cooldown_remaining_ms = 15000;
    win_lock.screen_lock_st.revision = 42;
    std::strcpy(win_lock.screen_lock_st.platform, "windows");
    std::strcpy(win_lock.screen_lock_st.reason, "cooldown");

    const std::string encoded = win_lock.to_json();
    crossdesk::RemoteAction decoded{};
    ok &= Expect(!encoded.empty() && decoded.from_json(encoded) &&
                     decoded.type == crossdesk::ControlType::screen_lock_status &&
                     decoded.screen_lock_st.locked &&
                     decoded.screen_lock_st.unlockable &&
                     decoded.screen_lock_st.password_supported &&
                     decoded.screen_lock_st.pin_supported &&
                     decoded.screen_lock_st.default_mode == 1 &&
                     decoded.screen_lock_st.cooldown_remaining_ms == 15000 &&
                     decoded.screen_lock_st.revision == 42 &&
                     std::string(decoded.screen_lock_st.platform) == "windows" &&
                     std::string(decoded.screen_lock_st.reason) == "cooldown",
                 "ScreenLockStatusAction Windows full roundtrip failed");

    // Minimal backward-compatible payload with only required "locked" field.
    crossdesk::RemoteAction minimal{};
    ok &= Expect(minimal.from_json(
                     R"({"type":37,"screen_lock_status":{"locked":true}})") &&
                     minimal.type == crossdesk::ControlType::screen_lock_status &&
                     minimal.screen_lock_st.locked &&
                     !minimal.screen_lock_st.unlockable &&
                     !minimal.screen_lock_st.password_supported &&
                     !minimal.screen_lock_st.pin_supported &&
                     minimal.screen_lock_st.default_mode == 0 &&
                     minimal.screen_lock_st.cooldown_remaining_ms == 0 &&
                     minimal.screen_lock_st.revision == 0 &&
                     minimal.screen_lock_st.platform[0] == '\0' &&
                     minimal.screen_lock_st.reason[0] == '\0',
                 "ScreenLockStatusAction minimal payload defaults mismatch");

    // macOS / Linux non-unlockable reason roundtrip.
    crossdesk::RemoteAction mac_lock{};
    mac_lock.type = crossdesk::ControlType::screen_lock_status;
    mac_lock.screen_lock_st.locked = true;
    mac_lock.screen_lock_st.unlockable = false;
    mac_lock.screen_lock_st.revision = 7;
    std::strcpy(mac_lock.screen_lock_st.platform, "macos");
    std::strcpy(mac_lock.screen_lock_st.reason, "no_accessibility");
    crossdesk::RemoteAction mac_decoded{};
    ok &= Expect(mac_decoded.from_json(mac_lock.to_json()) &&
                     mac_decoded.screen_lock_st.locked &&
                     !mac_decoded.screen_lock_st.unlockable &&
                     std::string(mac_decoded.screen_lock_st.platform) == "macos" &&
                     std::string(mac_decoded.screen_lock_st.reason) == "no_accessibility",
                 "ScreenLockStatusAction macOS no_accessibility roundtrip failed");

    // Long platform/reason within wire cap safely clamp with NUL termination.
    crossdesk::RemoteAction clamped{};
    ok &= Expect(
        clamped.from_json(
            R"({"type":37,"screen_lock_status":{"locked":true,"platform":"12345678901234567890","reason":"12345678901234567890123456789012345"}})") &&
            std::string(clamped.screen_lock_st.platform) == "123456789012345" &&
            std::string(clamped.screen_lock_st.reason) ==
                "1234567890123456789012345678901",
        "ScreenLockStatusAction must safely clamp bounded platform/reason strings");

    // Malformed payloads must be rejected cleanly.
    crossdesk::RemoteAction bad{};
    const std::string huge_str(257, 'a');
    ok &= Expect(
        !bad.from_json(R"({"type":37})") &&
            !bad.from_json(R"({"type":37,"screen_lock_status":{}})") &&
            !bad.from_json(R"({"type":37,"screen_lock_status":{"locked":"true"}})") &&
            !bad.from_json(R"({"type":37,"screen_lock_status":{"locked":true,"default_mode":2}})") &&
            !bad.from_json(R"({"type":37,"screen_lock_status":{"locked":true,"cooldown_remaining_ms":-1}})") &&
            !bad.from_json(R"({"type":37,"screen_lock_status":{"locked":true,"platform":123}})") &&
            !bad.from_json(R"({"type":37,"screen_lock_status":{"locked":true,"platform":")" +
                           huge_str + R"("}})") &&
            !bad.from_json(R"({"type":37,"screen_lock_status":{"locked":true,"reason":")" +
                           huge_str + R"("}})"),
        "malformed ScreenLockStatusAction payloads must be rejected");
  }

  {
    // Remote CLI shell stream name, HostInfo extensions, and binary frame codec.
    ok &= Expect(std::string(crossdesk::kShellStream) == "shell",
                 "kShellStream must be \"shell\"");

    // HostInfo remote shell capability & shell_only roundtrip.
    crossdesk::RemoteAction hi = crossdesk::MakeHostInformation(
        "shell-host", {}, false, "1.8.5", crossdesk::HostPlatform::Linux);
    hi.i.shell_only = true;
    hi.i.supports_remote_shell = true;
    hi.i.remote_shell_allowed = true;
    std::strcpy(hi.i.remote_shell_default, "bash");
    const std::string hi_json = hi.to_json();
    crossdesk::FreeRemoteAction(hi);

    crossdesk::RemoteAction hi_decoded{};
    ok &= Expect(hi_decoded.from_json(hi_json) &&
                     hi_decoded.type == crossdesk::ControlType::host_infomation &&
                     hi_decoded.i.shell_only &&
                     hi_decoded.i.supports_remote_shell &&
                     hi_decoded.i.remote_shell_allowed &&
                     std::string(hi_decoded.i.remote_shell_default) == "bash",
                 "HostInfo remote shell fields roundtrip failed");
    crossdesk::FreeRemoteAction(hi_decoded);

    // Backward compatibility: legacy HostInfo omitting remote shell keys.
    crossdesk::RemoteAction legacy_hi = crossdesk::MakeHostInformation(
        "legacy-host", {}, false, "1.8.0", crossdesk::HostPlatform::Windows);
    const std::string legacy_json = legacy_hi.to_json();
    crossdesk::FreeRemoteAction(legacy_hi);
    ok &= Expect(legacy_json.find("shell_only") == std::string::npos &&
                     legacy_json.find("supports_remote_shell") == std::string::npos &&
                     legacy_json.find("remote_shell_allowed") == std::string::npos &&
                     legacy_json.find("remote_shell_default") == std::string::npos,
                 "default false/empty remote shell fields should be omitted on wire");

    // Shell protocol mode parsing & string conversion.
    using namespace crossdesk::shell_protocol;
    ok &= Expect(ParseRemoteShellMode("disabled") == RemoteShellMode::Disabled &&
                     ParseRemoteShellMode("OFF") == RemoteShellMode::Disabled &&
                     ParseRemoteShellMode("0") == RemoteShellMode::Disabled &&
                     ParseRemoteShellMode("prompt") == RemoteShellMode::Prompt &&
                     ParseRemoteShellMode("1") == RemoteShellMode::Prompt &&
                     ParseRemoteShellMode("enabled") == RemoteShellMode::Enabled &&
                     ParseRemoteShellMode("2") == RemoteShellMode::Enabled &&
                     !ParseRemoteShellMode("invalid").has_value() &&
                     std::string(RemoteShellModeName(RemoteShellMode::Disabled)) == "disabled" &&
                     std::string(RemoteShellModeName(RemoteShellMode::Prompt)) == "prompt" &&
                     std::string(RemoteShellModeName(RemoteShellMode::Enabled)) == "enabled",
                 "RemoteShellMode parse/format mismatch");

    // Open roundtrip.
    OpenRequest open_req{};
    open_req.shell = "zsh";
    open_req.cwd = "/tmp";
    open_req.term = "xterm-256color";
    open_req.cols = 120;
    open_req.rows = 40;
    open_req.login = true;
    const auto open_wire = EncodeOpen(7, open_req);
    FrameView fv{};
    OpenRequest open_out{};
    ok &= Expect(DecodeFrame(open_wire.data(), open_wire.size(), &fv) &&
                     fv.header.type == FrameType::Open &&
                     fv.header.session_id == 7 &&
                     DecodeOpen(fv, &open_out) &&
                     open_out.shell == "zsh" && open_out.cwd == "/tmp" &&
                     open_out.term == "xterm-256color" &&
                     open_out.cols == 120 && open_out.rows == 40 &&
                     open_out.login,
                 "shell_protocol Open roundtrip failed");

    // Opened roundtrip.
    OpenedResponse opened_resp{};
    opened_resp.shell = "bash";
    opened_resp.shell_path = "/bin/bash";
    opened_resp.pid = 4321;
    opened_resp.platform = "linux";
    opened_resp.pty = true;
    opened_resp.cols = 120;
    opened_resp.rows = 40;
    const auto opened_wire = EncodeOpened(7, opened_resp);
    OpenedResponse opened_out{};
    ok &= Expect(DecodeFrame(opened_wire.data(), opened_wire.size(), &fv) &&
                     DecodeOpened(fv, &opened_out) &&
                     opened_out.shell == "bash" &&
                     opened_out.shell_path == "/bin/bash" &&
                     opened_out.pid == 4321 &&
                     opened_out.platform == "linux" &&
                     opened_out.pty &&
                     opened_out.cols == 120 && opened_out.rows == 40,
                 "shell_protocol Opened roundtrip failed");

    // Exec roundtrip.
    ExecRequest exec_req{};
    exec_req.command = "uname -a";
    exec_req.args = {"-s", "-r"};
    exec_req.shell = "sh";
    exec_req.cwd = "/var/tmp";
    exec_req.timeout_sec = 30;
    const auto exec_wire = EncodeExec(9, exec_req);
    ExecRequest exec_out{};
    ok &= Expect(DecodeFrame(exec_wire.data(), exec_wire.size(), &fv) &&
                     DecodeExec(fv, &exec_out) &&
                     exec_out.command == "uname -a" &&
                     exec_out.args.size() == 2 && exec_out.args[0] == "-s" &&
                     exec_out.shell == "sh" && exec_out.cwd == "/var/tmp" &&
                     exec_out.timeout_sec == 30,
                 "shell_protocol Exec roundtrip failed");

    // Raw binary Stdin/Stdout/Stderr frames with NUL & high bytes + EOF flag.
    const char raw_bytes[] = {'A', '\0', '\x03', '\x7f', '\x1b', '[', '3', '1', 'm'};
    const auto stdin_wire = EncodeStdin(7, raw_bytes, sizeof(raw_bytes), true);
    ok &= Expect(DecodeFrame(stdin_wire.data(), stdin_wire.size(), &fv) &&
                     fv.header.type == FrameType::Stdin &&
                     fv.header.session_id == 7 &&
                     (fv.header.flags & kFlagEof) != 0 &&
                     fv.payload_size == sizeof(raw_bytes) &&
                     std::memcmp(fv.payload, raw_bytes, sizeof(raw_bytes)) == 0,
                 "shell_protocol Stdin raw binary roundtrip failed");
    const auto stdout_wire = EncodeStdout(7, raw_bytes, sizeof(raw_bytes), false);
    ok &= Expect(DecodeFrame(stdout_wire.data(), stdout_wire.size(), &fv) &&
                     fv.header.type == FrameType::Stdout &&
                     fv.header.flags == kFlagNone &&
                     fv.payload_size == sizeof(raw_bytes),
                 "shell_protocol Stdout roundtrip failed");
    const auto stderr_wire = EncodeStderr(7, "err", 3, true);
    ok &= Expect(DecodeFrame(stderr_wire.data(), stderr_wire.size(), &fv) &&
                     fv.header.type == FrameType::Stderr &&
                     (fv.header.flags & kFlagEof) != 0 &&
                     fv.payload_size == 3 &&
                     std::string_view(fv.payload, fv.payload_size) == "err",
                 "shell_protocol Stderr roundtrip failed");

    // Resize, Signal, Exit, Close, Error, WindowUpdate roundtrips.
    const auto resize_wire = EncodeResize(7, 132, 43);
    ResizeRequest resize_out{};
    ok &= Expect(DecodeFrame(resize_wire.data(), resize_wire.size(), &fv) &&
                     DecodeResize(fv, &resize_out) &&
                     resize_out.cols == 132 && resize_out.rows == 43,
                 "shell_protocol Resize roundtrip failed");

    const auto sig_wire = EncodeSignal(7, "SIGINT");
    SignalRequest sig_out{};
    ok &= Expect(DecodeFrame(sig_wire.data(), sig_wire.size(), &fv) &&
                     DecodeSignal(fv, &sig_out) && sig_out.signal == "SIGINT",
                 "shell_protocol Signal roundtrip failed");

    const auto exit_wire = EncodeExit(7, ExitEvent{124, "SIGKILL", true});
    ExitEvent exit_out{};
    ok &= Expect(DecodeFrame(exit_wire.data(), exit_wire.size(), &fv) &&
                     DecodeExit(fv, &exit_out) &&
                     exit_out.exit_code == 124 &&
                     exit_out.signal == "SIGKILL" && exit_out.timed_out,
                 "shell_protocol Exit roundtrip failed");

    const auto close_wire = EncodeClose(7, "peer_disconnected");
    CloseRequest close_out{};
    ok &= Expect(DecodeFrame(close_wire.data(), close_wire.size(), &fv) &&
                     DecodeClose(fv, &close_out) &&
                     close_out.reason == "peer_disconnected",
                 "shell_protocol Close roundtrip failed");

    const auto err_wire =
        EncodeError(7, kErrorLocalSystemForbidden, "No SYSTEM shell");
    ErrorEvent err_out{};
    ok &= Expect(DecodeFrame(err_wire.data(), err_wire.size(), &fv) &&
                     DecodeError(fv, &err_out) &&
                     err_out.code == kErrorLocalSystemForbidden &&
                     err_out.message == "No SYSTEM shell",
                 "shell_protocol Error roundtrip failed");

    const auto wu_wire = EncodeWindowUpdate(7, 65536);
    WindowUpdateEvent wu_out{};
    ok &= Expect(DecodeFrame(wu_wire.data(), wu_wire.size(), &fv) &&
                     DecodeWindowUpdate(fv, &wu_out) && wu_out.bytes == 65536,
                 "shell_protocol WindowUpdate roundtrip failed");

    // Malformed & out-of-bounds frame rejection.
    auto bad_magic = resize_wire;
    bad_magic[0] = 'X';
    auto bad_ver = resize_wire;
    bad_ver[2] = 99;
    auto bad_type = resize_wire;
    bad_type[3] = 0xFF;
    auto bad_flags = resize_wire;
    bad_flags[8] = 0x01;
    auto truncated = resize_wire;
    truncated.pop_back();
    ok &= Expect(!DecodeFrame(bad_magic.data(), bad_magic.size(), &fv) &&
                     !DecodeFrame(bad_ver.data(), bad_ver.size(), &fv) &&
                     !DecodeFrame(bad_type.data(), bad_type.size(), &fv) &&
                     !DecodeFrame(bad_flags.data(), bad_flags.size(), &fv) &&
                     !DecodeFrame(truncated.data(), truncated.size(), &fv) &&
                     EncodeFrame(FrameType::Stdin, 1, 0, "x",
                                 kMaxPayloadBytes + 1)
                         .empty() &&
                     EncodeSignal(1, "SIGBOGUS").empty() &&
                     EncodeOpen(0, open_req).empty(),
                 "malformed shell_protocol frames must be rejected");
  }
  return ok ? 0 : 1;
}
