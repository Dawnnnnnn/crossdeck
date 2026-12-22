/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _GAMEPAD_WIRE_H_
#define _GAMEPAD_WIRE_H_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

namespace crossdesk {

inline constexpr uint8_t kMaxGamepadSlots = 4;
inline constexpr uint8_t kGamepadActiveSlotsMask =
    static_cast<uint8_t>((1u << kMaxGamepadSlots) - 1u);  // 0x0F
inline constexpr uint16_t kMaxGamepadRumbleDurationMs = 5000;
inline constexpr std::size_t kMaxGamepadDriverStatusBytes = 32;
inline constexpr std::size_t kMaxGamepadReasonBytes = 128;

// Canonical HostInfo.gamepad_driver_status / GamepadHostStatus.driver_status values.
inline constexpr const char* kGamepadDriverStatusReady = "ready";
inline constexpr const char* kGamepadDriverStatusMissing = "driver_missing";
inline constexpr const char* kGamepadDriverStatusPermissionDenied =
    "permission_denied";
inline constexpr const char* kGamepadDriverStatusUnsupported = "unsupported";

// Standard XInput / Xbox button bitmask (matches ViGEmBus XUSB_GAMEPAD_* bits
// in the low 16 bits, including Guide at 0x0400).
namespace GamepadButton {
inline constexpr uint32_t kDpadUp = 0x0001u;
inline constexpr uint32_t kDpadDown = 0x0002u;
inline constexpr uint32_t kDpadLeft = 0x0004u;
inline constexpr uint32_t kDpadRight = 0x0008u;
inline constexpr uint32_t kStart = 0x0010u;
inline constexpr uint32_t kBack = 0x0020u;
inline constexpr uint32_t kLeftThumb = 0x0040u;
inline constexpr uint32_t kRightThumb = 0x0080u;
inline constexpr uint32_t kLeftShoulder = 0x0100u;
inline constexpr uint32_t kRightShoulder = 0x0200u;
inline constexpr uint32_t kGuide = 0x0400u;
inline constexpr uint32_t kA = 0x1000u;
inline constexpr uint32_t kB = 0x2000u;
inline constexpr uint32_t kX = 0x4000u;
inline constexpr uint32_t kY = 0x8000u;
inline constexpr uint32_t kKnownMask =
    kDpadUp | kDpadDown | kDpadLeft | kDpadRight | kStart | kBack |
    kLeftThumb | kRightThumb | kLeftShoulder | kRightShoulder | kGuide | kA |
    kB | kX | kY;
}  // namespace GamepadButton

// Controller -> Host per-slot state snapshot (ControlType::gamepad_state = 32).
// Stick axis convention follows XInput / ViGEmBus:
//   left_x / right_x : -32768 = full left,  +32767 = full right
//   left_y / right_y : -32768 = full down,  +32767 = full up
// Triggers:
//   left_trigger / right_trigger : 0 = released, 255 = fully pressed
struct GamepadState {
  uint8_t slot = 0;
  bool connected = false;
  uint32_t sequence = 0;
  uint32_t buttons = 0;
  int16_t left_x = 0;
  int16_t left_y = 0;
  int16_t right_x = 0;
  int16_t right_y = 0;
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
};

inline bool operator==(const GamepadState& a, const GamepadState& b) noexcept {
  return a.slot == b.slot && a.connected == b.connected &&
         a.sequence == b.sequence && a.buttons == b.buttons &&
         a.left_x == b.left_x && a.left_y == b.left_y &&
         a.right_x == b.right_x && a.right_y == b.right_y &&
         a.left_trigger == b.left_trigger && a.right_trigger == b.right_trigger;
}

inline bool operator!=(const GamepadState& a, const GamepadState& b) noexcept {
  return !(a == b);
}

// Compares controller input fields while ignoring the monotonic sequence number.
inline bool GamepadStateInputEqual(const GamepadState& a,
                                   const GamepadState& b) noexcept {
  return a.slot == b.slot && a.connected == b.connected &&
         a.buttons == b.buttons && a.left_x == b.left_x &&
         a.left_y == b.left_y && a.right_x == b.right_x &&
         a.right_y == b.right_y && a.left_trigger == b.left_trigger &&
         a.right_trigger == b.right_trigger;
}

inline GamepadState MakeNeutralGamepadState(uint8_t slot, bool connected,
                                            uint32_t sequence = 0) noexcept {
  GamepadState state{};
  state.slot = slot;
  state.connected = connected;
  state.sequence = sequence;
  return state;
}

// Host -> Controller vibration command (ControlType::gamepad_rumble = 33).
struct GamepadRumble {
  uint8_t slot = 0;
  uint8_t large_motor = 0;  // Low-frequency motor [0, 255].
  uint8_t small_motor = 0;  // High-frequency motor [0, 255].
  uint16_t duration_ms = 0;  // Clamped to [0, kMaxGamepadRumbleDurationMs].
};

inline bool operator==(const GamepadRumble& a,
                       const GamepadRumble& b) noexcept {
  return a.slot == b.slot && a.large_motor == b.large_motor &&
         a.small_motor == b.small_motor && a.duration_ms == b.duration_ms;
}

inline bool operator!=(const GamepadRumble& a,
                       const GamepadRumble& b) noexcept {
  return !(a == b);
}

// Host -> Controller capability and slot status (ControlType::gamepad_host_status = 34).
struct GamepadHostStatus {
  bool supported = false;
  std::string driver_status;
  uint8_t active_slots = 0;  // Bitmask over slots 0..3 (bits 0..3 only).
  std::string reason;
};

inline bool operator==(const GamepadHostStatus& a,
                       const GamepadHostStatus& b) noexcept {
  return a.supported == b.supported && a.driver_status == b.driver_status &&
         a.active_slots == b.active_slots && a.reason == b.reason;
}

inline bool operator!=(const GamepadHostStatus& a,
                       const GamepadHostStatus& b) noexcept {
  return !(a == b);
}

inline constexpr bool ValidGamepadSlot(int64_t slot) noexcept {
  return slot >= 0 && slot < static_cast<int64_t>(kMaxGamepadSlots);
}

inline constexpr bool ValidGamepadSlot(uint8_t slot) noexcept {
  return slot < kMaxGamepadSlots;
}

inline constexpr uint16_t ClampGamepadRumbleDuration(
    uint32_t duration_ms) noexcept {
  return duration_ms > static_cast<uint32_t>(kMaxGamepadRumbleDurationMs)
             ? kMaxGamepadRumbleDurationMs
             : static_cast<uint16_t>(duration_ms);
}

inline constexpr bool IsGamepadRumbleStop(const GamepadRumble& rumble) noexcept {
  return (rumble.large_motor == 0 && rumble.small_motor == 0) ||
         rumble.duration_ms == 0;
}

// Wrap-safe monotonic sequence check (treats half-space ahead as newer).
inline constexpr bool IsNewerGamepadSequence(uint32_t incoming,
                                             uint32_t last) noexcept {
  const uint32_t diff = static_cast<uint32_t>(incoming - last);
  return diff != 0u && diff < 0x80000000u;
}

// Overflow-safe Y-axis inversion between SDL/Android/uinput (-32768 = up) and
// XInput/ViGEmBus (+32767 = up).
inline constexpr int16_t InvertGamepadAxis(int16_t value) noexcept {
  if (value == (std::numeric_limits<int16_t>::min)()) {
    return (std::numeric_limits<int16_t>::max)();
  }
  return static_cast<int16_t>(-static_cast<int32_t>(value));
}

// Converts a normalized [-1.0, 1.0] axis sample to signed 16-bit range.
inline int16_t FloatToGamepadAxis(float normalized) noexcept {
  if (!std::isfinite(normalized)) return 0;
  const float clamped = (std::max)(-1.0f, (std::min)(1.0f, normalized));
  if (clamped >= 0.0f) {
    const long rounded = std::lround(static_cast<double>(clamped) * 32767.0);
    return static_cast<int16_t>(
        (std::min)(static_cast<long>(32767), (std::max)(static_cast<long>(0), rounded)));
  }
  const long rounded = std::lround(static_cast<double>(clamped) * 32768.0);
  return static_cast<int16_t>(
      (std::max)(static_cast<long>(-32768), (std::min)(static_cast<long>(0), rounded)));
}

// Converts a normalized [0.0, 1.0] trigger sample to [0, 255].
inline uint8_t FloatToGamepadTrigger(float normalized) noexcept {
  if (!std::isfinite(normalized) || normalized <= 0.0f) return 0;
  const float clamped = (std::min)(1.0f, normalized);
  const long rounded = std::lround(static_cast<double>(clamped) * 255.0);
  return static_cast<uint8_t>(
      (std::min)(static_cast<long>(255), (std::max)(static_cast<long>(0), rounded)));
}

inline bool ValidGamepadDriverStatus(const std::string& status) noexcept {
  if (status.size() >= kMaxGamepadDriverStatusBytes ||
      status.find('\0') != std::string::npos) {
    return false;
  }
  for (unsigned char ch : status) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                    ch == '_' || ch == '-';
    if (!ok) return false;
  }
  return true;
}

inline bool IsKnownGamepadDriverStatus(const std::string& status) noexcept {
  return status == kGamepadDriverStatusReady ||
         status == kGamepadDriverStatusMissing ||
         status == kGamepadDriverStatusPermissionDenied ||
         status == kGamepadDriverStatusUnsupported;
}

inline bool ValidGamepadState(const GamepadState& state) noexcept {
  return ValidGamepadSlot(state.slot);
}

inline bool ValidGamepadRumble(const GamepadRumble& rumble) noexcept {
  return ValidGamepadSlot(rumble.slot);
}

inline bool ValidGamepadHostStatus(const GamepadHostStatus& status) noexcept {
  return ValidGamepadDriverStatus(status.driver_status) &&
         (status.active_slots & static_cast<uint8_t>(~kGamepadActiveSlotsMask)) == 0 &&
         status.reason.find('\0') == std::string::npos;
}

}  // namespace crossdesk

#endif
