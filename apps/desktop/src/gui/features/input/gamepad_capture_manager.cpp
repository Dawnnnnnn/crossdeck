/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include "gamepad_capture_manager.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if (defined(_WIN32) || \
     (defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__))) && \
    !defined(CROSSDESK_DISABLE_SDL_GAMEPAD)
#define CROSSDESK_USE_SDL3_GAMEPAD 1
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>
#else
#define CROSSDESK_USE_SDL3_GAMEPAD 0
#endif

#if defined(__APPLE__) && !defined(CROSSDESK_DISABLE_APPLE_GAMEPAD)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#define CROSSDESK_USE_MAC_GAMECONTROLLER 1
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>
#else
#define CROSSDESK_USE_MAC_GAMECONTROLLER 0
#endif
#else
#define CROSSDESK_USE_MAC_GAMECONTROLLER 0
#endif

namespace crossdesk {
namespace {

class NullGamepadBackend final : public IGamepadCaptureBackend {
 public:
  bool Initialize() override { return true; }
  void Shutdown() override {}
  void PollDevices(std::vector<RawGamepadSample>& out_devices) override {
    out_devices.clear();
  }
  bool SetRumble(uint64_t, uint8_t, uint8_t, uint16_t) override {
    return false;
  }
  const char* BackendName() const noexcept override { return "null"; }
};

#if CROSSDESK_USE_SDL3_GAMEPAD

inline uint8_t SdlTriggerAxisToByte(int16_t value) noexcept {
  if (value <= 0) return 0;
  const int32_t scaled = (static_cast<int32_t>(value) * 255 + 16383) / 32767;
  return static_cast<uint8_t>((std::min)(static_cast<int32_t>(255), scaled));
}

inline uint16_t MotorByteToU16(uint8_t value) noexcept {
  return static_cast<uint16_t>(static_cast<uint32_t>(value) * 257u);
}

class SdlGamepadBackend final : public IGamepadCaptureBackend {
 public:
  ~SdlGamepadBackend() override { Shutdown(); }

  bool Initialize() override {
    if (initialized_) return true;
    // Never capture events while unfocused or inject into the winit/Slint
    // window event loop; we only poll via SDL_UpdateGamepads().
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "0");
    const bool already_init =
        (SDL_WasInit(SDL_INIT_GAMEPAD) & SDL_INIT_GAMEPAD) != 0;
    if (!already_init) {
      if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        return false;
      }
      owns_subsystem_ = true;
    }
    initialized_ = true;
    return true;
  }

  void Shutdown() override {
    if (!initialized_) return;
    for (auto& entry : open_pads_) {
      if (entry.second) {
        SDL_RumbleGamepad(entry.second, 0, 0, 0);
        SDL_CloseGamepad(entry.second);
      }
    }
    open_pads_.clear();
    if (owns_subsystem_) {
      SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
      owns_subsystem_ = false;
    }
    initialized_ = false;
  }

  void PollDevices(std::vector<RawGamepadSample>& out_devices) override {
    out_devices.clear();
    if (!initialized_) return;

    // Deliberately avoid SDL_PollEvent / SDL_PumpEvents so we never steal
    // window messages from Slint/winit.
    SDL_UpdateGamepads();

    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    std::unordered_set<uint64_t> active_ids;
    std::vector<SDL_JoystickID> ordered_ids;
    if (ids && count > 0) {
      ordered_ids.reserve(static_cast<std::size_t>(count));
      for (int i = 0; i < count; ++i) {
        if (ids[i] == 0) continue;
        const uint64_t key = static_cast<uint64_t>(ids[i]);
        if (active_ids.insert(key).second) {
          ordered_ids.push_back(ids[i]);
        }
      }
    }
    if (ids) {
      SDL_free(ids);
    }

    // Close pads that disconnected or are no longer enumerated.
    for (auto it = open_pads_.begin(); it != open_pads_.end();) {
      SDL_Gamepad* pad = it->second;
      if (active_ids.find(it->first) == active_ids.end() || !pad ||
          !SDL_GamepadConnected(pad)) {
        if (pad) {
          SDL_RumbleGamepad(pad, 0, 0, 0);
          SDL_CloseGamepad(pad);
        }
        it = open_pads_.erase(it);
      } else {
        ++it;
      }
    }

    // Open newly discovered gamepads while keeping already-open pads intact.
    for (SDL_JoystickID id : ordered_ids) {
      const uint64_t key = static_cast<uint64_t>(id);
      auto it = open_pads_.find(key);
      if (it == open_pads_.end()) {
        if (open_pads_.size() >= kMaxGamepadSlots) continue;
        SDL_Gamepad* pad = SDL_OpenGamepad(id);
        if (!pad) continue;
        it = open_pads_.emplace(key, pad).first;
      }

      SDL_Gamepad* pad = it->second;
      if (!pad || !SDL_GamepadConnected(pad)) continue;

      RawGamepadSample sample{};
      sample.device_id = key;
      const char* raw_name = SDL_GetGamepadName(pad);
      if (raw_name) sample.name = raw_name;

      uint32_t buttons = 0;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP))
        buttons |= GamepadButton::kDpadUp;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN))
        buttons |= GamepadButton::kDpadDown;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT))
        buttons |= GamepadButton::kDpadLeft;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))
        buttons |= GamepadButton::kDpadRight;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START))
        buttons |= GamepadButton::kStart;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK))
        buttons |= GamepadButton::kBack;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_STICK))
        buttons |= GamepadButton::kLeftThumb;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK))
        buttons |= GamepadButton::kRightThumb;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))
        buttons |= GamepadButton::kLeftShoulder;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER))
        buttons |= GamepadButton::kRightShoulder;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_GUIDE))
        buttons |= GamepadButton::kGuide;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_SOUTH))
        buttons |= GamepadButton::kA;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST))
        buttons |= GamepadButton::kB;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_WEST))
        buttons |= GamepadButton::kX;
      if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_NORTH))
        buttons |= GamepadButton::kY;
      sample.buttons = buttons;

      // SDL3 stick Y axis is negative-up; invert to XInput positive-up wire convention.
      sample.left_x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
      sample.left_y =
          InvertGamepadAxis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY));
      sample.right_x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
      sample.right_y =
          InvertGamepadAxis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY));
      sample.left_trigger = SdlTriggerAxisToByte(
          SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
      sample.right_trigger = SdlTriggerAxisToByte(
          SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));

      out_devices.push_back(std::move(sample));
    }
  }

  bool SetRumble(uint64_t device_id, uint8_t large_motor, uint8_t small_motor,
                 uint16_t duration_ms) override {
    if (!initialized_) return false;
    auto it = open_pads_.find(device_id);
    if (it == open_pads_.end() || !it->second) return false;
    const uint16_t clamped_ms = ClampGamepadRumbleDuration(duration_ms);
    if ((large_motor == 0 && small_motor == 0) || clamped_ms == 0) {
      return SDL_RumbleGamepad(it->second, 0, 0, 0);
    }
    return SDL_RumbleGamepad(it->second, MotorByteToU16(large_motor),
                             MotorByteToU16(small_motor),
                             static_cast<Uint32>(clamped_ms));
  }

  const char* BackendName() const noexcept override { return "sdl3"; }

 private:
  bool initialized_ = false;
  bool owns_subsystem_ = false;
  std::unordered_map<uint64_t, SDL_Gamepad*> open_pads_;
};

