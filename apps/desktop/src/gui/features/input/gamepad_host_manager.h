#ifndef CROSSDESK_GUI_FEATURES_INPUT_GAMEPAD_HOST_MANAGER_H_
#define CROSSDESK_GUI_FEATURES_INPUT_GAMEPAD_HOST_MANAGER_H_

#include <gamepad_wire.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace crossdesk {

struct GamepadHostCapability {
  bool supported = false;
  int max_slots = 0;
  std::string driver_status = kGamepadDriverStatusUnsupported;
  std::string reason;
};

// Abstract host virtual-gamepad driver backend (Windows ViGEmBus, Linux uinput,
// unsupported platforms, or deterministic unit-test mocks).
class GamepadHostBackend {
 public:
  using DriverRumbleCallback = std::function<void(const GamepadRumble&)>;

  virtual ~GamepadHostBackend() = default;

  virtual GamepadHostCapability QueryCapability() = 0;
  virtual bool PlugIn(uint8_t slot, std::string* out_driver_status,
                      std::string* out_reason) = 0;
  virtual bool Unplug(uint8_t slot) = 0;
  virtual void UnplugAll() = 0;
  virtual bool SubmitState(uint8_t slot, const GamepadState& state) = 0;
  virtual void PollEvents() {}
  virtual void SetRumbleCallback(DriverRumbleCallback callback) = 0;
  virtual uint8_t ActiveSlotMask() const = 0;
};

// Manages up to 4 virtual Xbox 360 gamepads on the host machine across
// Windows (ViGEmBus IOCTL), Linux (/dev/uinput), and unsupported platforms.
// Enforces per-slot single-controller ownership, out-of-order sequence
// filtering, 500ms heartbeat neutralization, and guaranteed disconnect cleanup.
class GamepadHostManager {
 public:
  using Clock = std::chrono::steady_clock;
  using RumbleCallback =
      std::function<void(const std::string& remote_id,
                         const GamepadRumble& rumble)>;
  using StatusCallback = std::function<void(const GamepadHostStatus& status)>;

  static constexpr std::chrono::milliseconds kDefaultHeartbeatTimeout{500};

  GamepadHostManager();
  explicit GamepadHostManager(
      std::unique_ptr<GamepadHostBackend> backend,
      std::chrono::milliseconds heartbeat_timeout = kDefaultHeartbeatTimeout);
  ~GamepadHostManager();

  GamepadHostManager(const GamepadHostManager&) = delete;
  GamepadHostManager& operator=(const GamepadHostManager&) = delete;

  static std::unique_ptr<GamepadHostBackend> CreatePlatformBackend();

  GamepadHostCapability QueryHostCapability();
  GamepadHostStatus BuildHostStatus();

  bool HandleGamepadState(const std::string& remote_id,
                          const GamepadState& state);
  bool HandleGamepadState(const std::string& remote_id,
                          const GamepadState& state, Clock::time_point now);

  void Tick();
  void Tick(Clock::time_point now);

  void OnControllerDisconnected(const std::string& remote_id);
  void ResetAll();

  void SetRumbleCallback(RumbleCallback callback);
  void SetStatusCallback(StatusCallback callback);

  uint8_t ActiveSlotMask() const;
  bool HasActiveGamepads() const;
  bool IsSlotActive(uint8_t slot) const;
  std::string SlotOwner(uint8_t slot) const;

 private:
  struct SlotRecord {
    bool plugged = false;
    bool has_sequence = false;
    bool neutralized = true;
    bool rumble_active = false;
    uint32_t last_sequence = 0;
    std::string owner_id;
    Clock::time_point last_activity{};
  };

  static bool IsNeutralInput(const GamepadState& state) noexcept;
  void OnDriverRumble(const GamepadRumble& rumble);
  void EmitStatusChange(const GamepadHostCapability& cap, uint8_t active_mask);

  std::unique_ptr<GamepadHostBackend> backend_;
  std::chrono::milliseconds heartbeat_timeout_;

  // Lock ordering invariant: io_mutex_ -> state_mutex_ (never reversed).
  // Driver rumble callbacks only acquire state_mutex_, so backend Unplug()
  // joining notification threads under io_mutex_ can never deadlock.
  mutable std::mutex io_mutex_;
  mutable std::mutex state_mutex_;
  std::array<SlotRecord, kMaxGamepadSlots> slots_{};
  GamepadHostCapability last_capability_{};
  RumbleCallback rumble_callback_;
  StatusCallback status_callback_;
};

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_FEATURES_INPUT_GAMEPAD_HOST_MANAGER_H_
