/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include <bounded_json.h>
#include <remote_app_protocol.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

namespace crossdesk {
namespace {

using json = nlohmann::json;

bool IsValidUtf8AndBounded(std::string_view text, std::size_t max_bytes) {
  if (text.size() > max_bytes) return false;
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  for (std::size_t i = 0; i < text.size();) {
    const uint32_t first = bytes[i++];
    if (first == 0) return false;
    if (first < 0x80u) continue;
    const int extra = (first >= 0xC2u && first <= 0xDFu) ? 1
                    : (first >= 0xE0u && first <= 0xEFu) ? 2
                    : (first >= 0xF0u && first <= 0xF4u) ? 3
                                                         : -1;
    if (extra < 0 || text.size() - i < static_cast<std::size_t>(extra)) {
      return false;
    }
    uint32_t code = first & (0x7Fu >> (extra + 1));
    for (int j = 0; j < extra; ++j) {
      const uint32_t next = bytes[i++];
      if ((next & 0xC0u) != 0x80u) return false;
      code = (code << 6) | (next & 0x3Fu);
    }
    const uint32_t min_code = extra == 1 ? 0x80u : extra == 2 ? 0x800u : 0x10000u;
    if (code < min_code || code > 0x10FFFFu ||
        (code >= 0xD800u && code <= 0xDFFFu)) {
      return false;
    }
  }
  return true;
}

bool ValidCoord(int value) {
  return value >= kMinRemoteAppCoord && value <= kMaxRemoteAppCoord;
}

bool ValidDimension(int value) {
  return value >= 0 && value <= kMaxRemoteAppDimension;
}

bool ValidSlot(int slot) { return slot >= 0 && slot <= kMaxRemoteAppSlot; }

bool ReadBoundedInt(const json& obj, const char* key, int min_value,
                    int max_value, int* out) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) return false;
  if (it->is_number_unsigned()) {
    const uint64_t value = it->get<uint64_t>();
    if (max_value < 0 || value > static_cast<uint64_t>(max_value)) return false;
    const int narrowed = static_cast<int>(value);
    if (narrowed < min_value) return false;
    *out = narrowed;
    return true;
  }
  const int64_t value = it->get<int64_t>();
  if (value < min_value || value > max_value) return false;
  *out = static_cast<int>(value);
  return true;
}

bool ReadOptionalInt(const json& obj, const char* key, int min_value,
                     int max_value, int default_value, int* out) {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    *out = default_value;
    return true;
  }
  return ReadBoundedInt(obj, key, min_value, max_value, out);
}

bool ReadUint32(const json& obj, const char* key, bool required,
                uint32_t default_value, uint32_t* out) {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    if (required) return false;
    *out = default_value;
    return true;
  }
  if (!it->is_number_integer()) return false;
  if (it->is_number_unsigned()) {
    const uint64_t value = it->get<uint64_t>();
    if (value > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())) {
      return false;
    }
    *out = static_cast<uint32_t>(value);
    return true;
  }
  const int64_t value = it->get<int64_t>();
  if (value < 0 ||
      value > static_cast<int64_t>((std::numeric_limits<uint32_t>::max)())) {
    return false;
  }
  *out = static_cast<uint32_t>(value);
  return true;
}

bool ReadWindowIdValue(const json& value, uint64_t* out) {
  if (value.is_number_unsigned()) {
    *out = value.get<uint64_t>();
    return true;
  }
  if (value.is_number_integer()) {
    const int64_t signed_val = value.get<int64_t>();
    if (signed_val < 0) return false;
    *out = static_cast<uint64_t>(signed_val);
    return true;
  }
  if (!value.is_string()) return false;
  const auto& text = value.get_ref<const std::string&>();
  if (text.empty() || text.size() > 20) return false;
  uint64_t parsed_id = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto res = std::from_chars(begin, end, parsed_id);
  if (res.ec != std::errc{} || res.ptr != end) return false;
  *out = parsed_id;
  return true;
}

bool ReadWindowId(const json& obj, const char* key, bool required,
                  uint64_t* out) {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    if (required) return false;
    *out = 0;
    return true;
  }
  return ReadWindowIdValue(*it, out);
}

bool ReadBool(const json& obj, const char* key, bool required,
              bool default_value, bool* out) {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    if (required) return false;
    *out = default_value;
    return true;
  }
  if (!it->is_boolean()) return false;
  *out = it->get<bool>();
  return true;
}

bool ReadTolerantOptionalBool(const json& obj, const char* key,
                              bool default_value) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_boolean()) return default_value;
  return it->get<bool>();
}

int ReadSanitizedOptionalOffset(const json& obj, const char* key) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) return 0;
  if (it->is_number_unsigned()) {
    const uint64_t value = it->get<uint64_t>();
    const uint64_t clamped =
        (std::min)(value, static_cast<uint64_t>(kMaxRemoteAppDimension));
    return static_cast<int>(clamped);
  }
  const int64_t value = it->get<int64_t>();
  return static_cast<int>(std::clamp<int64_t>(value, 0, kMaxRemoteAppDimension));
}

bool ReadString(const json& obj, const char* key, bool required,
                std::size_t max_bytes, std::string* out) {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    if (required) return false;
    out->clear();
    return true;
  }
  if (!it->is_string()) return false;
  const auto& text = it->get_ref<const std::string&>();
  if (!IsValidUtf8AndBounded(text, max_bytes)) return false;
  *out = text;
  return true;
}