#endif  // CROSSDESK_USE_SDL3_GAMEPAD

#if CROSSDESK_USE_MAC_GAMECONTROLLER

namespace mac_objc {

inline id MsgId(id target, SEL sel) {
  if (!target || !sel) return nullptr;
  return reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(target, sel);
}

inline id MsgIdArgId(id target, SEL sel, id arg) {
  if (!target || !sel) return nullptr;
  return reinterpret_cast<id (*)(id, SEL, id)>(objc_msgSend)(target, sel, arg);
}

inline id MsgIdArgIndex(id target, SEL sel, std::size_t index) {
  if (!target || !sel) return nullptr;
  return reinterpret_cast<id (*)(id, SEL, std::size_t)>(objc_msgSend)(
      target, sel, index);
}

inline id MsgIdArgIdFloat(id target, SEL sel, id arg0, float arg1) {
  if (!target || !sel) return nullptr;
  return reinterpret_cast<id (*)(id, SEL, id, float)>(objc_msgSend)(
      target, sel, arg0, arg1);
}

inline id MsgIdArgIdIdDoubleDouble(id target, SEL sel, id arg0, id arg1,
                                   double arg2, double arg3) {
  if (!target || !sel) return nullptr;
  return reinterpret_cast<id (*)(id, SEL, id, id, double, double)>(
      objc_msgSend)(target, sel, arg0, arg1, arg2, arg3);
}

inline id MsgIdArgIdIdOutErr(id target, SEL sel, id arg0, id arg1,
                             id* out_err) {
  if (!target || !sel) return nullptr;
  return reinterpret_cast<id (*)(id, SEL, id, id, id*)>(objc_msgSend)(
      target, sel, arg0, arg1, out_err);
}

inline id MsgIdArgIdOutErr(id target, SEL sel, id arg0, id* out_err) {
  if (!target || !sel) return nullptr;
  return reinterpret_cast<id (*)(id, SEL, id, id*)>(objc_msgSend)(
      target, sel, arg0, out_err);
}

inline id MsgArrayWithObjectsCount(Class ns_array_cls, SEL sel, const id* objs,
                                   std::size_t count) {
  if (!ns_array_cls || !sel) return nullptr;
  return reinterpret_cast<id (*)(id, SEL, const id*, std::size_t)>(
      objc_msgSend)(reinterpret_cast<id>(ns_array_cls), sel, objs, count);
}

inline std::size_t MsgSize(id target, SEL sel) {
  if (!target || !sel) return 0;
  return reinterpret_cast<std::size_t (*)(id, SEL)>(objc_msgSend)(target, sel);
}

inline bool MsgBool(id target, SEL sel) {
  if (!target || !sel) return false;
  return reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(target, sel) != NO;
}

inline bool MsgRespondsToSelector(id target, SEL sel) {
  if (!target || !sel) return false;
  static const SEL kRespondsSel = sel_registerName("respondsToSelector:");
  return reinterpret_cast<BOOL (*)(id, SEL, SEL)>(objc_msgSend)(
             target, kRespondsSel, sel) != NO;
}

inline bool MsgBoolArgOutErr(id target, SEL sel, id* out_err) {
  if (!target || !sel) return false;
  return reinterpret_cast<BOOL (*)(id, SEL, id*)>(objc_msgSend)(
             target, sel, out_err) != NO;
}

inline bool MsgBoolArgDoubleOutErr(id target, SEL sel, double value,
                                   id* out_err) {
  if (!target || !sel) return false;
  return reinterpret_cast<BOOL (*)(id, SEL, double, id*)>(objc_msgSend)(
             target, sel, value, out_err) != NO;
}

inline float MsgFloat(id target, SEL sel) {
  if (!target || !sel) return 0.0f;
  return reinterpret_cast<float (*)(id, SEL)>(objc_msgSend)(target, sel);
}

inline const char* MsgCString(id target, SEL sel) {
  if (!target || !sel) return nullptr;
  return reinterpret_cast<const char* (*)(id, SEL)>(objc_msgSend)(target, sel);
}

inline void MsgVoid(id target, SEL sel) {
  if (!target || !sel) return;
  reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(target, sel);
}

inline void MsgVoidArgId(id target, SEL sel, id arg) {
  if (!target || !sel) return;
  reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(target, sel, arg);
}

inline id RetainObj(id obj) {
  if (!obj) return nullptr;
  static const SEL kRetain = sel_registerName("retain");
  return MsgId(obj, kRetain);
}

inline void ReleaseObj(id obj) {
  if (!obj) return;
  static const SEL kRelease = sel_registerName("release");
  MsgVoid(obj, kRelease);
}

struct ScopedAutoreleasePool {
  id pool = nullptr;
  ScopedAutoreleasePool() {
    static Class kPoolCls = objc_getClass("NSAutoreleasePool");
    static const SEL kAlloc = sel_registerName("alloc");
    static const SEL kInit = sel_registerName("init");
    if (kPoolCls) {
      id allocated = MsgId(reinterpret_cast<id>(kPoolCls), kAlloc);
      if (allocated) pool = MsgId(allocated, kInit);
    }
  }
  ~ScopedAutoreleasePool() {
    if (pool) {
      static const SEL kDrain = sel_registerName("drain");
      MsgVoid(pool, kDrain);
    }
  }
  ScopedAutoreleasePool(const ScopedAutoreleasePool&) = delete;
  ScopedAutoreleasePool& operator=(const ScopedAutoreleasePool&) = delete;
};

inline id LoadIdSymbol(void* handle, const char* symbol_name) {
  if (!handle || !symbol_name) return nullptr;
  void* sym = dlsym(handle, symbol_name);
  if (!sym) return nullptr;
  return *reinterpret_cast<id*>(sym);
}

inline void* CachedFrameworkHandle(const char* path) {
  static std::mutex handle_mutex;
  static std::unordered_map<std::string, void*> handles;
  std::lock_guard<std::mutex> lock(handle_mutex);
  auto it = handles.find(path);
  if (it != handles.end()) return it->second;
  // Never dlclose Objective-C system frameworks once loaded.
  void* handle = dlopen(path, RTLD_LAZY);
  handles.emplace(path, handle);
  return handle;
}

}  // namespace mac_objc

