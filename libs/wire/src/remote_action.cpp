#include <bounded_json.h>
#include <remote_action.h>
#include <display_resolution_preferences.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <nlohmann/json.hpp>

namespace crossdesk {
namespace {

using json = nlohmann::json;

json DisplayResolutionsJson(const std::vector<DisplayResolutionInfo>& displays) {
  json result = json::array();
  for (const auto& display : displays) {
    json modes = json::array();
    for (const auto& mode : display.modes)
      modes.push_back({{"width", mode.width}, {"height", mode.height}});
    auto value = DisplayResolutionPreferenceJson(display.CurrentPreference());
    value["display_id"] = display.display_id;
    value["modes"] = std::move(modes);
    result.push_back(std::move(value));
  }
  return result;
}

bool ReadInteger(const json& object, const char* key, int64_t min,
                 int64_t max, int64_t& result) {
  const auto& value = object.at(key);
  if (!value.is_number_integer() ||
      (value.is_number_unsigned() && value.get<uint64_t>() > uint64_t(max)))
    return false;
  result = value.get<int64_t>();
  return result >= min && result <= max;
}

bool ReadCursorImageId(const json& value, uint64_t& id) {
  if (value.is_number_unsigned()) {
    id = value.get<uint64_t>();
    return true;
  }
  if (!value.is_string()) return false;
  const auto& text = value.get_ref<const std::string&>();
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, id);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool ValidCursorImage(const CursorImage& image) {
  return image.image_id != 0 && image.width > 0 && image.height > 0 &&
         image.width <= kMaxCursorImageEdge && image.height <= kMaxCursorImageEdge &&
         std::isfinite(image.scale_factor) && image.scale_factor > 0 &&
         !image.data.empty() && image.data.size() <= kMaxCursorImageBase64;
}

bool ReadMouseDelta(const json& mouse, const char* key, float& delta) {
  const auto value = mouse.find(key);
  if (value == mouse.end()) {
    delta = 0.f;
    return true;
  }
  if (!value->is_number()) return false;
  delta = value->get<float>();
  return std::isfinite(delta);
}

bool ReadDisplayKey(const json& object, int& id, std::string& key) {
  int64_t index = 0;
  if (!ReadInteger(object, "display_id", 0, kMaxResolutionDisplays - 1, index))
    return false;
  key = object.at("display_key").get<std::string>();
  if (key.empty() || key.size() > 1024 || key.find('\0') != std::string::npos)
    return false;
  id = int(index);
  return true;
}

bool ReadDisplayResolutions(const json& values,
                            std::vector<DisplayResolutionInfo>& result) {
  result.clear();
  if (!values.is_array() || values.size() > kMaxResolutionDisplays) return false;
  for (const auto& value : values) {
    DisplayResolutionInfo display;
    if (!ReadDisplayKey(value, display.display_id, display.display_key) ||
        !ReadResolution(value, display.current) ||
        !ReadDisplayPixelSize(value, display.pixel_size)) return false;
    if (std::any_of(result.begin(), result.end(), [&](const auto& existing) {
          return existing.display_id == display.display_id;
        })) return false;
    const auto& modes = value.at("modes");
    if (!modes.is_array() || modes.size() > kMaxDisplayResolutionModes) return false;
    for (const auto& mode : modes) {
      DisplayResolution parsed;
      if (!ReadResolution(mode, parsed)) return false;
      if (std::find(display.modes.begin(), display.modes.end(), parsed) ==
          display.modes.end()) display.modes.push_back(parsed);
    }
    result.push_back(std::move(display));
  }
  return true;
}

void ResetHostInfo(HostInfo& info) {
  info.host_name[0] = '\0';
  info.host_name_size = 0;
  info.app_version[0] = '\0';
  info.platform = HostPlatform::Unknown;
  info.display_list = nullptr;
  info.display_num = 0;
  info.left = nullptr;
  info.top = nullptr;
  info.right = nullptr;
  info.bottom = nullptr;
  info.supports_privacy_screen = false;
  info.supports_video_settings = false;
  info.supports_microphone = false;
  info.supports_high_frame_rate = false;
  info.supports_video_codec_status = false;
  info.supports_text_input = false;
  info.supports_native_touch = false;
  info.supports_native_pen = false;
  info.uses_wayland_pointer = false;
  info.wayland_share_ended = false;
  info.supports_relative_mouse = false;
  info.supports_precise_wheel = false;
  info.supports_side_buttons = false;
  info.supports_display_windows = false;
  info.supports_display_input = false;
  info.supports_separate_display_cursor = false;
  info.display_windows_reported = false;
  info.supports_deskhub_preview = false;
  info.supports_deskhub_resolution = false;
  info.supports_deskhub_fps15 = false;
  info.supports_deskhub_bandwidth = false;
  info.supports_file_browser = false;
  info.supports_file_drag_out = false;
  info.supports_chunked_clipboard_text = false;
  info.supports_clipboard_write_ack = false;
  info.supports_file_clipboard = false;
  info.supports_clipboard_folders = false;
  info.supports_clipboard_images = false;
  info.file_clipboard_version = 0;
  info.supports_cursor_image = false;
  info.file_transfer_only = false;
  info.tunnel_only = false;
  info.supports_port_forward = false;
  info.port_forward_allowed = false;
  info.port_forward_lan_allowed = false;
  info.port_forward_version = 0;
  info.supports_remote_app = false;
  info.remote_app_only = false;
  info.remote_app_version = 0;
  info.supports_multi_remote_app = false;
  info.remote_app_max_slots = 0;
  info.supports_remote_app_resize = false;
  info.supports_remote_host_audio_mute = false;
  info.host_local_audio_muted = false;
  info.supports_hevc_444_encode = false;
  info.supports_hevc_444_decode = false;
  info.supports_auto_match_resolution = false;
  info.supports_hdr10_encode = false;
  info.supports_hdr10_decode = false;
  info.host_display_hdr_active = false;
  info.supports_remote_dpi = false;
  info.remote_update_supported = false;
  info.remote_update_silent_capable = false;
  info.remote_update_requires_local_auth = false;
  info.remote_update_current_version[0] = '\0';
  info.supports_gamepad = false;
  info.gamepad_max_slots = 0;
  info.gamepad_driver_status[0] = '\0';
  info.remote_update_only = false;
  info.supports_headless_remote_update = false;
  info.supports_extended_display = false;
  info.extended_display_driver_ready = false;
  info.extended_display_max_count = 0;
  info.extended_display_only = false;
  info.supports_extended_video_quality = false;
  info.shell_only = false;
  info.supports_remote_shell = false;
  info.remote_shell_allowed = false;
  info.remote_shell_default[0] = '\0';
}

void CopyBoundedUtf8(char* dst, std::size_t capacity, const std::string& src) {
  if (!dst || capacity == 0) return;
  std::size_t size = (std::min)({src.size(), src.find('\0'), capacity - 1});
  // Keep fixed-size UTF-8 fields from ending inside a multibyte character.
  while (size > 0 && size < src.size() &&
         (static_cast<unsigned char>(src[size]) & 0xC0) == 0x80) {
    --size;
  }
  std::memcpy(dst, src.data(), size);
  dst[size] = '\0';
}

std::string BoundedUtf8String(const std::string& src, std::size_t max_bytes) {
  if (max_bytes == 0 || src.empty()) return {};
  std::size_t size = (std::min)({src.size(), src.find('\0'), max_bytes});
  while (size > 0 && size < src.size() &&
         (static_cast<unsigned char>(src[size]) & 0xC0) == 0x80) {
    --size;
  }
  return src.substr(0, size);
}

bool ValidWireVersionString(const std::string& value, std::size_t max_len = 63) {
  if (value.size() > max_len || value.find('\0') != std::string::npos) return false;
  return std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return c >= 33 && c <= 126;
  });
}

bool ParseDisplayDpiAction(const json& value, DisplayDpiCommandAction& out) {
  if (value.is_string()) {
    const auto& s = value.get_ref<const std::string&>();
    if (s == "query") {
      out = DisplayDpiCommandAction::query;
      return true;
    }
    if (s == "set") {
      out = DisplayDpiCommandAction::set;
      return true;
    }
    return false;
  }
  if (value.is_number_integer()) {
    if (value.is_number_unsigned() && value.get<uint64_t>() > 1) return false;
    const int64_t v = value.get<int64_t>();
    if (v == 0) {
      out = DisplayDpiCommandAction::query;
      return true;
    }
    if (v == 1) {
      out = DisplayDpiCommandAction::set;
      return true;
    }
  }
  return false;
}

bool ParseRemoteUpdateActionValue(const json& value, RemoteUpdateAction& out) {
  if (value.is_string()) {
    const auto& s = value.get_ref<const std::string&>();
    if (s == "check_only") {
      out = RemoteUpdateAction::check_only;
      return true;
    }
    if (s == "start_upgrade") {
      out = RemoteUpdateAction::start_upgrade;
      return true;
    }
    return false;
  }
  if (value.is_number_integer()) {
    if (value.is_number_unsigned() && value.get<uint64_t>() > 1) return false;
    const int64_t v = value.get<int64_t>();
    if (v == 0) {
      out = RemoteUpdateAction::check_only;
      return true;
    }
    if (v == 1) {
      out = RemoteUpdateAction::start_upgrade;
      return true;
    }
  }
  return false;
}

bool ParseRemoteUpdateStageValue(const json& value, RemoteUpdateStage& out) {
  if (value.is_string()) {
    const auto& s = value.get_ref<const std::string&>();
    if (s == "idle") { out = RemoteUpdateStage::idle; return true; }
    if (s == "checking") { out = RemoteUpdateStage::checking; return true; }
    if (s == "up_to_date") { out = RemoteUpdateStage::up_to_date; return true; }
    if (s == "available") { out = RemoteUpdateStage::available; return true; }
    if (s == "downloading") { out = RemoteUpdateStage::downloading; return true; }
    if (s == "verifying") { out = RemoteUpdateStage::verifying; return true; }
    if (s == "ready_for_auth") { out = RemoteUpdateStage::ready_for_auth; return true; }
    if (s == "installing") { out = RemoteUpdateStage::installing; return true; }
    if (s == "restarting") { out = RemoteUpdateStage::restarting; return true; }
    if (s == "failed") { out = RemoteUpdateStage::failed; return true; }
    return false;
  }
  if (value.is_number_integer()) {
    constexpr uint64_t kMaxStage = static_cast<uint64_t>(RemoteUpdateStage::failed);
    if (value.is_number_unsigned() && value.get<uint64_t>() > kMaxStage) return false;
    const int64_t v = value.get<int64_t>();
    if (v < 0 || v > static_cast<int64_t>(kMaxStage)) return false;
    out = static_cast<RemoteUpdateStage>(v);
    return true;
  }
  return false;
}

bool ContainsForbiddenUpdateKeys(const json& obj) {
  static constexpr const char* kForbiddenKeys[] = {
      "url",           "download_url",   "installer_url", "package_url",
      "manifest_url",  "package_path",   "installer_path", "target_path",
      "file_path",     "command",        "args",
  };
  for (const char* key : kForbiddenKeys) {
    if (obj.contains(key)) return true;
  }
  return false;
}

bool ParseExtendedDisplayPlacementValue(const json& value,
                                        ExtendedDisplayPlacement& out) {
  if (value.is_string()) {
    return ParseExtendedDisplayPlacement(value.get_ref<const std::string&>(),
                                         &out);
  }
  if (value.is_number_integer()) {
    if (value.is_number_unsigned() &&
        value.get<uint64_t>() >
            static_cast<uint64_t>(ExtendedDisplayPlacement::bottom)) {
      return false;
    }
    const int64_t v = value.get<int64_t>();
    if (!ValidExtendedDisplayPlacement(v)) return false;
    out = static_cast<ExtendedDisplayPlacement>(v);
    return true;
  }
  return false;
}

bool ParseExtendedDisplayActionValue(const json& value,
                                     ExtendedDisplayAction& out) {
  if (value.is_string()) {
    return ParseExtendedDisplayAction(value.get_ref<const std::string&>(),
                                      &out);
  }
  if (value.is_number_integer()) {
    if (value.is_number_unsigned() &&
        value.get<uint64_t>() >
            static_cast<uint64_t>(ExtendedDisplayAction::install_driver)) {
      return false;
    }
    const int64_t v = value.get<int64_t>();
    if (!ValidExtendedDisplayAction(v)) return false;
    out = static_cast<ExtendedDisplayAction>(v);
    return true;
  }
  return false;
}

bool ParseExtendedDisplayStateValue(const json& value,
                                    ExtendedDisplayState& out) {
  if (value.is_string()) {
    return ParseExtendedDisplayState(value.get_ref<const std::string&>(), &out);
  }
  if (value.is_number_integer()) {
    if (value.is_number_unsigned() &&
        value.get<uint64_t>() >
            static_cast<uint64_t>(ExtendedDisplayState::failed)) {
      return false;
    }
    const int64_t v = value.get<int64_t>();
    if (!ValidExtendedDisplayState(v)) return false;
    out = static_cast<ExtendedDisplayState>(v);
    return true;
  }
  return false;
}

void CopyHostName(HostInfo& info, const std::string& host_name) {
  std::size_t size = std::min(
      {host_name.size(), host_name.find('\0'), sizeof(info.host_name) - 1});
  // Keep the fixed-size UTF-8 field from ending inside a multibyte character.
  while (size > 0 && size < host_name.size() &&
         (static_cast<unsigned char>(host_name[size]) & 0xC0) == 0x80) {
    --size;
  }
  std::memcpy(info.host_name, host_name.data(), size);
  info.host_name[size] = '\0';
  info.host_name_size = size;
}