json WindowInfoToJson(const RemoteAppWindowInfo& info) {
  json item = {
      {"window_id", info.window_id},
      {"title", info.title},
      {"app_name", info.app_name},
      {"pid", info.pid},
      {"left", info.left},
      {"top", info.top},
      {"width", info.width},
      {"height", info.height},
      {"minimized", info.minimized},
      {"active", info.active},
  };
  if (info.topmost) item["topmost"] = true;
  if (info.elevated) item["elevated"] = true;
  if (info.maximized) item["maximized"] = true;
  return item;
}

bool ParseWindowInfo(const json& item, RemoteAppWindowInfo* out) {
  if (!item.is_object() || !out) return false;
  RemoteAppWindowInfo parsed{};
  if (!ReadWindowId(item, "window_id", true, &parsed.window_id) ||
      !ReadString(item, "title", false, kMaxRemoteAppTitleBytes,
                  &parsed.title) ||
      !ReadString(item, "app_name", false, kMaxRemoteAppNameBytes,
                  &parsed.app_name) ||
      !ReadUint32(item, "pid", false, 0, &parsed.pid) ||
      !ReadBoundedInt(item, "left", kMinRemoteAppCoord, kMaxRemoteAppCoord,
                      &parsed.left) ||
      !ReadBoundedInt(item, "top", kMinRemoteAppCoord, kMaxRemoteAppCoord,
                      &parsed.top) ||
      !ReadBoundedInt(item, "width", 0, kMaxRemoteAppDimension,
                      &parsed.width) ||
      !ReadBoundedInt(item, "height", 0, kMaxRemoteAppDimension,
                      &parsed.height) ||
      !ReadBool(item, "minimized", false, false, &parsed.minimized) ||
      !ReadBool(item, "active", false, false, &parsed.active) ||
      !ReadBool(item, "topmost", false, false, &parsed.topmost) ||
      !ReadBool(item, "elevated", false, false, &parsed.elevated) ||
      !ReadBool(item, "maximized", false, false, &parsed.maximized)) {
    return false;
  }
  if (!ValidateRemoteAppWindowInfo(parsed)) return false;
  *out = std::move(parsed);
  return true;
}

json StateToJson(const RemoteAppState& state) {
  json obj = {
      {"active", state.active},
      {"slot", state.slot},
      {"window_id", state.window_id},
      {"title", state.title},
      {"app_name", state.app_name},
      {"left", state.left},
      {"top", state.top},
      {"width", state.width},
      {"height", state.height},
      {"closed", state.closed},
      {"minimized", state.minimized},
  };
  if (state.maximized) obj["maximized"] = true;
  if (!state.reason.empty()) obj["reason"] = state.reason;
  if (!state.closed) {
    if (state.has_popup) obj["has_popup"] = true;
    if (state.frame_offset_x > 0) obj["frame_offset_x"] = state.frame_offset_x;
    if (state.frame_offset_y > 0) obj["frame_offset_y"] = state.frame_offset_y;
  }
  return obj;
}

bool ParseState(const json& obj, int fallback_slot, RemoteAppState* out) {
  if (!obj.is_object() || !out) return false;
  RemoteAppState parsed{};
  if (!ReadBool(obj, "active", true, false, &parsed.active) ||
      !ReadOptionalInt(obj, "slot", 0, kMaxRemoteAppSlot, fallback_slot,
                       &parsed.slot) ||
      !ReadWindowId(obj, "window_id", false, &parsed.window_id) ||
      !ReadString(obj, "title", false, kMaxRemoteAppTitleBytes,
                  &parsed.title) ||
      !ReadString(obj, "app_name", false, kMaxRemoteAppNameBytes,
                  &parsed.app_name) ||
      !ReadOptionalInt(obj, "left", kMinRemoteAppCoord, kMaxRemoteAppCoord, 0,
                       &parsed.left) ||
      !ReadOptionalInt(obj, "top", kMinRemoteAppCoord, kMaxRemoteAppCoord, 0,
                       &parsed.top) ||
      !ReadOptionalInt(obj, "width", 0, kMaxRemoteAppDimension, 0,
                       &parsed.width) ||
      !ReadOptionalInt(obj, "height", 0, kMaxRemoteAppDimension, 0,
                       &parsed.height) ||
      !ReadBool(obj, "closed", false, false, &parsed.closed) ||
      !ReadBool(obj, "minimized", false, false, &parsed.minimized) ||
      !ReadBool(obj, "maximized", false, false, &parsed.maximized) ||
      !ReadString(obj, "reason", false, kMaxRemoteAppErrorBytes,
                  &parsed.reason)) {
    return false;
  }
  parsed.has_popup = ReadTolerantOptionalBool(obj, "has_popup", false);
  parsed.frame_offset_x = ReadSanitizedOptionalOffset(obj, "frame_offset_x");
  parsed.frame_offset_y = ReadSanitizedOptionalOffset(obj, "frame_offset_y");
  if (parsed.closed) {
    parsed.has_popup = false;
    parsed.frame_offset_x = 0;
    parsed.frame_offset_y = 0;
  }
  if (!ValidateRemoteAppState(parsed)) return false;
  *out = std::move(parsed);
  return true;
}

