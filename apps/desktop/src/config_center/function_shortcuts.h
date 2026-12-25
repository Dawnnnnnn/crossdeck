/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_CONFIG_CENTER_FUNCTION_SHORTCUTS_H_
#define CROSSDESK_CONFIG_CENTER_FUNCTION_SHORTCUTS_H_

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk {

struct FunctionShortcutSpec {
  const char* id;
  const char* label_key;
  const char* default_chord;
  const char* mac_default_chord;
};

// 18 customizable desktop function shortcuts (including boss key).
inline constexpr std::array<FunctionShortcutSpec, 18> kFunctionShortcutSpecs{{
    {"boss_key", "老板键（一键隐藏全部窗口）", "Ctrl+Alt+B", "Ctrl+Alt+B"},
    {"toggle_fullscreen", "全屏 / 窗口切换", "Ctrl+Alt+F", "Ctrl+Meta+F"},
    {"toggle_floating_ball", "显示 / 隐藏悬浮球", "Ctrl+Alt+G", "Ctrl+Alt+G"},
    {"prev_display", "切换上一个屏幕", "Ctrl+Alt+Left", "Ctrl+Alt+Left"},
    {"next_display", "切换下一个屏幕", "Ctrl+Alt+Right", "Ctrl+Alt+Right"},
    {"toggle_view_only", "切换仅观看模式", "Ctrl+Alt+V", "Ctrl+Alt+V"},
    {"toggle_mouse_lock", "锁定 / 解锁鼠标（游戏模式）", "Ctrl+Alt+Enter", "Ctrl+Alt+Enter"},
    {"toggle_mute", "静音 / 取消静音", "Ctrl+Alt+M", "Ctrl+Alt+M"},
    {"send_ctrl_alt_del", "发送 Ctrl+Alt+Del", "Ctrl+Alt+End", "Ctrl+Alt+End"},
    {"open_file_transfer", "打开文件传输", "Ctrl+Alt+T", "Ctrl+Alt+T"},
    {"toggle_privacy_screen", "开关隐私屏", "Ctrl+Alt+P", "Ctrl+Alt+P"},
    {"toggle_network_stats", "显示 / 隐藏网络状态", "Ctrl+Alt+N", "Ctrl+Alt+N"},
    {"toggle_hud_overlay", "切换全屏状态浮窗", "Ctrl+Alt+H", "Ctrl+Alt+H"},
    {"toggle_clipboard_sync", "切换当前设备剪贴板同步", "Ctrl+Alt+C", "Ctrl+Alt+C"},
    {"toggle_microphone", "开启 / 关闭麦克风共享", "Ctrl+Alt+K", "Ctrl+Alt+K"},
    {"open_session_settings", "打开会话画质与操控设置", "Ctrl+Alt+S", "Ctrl+Alt+S"},
    {"switch_stream_window", "切换远控会话窗口", "Ctrl+Alt+W", "Ctrl+Alt+W"},
    {"disconnect_session", "退出当前远控会话", "Ctrl+Alt+Q", "Ctrl+Alt+Q"},
}};

struct ParsedFunctionShortcut {
  bool ctrl = false;
  bool alt = false;
  bool shift = false;
  bool meta = false;
  int vk = 0;

  bool Valid() const noexcept { return vk != 0; }
  bool HasModifier() const noexcept { return ctrl || alt || shift || meta; }
  bool operator==(const ParsedFunctionShortcut& other) const noexcept {
    return ctrl == other.ctrl && alt == other.alt && shift == other.shift &&
           meta == other.meta && vk == other.vk;
  }
};

namespace shortcut_detail {

inline std::string TrimUpper(std::string_view input) {
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
    input.remove_prefix(1);
  }
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
    input.remove_suffix(1);
  }
  std::string out;
  out.reserve(input.size());
  for (char ch : input) {
    out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
  }
  return out;
}

inline int KeyNameToVk(std::string_view token) {
  const std::string upper = TrimUpper(token);
  if (upper.size() == 1) {
    const char ch = upper[0];
    if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
      return static_cast<int>(ch);
    }
    return 0;
  }
  if (upper == "ENTER" || upper == "RETURN") return 0x0D;
  if (upper == "SPACE") return 0x20;
  if (upper == "TAB") return 0x09;
  if (upper == "BACKSPACE") return 0x08;
  if (upper == "ESC" || upper == "ESCAPE") return 0x1B;
  if (upper == "LEFT") return 0x25;
  if (upper == "UP") return 0x26;
  if (upper == "RIGHT") return 0x27;
  if (upper == "DOWN") return 0x28;
  if (upper == "HOME") return 0x24;
  if (upper == "END") return 0x23;
  if (upper == "PAGEUP" || upper == "PGUP") return 0x21;
  if (upper == "PAGEDOWN" || upper == "PGDN") return 0x22;
  if (upper == "INSERT" || upper == "INS") return 0x2D;
  if (upper == "DELETE" || upper == "DEL") return 0x2E;
  if (upper.size() >= 2 && upper[0] == 'F') {
    int fn = 0;
    bool digits = true;
    for (size_t i = 1; i < upper.size(); ++i) {
      if (upper[i] < '0' || upper[i] > '9') {
        digits = false;
        break;
      }
      fn = fn * 10 + (upper[i] - '0');
    }
    if (digits && fn >= 1 && fn <= 12) return 0x70 + (fn - 1);
  }
  return 0;
}