// Dynamically loaded macOS GameController.framework + CoreHaptics.framework
// backend. Avoids SDL_PollEvent/SDL_UpdateGamepads Cocoa event loop conflicts
// with Slint/winit and requires zero xmake/framework link changes.
class MacGameControllerBackend final : public IGamepadCaptureBackend {
 public:
  ~MacGameControllerBackend() override { Shutdown(); }

  bool Initialize() override {
    if (initialized_) return true;
    gc_handle_ = mac_objc::CachedFrameworkHandle(
        "/System/Library/Frameworks/GameController.framework/GameController");
    if (!gc_handle_) return false;

    gc_controller_cls_ = objc_getClass("GCController");
    ns_array_cls_ = objc_getClass("NSArray");
    if (!gc_controller_cls_ || !ns_array_cls_) {
      gc_handle_ = nullptr;
      return false;
    }

    ch_handle_ = mac_objc::CachedFrameworkHandle(
        "/System/Library/Frameworks/CoreHaptics.framework/CoreHaptics");
    if (ch_handle_) {
      ch_event_cls_ = objc_getClass("CHHapticEvent");
      ch_event_param_cls_ = objc_getClass("CHHapticEventParameter");
      ch_pattern_cls_ = objc_getClass("CHHapticPattern");
      locality_default_ =
          mac_objc::LoadIdSymbol(gc_handle_, "GCHapticsLocalityDefault");
      locality_left_ =
          mac_objc::LoadIdSymbol(gc_handle_, "GCHapticsLocalityLeftHandle");
      locality_right_ =
          mac_objc::LoadIdSymbol(gc_handle_, "GCHapticsLocalityRightHandle");
      event_type_continuous_ = mac_objc::LoadIdSymbol(
          ch_handle_, "CHHapticEventTypeHapticContinuous");
      param_intensity_ = mac_objc::LoadIdSymbol(
          ch_handle_, "CHHapticEventParameterIDHapticIntensity");
      param_sharpness_ = mac_objc::LoadIdSymbol(
          ch_handle_, "CHHapticEventParameterIDHapticSharpness");
    }

    sel_controllers_ = sel_registerName("controllers");
    sel_count_ = sel_registerName("count");
    sel_object_at_index_ = sel_registerName("objectAtIndex:");
    sel_vendor_name_ = sel_registerName("vendorName");
    sel_utf8_string_ = sel_registerName("UTF8String");
    sel_extended_gamepad_ = sel_registerName("extendedGamepad");
    sel_is_pressed_ = sel_registerName("isPressed");
    sel_value_ = sel_registerName("value");
    sel_button_a_ = sel_registerName("buttonA");
    sel_button_b_ = sel_registerName("buttonB");
    sel_button_x_ = sel_registerName("buttonX");
    sel_button_y_ = sel_registerName("buttonY");
    sel_left_shoulder_ = sel_registerName("leftShoulder");
    sel_right_shoulder_ = sel_registerName("rightShoulder");
    sel_left_trigger_ = sel_registerName("leftTrigger");
    sel_right_trigger_ = sel_registerName("rightTrigger");
    sel_button_menu_ = sel_registerName("buttonMenu");
    sel_button_options_ = sel_registerName("buttonOptions");
    sel_button_home_ = sel_registerName("buttonHome");
    sel_left_thumb_btn_ = sel_registerName("leftThumbstickButton");
    sel_right_thumb_btn_ = sel_registerName("rightThumbstickButton");
    sel_dpad_ = sel_registerName("dpad");
    sel_up_ = sel_registerName("up");
    sel_down_ = sel_registerName("down");
    sel_left_ = sel_registerName("left");
    sel_right_ = sel_registerName("right");
    sel_left_stick_ = sel_registerName("leftThumbstick");
    sel_right_stick_ = sel_registerName("rightThumbstick");
    sel_x_axis_ = sel_registerName("xAxis");
    sel_y_axis_ = sel_registerName("yAxis");
    sel_haptics_ = sel_registerName("haptics");
    sel_create_engine_ = sel_registerName("createEngineWithLocality:");
    sel_start_and_return_err_ = sel_registerName("startAndReturnError:");
    sel_stop_with_completion_ = sel_registerName("stopWithCompletionHandler:");
    sel_create_player_ = sel_registerName("createPlayerWithPattern:error:");
    sel_start_at_time_ = sel_registerName("startAtTime:error:");
    sel_stop_at_time_ = sel_registerName("stopAtTime:error:");
    sel_alloc_ = sel_registerName("alloc");
    sel_init_param_ = sel_registerName("initWithParameterID:value:");
    sel_init_event_ =
        sel_registerName("initWithEventType:parameters:relativeTime:duration:");
    sel_init_pattern_ = sel_registerName("initWithEvents:parameters:error:");
    sel_array_ = sel_registerName("array");
    sel_array_with_objects_count_ =
        sel_registerName("arrayWithObjects:count:");

    initialized_ = true;
    return true;
  }

  void Shutdown() override {
    if (!initialized_) return;
    mac_objc::ScopedAutoreleasePool pool;
    for (auto& entry : devices_) {
      DestroyHapticChannel(entry.second.left_haptics);
      DestroyHapticChannel(entry.second.right_haptics);
      DestroyHapticChannel(entry.second.default_haptics);
      mac_objc::ReleaseObj(entry.second.controller);
    }
    devices_.clear();
    ch_handle_ = nullptr;
    gc_handle_ = nullptr;
    initialized_ = false;
  }