bool ActionRequiresWindowId(RemoteAppAction action) {
  switch (action) {
    case RemoteAppAction::SelectWindow:
    case RemoteAppAction::RestoreWindow:
    case RemoteAppAction::FocusWindow:
    case RemoteAppAction::CloseWindow:
    case RemoteAppAction::ResizeWindow:
    case RemoteAppAction::MaximizeWindow:
    case RemoteAppAction::BeginLocalMove:
      return true;
    default:
      return false;
  }
}

double ResolveMappedExtent(double eff_extent, int captured_px, int encoded_px,
                           double scale_factor) {
  if (encoded_px <= 0) return eff_extent;
  const double raw_px = captured_px > 0 ? static_cast<double>(captured_px)
                                        : eff_extent * scale_factor;
  const double encoded = static_cast<double>(encoded_px);
  // Floor-even alignment trims at most < 2 pixels without scaling the surface.
  if (raw_px >= encoded && (raw_px - encoded) < 2.0) {
    const double mapped = encoded / scale_factor;
    if (mapped > 0.0 && mapped <= eff_extent + 1e-6) {
      return (std::min)(mapped, eff_extent);
    }
  }
  return eff_extent;
}

}  // namespace

const char* RemoteAppActionName(RemoteAppAction action) {
  switch (action) {
    case RemoteAppAction::ListWindows:
      return "list_windows";
    case RemoteAppAction::SelectWindow:
      return "select_window";
    case RemoteAppAction::ExitRemoteApp:
      return "exit_remote_app";
    case RemoteAppAction::RestoreWindow:
      return "restore_window";
    case RemoteAppAction::FocusWindow:
      return "focus_window";
    case RemoteAppAction::CloseWindow:
      return "close_window";
    case RemoteAppAction::WindowList:
      return "window_list";
    case RemoteAppAction::WindowState:
      return "window_state";
    case RemoteAppAction::ResizeWindow:
      return "resize_window";
    case RemoteAppAction::MaximizeWindow:
      return "maximize_window";
    case RemoteAppAction::BeginLocalMove:
      return "begin_local_move";
    case RemoteAppAction::Invalid:
    default:
      return "";
  }
}

RemoteAppAction ParseRemoteAppAction(std::string_view name) {
  if (name == "list_windows") return RemoteAppAction::ListWindows;
  if (name == "select_window") return RemoteAppAction::SelectWindow;
  if (name == "exit_remote_app") return RemoteAppAction::ExitRemoteApp;
  if (name == "restore_window") return RemoteAppAction::RestoreWindow;
  if (name == "focus_window") return RemoteAppAction::FocusWindow;
  if (name == "close_window") return RemoteAppAction::CloseWindow;
  if (name == "window_list") return RemoteAppAction::WindowList;
  if (name == "window_state") return RemoteAppAction::WindowState;
  if (name == "resize_window") return RemoteAppAction::ResizeWindow;
  if (name == "maximize_window") return RemoteAppAction::MaximizeWindow;
  if (name == "begin_local_move") return RemoteAppAction::BeginLocalMove;
  return RemoteAppAction::Invalid;
}

bool IsRemoteAppJsonPayload(std::string_view payload) {
  return !payload.empty() && payload.size() <= kMaxRemoteAppMessageBytes &&
         payload.find("\"remote_app\"") != std::string_view::npos;
}

std::string SanitizeRemoteAppText(std::string_view text,
                                  std::size_t max_bytes) {
  std::string out;
  out.reserve((std::min)(text.size(), max_bytes));
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  for (std::size_t i = 0; i < text.size() && out.size() < max_bytes;) {
    const uint32_t first = bytes[i];
    if (first == 0) {
      ++i;
      continue;
    }
    if (first < 0x80u) {
      ++i;
      if (first == '\r' || first == '\n' || first == '\t') {
        out.push_back(' ');
      } else if (first >= 0x20u && first != 0x7Fu) {
        out.push_back(static_cast<char>(first));
      }
      continue;
    }
    const int extra = (first >= 0xC2u && first <= 0xDFu) ? 1
                    : (first >= 0xE0u && first <= 0xEFu) ? 2
                    : (first >= 0xF0u && first <= 0xF4u) ? 3
                                                         : -1;
    const std::size_t seq_len = extra > 0 ? static_cast<std::size_t>(extra + 1) : 0;
    if (extra < 0 || text.size() - i < seq_len) {
      ++i;
      continue;
    }
    uint32_t code = first & (0x7Fu >> (extra + 1));
    bool valid = true;
    for (int j = 1; j <= extra; ++j) {
      const uint32_t next = bytes[i + static_cast<std::size_t>(j)];
      if ((next & 0xC0u) != 0x80u) {
        valid = false;
        break;
      }
      code = (code << 6) | (next & 0x3Fu);
    }
    const uint32_t min_code = extra == 1 ? 0x80u : extra == 2 ? 0x800u : 0x10000u;
    if (!valid || code < min_code || code > 0x10FFFFu ||
        (code >= 0xD800u && code <= 0xDFFFu)) {
      ++i;
      continue;
    }
    if (out.size() + seq_len > max_bytes) break;
    out.append(text.data() + i, seq_len);
    i += seq_len;
  }
  return out;
}