inline std::string VkToCanonicalKeyName(int vk) {
  if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
    return std::string(1, static_cast<char>(vk));
  }
  switch (vk) {
    case 0x0D: return "Enter";
    case 0x20: return "Space";
    case 0x09: return "Tab";
    case 0x08: return "Backspace";
    case 0x1B: return "Esc";
    case 0x25: return "Left";
    case 0x26: return "Up";
    case 0x27: return "Right";
    case 0x28: return "Down";
    case 0x24: return "Home";
    case 0x23: return "End";
    case 0x21: return "PageUp";
    case 0x22: return "PageDown";
    case 0x2D: return "Insert";
    case 0x2E: return "Delete";
    default:
      if (vk >= 0x70 && vk <= 0x7B) {
        return "F" + std::to_string(vk - 0x70 + 1);
      }
      return {};
  }
}

inline bool IsFunctionKeyVk(int vk) noexcept { return vk >= 0x70 && vk <= 0x7B; }

}  // namespace shortcut_detail

inline bool IsKnownFunctionShortcutAction(std::string_view action_id) {
  for (const auto& spec : kFunctionShortcutSpecs) {
    if (action_id == spec.id) return true;
  }
  return false;
}

inline std::string DefaultFunctionShortcutChord(std::string_view action_id) {
  for (const auto& spec : kFunctionShortcutSpecs) {
    if (action_id == spec.id) {
#ifdef __APPLE__
      return spec.mac_default_chord;
#else
      return spec.default_chord;
#endif
    }
  }
  return {};
}

inline std::map<std::string, std::string> DefaultFunctionShortcuts() {
  std::map<std::string, std::string> result;
  for (const auto& spec : kFunctionShortcutSpecs) {
#ifdef __APPLE__
    result.emplace(spec.id, spec.mac_default_chord);
#else
    result.emplace(spec.id, spec.default_chord);
#endif
  }
  return result;
}

inline std::optional<ParsedFunctionShortcut> ParseFunctionShortcut(
    std::string_view chord) {
  ParsedFunctionShortcut parsed{};
  if (chord.empty()) return std::nullopt;
  size_t pos = 0;
  while (pos <= chord.size()) {
    const size_t plus = chord.find('+', pos);
    const std::string_view part =
        plus == std::string_view::npos ? chord.substr(pos)
                                       : chord.substr(pos, plus - pos);
    const std::string upper = shortcut_detail::TrimUpper(part);
    if (upper.empty()) return std::nullopt;
    if (upper == "CTRL" || upper == "CONTROL") {
      parsed.ctrl = true;
    } else if (upper == "ALT" || upper == "OPT" || upper == "OPTION") {
      parsed.alt = true;
    } else if (upper == "SHIFT") {
      parsed.shift = true;
    } else if (upper == "META" || upper == "WIN" || upper == "CMD" ||
               upper == "COMMAND" || upper == "SUPER") {
      parsed.meta = true;
    } else {
      const int vk = shortcut_detail::KeyNameToVk(upper);
      if (vk == 0 || parsed.vk != 0) return std::nullopt;
      parsed.vk = vk;
    }
    if (plus == std::string_view::npos) break;
    pos = plus + 1;
  }
  if (!parsed.Valid()) return std::nullopt;
  // Disallow bare printable/navigation keys without a modifier so typing is never hijacked.
  if (!parsed.HasModifier() && !shortcut_detail::IsFunctionKeyVk(parsed.vk)) {
    return std::nullopt;
  }
  return parsed;
}

inline std::string FormatFunctionShortcut(const ParsedFunctionShortcut& parsed) {
  if (!parsed.Valid()) return {};
  std::string out;
  auto append = [&](const char* token) {
    if (!out.empty()) out.push_back('+');
    out += token;
  };
  if (parsed.ctrl) append("Ctrl");
  if (parsed.alt) append("Alt");
  if (parsed.shift) append("Shift");
  if (parsed.meta) append("Meta");
  const std::string key = shortcut_detail::VkToCanonicalKeyName(parsed.vk);
  if (key.empty()) return {};
  append(key.c_str());
  return out;
}

// Empty string represents an intentionally unbound shortcut.
inline std::optional<std::string> NormalizeFunctionShortcutChord(
    std::string_view chord) {
  if (chord.empty()) return std::string{};
  const auto parsed = ParseFunctionShortcut(chord);
  if (!parsed) return std::nullopt;
  return FormatFunctionShortcut(*parsed);
}