  void PollDevices(std::vector<RawGamepadSample>& out_devices) override {
    out_devices.clear();
    if (!initialized_) return;

    mac_objc::ScopedAutoreleasePool pool;
    id controllers = mac_objc::MsgId(reinterpret_cast<id>(gc_controller_cls_),
                                     sel_controllers_);
    if (!controllers) return;

    const std::size_t count = mac_objc::MsgSize(controllers, sel_count_);
    std::unordered_set<uint64_t> active_ids;
    std::vector<id> ordered_controllers;
    ordered_controllers.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
      id ctrl =
          mac_objc::MsgIdArgIndex(controllers, sel_object_at_index_, i);
      if (!ctrl) continue;
      id ext = mac_objc::MsgId(ctrl, sel_extended_gamepad_);
      if (!ext) continue;
      const uint64_t key =
          static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(ctrl));
      if (active_ids.insert(key).second) {
        ordered_controllers.push_back(ctrl);
      }
    }

    // Release controllers that disconnected.
    for (auto it = devices_.begin(); it != devices_.end();) {
      if (active_ids.find(it->first) == active_ids.end()) {
        DestroyHapticChannel(it->second.left_haptics);
        DestroyHapticChannel(it->second.right_haptics);
        DestroyHapticChannel(it->second.default_haptics);
        mac_objc::ReleaseObj(it->second.controller);
        it = devices_.erase(it);
      } else {
        ++it;
      }
    }

    // Track and read up to kMaxGamepadSlots controllers.
    for (id ctrl : ordered_controllers) {
      const uint64_t key =
          static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(ctrl));
      if (devices_.find(key) == devices_.end()) {
        if (devices_.size() >= kMaxGamepadSlots) continue;
        TrackedController tracked{};
        tracked.controller = mac_objc::RetainObj(ctrl);
        devices_.emplace(key, tracked);
      }

      id ext = mac_objc::MsgId(ctrl, sel_extended_gamepad_);
      if (!ext) continue;

      RawGamepadSample sample{};
      sample.device_id = key;
      id vendor_name = mac_objc::MsgId(ctrl, sel_vendor_name_);
      if (vendor_name) {
        const char* utf8 = mac_objc::MsgCString(vendor_name, sel_utf8_string_);
        if (utf8) sample.name = utf8;
      }

      auto btn_pressed = [&](id obj, SEL btn_sel) -> bool {
        if (!mac_objc::MsgRespondsToSelector(obj, btn_sel)) return false;
        id btn = mac_objc::MsgId(obj, btn_sel);
        return btn && mac_objc::MsgBool(btn, sel_is_pressed_);
      };

      uint32_t buttons = 0;
      if (btn_pressed(ext, sel_button_a_)) buttons |= GamepadButton::kA;
      if (btn_pressed(ext, sel_button_b_)) buttons |= GamepadButton::kB;
      if (btn_pressed(ext, sel_button_x_)) buttons |= GamepadButton::kX;
      if (btn_pressed(ext, sel_button_y_)) buttons |= GamepadButton::kY;
      if (btn_pressed(ext, sel_left_shoulder_))
        buttons |= GamepadButton::kLeftShoulder;
      if (btn_pressed(ext, sel_right_shoulder_))
        buttons |= GamepadButton::kRightShoulder;
      if (btn_pressed(ext, sel_button_menu_)) buttons |= GamepadButton::kStart;
      if (btn_pressed(ext, sel_button_options_))
        buttons |= GamepadButton::kBack;
      if (btn_pressed(ext, sel_button_home_)) buttons |= GamepadButton::kGuide;
      if (btn_pressed(ext, sel_left_thumb_btn_))
        buttons |= GamepadButton::kLeftThumb;
      if (btn_pressed(ext, sel_right_thumb_btn_))
        buttons |= GamepadButton::kRightThumb;

      if (id dpad = mac_objc::MsgId(ext, sel_dpad_)) {
        if (btn_pressed(dpad, sel_up_)) buttons |= GamepadButton::kDpadUp;
        if (btn_pressed(dpad, sel_down_)) buttons |= GamepadButton::kDpadDown;
        if (btn_pressed(dpad, sel_left_)) buttons |= GamepadButton::kDpadLeft;
        if (btn_pressed(dpad, sel_right_)) buttons |= GamepadButton::kDpadRight;
      }
      sample.buttons = buttons;

      // GCControllerDirectionPad.yAxis is already positive-up (matches XInput wire).
      if (id left_stick = mac_objc::MsgId(ext, sel_left_stick_)) {
        id x_axis = mac_objc::MsgId(left_stick, sel_x_axis_);
        id y_axis = mac_objc::MsgId(left_stick, sel_y_axis_);
        sample.left_x = FloatToGamepadAxis(
            x_axis ? mac_objc::MsgFloat(x_axis, sel_value_) : 0.0f);
        sample.left_y = FloatToGamepadAxis(
            y_axis ? mac_objc::MsgFloat(y_axis, sel_value_) : 0.0f);
      }
      if (id right_stick = mac_objc::MsgId(ext, sel_right_stick_)) {
        id x_axis = mac_objc::MsgId(right_stick, sel_x_axis_);
        id y_axis = mac_objc::MsgId(right_stick, sel_y_axis_);
        sample.right_x = FloatToGamepadAxis(
            x_axis ? mac_objc::MsgFloat(x_axis, sel_value_) : 0.0f);
        sample.right_y = FloatToGamepadAxis(
            y_axis ? mac_objc::MsgFloat(y_axis, sel_value_) : 0.0f);
      }
      if (id lt = mac_objc::MsgId(ext, sel_left_trigger_)) {
        sample.left_trigger =
            FloatToGamepadTrigger(mac_objc::MsgFloat(lt, sel_value_));
      }
      if (id rt = mac_objc::MsgId(ext, sel_right_trigger_)) {
        sample.right_trigger =
            FloatToGamepadTrigger(mac_objc::MsgFloat(rt, sel_value_));
      }

      out_devices.push_back(std::move(sample));
    }
  }

  bool SetRumble(uint64_t device_id, uint8_t large_motor, uint8_t small_motor,
                 uint16_t duration_ms) override {
    if (!initialized_ || !ch_handle_ || !ch_event_cls_ || !ch_event_param_cls_ ||
        !ch_pattern_cls_ || !event_type_continuous_ || !param_intensity_ ||
        !param_sharpness_) {
      return false;
    }

    auto it = devices_.find(device_id);
    if (it == devices_.end() || !it->second.controller) return false;

    mac_objc::ScopedAutoreleasePool pool;
    TrackedController& dev = it->second;
    const uint16_t clamped_ms = ClampGamepadRumbleDuration(duration_ms);
    if ((large_motor == 0 && small_motor == 0) || clamped_ms == 0) {
      StopHapticPlayer(dev.left_haptics);
      StopHapticPlayer(dev.right_haptics);
      StopHapticPlayer(dev.default_haptics);
      return true;
    }

    if (!mac_objc::MsgRespondsToSelector(dev.controller, sel_haptics_)) {
      return false;
    }
    id haptics = mac_objc::MsgId(dev.controller, sel_haptics_);
    if (!haptics || !mac_objc::MsgRespondsToSelector(haptics, sel_create_engine_)) {
      return false;
    }

    const double seconds =
        (std::max)(0.01, static_cast<double>(clamped_ms) / 1000.0);
    const float large_intensity = static_cast<float>(large_motor) / 255.0f;
    const float small_intensity = static_cast<float>(small_motor) / 255.0f;

    // Prefer independent left/right handle engines; require every requested
    // non-zero motor to succeed before considering dual-handle playback active.
    bool dual_ok = false;
    if (locality_left_ && locality_right_) {
      bool left_ok = true;
      bool right_ok = true;
      if (large_motor > 0) {
        left_ok = PlayHapticChannel(haptics, locality_left_, dev.left_haptics,
                                    large_intensity, 0.2f, seconds);
      } else {
        StopHapticPlayer(dev.left_haptics);
      }
      if (small_motor > 0) {
        right_ok = PlayHapticChannel(haptics, locality_right_,
                                     dev.right_haptics, small_intensity, 0.85f,
                                     seconds);
      } else {
        StopHapticPlayer(dev.right_haptics);
      }
      dual_ok = left_ok && right_ok;
    }
    if (dual_ok) {
      StopHapticPlayer(dev.default_haptics);
      return true;
    }

    // Dual-handle playback unavailable for one or more requested motors; stop
    // any partial dual-handle players and fall back cleanly to default locality.
    StopHapticPlayer(dev.left_haptics);
    StopHapticPlayer(dev.right_haptics);
    if (locality_default_) {
      const float combined = (std::max)(large_intensity, small_intensity);
      const float sharpness =
          small_intensity > large_intensity ? 0.75f : 0.25f;
      return PlayHapticChannel(haptics, locality_default_, dev.default_haptics,
                               combined, sharpness, seconds);
    }
    return false;
  }

  const char* BackendName() const noexcept override {
    return "macos_gamecontroller";
  }

 private:
  struct HapticChannel {
    id engine = nullptr;  // Owned (+1 from createEngineWithLocality:)
    id player = nullptr;  // Retained (+1)
  };

  struct TrackedController {
    id controller = nullptr;  // Retained (+1)
    HapticChannel left_haptics{};
    HapticChannel right_haptics{};
    HapticChannel default_haptics{};
  };

  void StopHapticPlayer(HapticChannel& channel) {
    if (!channel.player) return;
    id err = nullptr;
    mac_objc::MsgBoolArgDoubleOutErr(channel.player, sel_stop_at_time_, 0.0,
                                     &err);
    mac_objc::ReleaseObj(channel.player);
    channel.player = nullptr;
  }

  void DestroyHapticChannel(HapticChannel& channel) {
    StopHapticPlayer(channel);
    if (channel.engine) {
      mac_objc::MsgVoidArgId(channel.engine, sel_stop_with_completion_,
                             nullptr);
      mac_objc::ReleaseObj(channel.engine);
      channel.engine = nullptr;
    }
  }

  bool PlayHapticChannel(id haptics, id locality, HapticChannel& channel,
                         float intensity, float sharpness,
                         double duration_seconds) {
    if (intensity <= 0.0f) {
      StopHapticPlayer(channel);
      return true;
    }
    if (!channel.engine) {
      // GCDeviceHaptics.createEngineWithLocality: is NS_RETURNS_RETAINED (+1).
      channel.engine =
          mac_objc::MsgIdArgId(haptics, sel_create_engine_, locality);
      if (!channel.engine) return false;
    }
    id err = nullptr;
    if (!mac_objc::MsgBoolArgOutErr(channel.engine, sel_start_and_return_err_,
                                    &err)) {
      return false;
    }

    id intensity_param = mac_objc::MsgIdArgIdFloat(
        mac_objc::MsgId(reinterpret_cast<id>(ch_event_param_cls_), sel_alloc_),
        sel_init_param_, param_intensity_, intensity);
    id sharpness_param = mac_objc::MsgIdArgIdFloat(
        mac_objc::MsgId(reinterpret_cast<id>(ch_event_param_cls_), sel_alloc_),
        sel_init_param_, param_sharpness_, sharpness);
    if (!intensity_param || !sharpness_param) {
      mac_objc::ReleaseObj(intensity_param);
      mac_objc::ReleaseObj(sharpness_param);
      return false;
    }

    const id param_objs[2] = {intensity_param, sharpness_param};
    id params_array = mac_objc::MsgArrayWithObjectsCount(
        ns_array_cls_, sel_array_with_objects_count_, param_objs, 2);
    id event = mac_objc::MsgIdArgIdIdDoubleDouble(
        mac_objc::MsgId(reinterpret_cast<id>(ch_event_cls_), sel_alloc_),
        sel_init_event_, event_type_continuous_, params_array, 0.0,
        duration_seconds);
    mac_objc::ReleaseObj(intensity_param);
    mac_objc::ReleaseObj(sharpness_param);
    if (!event) return false;

    const id event_objs[1] = {event};
    id events_array = mac_objc::MsgArrayWithObjectsCount(
        ns_array_cls_, sel_array_with_objects_count_, event_objs, 1);
    id empty_array =
        mac_objc::MsgId(reinterpret_cast<id>(ns_array_cls_), sel_array_);
    err = nullptr;
    id pattern = mac_objc::MsgIdArgIdIdOutErr(
        mac_objc::MsgId(reinterpret_cast<id>(ch_pattern_cls_), sel_alloc_),
        sel_init_pattern_, events_array, empty_array, &err);
    mac_objc::ReleaseObj(event);
    if (!pattern) return false;

    err = nullptr;
    id new_player = mac_objc::MsgIdArgIdOutErr(channel.engine,
                                               sel_create_player_, pattern, &err);
    mac_objc::ReleaseObj(pattern);
    if (!new_player) return false;

    StopHapticPlayer(channel);
    channel.player = mac_objc::RetainObj(new_player);
    err = nullptr;
    return mac_objc::MsgBoolArgDoubleOutErr(channel.player, sel_start_at_time_,
                                            0.0, &err);
  }

  bool initialized_ = false;
  void* gc_handle_ = nullptr;
  void* ch_handle_ = nullptr;
  Class gc_controller_cls_ = nullptr;
  Class ns_array_cls_ = nullptr;
  Class ch_event_cls_ = nullptr;
  Class ch_event_param_cls_ = nullptr;
  Class ch_pattern_cls_ = nullptr;
  id locality_default_ = nullptr;
  id locality_left_ = nullptr;
  id locality_right_ = nullptr;
  id event_type_continuous_ = nullptr;
  id param_intensity_ = nullptr;
  id param_sharpness_ = nullptr;

  SEL sel_controllers_ = nullptr;
  SEL sel_count_ = nullptr;
  SEL sel_object_at_index_ = nullptr;
  SEL sel_vendor_name_ = nullptr;
  SEL sel_utf8_string_ = nullptr;
  SEL sel_extended_gamepad_ = nullptr;
  SEL sel_is_pressed_ = nullptr;
  SEL sel_value_ = nullptr;
  SEL sel_button_a_ = nullptr;
  SEL sel_button_b_ = nullptr;
  SEL sel_button_x_ = nullptr;
  SEL sel_button_y_ = nullptr;
  SEL sel_left_shoulder_ = nullptr;
  SEL sel_right_shoulder_ = nullptr;
  SEL sel_left_trigger_ = nullptr;
  SEL sel_right_trigger_ = nullptr;
  SEL sel_button_menu_ = nullptr;
  SEL sel_button_options_ = nullptr;
  SEL sel_button_home_ = nullptr;
  SEL sel_left_thumb_btn_ = nullptr;
  SEL sel_right_thumb_btn_ = nullptr;
  SEL sel_dpad_ = nullptr;
  SEL sel_up_ = nullptr;
  SEL sel_down_ = nullptr;
  SEL sel_left_ = nullptr;
  SEL sel_right_ = nullptr;
  SEL sel_left_stick_ = nullptr;
  SEL sel_right_stick_ = nullptr;
  SEL sel_x_axis_ = nullptr;
  SEL sel_y_axis_ = nullptr;
  SEL sel_haptics_ = nullptr;
  SEL sel_create_engine_ = nullptr;
  SEL sel_start_and_return_err_ = nullptr;
  SEL sel_stop_with_completion_ = nullptr;
  SEL sel_create_player_ = nullptr;
  SEL sel_start_at_time_ = nullptr;
  SEL sel_stop_at_time_ = nullptr;
  SEL sel_alloc_ = nullptr;
  SEL sel_init_param_ = nullptr;
  SEL sel_init_event_ = nullptr;
  SEL sel_init_pattern_ = nullptr;
  SEL sel_array_ = nullptr;
  SEL sel_array_with_objects_count_ = nullptr;

  std::unordered_map<uint64_t, TrackedController> devices_;
};