bool ValidateRemoteAppWindowInfo(const RemoteAppWindowInfo& info) {
  return info.window_id != 0 &&
         IsValidUtf8AndBounded(info.title, kMaxRemoteAppTitleBytes) &&
         IsValidUtf8AndBounded(info.app_name, kMaxRemoteAppNameBytes) &&
         ValidCoord(info.left) && ValidCoord(info.top) &&
         ValidDimension(info.width) && ValidDimension(info.height);
}

bool ValidateRemoteAppState(const RemoteAppState& state) {
  if (!ValidSlot(state.slot)) return false;
  if (state.active && !state.closed && state.window_id == 0) return false;
  if (state.closed && (state.minimized || state.maximized)) return false;
  return IsValidUtf8AndBounded(state.title, kMaxRemoteAppTitleBytes) &&
         IsValidUtf8AndBounded(state.app_name, kMaxRemoteAppNameBytes) &&
         IsValidUtf8AndBounded(state.reason, kMaxRemoteAppErrorBytes) &&
         ValidCoord(state.left) && ValidCoord(state.top) &&
         ValidDimension(state.width) && ValidDimension(state.height) &&
         ValidDimension(state.frame_offset_x) &&
         ValidDimension(state.frame_offset_y);
}

bool ValidateRemoteAppMessage(const RemoteAppMessage& message) {
  if (message.version != kRemoteAppProtocolVersion) return false;
  if (message.action == RemoteAppAction::Invalid) return false;
  if (!ValidSlot(message.slot)) return false;
  if (!IsValidUtf8AndBounded(message.error, kMaxRemoteAppErrorBytes)) {
    return false;
  }
  if (ActionRequiresWindowId(message.action) && message.window_id == 0) {
    return false;
  }
  if (message.exit_all && message.action != RemoteAppAction::ExitRemoteApp) {
    return false;
  }
  if (message.action == RemoteAppAction::ResizeWindow) {
    if (message.width < kMinRemoteAppResizeWidth ||
        message.width > kMaxRemoteAppDimension ||
        message.height < kMinRemoteAppResizeHeight ||
        message.height > kMaxRemoteAppDimension) {
      return false;
    }
  }
  if (message.action == RemoteAppAction::WindowList) {
    if (message.windows.size() > kMaxRemoteAppWindows) return false;
    for (const auto& item : message.windows) {
      if (!ValidateRemoteAppWindowInfo(item)) return false;
    }
  }
  if (message.action == RemoteAppAction::WindowState) {
    if (!ValidateRemoteAppState(message.state)) return false;
    if (message.state.slot != message.slot) return false;
  }
  return true;
}

std::string EncodeRemoteAppMessage(const RemoteAppMessage& message) {
  if (!ValidateRemoteAppMessage(message)) return {};
  try {
    json envelope = {
        {"type", kRemoteAppMessageType},
        {"version", message.version},
        {"action", RemoteAppActionName(message.action)},
        {"slot", message.slot},
    };
    if (message.request_id != 0) envelope["request_id"] = message.request_id;

    switch (message.action) {
      case RemoteAppAction::ListWindows:
        break;
      case RemoteAppAction::ExitRemoteApp:
        if (message.exit_all) envelope["all"] = true;
        break;
      case RemoteAppAction::SelectWindow:
      case RemoteAppAction::RestoreWindow:
      case RemoteAppAction::MaximizeWindow:
      case RemoteAppAction::BeginLocalMove:
      case RemoteAppAction::FocusWindow:
      case RemoteAppAction::CloseWindow:
        envelope["window_id"] = message.window_id;
        break;
      case RemoteAppAction::ResizeWindow:
        envelope["window_id"] = message.window_id;
        envelope["width"] = message.width;
        envelope["height"] = message.height;
        break;
      case RemoteAppAction::WindowList: {
        envelope["accepted"] = message.accepted;
        if (!message.error.empty()) envelope["error"] = message.error;
        json list = json::array();
        for (const auto& item : message.windows) {
          list.push_back(WindowInfoToJson(item));
        }
        envelope["windows"] = std::move(list);
        break;
      }
      case RemoteAppAction::WindowState:
        envelope["accepted"] = message.accepted;
        if (!message.error.empty()) envelope["error"] = message.error;
        envelope["state"] = StateToJson(message.state);
        break;
      case RemoteAppAction::Invalid:
      default:
        return {};
    }

    const std::string dumped = envelope.dump();
    if (dumped.size() > kMaxRemoteAppMessageBytes) return {};
    return dumped;
  } catch (...) {
    return {};
  }
}