inline std::string DisplayFunctionShortcutChord(std::string_view chord) {
  if (chord.empty()) return {};
  const auto normalized = NormalizeFunctionShortcutChord(chord);
  if (!normalized || normalized->empty()) return {};
#ifdef __APPLE__
  std::string display = *normalized;
  auto replace_all = [](std::string& s, std::string_view from, std::string_view to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
      s.replace(pos, from.size(), to);
      pos += to.size();
    }
  };
  replace_all(display, "Ctrl", "Control");
  replace_all(display, "Alt", "Option");
  replace_all(display, "Meta", "Cmd");
  return display;
#else
  std::string display = *normalized;
  size_t pos = 0;
  while ((pos = display.find("Meta", pos)) != std::string::npos) {
    display.replace(pos, 4, "Win");
    pos += 3;
  }
  return display;
#endif
}

inline std::optional<std::string> FindFunctionShortcutConflict(
    const std::map<std::string, std::string>& bindings,
    std::string_view target_action_id, std::string_view candidate_chord) {
  if (candidate_chord.empty()) return std::nullopt;
  const auto normalized = NormalizeFunctionShortcutChord(candidate_chord);
  if (!normalized || normalized->empty()) return std::nullopt;
  for (const auto& [action_id, existing] : bindings) {
    if (action_id == target_action_id || existing.empty()) continue;
    const auto existing_norm = NormalizeFunctionShortcutChord(existing);
    if (existing_norm && *existing_norm == *normalized) {
      return action_id;
    }
  }
  return std::nullopt;
}

inline std::optional<std::string> MatchFunctionShortcutAction(
    const std::map<std::string, std::string>& bindings, int vk, bool ctrl,
    bool alt, bool shift, bool meta) {
  if (vk == 0) return std::nullopt;
  const ParsedFunctionShortcut candidate{ctrl, alt, shift, meta, vk};
  for (const auto& spec : kFunctionShortcutSpecs) {
    const auto it = bindings.find(spec.id);
    if (it == bindings.end() || it->second.empty()) continue;
    const auto parsed = ParseFunctionShortcut(it->second);
    if (parsed && *parsed == candidate) {
      return std::string(spec.id);
    }
  }
  return std::nullopt;
}

// Convert Slint KeyEvent.text + modifiers into a canonical chord string.
inline std::optional<std::string> SlintKeyEventToShortcutChord(
    std::string_view key_text, bool ctrl, bool alt, bool shift, bool meta) {
  int vk = 0;
  if (key_text.size() == 1) {
    const unsigned char c = static_cast<unsigned char>(key_text[0]);
    if (c >= 'a' && c <= 'z') vk = c - 'a' + 'A';
    else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) vk = c;
    else if (c == '\n' || c == '\r') vk = 0x0D;
    else if (c == '\t') vk = 0x09;
    else if (c == ' ') vk = 0x20;
    else if (c == 0x08) vk = 0x08;
    else if (c == 0x1b) vk = 0x1B;
    else if (c == 0x7f) vk = 0x2E;
  } else if (key_text.size() == 3 &&
             static_cast<unsigned char>(key_text[0]) == 0xEF &&
             static_cast<unsigned char>(key_text[1]) == 0x9C) {
    // Slint private-use-area special key codes (U+F700..U+F728).
    const unsigned char low = static_cast<unsigned char>(key_text[2]);
    switch (low) {
      case 0x80: vk = 0x26; break;  // UpArrow (U+F700)
      case 0x81: vk = 0x28; break;  // DownArrow (U+F701)
      case 0x82: vk = 0x25; break;  // LeftArrow (U+F702)
      case 0x83: vk = 0x27; break;  // RightArrow (U+F703)
      case 0x84: vk = 0x70; break;  // F1 (U+F704)
      case 0x85: vk = 0x71; break;
      case 0x86: vk = 0x72; break;
      case 0x87: vk = 0x73; break;
      case 0x88: vk = 0x74; break;
      case 0x89: vk = 0x75; break;
      case 0x8A: vk = 0x76; break;
      case 0x8B: vk = 0x77; break;
      case 0x8C: vk = 0x78; break;
      case 0x8D: vk = 0x79; break;
      case 0x8E: vk = 0x7A; break;
      case 0x8F: vk = 0x7B; break;  // F12 (U+F70F)
      case 0xA7: vk = 0x2D; break;  // Insert (U+F727)
      case 0xA8: vk = 0x2E; break;  // Delete (U+F728)
      case 0xA9: vk = 0x24; break;  // Home (U+F729)
      case 0xAB: vk = 0x23; break;  // End (U+F72B)
      case 0xAC: vk = 0x21; break;  // PageUp (U+F72C)
      case 0xAD: vk = 0x22; break;  // PageDown (U+F72D)
      default: break;
    }
  }
  if (vk == 0 || vk == 0x1B) return std::nullopt;
  ParsedFunctionShortcut parsed{ctrl, alt, shift, meta, vk};
  if (!parsed.HasModifier() && !shortcut_detail::IsFunctionKeyVk(vk)) {
    return std::nullopt;
  }
  return FormatFunctionShortcut(parsed);
}

}  // namespace crossdesk

#endif  // CROSSDESK_CONFIG_CENTER_FUNCTION_SHORTCUTS_H_
