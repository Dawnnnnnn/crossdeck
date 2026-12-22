/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _GAMEPAD_CAPTURE_MANAGER_H_
#define _GAMEPAD_CAPTURE_MANAGER_H_

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <gamepad_wire.h>

namespace crossdesk {

struct GamepadCaptureConfig {
  // Radial analog stick deadzone in raw 16-bit axis units [0, 16384].
  int16_t stick_deadzone = 2600;
  // Trigger deadzone in [0, 128].
  uint8_t trigger_deadzone = 4;
  // Minimum interval between consecutive input frames per slot (4ms = 250Hz).
  std::chrono::milliseconds min_send_interval{4};
  // Keepalive heartbeat interval while a slot is connected and idle.
  std::chrono::milliseconds heartbeat_interval{200};
  // Local safety watchdog cap to stop vibration if the host disconnects or
  // drops a stop packet. Clamped to <= kMaxGamepadRumbleDurationMs.
  std::chrono::milliseconds rumble_watchdog_max{2000};
};

// Normalized physical controller snapshot returned by a platform backend.
// Axis orientation must already follow XInput convention (+32767 = right/up).
struct RawGamepadSample {
  uint64_t device_id = 0;
  std::string name;
  uint32_t buttons = 0;
  int16_t left_x = 0;
  int16_t left_y = 0;
  int16_t right_x = 0;
  int16_t right_y = 0;
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
};

// Platform-specific physical gamepad polling and haptics backend.
// Custom backends can be injected for deterministic unit testing.
class IGamepadCaptureBackend {
 public:
  virtual ~IGamepadCaptureBackend() = default;
  virtual bool Initialize() = 0;
  virtual void Shutdown() = 0;
  virtual void PollDevices(std::vector<RawGamepadSample>& out_devices) = 0;
  virtual bool SetRumble(uint64_t device_id, uint8_t large_motor,
                         uint8_t small_motor, uint16_t duration_ms) = 0;
  virtual const char* BackendName() const noexcept = 0;
};

// Cross-platform 4-slot physical gamepad capture & rumble manager for desktop
// controllers.
// - Windows / Linux: uses statically linked SDL3 (SDL_UpdateGamepads only;
//   never calls SDL_PollEvent or SDL_PumpEvents).
// - macOS: dynamically loads GameController.framework + CoreHaptics.framework
//   via dlopen + Objective-C runtime to avoid winit/Cocoa event loop conflict.
// - Assigns stable slots 0..3 across hotplug events (no slot drifting).
// - Rate-limits state changes to <= 250Hz with 200ms idle heartbeats.
// - Automatically emits neutral reset frames and stops vibration on pause,
//   focus loss, disable, disconnect, or destruction.
class GamepadCaptureManager {
 public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;
  using StateCallback = std::function<void(const GamepadState&)>;

  explicit GamepadCaptureManager(GamepadCaptureConfig config = {});
  GamepadCaptureManager(std::unique_ptr<IGamepadCaptureBackend> backend,
                        GamepadCaptureConfig config = {});
  ~GamepadCaptureManager();

  GamepadCaptureManager(const GamepadCaptureManager&) = delete;
  GamepadCaptureManager& operator=(const GamepadCaptureManager&) = delete;
  GamepadCaptureManager(GamepadCaptureManager&&) = delete;
  GamepadCaptureManager& operator=(GamepadCaptureManager&&) = delete;

  void SetStateCallback(StateCallback callback);
  void SetConfig(const GamepadCaptureConfig& config);

  // Enables/disables remote forwarding (e.g. user toggle, host supports_gamepad,
  // non-view-only gate). Disabling emits disconnected neutral frames (connected=false)
  // for previously reported slots and stops all local motors.
  void SetEnabled(bool enabled, TimePoint now = Clock::now());

  // Focus/pause gate (e.g. stream window focus or local overlay menu open).
  // Losing focus emits neutral zeroed frames (connected=true) and stops motors
  // without unplugging the remote virtual controller.
  void SetFocused(bool focused, TimePoint now = Clock::now());

