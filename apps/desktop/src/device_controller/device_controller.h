/*
 * @Author: DI JUNKUN
 * @Date: 2023-12-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DEVICE_CONTROLLER_H_
#define _DEVICE_CONTROLLER_H_

#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <keyboard_mapper.h>
#include <remote_action.h>

#include "display_info.h"
#include "keyboard_layout_mode.h"

namespace crossdesk {

// int key_code, bool is_down, uint32_t scan_code, bool extended
using OnKeyAction = void (*)(int, bool, uint32_t, bool, void*);

class DeviceController {
 public:
  virtual ~DeviceController() = default;
};

class MouseController : public DeviceController {
 public:
  ~MouseController() override = default;

  virtual int Init(std::vector<DisplayInfo> display_info_list) = 0;
  virtual int Destroy() = 0;
  // Native modifier flags from the sending session, for backends that set them per event.
  virtual int SendMouseCommand(RemoteAction remote_action, int display_index,
                               uint64_t modifier_flags = 0) = 0;
  virtual bool SupportsNativeTouch() const { return false; }
  virtual bool UsesWaylandPointer() const { return false; }
  // Complete frame for one device. Unchanged contacts have phase stationary.
  virtual bool InjectTouch(const std::vector<TouchContact>&, const DisplayInfo&) { return false; }
  virtual void ClearTouchTapHistory() {}
  // Bits follow MouseButtonIndex. Return the subset confirmed released,
  // including buttons already up. Must not require valid display geometry.
  virtual unsigned ReleasePressedButtons(unsigned mask = kAllMouseButtons) = 0;
  virtual void UpdateDisplayInfoList(
      const std::vector<DisplayInfo>&) {}
};

// Hooks for multi-event text injection, called synchronously by the input worker.
struct TextInputContext {
  std::function<bool()> can_continue;
  // Keep the native release operation so retries use the same input backend.
  std::function<void(int, std::function<bool()>)> defer_release;
};

// The capture thread must decide before converting a hardware key to text.
// A shared mask is enough even for group control: a matching peer needs VKs.
struct MappedTypingKeys {
  std::array<uint16_t, 256> masks{};
  std::bitset<256> shortcut_keys;
  bool operator==(const MappedTypingKeys& other) const {
    return shortcut_keys == other.shortcut_keys && masks == other.masks;
  }

  void Include(const KeyboardProfile& profile) {
    for (const auto& rule : profile.rules) {
      masks[rule.from.key] |= rule.from.modifiers ? 1u << rule.from.modifiers : 0xffffu;
      if (rule.StartsShortcut()) {
        shortcut_keys.set(rule.from.key);
        if (rule.from.key == 0x12) {
          shortcut_keys.set(0xA4);
          shortcut_keys.set(0xA5);
        }
      }
    }
  }
  template <class Held>
  bool ShortcutHeld(Held held) const {
    if (shortcut_keys.none()) return false;
    for (size_t vk = 0; vk < shortcut_keys.size(); ++vk)
      if (shortcut_keys[vk] && held(vk)) return true;
    return false;
  }
  bool Matches(int key, bool ctrl, bool shift, bool alt, bool meta) const {
    const unsigned mask = (ctrl ? 1u : 0u) | (shift ? 2u : 0u) |
                          (alt ? 4u : 0u) | (meta ? 8u : 0u);
    return key > 0 && key < 256 && (masks[key] & (1u << mask));
  }
};

// Windows can detach its capture thread during shutdown. Keep its immutable
// snapshot available without retaining the GUI or reading session state.
class KeyboardMappingSnapshot {
 public:
  void Publish(const MappedTypingKeys& keys) {
    std::lock_guard lock(mutex_);
    if (*keys_ == keys) return;
    keys_ = std::make_shared<const MappedTypingKeys>(keys);
  }
  std::shared_ptr<const MappedTypingKeys> Read() const {
    std::lock_guard lock(mutex_);
    return keys_;
  }

 private:
  // Both C++17 capture and C++20 GUI targets use this same snapshot type.
  mutable std::mutex mutex_;
  std::shared_ptr<const MappedTypingKeys> keys_ = std::make_shared<const MappedTypingKeys>();
};

// Cross-platform routing predicate for deciding whether a Windows virtual-key
// event should be passed through to the local OS IME / WM_CHAR pipeline instead
// of being swallowed and forwarded as a physical key to the remote host.
inline bool IsLocalImeToggleOrControlKey(uint32_t vk) {
  switch (vk) {
    case 0x15u:  // VK_KANA / VK_HANGEUL / VK_HANGUL
    case 0x16u:  // VK_IME_ON
    case 0x17u:  // VK_JUNJA
    case 0x18u:  // VK_FINAL
    case 0x19u:  // VK_HANJA / VK_KANJI
    case 0x1Au:  // VK_IME_OFF
    case 0x1Cu:  // VK_CONVERT
    case 0x1Du:  // VK_NONCONVERT
    case 0x1Eu:  // VK_ACCEPT
    case 0x1Fu:  // VK_MODECHANGE
    case 0xE5u:  // VK_PROCESSKEY
      return true;
    default:
      return vk >= 0xF0u && vk <= 0xF5u;
  }
}

inline bool IsLocalImeCharacterKey(uint32_t vk) {
  return (vk >= static_cast<uint32_t>('0') && vk <= static_cast<uint32_t>('9')) ||
         (vk >= static_cast<uint32_t>('A') && vk <= static_cast<uint32_t>('Z')) ||
         (vk >= 0x60u && vk <= 0x6Bu) ||  // VK_NUMPAD0..9, MULTIPLY, ADD
         (vk >= 0x6Du && vk <= 0x6Fu) ||  // SUBTRACT, DECIMAL, DIVIDE
         (vk >= 0xBAu && vk <= 0xC0u) ||  // VK_OEM_1..VK_OEM_3
         (vk >= 0xDBu && vk <= 0xDFu) ||  // VK_OEM_4..VK_OEM_8
         vk == 0xE2u;                     // VK_OEM_102
}

inline bool IsLocalImeComposingEditKey(uint32_t vk) {
  switch (vk) {
    case 0x08u:  // VK_BACK
    case 0x09u:  // VK_TAB
    case 0x0Du:  // VK_RETURN
    case 0x10u:  // VK_SHIFT
    case 0x1Bu:  // VK_ESCAPE
    case 0x20u:  // VK_SPACE
    case 0x21u:  // VK_PRIOR (PageUp)
    case 0x22u:  // VK_NEXT (PageDown)
    case 0x23u:  // VK_END
    case 0x24u:  // VK_HOME
    case 0x25u:  // VK_LEFT
    case 0x26u:  // VK_UP
    case 0x27u:  // VK_RIGHT
    case 0x28u:  // VK_DOWN
    case 0x2Eu:  // VK_DELETE
    case 0xA0u:  // VK_LSHIFT
    case 0xA1u:  // VK_RSHIFT
      return true;
    default:
      return false;
  }
}

inline bool ShouldPassKeyToLocalIme(bool local_ime_enabled, bool composing,
                                    uint32_t vk, bool ctrl, bool alt, bool win,
                                    bool alt_gr) {
  if (!local_ime_enabled) return false;
  if (win) return false;
  if (!alt_gr && (ctrl || alt)) return false;
  if (IsLocalImeToggleOrControlKey(vk) || IsLocalImeCharacterKey(vk)) {
    return true;
  }
  if (composing && IsLocalImeComposingEditKey(vk)) {
    return true;
  }
  return false;
}

class KeyboardCapturer : public DeviceController {
 public:
  ~KeyboardCapturer() override = default;

  virtual int Hook(OnKeyAction on_key_action, void* user_ptr) = 0;
  virtual int Unhook() = 0;
  // Configured before Hook(), while the native capture thread is stopped.
  void SetTextCallback(std::function<void(std::string)> callback) {
    on_text_ = std::move(callback);
  }
  void SetMappedKeys(const MappedTypingKeys& keys) { mapped_keys_->Publish(keys); }
  virtual void SetLayoutMode(KeyboardLayoutMode mode) { layout_mode_ = mode; }
  virtual void SetLocalImeEnabled(bool enabled) {
    local_ime_enabled_.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
      local_ime_composing_.store(false, std::memory_order_relaxed);
    }
  }
  virtual void SetLocalImeComposing(bool composing) {
    local_ime_composing_.store(composing, std::memory_order_relaxed);
  }
  bool IsLocalImeEnabled() const {
    return local_ime_enabled_.load(std::memory_order_relaxed);
  }
  bool IsLocalImeComposing() const {
    return local_ime_composing_.load(std::memory_order_relaxed);
  }
  void SetCaptureFilter(std::function<bool()> filter) {
    capture_filter_ = std::move(filter);
  }
  bool CaptureAllowed() const { return !capture_filter_ || capture_filter_(); }
  using OnLocalFullscreen = void (*)(void*);
  void SetLocalFullscreenCallback(OnLocalFullscreen callback) {
    on_local_fullscreen_ = callback;
  }
  bool RequestLocalFullscreen(void* user_ptr) const {
    if (!on_local_fullscreen_) return false;
    on_local_fullscreen_(user_ptr);
    return true;
  }
  // Backends with an asynchronous capture loop override this so the UI can
  // fall back to window events if that loop stops unexpectedly.
  virtual bool IsHookActive() const { return true; }
  // Permission-denied backends can wait for an OS grant notification rather
  // than repeatedly releasing held fallback keys to retry an impossible hook.
  virtual bool ShouldRetryHook() const { return true; }
  virtual bool SupportsTextInput() const { return false; }
  virtual int SendTextCommand(const std::string&) { return -1; }
  virtual int SendTextCommand(const std::string& text, const TextInputContext&) {
    return SendTextCommand(text);
  }
  virtual int SendKeyboardCommand(int key_code, bool is_down,
                                  uint32_t scan_code = 0,
                                  bool extended = false) = 0;

 protected:
  std::function<void(std::string)> on_text_;
  std::shared_ptr<KeyboardMappingSnapshot> mapped_keys_ = std::make_shared<KeyboardMappingSnapshot>();
  std::atomic<KeyboardLayoutMode> layout_mode_{KeyboardLayoutMode::Physical};
  std::atomic<bool> local_ime_enabled_{false};
  std::atomic<bool> local_ime_composing_{false};

  std::function<bool()> capture_filter_;
  OnLocalFullscreen on_local_fullscreen_ = nullptr;
};

}  // namespace crossdesk

#endif