bool AllocateHostDisplays(HostInfo& info, std::size_t count) {
  if (count == 0) return true;
  if (count > static_cast<std::size_t>(kMaxResolutionDisplays)) return false;

  info.display_list = static_cast<char**>(std::calloc(count, sizeof(char*)));
  info.left = static_cast<int*>(std::malloc(count * sizeof(int)));
  info.top = static_cast<int*>(std::malloc(count * sizeof(int)));
  info.right = static_cast<int*>(std::malloc(count * sizeof(int)));
  info.bottom = static_cast<int*>(std::malloc(count * sizeof(int)));
  return info.display_list && info.left && info.top && info.right &&
         info.bottom;
}

char* DuplicateString(const std::string& value) {
  char* copy = static_cast<char*>(std::malloc(value.size() + 1));
  if (copy == nullptr) return nullptr;
  std::memcpy(copy, value.data(), value.size());
  copy[value.size()] = '\0';
  return copy;
}

}  // namespace

bool ParseDisplayResolutionPreferences(
    const std::string& text, std::vector<DisplayResolutionPreference>& result) {
  return text.size() <= 65536 && WithinJsonDepth(text) &&
      ReadDisplayResolutionPreferences(json::parse(text, nullptr, false), result);
}

const char* HostPlatformName(HostPlatform platform) {
  switch (platform) {
    case HostPlatform::Windows: return "windows";
    case HostPlatform::MacOS: return "macos";
    case HostPlatform::Linux: return "linux";
    case HostPlatform::IOS: return "ios";
    case HostPlatform::Android: return "android";
    case HostPlatform::HarmonyOS: return "harmonyos";
    default: return "unknown";
  }
}

HostPlatform ParseHostPlatform(const std::string& platform) {
  if (platform == "windows") return HostPlatform::Windows;
  if (platform == "macos") return HostPlatform::MacOS;
  if (platform == "linux") return HostPlatform::Linux;
  if (platform == "ios") return HostPlatform::IOS;
  if (platform == "android") return HostPlatform::Android;
  if (platform == "harmonyos") return HostPlatform::HarmonyOS;
  return HostPlatform::Unknown;
}

const char* RemoteUpdateActionName(RemoteUpdateAction action) {
  switch (action) {
    case RemoteUpdateAction::check_only: return "check_only";
    case RemoteUpdateAction::start_upgrade: return "start_upgrade";
    default: return "";
  }
}

const char* RemoteUpdateStageName(RemoteUpdateStage stage) {
  switch (stage) {
    case RemoteUpdateStage::idle: return "idle";
    case RemoteUpdateStage::checking: return "checking";
    case RemoteUpdateStage::up_to_date: return "up_to_date";
    case RemoteUpdateStage::available: return "available";
    case RemoteUpdateStage::downloading: return "downloading";
    case RemoteUpdateStage::verifying: return "verifying";
    case RemoteUpdateStage::ready_for_auth: return "ready_for_auth";
    case RemoteUpdateStage::installing: return "installing";
    case RemoteUpdateStage::restarting: return "restarting";
    case RemoteUpdateStage::failed: return "failed";
    default: return "";
  }
}

RemoteAction MakeHostInformation(const std::string& host_name,
                                 const std::vector<HostDisplay>& displays,
                                 bool supports_privacy_screen,
                                 const std::string& app_version,
                                 HostPlatform platform) {
  RemoteAction action{};
  action.type = ControlType::host_infomation;
  ResetHostInfo(action.i);

  const std::size_t count = displays.size();
  if (AllocateHostDisplays(action.i, count)) {
    action.i.display_num = count;
    for (std::size_t index = 0; index < count; ++index) {
      const HostDisplay& display = displays[index];
      action.i.display_list[index] = DuplicateString(display.name);
      action.i.left[index] = display.left;
      action.i.top[index] = display.top;
      action.i.right[index] = display.right;
      action.i.bottom[index] = display.bottom;
    }
  } else {
    FreeRemoteAction(action);
  }

  action.i.supports_privacy_screen = supports_privacy_screen;
  action.i.platform = platform;
  CopyHostName(action.i, host_name);
  // Never advertise a truncated version as a different, valid release.
  if (app_version.size() < sizeof(action.i.app_version) &&
      app_version.find('\0') == std::string::npos) {
    std::memcpy(action.i.app_version, app_version.c_str(), app_version.size() + 1);
  }
  return action;
}

std::string RemoteAction::to_json() const { return ToJson(*this); }

bool RemoteAction::from_json(const std::string& json_string) {
  RemoteAction temporary{};
  if (!FromJson(json_string, temporary)) return false;
  *this = temporary;
  return true;
}