  // Enables/disables vibration feedback. Disabling immediately stops all active motors.
  void SetRumbleEnabled(bool enabled);

  // Polls attached physical controllers, enforces 250Hz change throttling and
  // 200ms heartbeats, and services the vibration safety watchdog.
  // Safe to call periodically from the GUI tick loop or a dedicated capture loop.
  void Poll(TimePoint now = Clock::now());

  // Refreshes local physical controller count without emitting remote states.
  // Useful for showing connected controller count in settings/menus while paused.
  void RefreshDevices(TimePoint now = Clock::now());

  // Applies a remote rumble command to the physical controller in rumble.slot.
  // Stop commands (0,0 or duration 0) are always delivered even when disabled/unfocused.
  bool ApplyRumble(const GamepadRumble& rumble, TimePoint now = Clock::now());

  // Immediately stops all local vibration motors and emits neutral reset frames
  // for every slot that has previously reported state to the host.
  // Pass emit_disconnect=true on session teardown/disconnect to unplug remote slots.
  void ResetAndStopAll(bool emit_disconnect = true,
                       TimePoint now = Clock::now());

  // Releases backend resources (e.g. SDL gamepad subsystem / macOS haptic
  // engines) when forwarding is disabled and idle. Safe no-op while enabled;
  // re-initializes lazily on the next active Poll() or RefreshDevices().
  void ReleaseBackendIfIdle();

  std::size_t ConnectedCount() const noexcept;
  uint8_t ActiveSlotMask() const noexcept;
  std::string SlotDeviceName(uint8_t slot) const;
  bool IsEnabled() const noexcept;
  bool IsFocused() const noexcept;
  bool IsRumbleEnabled() const noexcept;
  bool IsActive() const noexcept;
  const char* BackendName() const noexcept;

  // Radial analog stick deadzone with smooth rescaling to full [-32768, 32767] range.
  static void ApplyStickDeadzone(int16_t raw_x, int16_t raw_y,
                                 int16_t deadzone, int16_t& out_x,
                                 int16_t& out_y) noexcept;
  // Trigger deadzone with smooth rescaling to [0, 255].
  static uint8_t ApplyTriggerDeadzone(uint8_t raw_value,
                                      uint8_t deadzone) noexcept;

 private:
  struct SlotState {
    bool occupied = false;
    uint64_t device_id = 0;
    std::string device_name;
    uint32_t next_sequence = 1;
    bool remote_reported = false;
    bool remote_connected = false;
    bool pending_remote_detach = false;
    bool dirty = false;
    bool has_last_sent = false;
    TimePoint last_sent_at{};
    GamepadState last_sent{};
    GamepadState current{};
    bool rumble_active = false;
    TimePoint rumble_deadline{};
  };

  static GamepadCaptureConfig SanitizeConfig(const GamepadCaptureConfig& config) noexcept;
  static std::unique_ptr<IGamepadCaptureBackend> CreateDefaultBackend();

  bool EnsureBackendInitializedLocked();
  void ReconcileSlotsLocked(const std::vector<RawGamepadSample>& samples,
                            bool emit_remote, TimePoint now,
                            std::vector<GamepadState>& out_events);
  void StopSlotRumbleLocked(SlotState& slot);
  void StopAllRumbleLocked();
  void ServiceRumbleWatchdogLocked(TimePoint now);
  void EmitNeutralForActiveSlotsLocked(bool emit_disconnect, TimePoint now,
                                       std::vector<GamepadState>& out_events);
  void DispatchEvents(const std::vector<GamepadState>& events,
                      const StateCallback& callback) const;

  mutable std::mutex mutex_;
  std::unique_ptr<IGamepadCaptureBackend> backend_;
  bool backend_initialized_ = false;
  bool backend_init_failed_ = false;
  GamepadCaptureConfig config_{};
  StateCallback state_callback_;
  bool enabled_ = false;
  bool focused_ = true;
  bool rumble_enabled_ = true;
  TimePoint last_passive_refresh_{};
  bool has_passive_refresh_ = false;
  std::array<SlotState, kMaxGamepadSlots> slots_{};
};

}  // namespace crossdesk

#endif