bool DecodeRemoteAppMessage(std::string_view json_text,
                            RemoteAppMessage* output) {
  if (!output || json_text.empty() ||
      json_text.size() > kMaxRemoteAppMessageBytes) {
    return false;
  }
  const json envelope =
      ParseBoundedJson(json_text, kMaxRemoteAppMessageBytes, kMaxJsonNestingDepth);
  if (!envelope.is_object()) return false;

  const auto type_it = envelope.find("type");
  if (type_it == envelope.end() || !type_it->is_string() ||
      type_it->get_ref<const std::string&>() != kRemoteAppMessageType) {
    return false;
  }

  RemoteAppMessage parsed{};
  if (!ReadBoundedInt(envelope, "version", kRemoteAppProtocolVersion,
                      kRemoteAppProtocolVersion, &parsed.version)) {
    return false;
  }
  const auto action_it = envelope.find("action");
  if (action_it == envelope.end() || !action_it->is_string()) return false;
  parsed.action = ParseRemoteAppAction(action_it->get_ref<const std::string&>());
  if (parsed.action == RemoteAppAction::Invalid) return false;

  if (!ReadUint32(envelope, "request_id", false, 0, &parsed.request_id) ||
      !ReadOptionalInt(envelope, "slot", 0, kMaxRemoteAppSlot, 0,
                       &parsed.slot) ||
      !ReadBool(envelope, "accepted", false, true, &parsed.accepted) ||
      !ReadString(envelope, "error", false, kMaxRemoteAppErrorBytes,
                  &parsed.error)) {
    return false;
  }

  switch (parsed.action) {
    case RemoteAppAction::ListWindows:
      break;
    case RemoteAppAction::ExitRemoteApp:
      if (!ReadBool(envelope, "all", false, false, &parsed.exit_all)) {
        return false;
      }
      break;
    case RemoteAppAction::SelectWindow:
    case RemoteAppAction::RestoreWindow:
    case RemoteAppAction::MaximizeWindow:
    case RemoteAppAction::BeginLocalMove:
    case RemoteAppAction::FocusWindow:
    case RemoteAppAction::CloseWindow:
      if (!ReadWindowId(envelope, "window_id", true, &parsed.window_id) ||
          parsed.window_id == 0) {
        return false;
      }
      break;
    case RemoteAppAction::ResizeWindow:
      if (!ReadWindowId(envelope, "window_id", true, &parsed.window_id) ||
          parsed.window_id == 0 ||
          !ReadBoundedInt(envelope, "width", kMinRemoteAppResizeWidth,
                          kMaxRemoteAppDimension, &parsed.width) ||
          !ReadBoundedInt(envelope, "height", kMinRemoteAppResizeHeight,
                          kMaxRemoteAppDimension, &parsed.height)) {
        return false;
      }
      break;
    case RemoteAppAction::WindowList: {
      const auto windows_it = envelope.find("windows");
      if (windows_it == envelope.end() || !windows_it->is_array() ||
          windows_it->size() > kMaxRemoteAppWindows) {
        return false;
      }
      parsed.windows.reserve(windows_it->size());
      for (const auto& item : *windows_it) {
        RemoteAppWindowInfo info{};
        if (!ParseWindowInfo(item, &info)) return false;
        parsed.windows.push_back(std::move(info));
      }
      break;
    }
    case RemoteAppAction::WindowState: {
      const auto state_it = envelope.find("state");
      if (state_it == envelope.end() ||
          !ParseState(*state_it, parsed.slot, &parsed.state)) {
        return false;
      }
      if (parsed.state.slot != parsed.slot) return false;
      break;
    }
    case RemoteAppAction::Invalid:
    default:
      return false;
  }

  if (!ValidateRemoteAppMessage(parsed)) return false;
  *output = std::move(parsed);
  return true;
}

RemoteAppMessage MakeListWindowsRequest(uint32_t request_id, int slot) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::ListWindows;
  msg.request_id = request_id;
  msg.slot = slot;
  return msg;
}

RemoteAppMessage MakeSelectWindowRequest(uint64_t window_id,
                                         uint32_t request_id, int slot) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::SelectWindow;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.window_id = window_id;
  return msg;
}

RemoteAppMessage MakeExitRemoteAppRequest(uint32_t request_id, int slot,
                                          bool exit_all) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::ExitRemoteApp;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.exit_all = exit_all;
  return msg;
}

RemoteAppMessage MakeRestoreWindowRequest(uint64_t window_id,
                                          uint32_t request_id, int slot) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::RestoreWindow;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.window_id = window_id;
  return msg;
}

RemoteAppMessage MakeMaximizeWindowRequest(uint64_t window_id,
                                           uint32_t request_id, int slot) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::MaximizeWindow;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.window_id = window_id;
  return msg;
}

RemoteAppMessage MakeBeginLocalMoveEvent(uint64_t window_id,
                                         uint32_t request_id, int slot) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::BeginLocalMove;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.window_id = window_id;
  return msg;
}

RemoteAppMessage MakeFocusWindowRequest(uint64_t window_id, uint32_t request_id,
                                        int slot) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::FocusWindow;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.window_id = window_id;
  return msg;
}

RemoteAppMessage MakeCloseWindowRequest(uint64_t window_id, uint32_t request_id,
                                        int slot) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::CloseWindow;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.window_id = window_id;
  return msg;
}

RemoteAppMessage MakeResizeWindowRequest(uint64_t window_id, int width,
                                         int height, uint32_t request_id,
                                         int slot) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::ResizeWindow;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.window_id = window_id;
  msg.width = width;
  msg.height = height;
  return msg;
}

RemoteAppMessage MakeWindowListResponse(
    std::vector<RemoteAppWindowInfo> windows, uint32_t request_id, int slot,
    bool accepted, std::string error) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::WindowList;
  msg.request_id = request_id;
  msg.slot = slot;
  msg.windows = std::move(windows);
  msg.accepted = accepted;
  msg.error = std::move(error);
  return msg;
}