std::string RemoteAction::ToJson(const RemoteAction& action) {
  if (action.type == ControlType::invalid) return {};

  json object;
  object["type"] = action.type;
  switch (action.type) {
    case ControlType::touch_frame: {
      auto points = json::array();
      if (action.touch_display < 0 || action.contacts.size() > kMaxTouchContacts) return {};
      uint32_t used = 0;
      for (const auto& p : action.contacts) {
        if (p.id < 0 || p.id > 31 || (used & (1u << p.id)) ||
            p.phase < TouchPhase::down || p.phase > TouchPhase::cancel ||
            !std::isfinite(p.x) || !std::isfinite(p.y) ||
            p.x < 0 || p.x > 1 || p.y < 0 || p.y > 1) return {};
        used |= 1u << p.id;
        if (p.pen) {
          const auto& pen = *p.pen;
          if (action.contacts.size() != 1 || !std::isfinite(pen.pressure) ||
              pen.pressure < 0 || pen.pressure > 1 || pen.tilt_x < -90 || pen.tilt_x > 90 ||
              pen.tilt_y < -90 || pen.tilt_y > 90 || (pen.flags & ~(pen_barrel | pen_eraser))) return {};
          points.push_back({p.id, int(p.phase), p.x, p.y, pen.pressure, pen.tilt_x, pen.tilt_y, pen.flags});
        } else {
          points.push_back({p.id, int(p.phase), p.x, p.y});
        }
      }
      object["contacts"] = std::move(points);
      object["display"] = action.touch_display;
      break;
    }
    case ControlType::mouse:
      if (!ValidWheelSteps(action.m.s)) return {};
      object["mouse"] = {{"x", action.m.x},
                         {"y", action.m.y},
                         {"s", action.m.s},
                         {"flag", action.m.flag}};
      if (action.mouse_click_compatibility && !action.m.relative && action.m.flag == MouseFlag::left_up)
        object["mouse"]["compat_click"] = true;
      if ((action.m.flag == MouseFlag::wheel_vertical || action.m.flag == MouseFlag::wheel_horizontal)
          && action.m.wheel_delta != 0) {
        object["mouse"]["wheel_delta"] = action.m.wheel_delta;
      }
      if (action.m.relative) {
        object["mouse"]["relative"] = true;
        if (action.m.flag == MouseFlag::move) {
          object["mouse"]["dx"] = action.m.dx;
          object["mouse"]["dy"] = action.m.dy;
        }
      }
      if (action.mouse_display != -1) {
        if (action.m.relative || action.mouse_display < 0 ||
            action.mouse_display >= kMaxResolutionDisplays) return {};
        object["mouse"]["display"] = action.mouse_display;
      }
      if (action.remote_app_slot >= 0) {
        if (action.m.relative || action.remote_app_slot > 15) return {};
        object["mouse"]["remote_app_slot"] = action.remote_app_slot;
      }
      if (action.pointer_sequence) object["mouse"]["seq"] = action.pointer_sequence;
      break;
    case ControlType::text_input:
      if (action.text.empty() || action.text.size() > kMaxTextInputBytes ||
          action.text.find('\0') != std::string::npos) return {};
      object["text"] = action.text;
      break;
    case ControlType::keyboard:
      object["keyboard"] = {{"key_value", action.k.key_value},
                            {"scan_code", action.k.scan_code},
                            {"extended", action.k.extended},
                            {"flag", action.k.flag}};
      break;
    case ControlType::keyboard_state: {
      json keys = json::array();
      const std::size_t pressed_count =
          std::min(action.ks.pressed_count, kMaxKeyboardStateKeys);
      for (std::size_t index = 0; index < pressed_count; ++index) {
        keys.push_back(
            {{"key_value", action.ks.pressed_keys[index].key_value},
             {"scan_code", action.ks.pressed_keys[index].scan_code},
             {"extended", action.ks.pressed_keys[index].extended}});
      }
      auto& state = object["keyboard_state"];
      state = {{"seq", action.ks.seq}, {"pressed_keys", keys}};
      const auto& locks = action.keyboard_locks;
      if (locks.caps) state["caps_lock"] = *locks.caps;
      if (locks.num) state["num_lock"] = *locks.num;
      if (locks.scroll) state["scroll_lock"] = *locks.scroll;
      break;
    }
    case ControlType::cursor_state:
      object["cursor_state"] =
          {{"seq", action.cs.seq},
           {"visible", action.cs.visible},
           {"shape", static_cast<int>(action.cs.shape)},
           {"position_valid", action.cs.position_valid},
           {"x", action.cs.x},
           {"y", action.cs.y},
           {"visual_offset_x", action.cs.visual_offset_x},
           {"visual_offset_y", action.cs.visual_offset_y},
           {"display_id", action.cs.display_id},
           {"position_update", action.cs.position_update},
           {"render_mode", static_cast<int>(action.cs.render_mode)},
           {"hidden_reason", static_cast<int>(action.cs.hidden_reason)}};
      if (action.cs.image_id != 0)
        object["cursor_state"]["image_id"] = std::to_string(action.cs.image_id);
      if (action.remote_app_slot >= 0) {
        if (action.remote_app_slot > 15) return {};
        object["cursor_state"]["remote_app_slot"] = action.remote_app_slot;
      }
      break;
    case ControlType::cursor_image: {
      const auto& image = action.cursor_bitmap;
      if (!ValidCursorImage(image) || image.hotspot_x < 0 || image.hotspot_y < 0 ||
          image.hotspot_x > int32_t(image.width) || image.hotspot_y > int32_t(image.height))
        return {};
      object.update({{"image_id", std::to_string(image.image_id)},
                     {"width", image.width}, {"height", image.height},
                     {"hotspot_x", image.hotspot_x}, {"hotspot_y", image.hotspot_y},
                     {"scale_factor", image.scale_factor}, {"encoding", "png"},
                     {"data", image.data}});
      // Keep the PNG usable by peers with the original message size limit.
      if (!image.and_xor_mask.empty() &&
          image.and_xor_mask.size() <= kMaxCursorImageBase64 - image.data.size())
        object["and_xor_mask"] = image.and_xor_mask;
      break;
    }
    case ControlType::video_codec_status:
      object["video_codec"] = {{"encoder", action.vcs.encoder}};
      if (action.vcs.capture_method[0])
        object["video_codec"]["capture_method"] = action.vcs.capture_method;
      if (action.vcs.hevc_timeout_stream[0])
        object["video_codec"]["hevc_timeout_stream"] = action.vcs.hevc_timeout_stream;
      break;
    case ControlType::display_resolution:
    case ControlType::display_resolution_status: {
      const auto& change = action.resolution_change;
      if (!ValidDisplayResolution(change.resolution) || change.request_id == 0 ||
          change.display_id < 0 || change.display_id >= kMaxResolutionDisplays ||
          change.display_key.empty() || change.display_key.size() > 1024 ||
          change.display_key.find('\0') != std::string::npos) return {};
      object["display_resolution"] = {
          {"display_id", change.display_id}, {"display_key", change.display_key},
          {"width", change.resolution.width}, {"height", change.resolution.height},
          {"request_id", change.request_id}, {"accepted", change.accepted}};
      if (action.type == ControlType::display_resolution_status)
        object["display_resolutions"] = DisplayResolutionsJson(action.display_resolutions);
      break;
    }
    case ControlType::video_settings:
    case ControlType::video_settings_status:
      if (!ValidVideoSettings(action.vs)) return {};
      object["video_settings"] = {{"quality", action.vs.quality},
                                  {"frame_rate", action.vs.frame_rate},
                                  {"preference", action.vs.preference},
                                  {"request_id", action.vs.request_id},
                                  {"accepted", action.vs.accepted}};
      if (action.vs.chroma_444) {
        object["video_settings"]["chroma_444"] = true;
      }
      if (action.vs.hdr_10bit) {
        object["video_settings"]["hdr_10bit"] = true;
      }
      if (action.type == ControlType::video_settings_status &&
          action.vs.hdr_reason[0] != '\0') {
        std::size_t raw_len = 0;
        while (raw_len < sizeof(action.vs.hdr_reason) &&
               action.vs.hdr_reason[raw_len] != '\0') {
          ++raw_len;
        }
        const std::string bounded = BoundedUtf8String(
            std::string(action.vs.hdr_reason, raw_len),
            sizeof(action.vs.hdr_reason) - 1);
        if (!bounded.empty()) {
          object["video_settings"]["hdr_reason"] = bounded;
        }
      }
      break;
    case ControlType::audio_capture:
      object["audio_capture"] = action.a;
      break;
    case ControlType::host_audio_command:
      object["host_audio_command"] = {
          {"mute_local_output", action.hac.mute_local_output},
          {"request_id", action.hac.request_id}};
      break;
    case ControlType::host_audio_status: {
      std::size_t reason_len = 0;
      while (reason_len < sizeof(action.has.reason) - 1 &&
             action.has.reason[reason_len] != '\0') {
        ++reason_len;
      }
      while (reason_len > 0 && reason_len < sizeof(action.has.reason) &&
             (static_cast<unsigned char>(action.has.reason[reason_len]) & 0xC0) == 0x80) {
        --reason_len;
      }
      object["host_audio_status"] = {
          {"supported", action.has.supported},
          {"muted", action.has.muted},
          {"revision", action.has.revision},
          {"failed", action.has.failed},
          {"reason", std::string(action.has.reason, reason_len)}};
      break;
    }
    case ControlType::auto_match_resolution_command: {
      if (action.amr.enabled &&
          !ValidDisplayResolution({action.amr.target_width, action.amr.target_height})) {
        return {};
      }
      object["auto_match_resolution"] = {
          {"enabled", action.amr.enabled},
          {"target_width", action.amr.enabled ? action.amr.target_width : 0},
          {"target_height", action.amr.enabled ? action.amr.target_height : 0},
          {"allow_virtual_display", action.amr.allow_virtual_display},
          {"request_id", action.amr.request_id}};
      break;
    }
    case ControlType::auto_match_resolution_status: {
      std::size_t reason_len = 0;
      while (reason_len < sizeof(action.amrs.reason) - 1 &&
             action.amrs.reason[reason_len] != '\0') {
        ++reason_len;
      }
      while (reason_len > 0 && reason_len < sizeof(action.amrs.reason) &&
             (static_cast<unsigned char>(action.amrs.reason[reason_len]) & 0xC0) == 0x80) {
        --reason_len;
      }
      object["auto_match_resolution_status"] = {
          {"supported", action.amrs.supported},
          {"active", action.amrs.active},
          {"mode", static_cast<int>(action.amrs.mode)},
          {"applied_width", action.amrs.applied_width},
          {"applied_height", action.amrs.applied_height},
          {"request_id", action.amrs.request_id},
          {"failed", action.amrs.failed},
          {"reason", std::string(action.amrs.reason, reason_len)}};
      break;
    }
    case ControlType::display_dpi_command: {
      const auto& cmd = action.display_dpi_cmd;
      if (cmd.display_id < 0 || cmd.display_id >= kMaxResolutionDisplays ||
          cmd.display_key.size() > 1024 ||
          cmd.display_key.find('\0') != std::string::npos) {
        return {};
      }
      const char* action_name = nullptr;
      if (cmd.action == DisplayDpiCommandAction::query) {
        action_name = "query";
      } else if (cmd.action == DisplayDpiCommandAction::set) {
        if (cmd.dpi_percent < kMinWireDisplayDpiPercent ||
            cmd.dpi_percent > kMaxWireDisplayDpiPercent) {
          return {};
        }
        action_name = "set";
      } else {
        return {};
      }
      object["display_dpi_command"] = {
          {"action", action_name},
          {"display_id", cmd.display_id},
          {"display_key", cmd.display_key},
          {"dpi_percent",
           cmd.action == DisplayDpiCommandAction::set ? cmd.dpi_percent : 0},
          {"request_id", cmd.request_id}};
      break;
    }
    case ControlType::display_dpi_status: {
      const auto& st = action.display_dpi_st;
      if (st.display_id < 0 || st.display_id >= kMaxResolutionDisplays ||
          st.display_key.size() > 1024 ||
          st.display_key.find('\0') != std::string::npos ||
          st.supported_dpi_scales.size() > kMaxWireDisplayDpiScales) {
        return {};
      }
      if ((st.current_dpi_percent != 0 &&
           (st.current_dpi_percent < kMinWireDisplayDpiPercent ||
            st.current_dpi_percent > kMaxWireObservedDpiPercent)) ||
          (st.recommended_dpi_percent != 0 &&
           (st.recommended_dpi_percent < kMinWireDisplayDpiPercent ||
            st.recommended_dpi_percent > kMaxWireObservedDpiPercent))) {
        return {};
      }
      json scales = json::array();
      for (int scale : st.supported_dpi_scales) {
        if (scale < kMinWireDisplayDpiPercent || scale > kMaxWireDisplayDpiPercent) {
          return {};
        }
        scales.push_back(scale);
      }
      object["display_dpi_status"] = {
          {"display_id", st.display_id},
          {"display_key", st.display_key},
          {"supported", st.supported},
          {"current_dpi_percent", st.current_dpi_percent},
          {"recommended_dpi_percent", st.recommended_dpi_percent},
          {"supported_dpi_scales", std::move(scales)},
          {"request_id", st.request_id},
          {"accepted", st.accepted},
          {"failed", st.failed},
          {"reason", BoundedUtf8String(st.reason, 255)}};
      break;
    }
    case ControlType::remote_update_command: {
      const auto& cmd = action.remote_update_cmd;
      const char* action_name = RemoteUpdateActionName(cmd.action);
      if (!action_name || action_name[0] == '\0') return {};
      object["remote_update_command"] = {
          {"action", action_name},
          {"request_id", cmd.request_id}};
      break;
    }
    case ControlType::remote_update_status: {
      const auto& st = action.remote_update_st;
      const char* stage_name = RemoteUpdateStageName(st.stage);
      if (!stage_name || stage_name[0] == '\0' ||
          !ValidWireVersionString(st.latest_version) ||
          st.download_percent < 0 || st.download_percent > 100 ||
          st.estimated_restart_seconds < 0 ||
          st.estimated_restart_seconds > kMaxWireEstimatedRestartSeconds) {
        return {};
      }
      object["remote_update_status"] = {
          {"stage", stage_name},
          {"request_id", st.request_id},
          {"latest_version", st.latest_version},
          {"download_percent", st.download_percent},
          {"estimated_restart_seconds", st.estimated_restart_seconds},
          {"silent_capable", st.silent_capable},
          {"requires_local_auth", st.requires_local_auth},
          {"reason", BoundedUtf8String(st.reason, 255)}};
      break;
    }
    case ControlType::gamepad_state: {
      const auto& gp = action.gamepad;
      if (!ValidGamepadState(gp)) return {};
      object["gamepad_state"] = {
          {"slot", gp.slot},
          {"connected", gp.connected},
          {"sequence", gp.sequence},
          {"buttons", gp.buttons},
          {"left_x", gp.left_x},
          {"left_y", gp.left_y},
          {"right_x", gp.right_x},
          {"right_y", gp.right_y},
          {"left_trigger", gp.left_trigger},
          {"right_trigger", gp.right_trigger}};
      break;
    }
    case ControlType::gamepad_rumble: {
      const auto& rb = action.rumble;
      if (!ValidGamepadRumble(rb)) return {};
      object["gamepad_rumble"] = {
          {"slot", rb.slot},
          {"large_motor", rb.large_motor},
          {"small_motor", rb.small_motor},
          {"duration_ms", ClampGamepadRumbleDuration(rb.duration_ms)}};
      break;
    }
    case ControlType::gamepad_host_status: {
      const auto& st = action.gamepad_status;
      if (!ValidGamepadHostStatus(st)) return {};
      object["gamepad_host_status"] = {
          {"supported", st.supported},
          {"driver_status", st.driver_status},
          {"active_slots", st.active_slots},
          {"reason", BoundedUtf8String(st.reason, kMaxGamepadReasonBytes - 1)}};
      break;
    }
    case ControlType::extended_display_command: {
      const auto& cmd = action.extended_display_cmd;
      if (!ValidExtendedDisplayCommand(cmd)) return {};
      const char* action_name = ExtendedDisplayActionName(cmd.action);
      const char* placement_name = ExtendedDisplayPlacementName(cmd.placement);
      if (!action_name || action_name[0] == '\0' || !placement_name ||
          placement_name[0] == '\0') {
        return {};
      }
      json cmd_json = {
          {"action", action_name},
          {"request_id", cmd.request_id},
          {"placement", placement_name},
          {"width", cmd.width},
          {"height", cmd.height},
          {"refresh_rate", cmd.refresh_rate},
          {"dpi_percent", cmd.dpi_percent},
          {"allow_input", cmd.allow_input}};
      if (cmd.has_custom_position) {
        cmd_json["custom_left"] = cmd.custom_left;
        cmd_json["custom_top"] = cmd.custom_top;
      }
      object["extended_display_command"] = std::move(cmd_json);
      break;
    }
    case ControlType::extended_display_status: {
      const auto& st = action.extended_display_st;
      if (!ValidExtendedDisplayStatus(st)) return {};
      const char* state_name = ExtendedDisplayStateName(st.state);
      const char* placement_name = ExtendedDisplayPlacementName(st.placement);
      if (!state_name || state_name[0] == '\0' || !placement_name ||
          placement_name[0] == '\0') {
        return {};
      }
      json st_json = {
          {"state", state_name},
          {"request_id", st.request_id},
          {"placement", placement_name},
          {"applied_width", st.applied_width},
          {"applied_height", st.applied_height},
          {"refresh_rate", st.refresh_rate},
          {"left", st.left},
          {"top", st.top},
          {"right", st.right},
          {"bottom", st.bottom},
          {"allow_input", st.allow_input},
          {"reason",
           BoundedUtf8String(st.reason, kMaxExtendedDisplayReasonBytes - 1)}};
      if (st.dpi_percent > 0) {
        st_json["dpi_percent"] = st.dpi_percent;
      }
      object["extended_display_status"] = std::move(st_json);
      break;
    }
    case ControlType::screen_lock_status: {
      const auto& st = action.screen_lock_st;
      if (st.default_mode > 1) return {};
      std::size_t platform_len = 0;
      while (platform_len < sizeof(st.platform) &&
             st.platform[platform_len] != '\0') {
        ++platform_len;
      }
      std::size_t reason_len = 0;
      while (reason_len < sizeof(st.reason) && st.reason[reason_len] != '\0') {
        ++reason_len;
      }
      object["screen_lock_status"] = {
          {"locked", st.locked},
          {"unlockable", st.unlockable},
          {"password_supported", st.password_supported},
          {"pin_supported", st.pin_supported},
          {"default_mode", st.default_mode},
          {"cooldown_remaining_ms", st.cooldown_remaining_ms},
          {"revision", st.revision},
          {"platform",
           BoundedUtf8String(std::string(st.platform, platform_len),
                             sizeof(st.platform) - 1)},
          {"reason", BoundedUtf8String(std::string(st.reason, reason_len),
                                       sizeof(st.reason) - 1)}};
      break;
    }
    case ControlType::disconnect_lock_request:
    case ControlType::disconnect_lock_result:
      object["request_id"] = action.lock_request_id;
      if (action.type == ControlType::disconnect_lock_result) object["accepted"] = action.lock_accepted;
      break;
    case ControlType::microphone_request:
    case ControlType::microphone_status:
      object["microphone"] = {{"request_id", action.microphone.request_id},
                              {"state", static_cast<int>(action.microphone.state)}};
      break;
    case ControlType::display_windows:
      object["displays"] = action.window_displays;
      if (action.separate_display_cursor) object["separate_cursor"] = true;
      break;
    case ControlType::display_id:
      object["display_id"] = action.d;
      break;
    case ControlType::service_status:
      object["service_status"] =
          {{"available", action.ss.available},
           {"interactive_stage", action.ss.interactive_stage}};
      break;
    case ControlType::service_command:
      object["service_command"] = {{"flag", action.c.flag}};
      break;
    case ControlType::privacy_command:
      object["privacy_command"] = {{"flag", action.pc.flag},
                                   {"block_local_input", action.pc.block_local_input}};
      break;
    case ControlType::privacy_status:
      object["privacy_status"] = {{"state", action.ps.state},
          {"supported", action.ps.supported},
          {"input_block_supported", action.ps.input_block_supported},
          {"overlay_active", action.ps.overlay_active},
          {"input_blocked", action.ps.input_blocked},
          {"remote_paused", action.ps.remote_paused},
          {"revision", action.ps.revision}, {"reason", action.ps.reason},
          {"local_unlock_revision", action.ps.local_unlock_revision}};
      if (action.ps.physical_displays_off)
        object["privacy_status"]["physical_displays_off"] = true;
      if (action.ps.supported && action.ps.lock_screen_supported)
        object["privacy_status"]["lock_screen_supported"] = true;
      break;
    case ControlType::host_infomation: {
      json displays = json::array();
      for (std::size_t index = 0; index < action.i.display_num; ++index) {
        displays.push_back(
            {{"name", action.i.display_list ? action.i.display_list[index]
                                             : ""},
             {"left", action.i.left ? action.i.left[index] : 0},
             {"top", action.i.top ? action.i.top[index] : 0},
             {"right", action.i.right ? action.i.right[index] : 0},
             {"bottom", action.i.bottom ? action.i.bottom[index] : 0}});
      }
      object["host_info"] = {
          {"host_name", action.i.host_name},
          {"app_version", action.i.app_version},
          {"platform", HostPlatformName(action.i.platform)},
          {"display_num", action.i.display_num},
          {"displays", displays},
          {"supports_privacy_screen", action.i.supports_privacy_screen},
          {"supports_video_settings", action.i.supports_video_settings},
          {"supports_microphone", action.i.supports_microphone},
          {"supports_high_frame_rate", action.i.supports_high_frame_rate},
          {"supports_video_codec_status", action.i.supports_video_codec_status},
          {"supports_text_input", action.i.supports_text_input},
          {"supports_native_touch", action.i.supports_native_touch},
          {"supports_native_pen", action.i.supports_native_pen},
          {"supports_display_windows", action.i.supports_display_windows},
          {"supports_display_input", action.i.supports_display_input},
          {"supports_separate_display_cursor", action.i.supports_separate_display_cursor},
          {"supports_relative_mouse", action.i.supports_relative_mouse},
          {"supports_precise_wheel", action.i.supports_precise_wheel},
          {"supports_side_buttons", action.i.supports_side_buttons},
          {"supports_deskhub_preview", action.i.supports_deskhub_preview},
          {"supports_deskhub_resolution", action.i.supports_deskhub_resolution},
          {"supports_deskhub_fps15", action.i.supports_deskhub_fps15},
          {"supports_deskhub_bandwidth", action.i.supports_deskhub_bandwidth},
          {"supports_file_browser", action.i.supports_file_browser},
          {"supports_file_drag_out", action.i.supports_file_drag_out},
          {"supports_clipboard_write_ack", action.i.supports_clipboard_write_ack},
          {"supports_chunked_clipboard_text", action.i.supports_chunked_clipboard_text},
          {"supports_file_clipboard", action.i.supports_file_clipboard},
          {"supports_clipboard_folders", action.i.supports_clipboard_folders},
          {"supports_clipboard_images", action.i.supports_clipboard_images},
          {"file_clipboard_version", action.i.file_clipboard_version},
          {"supports_cursor_image", action.i.supports_cursor_image}};
      if (action.prefers_ime_keys.has_value())
        object["host_info"]["prefers_ime_keys"] = *action.prefers_ime_keys;
      if (action.lock_on_disconnect.has_value()) {
        object["host_info"]["lock_on_disconnect"] = *action.lock_on_disconnect;
        if (action.other_controllers_connected) object["host_info"]["other_controllers_connected"] = true;
      }
      if (action.i.uses_wayland_pointer) object["host_info"]["uses_wayland_pointer"] = true;
      if (action.i.wayland_share_ended) object["host_info"]["wayland_share_ended"] = true;
      if (action.i.file_transfer_only) object["host_info"]["file_transfer_only"] = true;
      if (action.i.tunnel_only) object["host_info"]["tunnel_only"] = true;
      if (action.i.supports_port_forward)
        object["host_info"]["supports_port_forward"] = true;
      if (action.i.port_forward_allowed)
        object["host_info"]["port_forward_allowed"] = true;
      if (action.i.port_forward_lan_allowed)
        object["host_info"]["port_forward_lan_allowed"] = true;
      if (action.i.port_forward_version > 0)
        object["host_info"]["port_forward_version"] = action.i.port_forward_version;
      if (action.i.supports_remote_app)
        object["host_info"]["supports_remote_app"] = true;
      if (action.i.remote_app_only)
        object["host_info"]["remote_app_only"] = true;
      if (action.i.remote_app_version > 0)
        object["host_info"]["remote_app_version"] = action.i.remote_app_version;
      if (action.i.supports_multi_remote_app)
        object["host_info"]["supports_multi_remote_app"] = true;
      if (action.i.remote_app_max_slots > 0 && action.i.remote_app_max_slots <= 16)
        object["host_info"]["remote_app_max_slots"] = action.i.remote_app_max_slots;
      if (action.i.supports_remote_app_resize)
        object["host_info"]["supports_remote_app_resize"] = true;
      if (action.i.supports_remote_host_audio_mute)
        object["host_info"]["supports_remote_host_audio_mute"] = true;
      if (action.i.supports_remote_host_audio_mute ||
          action.i.host_local_audio_muted)
        object["host_info"]["host_local_audio_muted"] =
            action.i.host_local_audio_muted;
      if (action.i.supports_hevc_444_encode)
        object["host_info"]["supports_hevc_444_encode"] = true;
      if (action.i.supports_hevc_444_decode)
        object["host_info"]["supports_hevc_444_decode"] = true;
      if (action.i.supports_auto_match_resolution)
        object["host_info"]["supports_auto_match_resolution"] = true;
      if (action.i.supports_hdr10_encode)
        object["host_info"]["supports_hdr10_encode"] = true;
      if (action.i.supports_hdr10_decode)
        object["host_info"]["supports_hdr10_decode"] = true;
      if (action.i.host_display_hdr_active)
        object["host_info"]["host_display_hdr_active"] = true;
      if (action.i.supports_remote_dpi)
        object["host_info"]["supports_remote_dpi"] = true;
      if (action.i.remote_update_supported)
        object["host_info"]["remote_update_supported"] = true;
      if (action.i.remote_update_silent_capable)
        object["host_info"]["remote_update_silent_capable"] = true;
      if (action.i.remote_update_requires_local_auth)
        object["host_info"]["remote_update_requires_local_auth"] = true;
      if (action.i.remote_update_current_version[0] != '\0') {
        std::size_t ver_len = 0;
        while (ver_len < sizeof(action.i.remote_update_current_version) &&
               action.i.remote_update_current_version[ver_len] != '\0') {
          ++ver_len;
        }
        const std::string cur_ver(action.i.remote_update_current_version, ver_len);
        if (ValidWireVersionString(
                cur_ver, sizeof(action.i.remote_update_current_version) - 1)) {
          object["host_info"]["remote_update_current_version"] = cur_ver;
        }
      }
      if (action.i.supports_gamepad)
        object["host_info"]["supports_gamepad"] = true;
      if (action.i.gamepad_max_slots > 0 &&
          action.i.gamepad_max_slots <= static_cast<int>(kMaxGamepadSlots))
        object["host_info"]["gamepad_max_slots"] = action.i.gamepad_max_slots;
      if (action.i.gamepad_driver_status[0] != '\0') {
        std::size_t st_len = 0;
        while (st_len < sizeof(action.i.gamepad_driver_status) &&
               action.i.gamepad_driver_status[st_len] != '\0') {
          ++st_len;
        }
        const std::string gp_status(action.i.gamepad_driver_status, st_len);
        if (ValidGamepadDriverStatus(gp_status)) {
          object["host_info"]["gamepad_driver_status"] = gp_status;
        }
      }
      if (action.i.remote_update_only)
        object["host_info"]["remote_update_only"] = true;
      if (action.i.supports_headless_remote_update)
        object["host_info"]["supports_headless_remote_update"] = true;
      if (action.i.supports_extended_display)
        object["host_info"]["supports_extended_display"] = true;
      if (action.i.extended_display_driver_ready)
        object["host_info"]["extended_display_driver_ready"] = true;
      if (action.i.extended_display_max_count > 0 &&
          action.i.extended_display_max_count <= kMaxExtendedDisplayCount)
        object["host_info"]["extended_display_max_count"] =
            action.i.extended_display_max_count;
      if (action.i.extended_display_only)
        object["host_info"]["extended_display_only"] = true;
      if (action.i.supports_extended_video_quality)
        object["host_info"]["supports_extended_video_quality"] = true;
      if (action.i.shell_only) object["host_info"]["shell_only"] = true;
      if (action.i.supports_remote_shell)
        object["host_info"]["supports_remote_shell"] = true;
      if (action.i.remote_shell_allowed)
        object["host_info"]["remote_shell_allowed"] = true;
      if (action.i.remote_shell_default[0] != '\0') {
        std::size_t sh_len = 0;
        while (sh_len < sizeof(action.i.remote_shell_default) &&
               action.i.remote_shell_default[sh_len] != '\0') {
          ++sh_len;
        }
        bool valid_shell = sh_len > 0 && sh_len < sizeof(action.i.remote_shell_default);
        for (std::size_t idx = 0; valid_shell && idx < sh_len; ++idx) {
          const unsigned char ch =
              static_cast<unsigned char>(action.i.remote_shell_default[idx]);
          if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.')) {
            valid_shell = false;
          }
        }
        if (valid_shell) {
          object["host_info"]["remote_shell_default"] =
              std::string(action.i.remote_shell_default, sh_len);
        }
      }
      if (!action.display_resolutions.empty())
        object["host_info"]["display_resolutions"] =
            DisplayResolutionsJson(action.display_resolutions);
      if (!action.preferred_display_resolutions.empty())
        object["host_info"]["preferred_display_resolutions"] =
            DisplayResolutionPreferencesJson(action.preferred_display_resolutions);
      break;
    }
    case ControlType::invalid:
    default:
      return {};
  }
  return object.dump();
}