#endif  // CROSSDESK_USE_MAC_GAMECONTROLLER

inline constexpr std::chrono::milliseconds kPassiveRefreshInterval{500};

}  // namespace

GamepadCaptureConfig GamepadCaptureManager::SanitizeConfig(
    const GamepadCaptureConfig& config) noexcept {
  GamepadCaptureConfig out = config;
  out.stick_deadzone = static_cast<int16_t>(
      (std::max)(static_cast<int16_t>(0),
                 (std::min)(static_cast<int16_t>(16384), out.stick_deadzone)));
  out.trigger_deadzone =
      (std::min)(static_cast<uint8_t>(128), out.trigger_deadzone);
  if (out.min_send_interval < std::chrono::milliseconds(1)) {
    out.min_send_interval = std::chrono::milliseconds(1);
  }
  if (out.min_send_interval > std::chrono::milliseconds(100)) {
    out.min_send_interval = std::chrono::milliseconds(100);
  }
  if (out.heartbeat_interval < std::chrono::milliseconds(20)) {
    out.heartbeat_interval = std::chrono::milliseconds(20);
  }
  if (out.heartbeat_interval > std::chrono::milliseconds(2000)) {
    out.heartbeat_interval = std::chrono::milliseconds(2000);
  }
  if (out.rumble_watchdog_max < std::chrono::milliseconds(100)) {
    out.rumble_watchdog_max = std::chrono::milliseconds(100);
  }
  const auto wire_max = std::chrono::milliseconds(kMaxGamepadRumbleDurationMs);
  if (out.rumble_watchdog_max > wire_max) {
    out.rumble_watchdog_max = wire_max;
  }
  return out;
}