RemoteAppMessage MakeWindowStateEvent(const RemoteAppState& state,
                                      uint32_t request_id, bool accepted,
                                      std::string error) {
  RemoteAppMessage msg{};
  msg.action = RemoteAppAction::WindowState;
  msg.request_id = request_id;
  msg.slot = state.slot;
  msg.state = state;
  msg.accepted = accepted;
  msg.error = std::move(error);
  return msg;
}

RemoteAppFrameGeometry MakeRemoteAppFrameGeometryWithDwm(
    const RemoteAppRect& window_rect, const RemoteAppRect& extended_bounds,
    int encoded_width, int encoded_height, double scale_factor) {
  RemoteAppFrameGeometry geom{};
  geom.encoded_width = encoded_width;
  geom.encoded_height = encoded_height;
  geom.scale_factor = scale_factor;

  if (!window_rect.valid() && extended_bounds.valid()) {
    geom.window_bounds = extended_bounds;
    return geom;
  }
  if (!extended_bounds.valid()) {
    geom.window_bounds = window_rect;
    return geom;
  }

  // If the encoded frame matches the full GetWindowRect (including invisible
  // DWM borders) rather than DWMWA_EXTENDED_FRAME_BOUNDS, keep window_rect
  // uncropped so input lands on the rendered pixels.
  if (encoded_width > 0 && encoded_height > 0 &&
      std::isfinite(scale_factor) && scale_factor > 0.0) {
    const int ext_even_w =
        static_cast<int>(std::floor(extended_bounds.width * scale_factor)) & ~1;
    const int ext_even_h =
        static_cast<int>(std::floor(extended_bounds.height * scale_factor)) &
        ~1;
    const int raw_even_w =
        static_cast<int>(std::floor(window_rect.width * scale_factor)) & ~1;
    const int raw_even_h =
        static_cast<int>(std::floor(window_rect.height * scale_factor)) & ~1;
    const int diff_ext =
        std::abs(encoded_width - ext_even_w) + std::abs(encoded_height - ext_even_h);
    const int diff_raw =
        std::abs(encoded_width - raw_even_w) + std::abs(encoded_height - raw_even_h);
    if (diff_raw <= 2 && diff_ext > diff_raw + 2) {
      geom.window_bounds = window_rect;
      return geom;
    }
  }

  geom.window_bounds = window_rect;
  geom.border_left = extended_bounds.left - window_rect.left;
  geom.border_top = extended_bounds.top - window_rect.top;
  geom.border_right = window_rect.right() - extended_bounds.right();
  geom.border_bottom = window_rect.bottom() - extended_bounds.bottom();
  return geom;
}

bool ResolveRemoteAppEffectiveRect(const RemoteAppFrameGeometry& geometry,
                                   double* out_left, double* out_top,
                                   double* out_mapped_width,
                                   double* out_mapped_height) {
  if (!out_left || !out_top || !out_mapped_width || !out_mapped_height) {
    return false;
  }
  if (!std::isfinite(geometry.scale_factor) || geometry.scale_factor <= 0.0) {
    return false;
  }
  const int64_t eff_left =
      static_cast<int64_t>(geometry.window_bounds.left) + geometry.border_left;
  const int64_t eff_top =
      static_cast<int64_t>(geometry.window_bounds.top) + geometry.border_top;
  const int64_t eff_width =
      static_cast<int64_t>(geometry.window_bounds.width) -
      geometry.border_left - geometry.border_right;
  const int64_t eff_height =
      static_cast<int64_t>(geometry.window_bounds.height) -
      geometry.border_top - geometry.border_bottom;
  if (eff_width <= 0 || eff_height <= 0 ||
      eff_width > kMaxRemoteAppDimension ||
      eff_height > kMaxRemoteAppDimension) {
    return false;
  }
  const double mapped_w = ResolveMappedExtent(
      static_cast<double>(eff_width), geometry.captured_width,
      geometry.encoded_width, geometry.scale_factor);
  const double mapped_h = ResolveMappedExtent(
      static_cast<double>(eff_height), geometry.captured_height,
      geometry.encoded_height, geometry.scale_factor);
  if (!(mapped_w > 0.0 && mapped_h > 0.0)) return false;

  *out_left = static_cast<double>(eff_left);
  *out_top = static_cast<double>(eff_top);
  *out_mapped_width = mapped_w;
  *out_mapped_height = mapped_h;
  return true;
}