bool RemoteAction::FromJson(const std::string& json_string,
                            RemoteAction& output) {
  constexpr std::size_t kMaxRemoteActionJsonBytes = 512 * 1024;
  bool owns_host_info = false;
  try {
    if (json_string.empty() || json_string.size() > kMaxRemoteActionJsonBytes ||
        !WithinJsonDepth(json_string)) {
      return false;
    }
    const json object = json::parse(json_string);
    output.display_resolutions.clear();
    output.preferred_display_resolutions.clear();
    output.remote_app_slot = -1;
    output.type = static_cast<ControlType>(object.at("type").get<int>());
    switch (output.type) {
      case ControlType::display_resolution:
      case ControlType::display_resolution_status: {
        const auto& value = object.at("display_resolution");
        auto& change = output.resolution_change;
        int64_t request_id = 0;
        if (!ReadDisplayKey(value, change.display_id, change.display_key) ||
            !ReadResolution(value, change.resolution) ||
            !ReadInteger(value, "request_id", 1, UINT32_MAX, request_id)) return false;
        change.request_id = uint32_t(request_id);
        change.accepted = false;
        if (output.type == ControlType::display_resolution_status) {
          change.accepted = value.at("accepted").get<bool>();
          if (!ReadDisplayResolutions(object.at("display_resolutions"),
                                       output.display_resolutions)) return false;
        }
        break;
      }
      case ControlType::touch_frame: {
        const auto& points = object.at("contacts");
        int64_t display = 0;
        if (!ReadInteger(object, "display", 0, INT32_MAX, display) ||
            !points.is_array() || points.size() > kMaxTouchContacts) return false;
        output.touch_display = int(display);
        output.contacts.clear();
        uint32_t used = 0;
        for (const auto& p : points) {
          if (!p.is_array() || (p.size() != 4 && p.size() != 8) || !p[0].is_number_integer() ||
              !p[1].is_number_integer() || p[0] < 0 || p[0] > 31 ||
              p[1] < 0 || p[1] > 3 || !p[2].is_number() || !p[3].is_number() ||
              p[2] < 0 || p[2] > 1 || p[3] < 0 || p[3] > 1) return false;
          const int id = p[0].get<int>();
          if (used & (1u << id)) return false;
          used |= 1u << id;
          TouchContact contact{id, TouchPhase(p[1].get<int>()), p[2].get<float>(), p[3].get<float>()};
          if (p.size() == 8) {
            if (points.size() != 1 || !p[4].is_number() || p[4] < 0 || p[4] > 1 ||
                !p[5].is_number_integer() || p[5] < -90 || p[5] > 90 ||
                !p[6].is_number_integer() || p[6] < -90 || p[6] > 90 ||
                !p[7].is_number_integer() || p[7] < 0 || p[7] > (pen_barrel | pen_eraser)) return false;
            contact.pen = PenSample{p[4].get<float>(), p[5].get<int>(), p[6].get<int>(), p[7].get<int>()};
          }
          output.contacts.push_back(contact);
        }
        break;
      }
      case ControlType::mouse: {
        const auto& mouse = object.at("mouse");
        if (!mouse.is_object()) return false;
        output.pointer_sequence = mouse.value("seq", uint64_t{0});
        const auto& raw_x_json = mouse.at("x");
        const auto& raw_y_json = mouse.at("y");
        if (!raw_x_json.is_number() || !raw_y_json.is_number()) return false;
        const double raw_x = raw_x_json.get<double>();
        const double raw_y = raw_y_json.get<double>();
        if (!std::isfinite(raw_x) || !std::isfinite(raw_y)) return false;
        output.m.x = static_cast<float>(raw_x);
        output.m.y = static_cast<float>(raw_y);
        if (!std::isfinite(output.m.x) || !std::isfinite(output.m.y)) return false;
        int64_t steps = 0, flag = 0;
        if (!ReadInteger(mouse, "s", -kMaxWheelSteps, kMaxWheelSteps, steps) ||
            !ReadInteger(mouse, "flag", MouseFlag::move, MouseFlag::forward_up, flag))
          return false;
        output.m.s = static_cast<int>(steps);
        output.m.flag = static_cast<MouseFlag>(flag);
        int64_t wheel_delta = 0;
        if (mouse.contains("wheel_delta") &&
            ((flag != MouseFlag::wheel_vertical && flag != MouseFlag::wheel_horizontal) ||
             !ReadInteger(mouse, "wheel_delta", INT16_MIN, INT16_MAX, wheel_delta)))
          return false;
        output.m.wheel_delta = static_cast<int>(wheel_delta);
        output.m.relative = mouse.value("relative", false);
        output.mouse_click_compatibility = !output.m.relative && output.m.flag == MouseFlag::left_up &&
                                           mouse.value("compat_click", false);
        int64_t display = -1;
        if (mouse.contains("display") && (output.m.relative ||
            !ReadInteger(mouse, "display", 0, kMaxResolutionDisplays - 1, display))) return false;
        output.mouse_display = static_cast<int>(display);
        int64_t ra_slot = -1;
        if (mouse.contains("remote_app_slot") && (output.m.relative ||
            !ReadInteger(mouse, "remote_app_slot", 0, 15, ra_slot))) return false;
        output.remote_app_slot = static_cast<int>(ra_slot);
        if (!ReadMouseDelta(mouse, "dx", output.m.dx) ||
            !ReadMouseDelta(mouse, "dy", output.m.dy)) return false;
        break;
      }
      case ControlType::text_input:
        output.text = object.at("text").get<std::string>();
        if (output.text.empty() || output.text.size() > kMaxTextInputBytes ||
            output.text.find('\0') != std::string::npos) return false;
        break;
      case ControlType::keyboard: {
        const auto& keyboard = object.at("keyboard");
        if (!keyboard.is_object()) return false;
        const auto& key_value = keyboard.at("key_value");
        if (!key_value.is_number_unsigned()) return false;
        int64_t flag = 0;
        if (!ReadInteger(keyboard, "flag", KeyFlag::key_down, KeyFlag::key_up,
                         flag)) {
          return false;
        }
        output.k.key_value = key_value.get<std::size_t>();
        output.k.scan_code = keyboard.value("scan_code", 0u);
        output.k.extended = keyboard.value("extended", false);
        output.k.flag = static_cast<KeyFlag>(flag);
        break;
      }
      case ControlType::keyboard_state: {
        const auto& keyboard_state_object = object.at("keyboard_state");
        output.keyboard_locks = {};
        output.ks.seq = keyboard_state_object.value("seq", 0u);
        output.ks.pressed_count = 0;
        const auto keys =
            keyboard_state_object.value("pressed_keys", json::array());
        if (!keys.is_array()) break;
        const auto read_lock = [&](const char* name) -> std::optional<bool> {
          auto it = keyboard_state_object.find(name);
          if (it == keyboard_state_object.end() || !it->is_boolean()) return {};
          return it->get<bool>();
        };
        output.keyboard_locks = {read_lock("caps_lock"), read_lock("num_lock"),
                                 read_lock("scroll_lock")};
        const std::size_t count =
            std::min(keys.size(), kMaxKeyboardStateKeys);
        for (std::size_t index = 0; index < count; ++index) {
          output.ks.pressed_keys[index].key_value =
              keys[index].at("key_value").get<std::size_t>();
          output.ks.pressed_keys[index].scan_code =
              keys[index].value("scan_code", 0u);
          output.ks.pressed_keys[index].extended =
              keys[index].value("extended", false);
        }
        output.ks.pressed_count = count;
        break;
      }
      case ControlType::cursor_image: {
        if (json_string.size() > kMaxCursorImageBase64 + 1024 ||
            object.at("encoding") != "png")
          return false;
        CursorImage image;
        int64_t width, height, x, y;
        if (!ReadCursorImageId(object.at("image_id"), image.image_id) ||
            !ReadInteger(object, "width", 1, kMaxCursorImageEdge, width) ||
            !ReadInteger(object, "height", 1, kMaxCursorImageEdge, height) ||
            !ReadInteger(object, "hotspot_x", INT32_MIN, INT32_MAX, x) ||
            !ReadInteger(object, "hotspot_y", INT32_MIN, INT32_MAX, y))
          return false;
        image.width = uint32_t(width);
        image.height = uint32_t(height);
        image.hotspot_x = int32_t(std::clamp(x, int64_t{0}, width));
        image.hotspot_y = int32_t(std::clamp(y, int64_t{0}, height));
        image.scale_factor = object.value("scale_factor", 1.0f);
        image.data = object.at("data").get<std::string>();
        if (!ValidCursorImage(image)) return false;
        const auto mask = object.find("and_xor_mask");
        if (mask != object.end() && mask->is_string() &&
            mask->get_ref<const std::string&>().size() <= kMaxCursorImageBase64 - image.data.size())
          image.and_xor_mask = mask->get<std::string>();
        output.cursor_bitmap = std::move(image);
        break;
      }
      case ControlType::cursor_state: {
        const auto& cursor_state_object = object.at("cursor_state");
        const int shape = cursor_state_object.at("shape").get<int>();
        if (shape < static_cast<int>(RemoteCursorShape::default_cursor) ||
            shape > static_cast<int>(RemoteCursorShape::nwse_resize)) {
          return false;
        }
        output.cs.image_id = 0;
        if (const auto id = cursor_state_object.find("image_id");
            id != cursor_state_object.end()) {
          uint64_t parsed_id = 0;
          if (ReadCursorImageId(*id, parsed_id)) output.cs.image_id = parsed_id;
        }
        output.cs.seq = cursor_state_object.at("seq").get<uint32_t>();
        output.cs.visible = cursor_state_object.at("visible").get<bool>();
        output.cs.shape = static_cast<RemoteCursorShape>(shape);
        const int mode = cursor_state_object.value("render_mode", 0);
        const int reason = cursor_state_object.value("hidden_reason", 0);
        // Unknown extensions from a newer peer fall back to visible/shape.
        output.cs.render_mode =
            mode >= 0 && mode <= static_cast<int>(CursorRenderMode::unknown)
                ? static_cast<CursorRenderMode>(mode)
                : CursorRenderMode::legacy;
        output.cs.hidden_reason =
            reason >= 0 &&
                    reason <= static_cast<int>(
                                  CursorHiddenReason::secure_desktop_pending)
                ? static_cast<CursorHiddenReason>(reason)
                : CursorHiddenReason::unspecified;
        output.cs.position_valid =
            cursor_state_object.value("position_valid", false);
        output.cs.x = cursor_state_object.value("x", 0.5f);
        output.cs.y = cursor_state_object.value("y", 0.5f);
        output.cs.visual_offset_x =
            cursor_state_object.value("visual_offset_x", 0.0f);
        output.cs.visual_offset_y =
            cursor_state_object.value("visual_offset_y", 0.0f);
        output.cs.display_id = cursor_state_object.value("display_id", -1);
        // Cursor state messages predating position-only echo suppression
        // always carried an authoritative position update.
        output.cs.position_update =
            cursor_state_object.value("position_update", true);
        if (!std::isfinite(output.cs.x) || !std::isfinite(output.cs.y) ||
            !std::isfinite(output.cs.visual_offset_x) ||
            !std::isfinite(output.cs.visual_offset_y)) {
          return false;
        }
        output.cs.x = std::clamp(output.cs.x, 0.0f, 1.0f);
        output.cs.y = std::clamp(output.cs.y, 0.0f, 1.0f);
        output.cs.visual_offset_x =
            std::clamp(output.cs.visual_offset_x, -1.0f, 1.0f);
        output.cs.visual_offset_y =
            std::clamp(output.cs.visual_offset_y, -1.0f, 1.0f);
        int64_t ra_slot = -1;
        if (cursor_state_object.contains("remote_app_slot") &&
            !ReadInteger(cursor_state_object, "remote_app_slot", 0, 15, ra_slot)) {
          return false;
        }
        output.remote_app_slot = static_cast<int>(ra_slot);
        break;
      }
      case ControlType::video_codec_status: {
        const auto encoder = object.at("video_codec").at("encoder").get<std::string>();
        if (encoder.size() >= sizeof(output.vcs.encoder) ||
            std::any_of(encoder.begin(), encoder.end(), [](unsigned char c) {
              return c < 32 || c > 126;
            })) return false;
        std::memcpy(output.vcs.encoder, encoder.c_str(), encoder.size() + 1);
        const auto& codec = object.at("video_codec");
        output.vcs.capture_method[0] = '\0';
        if (const auto field = codec.find("capture_method"); field != codec.end() && field->is_string()) {
          const auto& method = field->get_ref<const std::string&>();
          if (method.size() < sizeof(output.vcs.capture_method) &&
              std::all_of(method.begin(), method.end(), [](unsigned char c) { return c >= 32 && c <= 126; }))
            std::memcpy(output.vcs.capture_method, method.c_str(), method.size() + 1);
        }
        const auto stream = codec.value("hevc_timeout_stream", std::string{});
        if (stream.size() >= sizeof(output.vcs.hevc_timeout_stream) ||
            stream.find('\0') != std::string::npos) return false;
        std::memcpy(output.vcs.hevc_timeout_stream, stream.c_str(), stream.size() + 1);
        break;
      }
      case ControlType::video_settings:
      case ControlType::video_settings_status: {
        const auto& settings = object.at("video_settings");
        for (const auto* field : {"quality", "frame_rate", "preference"}) {
          const auto& item = settings.at(field);
          if (!item.is_number_integer() ||
              (item.is_number_unsigned() &&
               item.get<uint64_t>() >
                   static_cast<uint64_t>(kVideoFrameRates.back()))) {
            return false;
          }
          const auto value = item.get<int64_t>();
          if (value < 0 || value > kVideoFrameRates.back()) return false;
        }
        output.vs = {};
        output.vs.quality = settings.at("quality").get<int>();
        output.vs.frame_rate = settings.at("frame_rate").get<int>();
        output.vs.preference = settings.at("preference").get<int>();
        if (!ValidVideoSettings(output.vs)) return false;
        const auto& request_id = settings.at("request_id");
        if (!request_id.is_number_integer() || request_id.get<int64_t>() < 0 ||
            request_id.get<uint64_t>() > UINT32_MAX)
          return false;
        output.vs.request_id = request_id.get<uint32_t>();
        output.vs.accepted = settings.value("accepted", false);
        output.vs.chroma_444 = settings.value("chroma_444", json{}) == true;
        output.vs.hdr_10bit = settings.value("hdr_10bit", json{}) == true;
        if (const auto reason_it = settings.find("hdr_reason");
            reason_it != settings.end() && reason_it->is_string()) {
          const auto& reason = reason_it->get_ref<const std::string&>();
          if (reason.size() <= 4096) {
            CopyBoundedUtf8(output.vs.hdr_reason, sizeof(output.vs.hdr_reason),
                            reason);
          }
        }
        break;
      }
      case ControlType::audio_capture:
        output.a = object.at("audio_capture").get<bool>();
        break;
      case ControlType::host_audio_command: {
        const auto& cmd = object.at("host_audio_command");
        if (!cmd.is_object() || !cmd.contains("mute_local_output") ||
            !cmd.at("mute_local_output").is_boolean()) {
          return false;
        }
        output.hac = {};
        output.hac.mute_local_output = cmd.at("mute_local_output").get<bool>();
        if (cmd.contains("request_id")) {
          int64_t request_id = 0;
          if (!ReadInteger(cmd, "request_id", 0, UINT32_MAX, request_id)) {
            return false;
          }
          output.hac.request_id = static_cast<uint32_t>(request_id);
        }
        break;
      }
      case ControlType::host_audio_status: {
        const auto& status = object.at("host_audio_status");
        if (!status.is_object() ||
            !status.contains("supported") || !status.at("supported").is_boolean() ||
            !status.contains("muted") || !status.at("muted").is_boolean()) {
          return false;
        }
        output.has = {};
        output.has.supported = status.at("supported").get<bool>();
        output.has.muted = status.at("muted").get<bool>();
        if (status.contains("failed")) {
          if (!status.at("failed").is_boolean()) return false;
          output.has.failed = status.at("failed").get<bool>();
        }
        if (status.contains("revision")) {
          int64_t revision = 0;
          if (!ReadInteger(status, "revision", 0, UINT32_MAX, revision)) {
            return false;
          }
          output.has.revision = static_cast<uint32_t>(revision);
        }
        if (status.contains("reason")) {
          if (!status.at("reason").is_string()) return false;
          const auto& reason = status.at("reason").get_ref<const std::string&>();
          if (reason.size() > 4096) return false;
          CopyBoundedUtf8(output.has.reason, sizeof(output.has.reason), reason);
        }
        break;
      }
      case ControlType::auto_match_resolution_command: {
        const auto& cmd = object.at("auto_match_resolution");
        if (!cmd.is_object() || !cmd.contains("enabled") ||
            !cmd.at("enabled").is_boolean()) {
          return false;
        }
        output.amr = {};
        output.amr.enabled = cmd.at("enabled").get<bool>();
        if (cmd.contains("target_width")) {
          int64_t width = 0;
          if (!ReadInteger(cmd, "target_width", 0, 32768, width)) return false;
          output.amr.target_width = static_cast<int>(width);
        }
        if (cmd.contains("target_height")) {
          int64_t height = 0;
          if (!ReadInteger(cmd, "target_height", 0, 32768, height)) return false;
          output.amr.target_height = static_cast<int>(height);
        }
        if (output.amr.enabled &&
            !ValidDisplayResolution({output.amr.target_width, output.amr.target_height})) {
          return false;
        }
        output.amr.allow_virtual_display =
            cmd.value("allow_virtual_display", json{}) == true;
        if (cmd.contains("request_id")) {
          int64_t request_id = 0;
          if (!ReadInteger(cmd, "request_id", 0, UINT32_MAX, request_id)) {
            return false;
          }
          output.amr.request_id = static_cast<uint32_t>(request_id);
        }
        break;
      }
      case ControlType::auto_match_resolution_status: {
        const auto& status = object.at("auto_match_resolution_status");
        if (!status.is_object() ||
            !status.contains("supported") || !status.at("supported").is_boolean() ||
            !status.contains("active") || !status.at("active").is_boolean()) {
          return false;
        }
        output.amrs = {};
        output.amrs.supported = status.at("supported").get<bool>();
        output.amrs.active = status.at("active").get<bool>();
        if (status.contains("mode")) {
          int64_t mode = 0;
          if (!ReadInteger(status, "mode", 0,
                           static_cast<int64_t>(AutoMatchResolutionMode::unchanged),
                           mode)) {
            return false;
          }
          output.amrs.mode = static_cast<AutoMatchResolutionMode>(mode);
        }
        if (status.contains("applied_width")) {
          int64_t width = 0;
          if (!ReadInteger(status, "applied_width", 0, 32768, width)) return false;
          output.amrs.applied_width = static_cast<int>(width);
        }
        if (status.contains("applied_height")) {
          int64_t height = 0;
          if (!ReadInteger(status, "applied_height", 0, 32768, height)) return false;
          output.amrs.applied_height = static_cast<int>(height);
        }
        if (status.contains("request_id")) {
          int64_t request_id = 0;
          if (!ReadInteger(status, "request_id", 0, UINT32_MAX, request_id)) {
            return false;
          }
          output.amrs.request_id = static_cast<uint32_t>(request_id);
        }
        if (status.contains("failed")) {
          if (!status.at("failed").is_boolean()) return false;
          output.amrs.failed = status.at("failed").get<bool>();
        }
        if (status.contains("reason")) {
          if (!status.at("reason").is_string()) return false;
          const auto& reason = status.at("reason").get_ref<const std::string&>();
          if (reason.size() > 4096) return false;
          CopyBoundedUtf8(output.amrs.reason, sizeof(output.amrs.reason), reason);
        }
        break;
      }
      case ControlType::display_dpi_command: {
        const auto& cmd = object.at("display_dpi_command");
        if (!cmd.is_object() || !cmd.contains("action")) return false;
        output.display_dpi_cmd = {};
        if (!ParseDisplayDpiAction(cmd.at("action"), output.display_dpi_cmd.action)) {
          return false;
        }
        int64_t display_id = 0;
        if (cmd.contains("display_id")) {
          if (!ReadInteger(cmd, "display_id", 0, kMaxResolutionDisplays - 1,
                           display_id)) {
            return false;
          }
        }
        output.display_dpi_cmd.display_id = static_cast<int>(display_id);
        if (cmd.contains("display_key")) {
          if (!cmd.at("display_key").is_string()) return false;
          const auto& key = cmd.at("display_key").get_ref<const std::string&>();
          if (key.size() > 1024 || key.find('\0') != std::string::npos) return false;
          output.display_dpi_cmd.display_key = key;
        }
        if (cmd.contains("dpi_percent")) {
          int64_t pct = 0;
          const int64_t min_pct =
              output.display_dpi_cmd.action == DisplayDpiCommandAction::set
                  ? kMinWireDisplayDpiPercent
                  : 0;
          if (!ReadInteger(cmd, "dpi_percent", min_pct, kMaxWireDisplayDpiPercent, pct)) {
            return false;
          }
          output.display_dpi_cmd.dpi_percent = static_cast<int>(pct);
        } else if (output.display_dpi_cmd.action == DisplayDpiCommandAction::set) {
          return false;
        }
        if (cmd.contains("request_id")) {
          int64_t request_id = 0;
          if (!ReadInteger(cmd, "request_id", 0, UINT32_MAX, request_id)) {
            return false;
          }
          output.display_dpi_cmd.request_id = static_cast<uint32_t>(request_id);
        }
        break;
      }
      case ControlType::display_dpi_status: {
        const auto& st = object.at("display_dpi_status");
        if (!st.is_object() || !st.contains("supported") ||
            !st.at("supported").is_boolean()) {
          return false;
        }
        output.display_dpi_st = {};
        output.display_dpi_st.supported = st.at("supported").get<bool>();
        if (st.contains("display_id")) {
          int64_t display_id = 0;
          if (!ReadInteger(st, "display_id", 0, kMaxResolutionDisplays - 1,
                           display_id)) {
            return false;
          }
          output.display_dpi_st.display_id = static_cast<int>(display_id);
        }
        if (st.contains("display_key")) {
          if (!st.at("display_key").is_string()) return false;
          const auto& key = st.at("display_key").get_ref<const std::string&>();
          if (key.size() > 1024 || key.find('\0') != std::string::npos) return false;
          output.display_dpi_st.display_key = key;
        }
        if (st.contains("current_dpi_percent")) {
          int64_t pct = 0;
          if (!ReadInteger(st, "current_dpi_percent", 0, kMaxWireObservedDpiPercent,
                           pct) ||
              (pct != 0 && pct < kMinWireDisplayDpiPercent)) {
            return false;
          }
          output.display_dpi_st.current_dpi_percent = static_cast<int>(pct);
        }
        if (st.contains("recommended_dpi_percent")) {
          int64_t pct = 0;
          if (!ReadInteger(st, "recommended_dpi_percent", 0,
                           kMaxWireObservedDpiPercent, pct) ||
              (pct != 0 && pct < kMinWireDisplayDpiPercent)) {
            return false;
          }
          output.display_dpi_st.recommended_dpi_percent = static_cast<int>(pct);
        }
        if (st.contains("supported_dpi_scales")) {
          const auto& scales = st.at("supported_dpi_scales");
          if (!scales.is_array() || scales.size() > kMaxWireDisplayDpiScales) {
            return false;
          }
          for (const auto& item : scales) {
            if (!item.is_number_integer() ||
                (item.is_number_unsigned() &&
                 item.get<uint64_t>() > static_cast<uint64_t>(kMaxWireDisplayDpiPercent))) {
              return false;
            }
            const int64_t val = item.get<int64_t>();
            if (val < kMinWireDisplayDpiPercent || val > kMaxWireDisplayDpiPercent) {
              return false;
            }
            const int pct = static_cast<int>(val);
            if (std::find(output.display_dpi_st.supported_dpi_scales.begin(),
                          output.display_dpi_st.supported_dpi_scales.end(),
                          pct) ==
                output.display_dpi_st.supported_dpi_scales.end()) {
              output.display_dpi_st.supported_dpi_scales.push_back(pct);
            }
          }
        }
        if (st.contains("request_id")) {
          int64_t request_id = 0;
          if (!ReadInteger(st, "request_id", 0, UINT32_MAX, request_id)) {
            return false;
          }
          output.display_dpi_st.request_id = static_cast<uint32_t>(request_id);
        }
        if (st.contains("accepted")) {
          if (!st.at("accepted").is_boolean()) return false;
          output.display_dpi_st.accepted = st.at("accepted").get<bool>();
        }
        if (st.contains("failed")) {
          if (!st.at("failed").is_boolean()) return false;
          output.display_dpi_st.failed = st.at("failed").get<bool>();
        }
        if (st.contains("reason")) {
          if (!st.at("reason").is_string()) return false;
          const auto& reason = st.at("reason").get_ref<const std::string&>();
          if (reason.size() > 4096) return false;
          output.display_dpi_st.reason = BoundedUtf8String(reason, 255);
        }
        break;
      }
      case ControlType::remote_update_command: {
        const auto& cmd = object.at("remote_update_command");
        if (!cmd.is_object() || !cmd.contains("action") ||
            ContainsForbiddenUpdateKeys(cmd)) {
          return false;
        }
        output.remote_update_cmd = {};
        if (!ParseRemoteUpdateActionValue(cmd.at("action"),
                                          output.remote_update_cmd.action)) {
          return false;
        }
        if (cmd.contains("request_id")) {
          int64_t request_id = 0;
          if (!ReadInteger(cmd, "request_id", 0, UINT32_MAX, request_id)) {
            return false;
          }
          output.remote_update_cmd.request_id = static_cast<uint32_t>(request_id);
        }
        break;
      }
      case ControlType::remote_update_status: {
        const auto& st = object.at("remote_update_status");
        if (!st.is_object() || !st.contains("stage")) return false;
        output.remote_update_st = {};
        if (!ParseRemoteUpdateStageValue(st.at("stage"),
                                         output.remote_update_st.stage)) {
          return false;
        }
        if (st.contains("request_id")) {
          int64_t request_id = 0;
          if (!ReadInteger(st, "request_id", 0, UINT32_MAX, request_id)) {
            return false;
          }
          output.remote_update_st.request_id = static_cast<uint32_t>(request_id);
        }
        if (st.contains("latest_version")) {
          if (!st.at("latest_version").is_string()) return false;
          const auto& ver = st.at("latest_version").get_ref<const std::string&>();
          if (!ValidWireVersionString(ver)) return false;
          output.remote_update_st.latest_version = ver;
        }
        if (st.contains("download_percent")) {
          int64_t pct = 0;
          if (!ReadInteger(st, "download_percent", 0, 100, pct)) return false;
          output.remote_update_st.download_percent = static_cast<int>(pct);
        }
        if (st.contains("estimated_restart_seconds")) {
          int64_t secs = 0;
          if (!ReadInteger(st, "estimated_restart_seconds", 0,
                           kMaxWireEstimatedRestartSeconds, secs)) {
            return false;
          }
          output.remote_update_st.estimated_restart_seconds = static_cast<int>(secs);
        }
        if (st.contains("silent_capable")) {
          if (!st.at("silent_capable").is_boolean()) return false;
          output.remote_update_st.silent_capable =
              st.at("silent_capable").get<bool>();
        }
        if (st.contains("requires_local_auth")) {
          if (!st.at("requires_local_auth").is_boolean()) return false;
          output.remote_update_st.requires_local_auth =
              st.at("requires_local_auth").get<bool>();
        }
        if (st.contains("reason")) {
          if (!st.at("reason").is_string()) return false;
          const auto& reason = st.at("reason").get_ref<const std::string&>();
          if (reason.size() > 4096) return false;
          output.remote_update_st.reason = BoundedUtf8String(reason, 255);
        }
        break;
      }
      case ControlType::gamepad_state: {
        const auto& gp = object.at("gamepad_state");
        if (!gp.is_object() || !gp.contains("slot") ||
            !gp.contains("connected") || !gp.at("connected").is_boolean()) {
          return false;
        }
        int64_t slot = 0;
        if (!ReadInteger(gp, "slot", 0,
                         static_cast<int64_t>(kMaxGamepadSlots) - 1, slot)) {
          return false;
        }
        output.gamepad = {};
        output.gamepad.slot = static_cast<uint8_t>(slot);
        output.gamepad.connected = gp.at("connected").get<bool>();
        if (gp.contains("sequence")) {
          int64_t seq = 0;
          if (!ReadInteger(gp, "sequence", 0, UINT32_MAX, seq)) return false;
          output.gamepad.sequence = static_cast<uint32_t>(seq);
        }
        if (gp.contains("buttons")) {
          int64_t buttons = 0;
          if (!ReadInteger(gp, "buttons", 0, UINT32_MAX, buttons)) return false;
          output.gamepad.buttons = static_cast<uint32_t>(buttons);
        }
        auto read_axis = [&](const char* key, int16_t& dest) -> bool {
          if (!gp.contains(key)) {
            dest = 0;
            return true;
          }
          int64_t val = 0;
          if (!ReadInteger(gp, key, INT16_MIN, INT16_MAX, val)) return false;
          dest = static_cast<int16_t>(val);
          return true;
        };
        auto read_trigger = [&](const char* key, uint8_t& dest) -> bool {
          if (!gp.contains(key)) {
            dest = 0;
            return true;
          }
          int64_t val = 0;
          if (!ReadInteger(gp, key, 0, UINT8_MAX, val)) return false;
          dest = static_cast<uint8_t>(val);
          return true;
        };
        if (!read_axis("left_x", output.gamepad.left_x) ||
            !read_axis("left_y", output.gamepad.left_y) ||
            !read_axis("right_x", output.gamepad.right_x) ||
            !read_axis("right_y", output.gamepad.right_y) ||
            !read_trigger("left_trigger", output.gamepad.left_trigger) ||
            !read_trigger("right_trigger", output.gamepad.right_trigger)) {
          return false;
        }
        break;
      }
      case ControlType::gamepad_rumble: {
        const auto& rb = object.at("gamepad_rumble");
        if (!rb.is_object() || !rb.contains("slot") ||
            !rb.contains("large_motor") || !rb.contains("small_motor")) {
          return false;
        }
        int64_t slot = 0;
        int64_t large = 0;
        int64_t small = 0;
        if (!ReadInteger(rb, "slot", 0,
                         static_cast<int64_t>(kMaxGamepadSlots) - 1, slot) ||
            !ReadInteger(rb, "large_motor", 0, UINT8_MAX, large) ||
            !ReadInteger(rb, "small_motor", 0, UINT8_MAX, small)) {
          return false;
        }
        int64_t duration = 0;
        if (rb.contains("duration_ms")) {
          if (!ReadInteger(rb, "duration_ms", 0, UINT16_MAX, duration)) {
            return false;
          }
        }
        output.rumble = {};
        output.rumble.slot = static_cast<uint8_t>(slot);
        output.rumble.large_motor = static_cast<uint8_t>(large);
        output.rumble.small_motor = static_cast<uint8_t>(small);
        output.rumble.duration_ms =
            ClampGamepadRumbleDuration(static_cast<uint32_t>(duration));
        break;
      }
      case ControlType::gamepad_host_status: {
        const auto& st = object.at("gamepad_host_status");
        if (!st.is_object() || !st.contains("supported") ||
            !st.at("supported").is_boolean()) {
          return false;
        }
        output.gamepad_status = {};
        output.gamepad_status.supported = st.at("supported").get<bool>();
        if (st.contains("driver_status")) {
          if (!st.at("driver_status").is_string()) return false;
          const auto& drv = st.at("driver_status").get_ref<const std::string&>();
          if (!ValidGamepadDriverStatus(drv)) return false;
          output.gamepad_status.driver_status = drv;
        }
        if (st.contains("active_slots")) {
          int64_t mask = 0;
          if (!ReadInteger(st, "active_slots", 0,
                           static_cast<int64_t>(kGamepadActiveSlotsMask),
                           mask)) {
            return false;
          }
          output.gamepad_status.active_slots = static_cast<uint8_t>(mask);
        }
        if (st.contains("reason")) {
          if (!st.at("reason").is_string()) return false;
          const auto& reason = st.at("reason").get_ref<const std::string&>();
          if (reason.size() > 4096) return false;
          output.gamepad_status.reason =
              BoundedUtf8String(reason, kMaxGamepadReasonBytes - 1);
        }
        break;
      }
      case ControlType::extended_display_command: {
        const auto& cmd = object.at("extended_display_command");
        if (!cmd.is_object() || !cmd.contains("action")) return false;
        output.extended_display_cmd = {};
        if (!ParseExtendedDisplayActionValue(
                cmd.at("action"), output.extended_display_cmd.action)) {
          return false;
        }
        if (cmd.contains("request_id")) {
          if (!cmd.at("request_id").is_string()) return false;
          const auto& req_id = cmd.at("request_id").get_ref<const std::string&>();
          if (!ValidExtendedDisplayRequestId(req_id)) return false;
          output.extended_display_cmd.request_id = req_id;
        }
        if (cmd.contains("placement")) {
          if (!ParseExtendedDisplayPlacementValue(
                  cmd.at("placement"), output.extended_display_cmd.placement)) {
            return false;
          }
        }
        const bool needs_geometry =
            output.extended_display_cmd.action == ExtendedDisplayAction::start ||
            output.extended_display_cmd.action ==
                ExtendedDisplayAction::update_layout;
        if (cmd.contains("width")) {
          int64_t width = 0;
          if (!ReadInteger(cmd, "width", 0, kMaxExtendedDisplayWidth, width)) {
            return false;
          }
          output.extended_display_cmd.width = static_cast<int>(width);
        } else if (needs_geometry) {
          return false;
        }
        if (cmd.contains("height")) {
          int64_t height = 0;
          if (!ReadInteger(cmd, "height", 0, kMaxExtendedDisplayHeight, height)) {
            return false;
          }
          output.extended_display_cmd.height = static_cast<int>(height);
        } else if (needs_geometry) {
          return false;
        }
        if (cmd.contains("refresh_rate")) {
          int64_t rate = 0;
          if (!ReadInteger(cmd, "refresh_rate", 0, 120, rate)) return false;
          output.extended_display_cmd.refresh_rate = static_cast<int>(rate);
        } else if (needs_geometry) {
          output.extended_display_cmd.refresh_rate =
              kDefaultExtendedDisplayRefreshRate;
        }
        if (cmd.contains("dpi_percent")) {
          int64_t dpi = 0;
          if (!ReadInteger(cmd, "dpi_percent", 0, kMaxWireDisplayDpiPercent,
                           dpi)) {
            return false;
          }
          output.extended_display_cmd.dpi_percent = static_cast<int>(dpi);
        }
        if (cmd.contains("allow_input")) {
          if (!cmd.at("allow_input").is_boolean()) return false;
          output.extended_display_cmd.allow_input =
              cmd.at("allow_input").get<bool>();
        }
        const bool has_custom_left = cmd.contains("custom_left");
        const bool has_custom_top = cmd.contains("custom_top");
        if (has_custom_left != has_custom_top) {
          return false;
        }
        if (has_custom_left) {
          int64_t custom_left = 0;
          int64_t custom_top = 0;
          if (!ReadInteger(cmd, "custom_left", kMinExtendedDisplayCustomCoord,
                           kMaxExtendedDisplayCustomCoord, custom_left) ||
              !ReadInteger(cmd, "custom_top", kMinExtendedDisplayCustomCoord,
                           kMaxExtendedDisplayCustomCoord, custom_top)) {
            return false;
          }
          output.extended_display_cmd.has_custom_position = true;
          output.extended_display_cmd.custom_left =
              static_cast<int>(custom_left);
          output.extended_display_cmd.custom_top = static_cast<int>(custom_top);
        }
        if (!ValidExtendedDisplayCommand(output.extended_display_cmd)) {
          return false;
        }
        break;
      }
      case ControlType::extended_display_status: {
        const auto& st = object.at("extended_display_status");
        if (!st.is_object() || !st.contains("state")) return false;
        output.extended_display_st = {};
        if (!ParseExtendedDisplayStateValue(st.at("state"),
                                            output.extended_display_st.state)) {
          return false;
        }
        if (st.contains("request_id")) {
          if (!st.at("request_id").is_string()) return false;
          const auto& req_id = st.at("request_id").get_ref<const std::string&>();
          if (!ValidExtendedDisplayRequestId(req_id)) return false;
          output.extended_display_st.request_id = req_id;
        }
        if (st.contains("placement")) {
          if (!ParseExtendedDisplayPlacementValue(
                  st.at("placement"), output.extended_display_st.placement)) {
            return false;
          }
        }
        if (st.contains("applied_width")) {
          int64_t width = 0;
          if (!ReadInteger(st, "applied_width", 0, kMaxExtendedDisplayWidth,
                           width)) {
            return false;
          }
          output.extended_display_st.applied_width = static_cast<int>(width);
        }
        if (st.contains("applied_height")) {
          int64_t height = 0;
          if (!ReadInteger(st, "applied_height", 0, kMaxExtendedDisplayHeight,
                           height)) {
            return false;
          }
          output.extended_display_st.applied_height = static_cast<int>(height);
        }
        if (st.contains("refresh_rate")) {
          int64_t rate = 0;
          if (!ReadInteger(st, "refresh_rate", 0, 120, rate)) return false;
          output.extended_display_st.refresh_rate = static_cast<int>(rate);
        }
        if (st.contains("dpi_percent")) {
          int64_t dpi = 0;
          if (!ReadInteger(st, "dpi_percent", 0, kMaxExtendedDisplayDpiPercent,
                           dpi) ||
              !IsValidExtendedDisplayStatusDpiPercent(static_cast<int>(dpi))) {
            return false;
          }
          output.extended_display_st.dpi_percent = static_cast<int>(dpi);
        }
        auto read_coord = [&](const char* key, int& dest) -> bool {
          if (!st.contains(key)) {
            dest = 0;
            return true;
          }
          int64_t coord = 0;
          if (!ReadInteger(st, key, kMinExtendedDisplayCoord,
                           kMaxExtendedDisplayCoord, coord)) {
            return false;
          }
          dest = static_cast<int>(coord);
          return true;
        };
        if (!read_coord("left", output.extended_display_st.left) ||
            !read_coord("top", output.extended_display_st.top) ||
            !read_coord("right", output.extended_display_st.right) ||
            !read_coord("bottom", output.extended_display_st.bottom)) {
          return false;
        }
        if (st.contains("allow_input")) {
          if (!st.at("allow_input").is_boolean()) return false;
          output.extended_display_st.allow_input =
              st.at("allow_input").get<bool>();
        }
        if (st.contains("reason")) {
          if (!st.at("reason").is_string()) return false;
          const auto& reason = st.at("reason").get_ref<const std::string&>();
          if (reason.size() > 4096) return false;
          output.extended_display_st.reason =
              BoundedUtf8String(reason, kMaxExtendedDisplayReasonBytes - 1);
        }
        if (!ValidExtendedDisplayStatus(output.extended_display_st)) {
          return false;
        }
        break;
      }
      case ControlType::screen_lock_status: {
        const auto& st = object.at("screen_lock_status");
        if (!st.is_object() || !st.contains("locked") ||
            !st.at("locked").is_boolean()) {
          return false;
        }
        output.screen_lock_st = {};
        output.screen_lock_st.locked = st.at("locked").get<bool>();
        auto read_optional_bool = [&](const char* key, bool& dest) -> bool {
          const auto it = st.find(key);
          if (it == st.end()) {
            dest = false;
            return true;
          }
          if (!it->is_boolean()) return false;
          dest = it->get<bool>();
          return true;
        };
        if (!read_optional_bool("unlockable",
                                output.screen_lock_st.unlockable) ||
            !read_optional_bool("password_supported",
                                output.screen_lock_st.password_supported) ||
            !read_optional_bool("pin_supported",
                                output.screen_lock_st.pin_supported)) {
          return false;
        }
        if (st.contains("default_mode")) {
          int64_t mode = 0;
          if (!ReadInteger(st, "default_mode", 0, 1, mode)) return false;
          output.screen_lock_st.default_mode = static_cast<uint8_t>(mode);
        }
        if (st.contains("cooldown_remaining_ms")) {
          int64_t cooldown = 0;
          if (!ReadInteger(st, "cooldown_remaining_ms", 0, UINT32_MAX,
                           cooldown)) {
            return false;
          }
          output.screen_lock_st.cooldown_remaining_ms =
              static_cast<uint32_t>(cooldown);
        }
        if (st.contains("revision")) {
          int64_t rev = 0;
          if (!ReadInteger(st, "revision", 0, UINT32_MAX, rev)) return false;
          output.screen_lock_st.revision = static_cast<uint32_t>(rev);
        }
        if (st.contains("platform")) {
          if (!st.at("platform").is_string()) return false;
          const auto& platform = st.at("platform").get_ref<const std::string&>();
          if (platform.size() > 256 ||
              platform.find('\0') != std::string::npos) {
            return false;
          }
          CopyBoundedUtf8(output.screen_lock_st.platform,
                          sizeof(output.screen_lock_st.platform), platform);
        }
        if (st.contains("reason")) {
          if (!st.at("reason").is_string()) return false;
          const auto& reason = st.at("reason").get_ref<const std::string&>();
          if (reason.size() > 256 || reason.find('\0') != std::string::npos) {
            return false;
          }
          CopyBoundedUtf8(output.screen_lock_st.reason,
                          sizeof(output.screen_lock_st.reason), reason);
        }
        break;
      }
      case ControlType::disconnect_lock_request:
      case ControlType::disconnect_lock_result: {
        int64_t id;
        if (!ReadInteger(object, "request_id", 1, UINT32_MAX, id)) return false;
        output.lock_request_id = static_cast<uint32_t>(id);
        output.lock_accepted = output.type == ControlType::disconnect_lock_result && object.at("accepted").get<bool>();
        break;
      }
      case ControlType::microphone_request:
      case ControlType::microphone_status: {
        const auto& mic = object.at("microphone");
        const auto max_state = output.type == ControlType::microphone_request
                                   ? MicrophoneState::ready : MicrophoneState::unavailable;
        int64_t id, state;
        if (!ReadInteger(mic, "request_id", 1, UINT32_MAX, id) ||
            !ReadInteger(mic, "state", 0, static_cast<int>(max_state), state)) return false;
        output.microphone = {static_cast<uint32_t>(id), static_cast<MicrophoneState>(state)};
        break;
      }
      case ControlType::display_windows: {
        const auto& displays = object.at("displays");
        if (!displays.is_array() || displays.size() > kMaxResolutionDisplays) return false;
        std::vector<int> slots;
        for (const auto& value : displays) {
          if (!value.is_number_integer() || value < 0 || value >= kMaxResolutionDisplays)
            return false;
          slots.push_back(value.get<int>());
        }
        std::sort(slots.begin(), slots.end());
        if (std::adjacent_find(slots.begin(), slots.end()) != slots.end()) return false;
        output.window_displays = std::move(slots);
        output.separate_display_cursor = object.value("separate_cursor", false);
        break;
      }
      case ControlType::display_id: {
        int64_t display_id = 0;
        if (!ReadInteger(object, "display_id", 0, kMaxResolutionDisplays - 1,
                         display_id)) {
          return false;
        }
        output.d = static_cast<int>(display_id);
        break;
      }
      case ControlType::service_status: {
        const auto& service_status_object = object.at("service_status");
        output.ss.available = service_status_object.value("available", false);
        const std::string stage = service_status_object.value(
            "interactive_stage", std::string());
        std::strncpy(output.ss.interactive_stage, stage.c_str(),
                     sizeof(output.ss.interactive_stage) - 1);
        output.ss.interactive_stage[sizeof(output.ss.interactive_stage) - 1] =
            '\0';
        break;
      }
      case ControlType::service_command: {
        const auto& command = object.at("service_command");
        if (!command.is_object()) return false;
        int64_t flag = 0;
        if (!ReadInteger(command, "flag", ServiceCommandFlag::send_sas,
                         ServiceCommandFlag::lock_workstation, flag)) {
          return false;
        }
        output.c.flag = static_cast<ServiceCommandFlag>(flag);
        break;
      }
      case ControlType::privacy_command: {
        const auto& command = object.at("privacy_command");
        const int flag = command.at("flag").get<int>();
        if (flag < 0 || flag > 3) return false;
        output.pc.flag = static_cast<PrivacyCommandFlag>(flag);
        output.pc.block_local_input = command.at("block_local_input").get<bool>();
        break;
      }
      case ControlType::privacy_status: {
        const auto& status = object.at("privacy_status");
        const int state = status.at("state").get<int>();
        const auto reason = status.at("reason").get<std::string>();
        if (state < 0 || state > 5 || reason.size() >= sizeof(output.ps.reason) ||
            reason.find('\0') != std::string::npos) return false;
        output.ps.state = static_cast<PrivacyState>(state);
        output.ps.supported = status.at("supported").get<bool>();
        output.ps.input_block_supported = status.at("input_block_supported").get<bool>();
        output.ps.overlay_active = status.at("overlay_active").get<bool>();
        output.ps.input_blocked = status.at("input_blocked").get<bool>();
        output.ps.remote_paused = status.at("remote_paused").get<bool>();
        output.ps.physical_displays_off = output.ps.state == PrivacyState::on &&
            status.value("physical_displays_off", json{}) == true;
        output.ps.lock_screen_supported = output.ps.supported &&
            status.value("lock_screen_supported", json{}) == true;
        output.ps.revision = status.at("revision").get<uint32_t>();
        output.ps.local_unlock_revision = 0;
        if (const auto event = status.find("local_unlock_revision"); event != status.end()) {
          if (!event->is_number_integer() || event->get<int64_t>() < 0 ||
              event->get<uint64_t>() > UINT32_MAX) return false;
          output.ps.local_unlock_revision = event->get<uint32_t>();
        }
        std::memcpy(output.ps.reason, reason.c_str(), reason.size() + 1);
        // Never render a contradictory success from a malformed peer.
        if (output.ps.state == PrivacyState::on &&
            (!output.ps.supported || !output.ps.overlay_active || output.ps.remote_paused)) return false;
        break;
      }
      case ControlType::host_infomation: {
        ResetHostInfo(output.i);
        owns_host_info = true;
        const auto& host_info_object = object.at("host_info");
        output.prefers_ime_keys.reset();
        if (auto it = host_info_object.find("prefers_ime_keys");
            it != host_info_object.end() && it->is_boolean())
          output.prefers_ime_keys = it->get<bool>();
        output.lock_on_disconnect.reset();
        if (auto it = host_info_object.find("lock_on_disconnect"); it != host_info_object.end() && it->is_boolean())
          output.lock_on_disconnect = it->get<bool>();
        output.other_controllers_connected = host_info_object.value("other_controllers_connected", json{}) == true;
        // A corrupt optional preference must not prevent a connection.
        if (const auto preferences = host_info_object.find("preferred_display_resolutions");
            preferences != host_info_object.end())
          ReadDisplayResolutionPreferences(*preferences,
                                           output.preferred_display_resolutions);
        if (const auto modes = host_info_object.find("display_resolutions");
            modes != host_info_object.end() &&
            !ReadDisplayResolutions(*modes, output.display_resolutions)) return false;
        const auto platform = host_info_object.find("platform");
        if (platform != host_info_object.end() && platform->is_string()) {
          output.i.platform =
              ParseHostPlatform(platform->get_ref<const std::string&>());
        }
        const auto app_version = host_info_object.find("app_version");
        if (app_version != host_info_object.end() && app_version->is_string()) {
          const auto& version = app_version->get_ref<const std::string&>();
          if (version.size() < sizeof(output.i.app_version) &&
              version.find('\0') == std::string::npos) {
            std::memcpy(output.i.app_version, version.c_str(), version.size() + 1);
          }
        }
        const auto privacy_support =
            host_info_object.find("supports_privacy_screen");
        output.i.supports_privacy_screen =
            privacy_support != host_info_object.end() &&
            privacy_support->is_boolean() && privacy_support->get<bool>();
        output.i.supports_text_input =
            host_info_object.value("supports_text_input", false);
        output.i.supports_native_touch = host_info_object.value("supports_native_touch", false);
        output.i.supports_native_pen = host_info_object.value("supports_native_pen", false);
        output.i.uses_wayland_pointer = host_info_object.value("uses_wayland_pointer", false);
        output.i.wayland_share_ended = host_info_object.value("wayland_share_ended", false);
        output.i.supports_display_input = host_info_object.value("supports_display_input", false);
        output.i.supports_separate_display_cursor = host_info_object.value("supports_separate_display_cursor", false);
        output.i.display_windows_reported = host_info_object.contains("supports_display_windows");
        output.i.supports_display_windows = host_info_object.value("supports_display_windows", false);
        output.i.supports_precise_wheel = host_info_object.value("supports_precise_wheel", false);
        output.i.supports_side_buttons = host_info_object.value("supports_side_buttons", false);
        output.i.supports_relative_mouse =
            host_info_object.value("supports_relative_mouse", false);
        output.i.supports_high_frame_rate =
            host_info_object.value("supports_high_frame_rate", false);
        output.i.supports_video_settings =
            host_info_object.value("supports_video_settings", false);
        output.i.supports_microphone = host_info_object.value("supports_microphone", false);
        output.i.supports_video_codec_status =
            host_info_object.value("supports_video_codec_status", false);
        output.i.supports_deskhub_preview =
            host_info_object.value("supports_deskhub_preview", false);
        output.i.supports_deskhub_resolution =
            host_info_object.value("supports_deskhub_resolution", false);
        output.i.supports_deskhub_fps15 =
            host_info_object.value("supports_deskhub_fps15", false);
        output.i.supports_deskhub_bandwidth =
            host_info_object.value("supports_deskhub_bandwidth", false);
        output.i.supports_file_browser =
            host_info_object.value("supports_file_browser", false);
        output.i.supports_file_drag_out = host_info_object.value("supports_file_drag_out", false);
        output.i.supports_clipboard_write_ack = host_info_object.value("supports_clipboard_write_ack", false);
        output.i.supports_chunked_clipboard_text =
            host_info_object.value("supports_chunked_clipboard_text", false);
        output.i.supports_file_clipboard =
            host_info_object.value("supports_file_clipboard", false);
        output.i.file_clipboard_version = host_info_object.value("file_clipboard_version", 0);
        output.i.supports_clipboard_folders = host_info_object.value("supports_clipboard_folders", false);
        output.i.supports_clipboard_images = host_info_object.value("supports_clipboard_images", false);
        output.i.supports_cursor_image = host_info_object.value("supports_cursor_image", false);
        output.i.file_transfer_only =
            host_info_object.value("file_transfer_only", json{}) == true;
        output.i.tunnel_only =
            host_info_object.value("tunnel_only", json{}) == true;
        output.i.supports_port_forward =
            host_info_object.value("supports_port_forward", json{}) == true;
        output.i.port_forward_allowed =
            host_info_object.value("port_forward_allowed", json{}) == true;
        output.i.port_forward_lan_allowed =
            host_info_object.value("port_forward_lan_allowed", json{}) == true;
        if (const auto pf_ver = host_info_object.find("port_forward_version");
            pf_ver != host_info_object.end() && pf_ver->is_number_integer()) {
          const bool ok_unsigned =
              !pf_ver->is_number_unsigned() || pf_ver->get<uint64_t>() <= 1024;
          if (ok_unsigned) {
            const int64_t version = pf_ver->get<int64_t>();
            if (version > 0 && version <= 1024) {
              output.i.port_forward_version = static_cast<int>(version);
            }
          }
        }
        output.i.supports_remote_app =
            host_info_object.value("supports_remote_app", json{}) == true;
        output.i.remote_app_only =
            host_info_object.value("remote_app_only", json{}) == true;
        if (const auto ra_ver = host_info_object.find("remote_app_version");
            ra_ver != host_info_object.end() && ra_ver->is_number_integer()) {
          const bool ok_unsigned =
              !ra_ver->is_number_unsigned() || ra_ver->get<uint64_t>() <= 1024;
          if (ok_unsigned) {
            const int64_t version = ra_ver->get<int64_t>();
            if (version > 0 && version <= 1024) {
              output.i.remote_app_version = static_cast<int>(version);
            }
          }
        }
        output.i.supports_multi_remote_app =
            host_info_object.value("supports_multi_remote_app", json{}) == true;
        if (const auto ra_slots = host_info_object.find("remote_app_max_slots");
            ra_slots != host_info_object.end() && ra_slots->is_number_integer()) {
          const bool ok_unsigned =
              !ra_slots->is_number_unsigned() || ra_slots->get<uint64_t>() <= 16;
          if (ok_unsigned) {
            const int64_t slots = ra_slots->get<int64_t>();
            if (slots > 0 && slots <= 16) {
              output.i.remote_app_max_slots = static_cast<int>(slots);
            }
          }
        }
        output.i.supports_remote_app_resize =
            host_info_object.value("supports_remote_app_resize", json{}) == true;
        output.i.supports_remote_host_audio_mute =
            host_info_object.value("supports_remote_host_audio_mute", json{}) == true;
        output.i.host_local_audio_muted =
            host_info_object.value("host_local_audio_muted", json{}) == true;
        output.i.supports_hevc_444_encode =
            host_info_object.value("supports_hevc_444_encode", json{}) == true;
        output.i.supports_hevc_444_decode =
            host_info_object.value("supports_hevc_444_decode", json{}) == true;
        output.i.supports_auto_match_resolution =
            host_info_object.value("supports_auto_match_resolution", json{}) == true;
        output.i.supports_hdr10_encode =
            host_info_object.value("supports_hdr10_encode", json{}) == true;
        output.i.supports_hdr10_decode =
            host_info_object.value("supports_hdr10_decode", json{}) == true;
        output.i.host_display_hdr_active =
            host_info_object.value("host_display_hdr_active", json{}) == true;
        output.i.supports_remote_dpi =
            host_info_object.value("supports_remote_dpi", json{}) == true;
        output.i.remote_update_supported =
            host_info_object.value("remote_update_supported", json{}) == true;
        output.i.remote_update_silent_capable =
            host_info_object.value("remote_update_silent_capable", json{}) == true;
        output.i.remote_update_requires_local_auth =
            host_info_object.value("remote_update_requires_local_auth", json{}) == true;
        if (const auto ru_ver = host_info_object.find("remote_update_current_version");
            ru_ver != host_info_object.end() && ru_ver->is_string()) {
          const auto& version = ru_ver->get_ref<const std::string&>();
          if (ValidWireVersionString(
                  version, sizeof(output.i.remote_update_current_version) - 1)) {
            std::memcpy(output.i.remote_update_current_version, version.c_str(),
                        version.size() + 1);
          }
        }
        output.i.supports_gamepad =
            host_info_object.value("supports_gamepad", json{}) == true;
        if (const auto gp_slots = host_info_object.find("gamepad_max_slots");
            gp_slots != host_info_object.end() && gp_slots->is_number_integer()) {
          const bool ok_unsigned =
              !gp_slots->is_number_unsigned() ||
              gp_slots->get<uint64_t>() <=
                  static_cast<uint64_t>(kMaxGamepadSlots);
          if (ok_unsigned) {
            const int64_t slots = gp_slots->get<int64_t>();
            if (slots >= 0 && slots <= static_cast<int64_t>(kMaxGamepadSlots)) {
              output.i.gamepad_max_slots = static_cast<int>(slots);
            }
          }
        }
        if (const auto gp_drv = host_info_object.find("gamepad_driver_status");
            gp_drv != host_info_object.end() && gp_drv->is_string()) {
          const auto& status = gp_drv->get_ref<const std::string&>();
          if (ValidGamepadDriverStatus(status) &&
              status.size() < sizeof(output.i.gamepad_driver_status)) {
            std::memcpy(output.i.gamepad_driver_status, status.c_str(),
                        status.size() + 1);
          }
        }
        output.i.remote_update_only =
            host_info_object.value("remote_update_only", json{}) == true;
        output.i.supports_headless_remote_update =
            host_info_object.value("supports_headless_remote_update", json{}) ==
            true;
        output.i.supports_extended_display =
            host_info_object.value("supports_extended_display", json{}) == true;
        output.i.extended_display_driver_ready =
            host_info_object.value("extended_display_driver_ready", json{}) ==
            true;
        if (const auto ed_max =
                host_info_object.find("extended_display_max_count");
            ed_max != host_info_object.end() && ed_max->is_number_integer()) {
          const bool ok_unsigned =
              !ed_max->is_number_unsigned() ||
              ed_max->get<uint64_t>() <=
                  static_cast<uint64_t>(kMaxExtendedDisplayCount);
          if (ok_unsigned) {
            const int64_t count = ed_max->get<int64_t>();
            if (count > 0 &&
                count <= static_cast<int64_t>(kMaxExtendedDisplayCount)) {
              output.i.extended_display_max_count = static_cast<uint8_t>(count);
            }
          }
        }
        output.i.extended_display_only =
            host_info_object.value("extended_display_only", json{}) == true;
        output.i.supports_extended_video_quality =
            host_info_object.value("supports_extended_video_quality",
                                   json{}) == true;
        output.i.shell_only =
            host_info_object.value("shell_only", json{}) == true;
        output.i.supports_remote_shell =
            host_info_object.value("supports_remote_shell", json{}) == true;
        output.i.remote_shell_allowed =
            host_info_object.value("remote_shell_allowed", json{}) == true;
        if (const auto sh_def = host_info_object.find("remote_shell_default");
            sh_def != host_info_object.end() && sh_def->is_string()) {
          const auto& shell_name = sh_def->get_ref<const std::string&>();
          bool valid_shell = !shell_name.empty() &&
                             shell_name.size() < sizeof(output.i.remote_shell_default);
          for (unsigned char ch : shell_name) {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.')) {
              valid_shell = false;
              break;
            }
          }
          if (valid_shell) {
            std::memcpy(output.i.remote_shell_default, shell_name.c_str(),
                        shell_name.size() + 1);
          }
        }
        const std::string host_name =
            host_info_object.at("host_name").get<std::string>();
        CopyHostName(output.i, host_name);

        const auto& displays = host_info_object.at("displays");
        if (!displays.is_array() ||
            displays.size() > static_cast<std::size_t>(kMaxResolutionDisplays)) {
          return false;
        }
        int64_t display_num = 0;
        if (!ReadInteger(host_info_object, "display_num", 0,
                         kMaxResolutionDisplays, display_num) ||
            static_cast<std::size_t>(display_num) != displays.size()) {
          return false;
        }
        output.i.display_num = static_cast<std::size_t>(display_num);
        if (!AllocateHostDisplays(output.i, output.i.display_num)) {
          FreeRemoteAction(output);
          return false;
        }

        for (std::size_t index = 0; index < output.i.display_num; ++index) {
          if (!displays[index].is_object()) {
            FreeRemoteAction(output);
            return false;
          }
          if (const auto modes_it = displays[index].find("modes");
              modes_it != displays[index].end() &&
              (!modes_it->is_array() ||
               modes_it->size() >
                   static_cast<std::size_t>(kMaxDisplayResolutionModes))) {
            FreeRemoteAction(output);
            return false;
          }
          const std::string name =
              displays[index].at("name").get<std::string>();
          if (name.size() > 1024 || name.find('\0') != std::string::npos) {
            FreeRemoteAction(output);
            return false;
          }
          output.i.display_list[index] =
              static_cast<char*>(std::malloc(name.size() + 1));
          if (!output.i.display_list[index]) {
            FreeRemoteAction(output);
            return false;
          }
          std::memcpy(output.i.display_list[index], name.c_str(),
                      name.size() + 1);
          output.i.left[index] = displays[index].at("left").get<int>();
          output.i.top[index] = displays[index].at("top").get<int>();
          output.i.right[index] = displays[index].at("right").get<int>();
          output.i.bottom[index] = displays[index].at("bottom").get<int>();
        }
        break;
      }
      default:
        return false;
    }
    return true;
  } catch (const std::exception& exception) {
    if (owns_host_info) {
      FreeRemoteAction(output);
    }
    std::fprintf(stderr, "Failed to parse RemoteAction JSON: %s\n",
                 exception.what());
    return false;
  }
}

bool HostSupportsRelativeMouse() {
#if defined(_WIN32) || (defined(__APPLE__) && TARGET_OS_OSX) || \
    (defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__))
  return true;
#else
  return false;
#endif
}

void FreeRemoteAction(RemoteAction& action) {
  if (action.type != ControlType::host_infomation) return;

  if (action.i.display_list) {
    for (std::size_t index = 0; index < action.i.display_num; ++index) {
      std::free(action.i.display_list[index]);
    }
  }
  std::free(action.i.display_list);
  std::free(action.i.left);
  std::free(action.i.top);
  std::free(action.i.right);
  std::free(action.i.bottom);
  ResetHostInfo(action.i);
}

}  // namespace crossdesk