std::unique_ptr<IGamepadCaptureBackend>
GamepadCaptureManager::CreateDefaultBackend() {
#if CROSSDESK_USE_MAC_GAMECONTROLLER
  return std::make_unique<MacGameControllerBackend>();
#elif CROSSDESK_USE_SDL3_GAMEPAD
  return std::make_unique<SdlGamepadBackend>();
#else
  return std::make_unique<NullGamepadBackend>();
#endif
}

GamepadCaptureManager::GamepadCaptureManager(GamepadCaptureConfig config)
    : backend_(CreateDefaultBackend()), config_(SanitizeConfig(config)) {}

GamepadCaptureManager::GamepadCaptureManager(
    std::unique_ptr<IGamepadCaptureBackend> backend,
    GamepadCaptureConfig config)
    : backend_(backend ? std::move(backend) : CreateDefaultBackend()),
      config_(SanitizeConfig(config)) {}

GamepadCaptureManager::~GamepadCaptureManager() {
  std::lock_guard<std::mutex> lock(mutex_);
  StopAllRumbleLocked();
  if (backend_ && backend_initialized_) {
    backend_->Shutdown();
    backend_initialized_ = false;
  }
}

void GamepadCaptureManager::SetStateCallback(StateCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  state_callback_ = std::move(callback);
}

void GamepadCaptureManager::SetConfig(const GamepadCaptureConfig& config) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_ = SanitizeConfig(config);
}

void GamepadCaptureManager::SetEnabled(bool enabled, TimePoint now) {
  std::vector<GamepadState> events;
  StateCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    if (!enabled_) {
      StopAllRumbleLocked();
      EmitNeutralForActiveSlotsLocked(/*emit_disconnect=*/true, now, events);
      cb = state_callback_;
    } else if (focused_) {
      // Mark occupied slots dirty so the next Poll immediately emits fresh state.
      for (auto& slot : slots_) {
        if (slot.occupied) slot.dirty = true;
      }
    }
  }
  DispatchEvents(events, cb);
}

void GamepadCaptureManager::SetFocused(bool focused, TimePoint now) {
  std::vector<GamepadState> events;
  StateCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (focused_ == focused) return;
    focused_ = focused;
    if (!focused_) {
      StopAllRumbleLocked();
      EmitNeutralForActiveSlotsLocked(/*emit_disconnect=*/false, now, events);
      cb = state_callback_;
    } else if (enabled_) {
      for (auto& slot : slots_) {
        if (slot.occupied) slot.dirty = true;
      }
    }
  }
  DispatchEvents(events, cb);
}

void GamepadCaptureManager::SetRumbleEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rumble_enabled_ == enabled) return;
  rumble_enabled_ = enabled;
  if (!rumble_enabled_) {
    StopAllRumbleLocked();
  }
}

void GamepadCaptureManager::Poll(TimePoint now) {
  std::vector<GamepadState> events;
  StateCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ServiceRumbleWatchdogLocked(now);

    const bool active = enabled_ && focused_;
    if (!active) {
      // Keep local device presence reasonably fresh only if backend was already
      // initialized (avoid cold-starting SDL/GameController when unused).
      if (backend_initialized_ &&
          (!has_passive_refresh_ ||
           now - last_passive_refresh_ >= kPassiveRefreshInterval)) {
        std::vector<RawGamepadSample> samples;
        backend_->PollDevices(samples);
        ReconcileSlotsLocked(samples, /*emit_remote=*/false, now, events);
        last_passive_refresh_ = now;
        has_passive_refresh_ = true;
      }
      return;
    }

    if (!EnsureBackendInitializedLocked()) return;

    std::vector<RawGamepadSample> samples;
    backend_->PollDevices(samples);
    ReconcileSlotsLocked(samples, /*emit_remote=*/true, now, events);
    cb = state_callback_;
  }
  DispatchEvents(events, cb);
}

void GamepadCaptureManager::RefreshDevices(TimePoint now) {
  std::lock_guard<std::mutex> lock(mutex_);
  ServiceRumbleWatchdogLocked(now);
  if (!EnsureBackendInitializedLocked()) return;
  std::vector<RawGamepadSample> samples;
  backend_->PollDevices(samples);
  std::vector<GamepadState> ignored_events;
  ReconcileSlotsLocked(samples, /*emit_remote=*/false, now, ignored_events);
  last_passive_refresh_ = now;
  has_passive_refresh_ = true;
}