bool MapWindowNormalizedToScreen(
    float norm_x, float norm_y, const RemoteAppFrameGeometry& geometry,
    RemoteAppScreenPoint* out_screen, bool allow_extrapolation,
    const RemoteAppRect* virtual_desktop_bounds) {
  if (!out_screen || !std::isfinite(norm_x) || !std::isfinite(norm_y)) {
    return false;
  }
  double left = 0.0, top = 0.0, width = 0.0, height = 0.0;
  if (!ResolveRemoteAppEffectiveRect(geometry, &left, &top, &width, &height)) {
    return false;
  }
  if (!allow_extrapolation) {
    const double cx = std::clamp(static_cast<double>(norm_x), 0.0, 1.0);
    const double cy = std::clamp(static_cast<double>(norm_y), 0.0, 1.0);
    const double sx = left + cx * width;
    const double sy = top + cy * height;

    const int max_dx = (std::max)(0, static_cast<int>(std::ceil(width)) - 1);
    const int max_dy = (std::max)(0, static_cast<int>(std::ceil(height)) - 1);
    const int dx =
        (std::min)(static_cast<int>(std::floor(cx * width)), max_dx);
    const int dy =
        (std::min)(static_cast<int>(std::floor(cy * height)), max_dy);

    out_screen->x = sx;
    out_screen->y = sy;
    out_screen->pixel_x = static_cast<int>(std::llround(left)) + dx;
    out_screen->pixel_y = static_cast<int>(std::llround(top)) + dy;
    return true;
  }

  const double cx = std::clamp(static_cast<double>(norm_x),
                               kMinRemoteAppExtrapolatedNorm,
                               kMaxRemoteAppExtrapolatedNorm);
  const double cy = std::clamp(static_cast<double>(norm_y),
                               kMinRemoteAppExtrapolatedNorm,
                               kMaxRemoteAppExtrapolatedNorm);
  double sx = left + cx * width;
  double sy = top + cy * height;

  const int64_t int_min =
      static_cast<int64_t>((std::numeric_limits<int>::min)());
  const int64_t int_max =
      static_cast<int64_t>((std::numeric_limits<int>::max)());
  int64_t min_px = kMinRemoteAppCoord;
  int64_t max_px = kMaxRemoteAppCoord;
  int64_t min_py = kMinRemoteAppCoord;
  int64_t max_py = kMaxRemoteAppCoord;
  if (virtual_desktop_bounds && virtual_desktop_bounds->valid()) {
    min_px = std::clamp<int64_t>(
        static_cast<int64_t>(virtual_desktop_bounds->left), int_min, int_max);
    max_px = std::clamp<int64_t>(
        static_cast<int64_t>(virtual_desktop_bounds->left) +
            static_cast<int64_t>(virtual_desktop_bounds->width) - 1,
        min_px, int_max);
    min_py = std::clamp<int64_t>(
        static_cast<int64_t>(virtual_desktop_bounds->top), int_min, int_max);
    max_py = std::clamp<int64_t>(
        static_cast<int64_t>(virtual_desktop_bounds->top) +
            static_cast<int64_t>(virtual_desktop_bounds->height) - 1,
        min_py, int_max);
    sx = std::clamp(sx, static_cast<double>(min_px),
                    static_cast<double>(max_px) + 1.0);
    sy = std::clamp(sy, static_cast<double>(min_py),
                    static_cast<double>(max_py) + 1.0);
  } else {
    sx = std::clamp(sx, static_cast<double>(min_px),
                    static_cast<double>(max_px));
    sy = std::clamp(sy, static_cast<double>(min_py),
                    static_cast<double>(max_py));
  }

  const int64_t raw_px = static_cast<int64_t>(std::floor(sx));
  const int64_t raw_py = static_cast<int64_t>(std::floor(sy));
  out_screen->x = sx;
  out_screen->y = sy;
  out_screen->pixel_x =
      static_cast<int>(std::clamp<int64_t>(raw_px, min_px, max_px));
  out_screen->pixel_y =
      static_cast<int>(std::clamp<int64_t>(raw_py, min_py, max_py));
  return true;
}

bool MapScreenCursorToWindow(double screen_x, double screen_y,
                             const RemoteAppFrameGeometry& geometry,
                             RemoteAppCursorMapping* out_cursor) {
  if (!out_cursor) return false;
  *out_cursor = {};
  if (!std::isfinite(screen_x) || !std::isfinite(screen_y)) return false;

  double left = 0.0, top = 0.0, width = 0.0, height = 0.0;
  if (!ResolveRemoteAppEffectiveRect(geometry, &left, &top, &width, &height)) {
    return false;
  }

  const bool inside = screen_x >= left && screen_x < left + width &&
                      screen_y >= top && screen_y < top + height;
  const double nx = (screen_x - left) / width;
  const double ny = (screen_y - top) / height;
  out_cursor->inside = inside;
  out_cursor->x = static_cast<float>(std::clamp(nx, 0.0, 1.0));
  out_cursor->y = static_cast<float>(std::clamp(ny, 0.0, 1.0));
  return true;
}

bool RemoteAppDragAnchor::OnButtonDown(
    uint32_t button_bit, float norm_x, float norm_y,
    const RemoteAppFrameGeometry& current_geometry,
    RemoteAppScreenPoint* out_screen, bool allow_extrapolation,
    const RemoteAppRect* virtual_desktop_bounds) {
  if (button_bit == 0) return false;
  if (!anchored_) {
    RemoteAppScreenPoint mapped{};
    if (!MapWindowNormalizedToScreen(norm_x, norm_y, current_geometry, &mapped,
                                     false, virtual_desktop_bounds)) {
      return false;
    }
    anchor_geometry_ = current_geometry;
    anchored_ = true;
    pressed_buttons_ = button_bit;
    if (out_screen) *out_screen = mapped;
    return true;
  }

  RemoteAppScreenPoint mapped{};
  if (!MapWindowNormalizedToScreen(norm_x, norm_y, anchor_geometry_, &mapped,
                                   allow_extrapolation,
                                   virtual_desktop_bounds)) {
    return false;
  }
  pressed_buttons_ |= button_bit;
  if (out_screen) *out_screen = mapped;
  return true;
}