bool GamepadCaptureManager::ApplyRumble(const GamepadRumble& rumble,
                                        TimePoint now) {
  if (!ValidGamepadRumble(rumble)) return false;

  std::lock_guard<std::mutex> lock(mutex_);
  SlotState& slot = slots_[rumble.slot];
  if (!slot.occupied || !backend_ || !backend_initialized_) return false;

  GamepadRumble clamped = rumble;
  clamped.duration_ms = ClampGamepadRumbleDuration(rumble.duration_ms);

  if (IsGamepadRumbleStop(clamped)) {
    slot.rumble_active = false;
    slot.rumble_deadline = {};
    return backend_->SetRumble(slot.device_id, 0, 0, 0);
  }

  if (!enabled_ || !focused_ || !rumble_enabled_) {
    return false;
  }

  const auto requested = std::chrono::milliseconds(clamped.duration_ms);
  const auto effective_duration =
      requested < config_.rumble_watchdog_max ? requested
                                              : config_.rumble_watchdog_max;
  const uint16_t hw_duration_ms =
      static_cast<uint16_t>(effective_duration.count());
  const bool ok = backend_->SetRumble(slot.device_id, clamped.large_motor,
                                      clamped.small_motor, hw_duration_ms);
  if (ok) {
    slot.rumble_active = true;
    slot.rumble_deadline = now + effective_duration;
  }
  return ok;
}

void GamepadCaptureManager::ResetAndStopAll(bool emit_disconnect,
                                            TimePoint now) {
  std::vector<GamepadState> events;
  StateCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    StopAllRumbleLocked();
    EmitNeutralForActiveSlotsLocked(emit_disconnect, now, events);
    cb = state_callback_;
  }
  DispatchEvents(events, cb);
}

void GamepadCaptureManager::ReleaseBackendIfIdle() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (enabled_) {
    return;
  }
  StopAllRumbleLocked();
  if (backend_ && backend_initialized_) {
    backend_->Shutdown();
    backend_initialized_ = false;
  }
  backend_init_failed_ = false;
  has_passive_refresh_ = false;
  last_passive_refresh_ = {};
  for (uint8_t slot_idx = 0; slot_idx < kMaxGamepadSlots; ++slot_idx) {
    SlotState& slot = slots_[slot_idx];
    const uint32_t next_seq = slot.next_sequence;
    slot = SlotState{};
    slot.next_sequence = next_seq;
    slot.device_name.shrink_to_fit();
  }
}

std::size_t GamepadCaptureManager::ConnectedCount() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  std::size_t count = 0;
  for (const auto& slot : slots_) {
    if (slot.occupied) ++count;
  }
  return count;
}

uint8_t GamepadCaptureManager::ActiveSlotMask() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  uint8_t mask = 0;
  for (uint8_t i = 0; i < kMaxGamepadSlots; ++i) {
    if (slots_[i].occupied) {
      mask = static_cast<uint8_t>(mask | (1u << i));
    }
  }
  return mask;
}

std::string GamepadCaptureManager::SlotDeviceName(uint8_t slot) const {
  if (!ValidGamepadSlot(slot)) return {};
  std::lock_guard<std::mutex> lock(mutex_);
  return slots_[slot].occupied ? slots_[slot].device_name : std::string{};
}

bool GamepadCaptureManager::IsEnabled() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return enabled_;
}

bool GamepadCaptureManager::IsFocused() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return focused_;
}

bool GamepadCaptureManager::IsRumbleEnabled() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return rumble_enabled_;
}

bool GamepadCaptureManager::IsActive() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return enabled_ && focused_;
}

const char* GamepadCaptureManager::BackendName() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return backend_ ? backend_->BackendName() : "null";
}

void GamepadCaptureManager::ApplyStickDeadzone(int16_t raw_x, int16_t raw_y,
                                               int16_t deadzone, int16_t& out_x,
                                               int16_t& out_y) noexcept {
  const int dz = (std::max)(0, (std::min)(16384, static_cast<int>(deadzone)));
  if (dz == 0) {
    out_x = raw_x;
    out_y = raw_y;
    return;
  }
  const double fx = static_cast<double>(raw_x);
  const double fy = static_cast<double>(raw_y);
  const double mag = std::hypot(fx, fy);
  if (mag <= static_cast<double>(dz) || mag <= 0.0) {
    out_x = 0;
    out_y = 0;
    return;
  }
  const double denom = 32767.0 - static_cast<double>(dz);
  const double norm =
      (std::min)(1.0, (mag - static_cast<double>(dz)) / denom);
  const double scale = (norm * 32767.0) / mag;
  const long rx = std::lround(fx * scale);
  const long ry = std::lround(fy * scale);
  out_x = static_cast<int16_t>(
      (std::max)(static_cast<long>(-32768),
                 (std::min)(static_cast<long>(32767), rx)));
  out_y = static_cast<int16_t>(
      (std::max)(static_cast<long>(-32768),
                 (std::min)(static_cast<long>(32767), ry)));
}

uint8_t GamepadCaptureManager::ApplyTriggerDeadzone(uint8_t raw_value,
                                                    uint8_t deadzone) noexcept {
  const uint8_t dz = (std::min)(static_cast<uint8_t>(128), deadzone);
  if (dz == 0) return raw_value;
  if (raw_value <= dz) return 0;
  const int numer = (static_cast<int>(raw_value) - static_cast<int>(dz)) * 255;
  const int denom = 255 - static_cast<int>(dz);
  const int scaled = (numer + denom / 2) / denom;
  return static_cast<uint8_t>((std::max)(0, (std::min)(255, scaled)));
}

bool GamepadCaptureManager::EnsureBackendInitializedLocked() {
  if (backend_initialized_) return true;
  if (!backend_ || backend_init_failed_) return false;
  if (!backend_->Initialize()) {
    backend_init_failed_ = true;
    return false;
  }
  backend_initialized_ = true;
  return true;
}