bool RemoteAppDragAnchor::OnMove(
    float norm_x, float norm_y, const RemoteAppFrameGeometry& current_geometry,
    RemoteAppScreenPoint* out_screen, bool allow_extrapolation,
    const RemoteAppRect* virtual_desktop_bounds) const {
  const auto& active_geometry = anchored_ ? anchor_geometry_ : current_geometry;
  const bool extrapolate = allow_extrapolation && anchored_;
  return MapWindowNormalizedToScreen(norm_x, norm_y, active_geometry,
                                     out_screen, extrapolate,
                                     virtual_desktop_bounds);
}

bool RemoteAppDragAnchor::OnButtonUp(
    uint32_t button_bit, float norm_x, float norm_y,
    const RemoteAppFrameGeometry& current_geometry,
    RemoteAppScreenPoint* out_screen, bool allow_extrapolation,
    const RemoteAppRect* virtual_desktop_bounds) {
  const auto& active_geometry = anchored_ ? anchor_geometry_ : current_geometry;
  const bool extrapolate = allow_extrapolation && anchored_;
  RemoteAppScreenPoint mapped{};
  const bool ok = MapWindowNormalizedToScreen(norm_x, norm_y, active_geometry,
                                              &mapped, extrapolate,
                                              virtual_desktop_bounds);
  if (ok && out_screen) *out_screen = mapped;
  if (button_bit != 0) {
    pressed_buttons_ &= ~button_bit;
    if (pressed_buttons_ == 0) {
      anchored_ = false;
      anchor_geometry_ = {};
    }
  }
  return ok;
}

void RemoteAppDragAnchor::Reset() {
  anchored_ = false;
  pressed_buttons_ = 0;
  anchor_geometry_ = {};
}

RemoteAppAnchoredPositionResult ComputeRemoteAppAnchoredPosition(
    double current_pos_x, double current_pos_y, int prev_offset_x,
    int prev_offset_y, int next_offset_x, int next_offset_y,
    int prev_anchor_shift_x, int prev_anchor_shift_y, double effective_scale,
    double desktop_scale, const RemoteAppRect& work_area,
    double outer_width_desktop, double outer_height_desktop) {
  const double safe_pos_x = std::isfinite(current_pos_x) ? current_pos_x : 0.0;
  const double safe_pos_y = std::isfinite(current_pos_y) ? current_pos_y : 0.0;
  const double safe_eff_scale =
      (std::isfinite(effective_scale) && effective_scale > 0.0)
          ? effective_scale
          : 1.0;
  const double safe_desk_scale =
      (std::isfinite(desktop_scale) && desktop_scale > 0.0) ? desktop_scale
                                                            : 1.0;
  const int safe_prev_ox = (std::max)(0, prev_offset_x);
  const int safe_prev_oy = (std::max)(0, prev_offset_y);
  const int safe_next_ox = (std::max)(0, next_offset_x);
  const int safe_next_oy = (std::max)(0, next_offset_y);
  const double safe_outer_w =
      (std::isfinite(outer_width_desktop) && outer_width_desktop > 0.0)
          ? outer_width_desktop
          : 0.0;
  const double safe_outer_h =
      (std::isfinite(outer_height_desktop) && outer_height_desktop > 0.0)
          ? outer_height_desktop
          : 0.0;

  const double desired_dx =
      (safe_next_ox == 0 && safe_prev_ox > 0)
          ? -static_cast<double>(prev_anchor_shift_x)
          : -(static_cast<double>(safe_next_ox - safe_prev_ox) /
              safe_eff_scale) *
                safe_desk_scale;
  const double desired_dy =
      (safe_next_oy == 0 && safe_prev_oy > 0)
          ? -static_cast<double>(prev_anchor_shift_y)
          : -(static_cast<double>(safe_next_oy - safe_prev_oy) /
              safe_eff_scale) *
                safe_desk_scale;

  double target_x = safe_pos_x + desired_dx;
  double target_y = safe_pos_y + desired_dy;
  if (work_area.valid()) {
    const double min_x = static_cast<double>(work_area.left);
    const double min_y = static_cast<double>(work_area.top);
    const double spare_w =
        (std::max)(0.0, static_cast<double>(work_area.width) - safe_outer_w);
    const double spare_h =
        (std::max)(0.0, static_cast<double>(work_area.height) - safe_outer_h);
    target_x = std::clamp(target_x, min_x, min_x + spare_w);
    target_y = std::clamp(target_y, min_y, min_y + spare_h);
  }

  const int cur_x = static_cast<int>(std::llround(safe_pos_x));
  const int cur_y = static_cast<int>(std::llround(safe_pos_y));
  RemoteAppAnchoredPositionResult result{};
  result.pos_x = static_cast<int>(std::llround(target_x));
  result.pos_y = static_cast<int>(std::llround(target_y));
  result.applied_delta_x = result.pos_x - cur_x;
  result.applied_delta_y = result.pos_y - cur_y;
  result.next_anchor_shift_x =
      (safe_next_ox == 0) ? 0 : (prev_anchor_shift_x + result.applied_delta_x);
  result.next_anchor_shift_y =
      (safe_next_oy == 0) ? 0 : (prev_anchor_shift_y + result.applied_delta_y);
  return result;
}

}  // namespace crossdesk