void GamepadCaptureManager::ReconcileSlotsLocked(
    const std::vector<RawGamepadSample>& samples, bool emit_remote,
    TimePoint now, std::vector<GamepadState>& out_events) {
  std::unordered_map<uint64_t, const RawGamepadSample*> sample_by_id;
  sample_by_id.reserve(samples.size());
  for (const auto& sample : samples) {
    if (sample.device_id == 0) continue;
    sample_by_id.emplace(sample.device_id, &sample);
  }

  // Phase 1: Detach disconnected devices from their existing slots without
  // shifting other occupied slots.
  for (uint8_t slot_idx = 0; slot_idx < kMaxGamepadSlots; ++slot_idx) {
    SlotState& slot = slots_[slot_idx];
    if (!slot.occupied) continue;
    if (sample_by_id.find(slot.device_id) != sample_by_id.end()) continue;

    StopSlotRumbleLocked(slot);
    if (slot.remote_reported && slot.remote_connected) {
      if (emit_remote) {
        GamepadState detach = MakeNeutralGamepadState(
            slot_idx, /*connected=*/false, slot.next_sequence++);
        slot.last_sent = detach;
        slot.has_last_sent = true;
        slot.last_sent_at = now;
        slot.remote_connected = false;
        slot.remote_reported = false;
        slot.pending_remote_detach = false;
        out_events.push_back(detach);
      } else {
        // Defer detach notification until remote emission resumes or shuts down.
        slot.pending_remote_detach = true;
      }
    }
    slot.occupied = false;
    slot.device_id = 0;
    slot.device_name.clear();
    slot.dirty = false;
    slot.current = MakeNeutralGamepadState(slot_idx, false, 0);
  }

  // Phase 2: Assign newly discovered physical devices to the lowest free slot.
  for (const auto& sample : samples) {
    if (sample.device_id == 0) continue;
    bool already_assigned = false;
    for (const auto& slot : slots_) {
      if (slot.occupied && slot.device_id == sample.device_id) {
        already_assigned = true;
        break;
      }
    }
    if (already_assigned) continue;

    for (uint8_t slot_idx = 0; slot_idx < kMaxGamepadSlots; ++slot_idx) {
      SlotState& slot = slots_[slot_idx];
      if (slot.occupied) continue;
      slot.occupied = true;
      slot.device_id = sample.device_id;
      slot.device_name = sample.name;
      slot.dirty = true;
      slot.has_last_sent = false;
      slot.pending_remote_detach = false;
      slot.remote_reported = false;
      slot.remote_connected = false;
      slot.rumble_active = false;
      slot.rumble_deadline = {};
      break;
    }
  }

  // Phase 2.5: Flush any deferred detach from a passive poll once emission resumes.
  if (emit_remote) {
    for (uint8_t slot_idx = 0; slot_idx < kMaxGamepadSlots; ++slot_idx) {
      SlotState& slot = slots_[slot_idx];
      if (!slot.occupied && slot.pending_remote_detach) {
        GamepadState detach = MakeNeutralGamepadState(
            slot_idx, /*connected=*/false, slot.next_sequence++);
        slot.last_sent = detach;
        slot.has_last_sent = true;
        slot.last_sent_at = now;
        slot.remote_connected = false;
        slot.remote_reported = false;
        slot.pending_remote_detach = false;
        out_events.push_back(detach);
      }
    }
  }

  // Phase 3: Filter deadzones and emit rate-limited changes / 200ms heartbeats.
  for (uint8_t slot_idx = 0; slot_idx < kMaxGamepadSlots; ++slot_idx) {
    SlotState& slot = slots_[slot_idx];
    if (!slot.occupied) continue;
    auto it = sample_by_id.find(slot.device_id);
    if (it == sample_by_id.end()) continue;

    const RawGamepadSample& raw = *it->second;
    slot.device_name = raw.name;

    GamepadState filtered{};
    filtered.slot = slot_idx;
    filtered.connected = true;
    filtered.buttons = raw.buttons & GamepadButton::kKnownMask;
    ApplyStickDeadzone(raw.left_x, raw.left_y, config_.stick_deadzone,
                       filtered.left_x, filtered.left_y);
    ApplyStickDeadzone(raw.right_x, raw.right_y, config_.stick_deadzone,
                       filtered.right_x, filtered.right_y);
    filtered.left_trigger =
        ApplyTriggerDeadzone(raw.left_trigger, config_.trigger_deadzone);
    filtered.right_trigger =
        ApplyTriggerDeadzone(raw.right_trigger, config_.trigger_deadzone);
    slot.current = filtered;

    if (!emit_remote) continue;

    const bool first_report = !slot.has_last_sent || !slot.remote_connected;
    const bool changed =
        first_report || !GamepadStateInputEqual(filtered, slot.last_sent);
    if (changed) {
      slot.dirty = true;
    }

    const bool interval_elapsed =
        !slot.has_last_sent ||
        (now - slot.last_sent_at >= config_.min_send_interval);
    const bool heartbeat_due =
        slot.has_last_sent &&
        (now - slot.last_sent_at >= config_.heartbeat_interval);

    // Connect transition bypasses throttle; ongoing changes obey 250Hz cap.
    const bool should_send =
        first_report || (slot.dirty && interval_elapsed) || heartbeat_due;
    if (should_send) {
      filtered.sequence = slot.next_sequence++;
      slot.last_sent = filtered;
      slot.has_last_sent = true;
      slot.last_sent_at = now;
      slot.dirty = false;
      slot.remote_reported = true;
      slot.remote_connected = true;
      out_events.push_back(filtered);
    }
  }
}

void GamepadCaptureManager::StopSlotRumbleLocked(SlotState& slot) {
  if (slot.rumble_active && slot.occupied && backend_ && backend_initialized_) {
    backend_->SetRumble(slot.device_id, 0, 0, 0);
  }
  slot.rumble_active = false;
  slot.rumble_deadline = {};
}

void GamepadCaptureManager::StopAllRumbleLocked() {
  for (auto& slot : slots_) {
    StopSlotRumbleLocked(slot);
  }
}

void GamepadCaptureManager::ServiceRumbleWatchdogLocked(TimePoint now) {
  for (auto& slot : slots_) {
    if (slot.rumble_active && now >= slot.rumble_deadline) {
      StopSlotRumbleLocked(slot);
    }
  }
}

void GamepadCaptureManager::EmitNeutralForActiveSlotsLocked(
    bool emit_disconnect, TimePoint now,
    std::vector<GamepadState>& out_events) {
  for (uint8_t slot_idx = 0; slot_idx < kMaxGamepadSlots; ++slot_idx) {
    SlotState& slot = slots_[slot_idx];
    const bool needs_detach =
        emit_disconnect &&
        ((slot.remote_reported && slot.remote_connected) ||
         slot.pending_remote_detach);
    if (needs_detach) {
      GamepadState reset = MakeNeutralGamepadState(
          slot_idx, /*connected=*/false, slot.next_sequence++);
      slot.last_sent = reset;
      slot.has_last_sent = true;
      slot.last_sent_at = now;
      slot.dirty = false;
      slot.remote_connected = false;
      slot.remote_reported = false;
      slot.pending_remote_detach = false;
      out_events.push_back(reset);
      continue;
    }
    if (emit_disconnect || !slot.remote_reported || !slot.remote_connected) {
      continue;
    }
    const GamepadState neutral =
        MakeNeutralGamepadState(slot_idx, /*connected=*/true, 0);
    if (slot.has_last_sent && GamepadStateInputEqual(slot.last_sent, neutral)) {
      continue;
    }
    GamepadState reset = MakeNeutralGamepadState(
        slot_idx, /*connected=*/true, slot.next_sequence++);
    slot.last_sent = reset;
    slot.has_last_sent = true;
    slot.last_sent_at = now;
    slot.dirty = false;
    out_events.push_back(reset);
  }
}

void GamepadCaptureManager::DispatchEvents(
    const std::vector<GamepadState>& events,
    const StateCallback& callback) const {
  if (!callback) return;
  for (const auto& state : events) {
    callback(state);
  }
}

}  // namespace crossdesk
