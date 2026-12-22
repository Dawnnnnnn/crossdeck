#include "gamepad_host_manager.h"

#include <utility>
#include <vector>

#if defined(_WIN32)
#include "platform/windows/input/vigem_gamepad_driver.h"
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
#include "platform/linux/input/uinput_gamepad_driver.h"
#endif

namespace crossdesk {

namespace {

#if defined(_WIN32)

static_assert(GamepadButton::kDpadUp == vigem::xusb_button::kDpadUp);
static_assert(GamepadButton::kDpadDown == vigem::xusb_button::kDpadDown);
static_assert(GamepadButton::kDpadLeft == vigem::xusb_button::kDpadLeft);
static_assert(GamepadButton::kDpadRight == vigem::xusb_button::kDpadRight);
static_assert(GamepadButton::kStart == vigem::xusb_button::kStart);
static_assert(GamepadButton::kBack == vigem::xusb_button::kBack);
static_assert(GamepadButton::kLeftThumb == vigem::xusb_button::kLeftThumb);
static_assert(GamepadButton::kRightThumb == vigem::xusb_button::kRightThumb);
static_assert(GamepadButton::kLeftShoulder ==
              vigem::xusb_button::kLeftShoulder);
static_assert(GamepadButton::kRightShoulder ==
              vigem::xusb_button::kRightShoulder);
static_assert(GamepadButton::kGuide == vigem::xusb_button::kGuide);
static_assert(GamepadButton::kA == vigem::xusb_button::kA);
static_assert(GamepadButton::kB == vigem::xusb_button::kB);
static_assert(GamepadButton::kX == vigem::xusb_button::kX);
static_assert(GamepadButton::kY == vigem::xusb_button::kY);

GamepadHostCapability CapabilityFromVigemStatus(vigem::VigemOpenStatus status) {
  GamepadHostCapability cap{};
  switch (status) {
    case vigem::VigemOpenStatus::kOk:
      cap.supported = true;
      cap.max_slots = static_cast<int>(kMaxGamepadSlots);
      cap.driver_status = kGamepadDriverStatusReady;
      break;
    case vigem::VigemOpenStatus::kPermissionDenied:
      cap.supported = false;
      cap.max_slots = 0;
      cap.driver_status = kGamepadDriverStatusPermissionDenied;
      cap.reason = "vigembus_access_denied";
      break;
    case vigem::VigemOpenStatus::kVersionMismatch:
      cap.supported = false;
      cap.max_slots = 0;
      cap.driver_status = kGamepadDriverStatusMissing;
      cap.reason = "vigembus_version_mismatch";
      break;
    case vigem::VigemOpenStatus::kOpenFailed:
      cap.supported = false;
      cap.max_slots = 0;
      cap.driver_status = kGamepadDriverStatusMissing;
      cap.reason = "vigembus_open_failed";
      break;
    case vigem::VigemOpenStatus::kDriverMissing:
    default:
      cap.supported = false;
      cap.max_slots = 0;
      cap.driver_status = kGamepadDriverStatusMissing;
      cap.reason = "vigembus_not_installed";
      break;
  }
  return cap;
}

vigem::XusbReport ToXusbReport(const GamepadState& state) noexcept {
  vigem::XusbReport report{};
  report.buttons = static_cast<uint16_t>(
      state.buttons & GamepadButton::kKnownMask & vigem::xusb_button::kValidMask);
  report.left_trigger = state.left_trigger;
  report.right_trigger = state.right_trigger;
  report.thumb_lx = state.left_x;
  report.thumb_ly = state.left_y;
  report.thumb_rx = state.right_x;
  report.thumb_ry = state.right_y;
  return report;
}

class WindowsVigemHostBackend final : public GamepadHostBackend {
 public:
  WindowsVigemHostBackend() {
    driver_.SetRumbleCallback([this](const vigem::XusbRumbleEvent& ev) {
      DriverRumbleCallback cb;
      {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        cb = rumble_cb_;
      }
      if (!cb) {
        return;
      }
      GamepadRumble rumble{};
      rumble.slot = ev.slot;
      rumble.large_motor = ev.large_motor;
      rumble.small_motor = ev.small_motor;
      rumble.duration_ms =
          (ev.large_motor == 0u && ev.small_motor == 0u)
              ? 0u
              : kMaxGamepadRumbleDurationMs;
      cb(rumble);
    });
  }

  ~WindowsVigemHostBackend() override { driver_.Disconnect(); }

  GamepadHostCapability QueryCapability() override {
    return CapabilityFromVigemStatus(driver_.Probe());
  }

  bool PlugIn(uint8_t slot, std::string* out_driver_status,
              std::string* out_reason) override {
    if (!driver_.IsConnected()) {
      const vigem::VigemOpenStatus status = driver_.Connect();
      if (status != vigem::VigemOpenStatus::kOk) {
        const GamepadHostCapability cap = CapabilityFromVigemStatus(status);
        if (out_driver_status != nullptr) {
          *out_driver_status = cap.driver_status;
        }
        if (out_reason != nullptr) {
          *out_reason = cap.reason;
        }
        return false;
      }
    }
    if (!driver_.PlugIn(slot)) {
      if (out_driver_status != nullptr) {
        *out_driver_status = kGamepadDriverStatusMissing;
      }
      if (out_reason != nullptr) {
        *out_reason = "vigembus_plugin_failed";
      }
      return false;
    }
    if (out_driver_status != nullptr) {
      *out_driver_status = kGamepadDriverStatusReady;
    }
    if (out_reason != nullptr) {
      out_reason->clear();
    }
    return true;
  }

  bool Unplug(uint8_t slot) override { return driver_.Unplug(slot); }

  void UnplugAll() override { driver_.UnplugAll(); }

  bool SubmitState(uint8_t slot, const GamepadState& state) override {
    return driver_.SubmitReport(slot, ToXusbReport(state));
  }

  void SetRumbleCallback(DriverRumbleCallback callback) override {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    rumble_cb_ = std::move(callback);
  }

  uint8_t ActiveSlotMask() const override { return driver_.ActiveSlotMask(); }

 private:
  vigem::VigemGamepadDriver driver_;
  std::mutex cb_mutex_;
  DriverRumbleCallback rumble_cb_;
};

#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)

static_assert(GamepadButton::kDpadUp == uinput_gamepad::button::kDpadUp);
static_assert(GamepadButton::kDpadDown == uinput_gamepad::button::kDpadDown);
static_assert(GamepadButton::kDpadLeft == uinput_gamepad::button::kDpadLeft);
static_assert(GamepadButton::kDpadRight == uinput_gamepad::button::kDpadRight);
static_assert(GamepadButton::kStart == uinput_gamepad::button::kStart);
static_assert(GamepadButton::kBack == uinput_gamepad::button::kBack);
static_assert(GamepadButton::kLeftThumb == uinput_gamepad::button::kLeftThumb);
static_assert(GamepadButton::kRightThumb ==
              uinput_gamepad::button::kRightThumb);
static_assert(GamepadButton::kLeftShoulder ==
              uinput_gamepad::button::kLeftShoulder);
static_assert(GamepadButton::kRightShoulder ==
              uinput_gamepad::button::kRightShoulder);
static_assert(GamepadButton::kGuide == uinput_gamepad::button::kGuide);
static_assert(GamepadButton::kA == uinput_gamepad::button::kA);
static_assert(GamepadButton::kB == uinput_gamepad::button::kB);
static_assert(GamepadButton::kX == uinput_gamepad::button::kX);
static_assert(GamepadButton::kY == uinput_gamepad::button::kY);

GamepadHostCapability CapabilityFromUinputStatus(
    uinput_gamepad::UinputStatus status) {
  GamepadHostCapability cap{};
  switch (status) {
    case uinput_gamepad::UinputStatus::kOk:
      cap.supported = true;
      cap.max_slots = static_cast<int>(kMaxGamepadSlots);
      cap.driver_status = kGamepadDriverStatusReady;
      break;
    case uinput_gamepad::UinputStatus::kPermissionDenied:
      cap.supported = false;
      cap.max_slots = 0;
      cap.driver_status = kGamepadDriverStatusPermissionDenied;
      cap.reason = "uinput_permission_denied";
      break;
    case uinput_gamepad::UinputStatus::kOpenFailed:
      cap.supported = false;
      cap.max_slots = 0;
      cap.driver_status = kGamepadDriverStatusUnsupported;
      cap.reason = "uinput_open_failed";
      break;
    case uinput_gamepad::UinputStatus::kUnsupported:
    default:
      cap.supported = false;
      cap.max_slots = 0;
      cap.driver_status = kGamepadDriverStatusUnsupported;
      cap.reason = "uinput_unavailable";
      break;
  }
  return cap;
}

uinput_gamepad::UinputGamepadReport ToUinputReport(
    const GamepadState& state) noexcept {
  uinput_gamepad::UinputGamepadReport report{};
  report.buttons = static_cast<uint16_t>(state.buttons & GamepadButton::kKnownMask);
  report.left_trigger = state.left_trigger;
  report.right_trigger = state.right_trigger;
  report.left_x = state.left_x;
  report.left_y = state.left_y;
  report.right_x = state.right_x;
  report.right_y = state.right_y;
  return report;
}

class LinuxUinputHostBackend final : public GamepadHostBackend {
 public:
  LinuxUinputHostBackend() {
    driver_.SetRumbleCallback([this](const uinput_gamepad::UinputRumbleEvent& ev) {
      DriverRumbleCallback cb;
      {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        cb = rumble_cb_;
      }
      if (!cb) {
        return;
      }
      GamepadRumble rumble{};
      rumble.slot = ev.slot;
      rumble.large_motor = ev.large_motor;
      rumble.small_motor = ev.small_motor;
      rumble.duration_ms =
          (ev.large_motor == 0u && ev.small_motor == 0u)
              ? 0u
              : ClampGamepadRumbleDuration(ev.duration_ms);
      cb(rumble);
    });
  }

  ~LinuxUinputHostBackend() override { driver_.UnplugAll(); }

  GamepadHostCapability QueryCapability() override {
    return CapabilityFromUinputStatus(driver_.Probe());
  }

  bool PlugIn(uint8_t slot, std::string* out_driver_status,
              std::string* out_reason) override {
    const uinput_gamepad::UinputStatus status = driver_.PlugIn(slot);
    const GamepadHostCapability cap = CapabilityFromUinputStatus(status);
    if (out_driver_status != nullptr) {
      *out_driver_status = cap.driver_status;
    }
    if (out_reason != nullptr) {
      *out_reason = cap.reason;
    }
    return status == uinput_gamepad::UinputStatus::kOk;
  }

  bool Unplug(uint8_t slot) override { return driver_.Unplug(slot); }

  void UnplugAll() override { driver_.UnplugAll(); }

  bool SubmitState(uint8_t slot, const GamepadState& state) override {
    return driver_.SubmitReport(slot, ToUinputReport(state));
  }

  void PollEvents() override { driver_.PollEvents(); }

  void SetRumbleCallback(DriverRumbleCallback callback) override {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    rumble_cb_ = std::move(callback);
  }

  uint8_t ActiveSlotMask() const override { return driver_.ActiveSlotMask(); }

 private:
  uinput_gamepad::UinputGamepadDriver driver_;
  std::mutex cb_mutex_;
  DriverRumbleCallback rumble_cb_;
};

#endif

class UnsupportedGamepadHostBackend final : public GamepadHostBackend {
 public:
  GamepadHostCapability QueryCapability() override {
    GamepadHostCapability cap{};
    cap.supported = false;
    cap.max_slots = 0;
    cap.driver_status = kGamepadDriverStatusUnsupported;
    cap.reason = "host_platform_unsupported";
    return cap;
  }

  bool PlugIn(uint8_t, std::string* out_driver_status,
              std::string* out_reason) override {
    if (out_driver_status != nullptr) {
      *out_driver_status = kGamepadDriverStatusUnsupported;
    }
    if (out_reason != nullptr) {
      *out_reason = "host_platform_unsupported";
    }
    return false;
  }

  bool Unplug(uint8_t) override { return true; }

  void UnplugAll() override {}

  bool SubmitState(uint8_t, const GamepadState&) override { return false; }

  void SetRumbleCallback(DriverRumbleCallback) override {}

  uint8_t ActiveSlotMask() const override { return 0u; }
};

}  // namespace

std::unique_ptr<GamepadHostBackend>
GamepadHostManager::CreatePlatformBackend() {
#if defined(_WIN32)
  return std::make_unique<WindowsVigemHostBackend>();
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
  return std::make_unique<LinuxUinputHostBackend>();
#else
  return std::make_unique<UnsupportedGamepadHostBackend>();
#endif
}

GamepadHostManager::GamepadHostManager()
    : GamepadHostManager(CreatePlatformBackend(), kDefaultHeartbeatTimeout) {}

GamepadHostManager::GamepadHostManager(
    std::unique_ptr<GamepadHostBackend> backend,
    std::chrono::milliseconds heartbeat_timeout)
    : backend_(backend ? std::move(backend)
                       : std::make_unique<UnsupportedGamepadHostBackend>()),
      heartbeat_timeout_(heartbeat_timeout.count() > 0
                             ? heartbeat_timeout
                             : kDefaultHeartbeatTimeout) {
  backend_->SetRumbleCallback(
      [this](const GamepadRumble& rumble) { OnDriverRumble(rumble); });
  last_capability_ = backend_->QueryCapability();
}

GamepadHostManager::~GamepadHostManager() {
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    rumble_callback_ = {};
    status_callback_ = {};
  }
  ResetAll();
  if (backend_) {
    backend_->SetRumbleCallback({});
  }
}

GamepadHostCapability GamepadHostManager::QueryHostCapability() {
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  GamepadHostCapability cap = backend_->QueryCapability();
  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    last_capability_ = cap;
  }
  return cap;
}

GamepadHostStatus GamepadHostManager::BuildHostStatus() {
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  const GamepadHostCapability cap = backend_->QueryCapability();
  uint8_t mask = 0u;
  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    last_capability_ = cap;
    for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
      if (slots_[slot].plugged) {
        mask = static_cast<uint8_t>(mask | (1u << slot));
      }
    }
  }
  GamepadHostStatus status{};
  status.supported = cap.supported;
  status.driver_status = cap.driver_status;
  status.active_slots = mask;
  status.reason = cap.reason;
  return status;
}

bool GamepadHostManager::HandleGamepadState(const std::string& remote_id,
                                            const GamepadState& state) {
  return HandleGamepadState(remote_id, state, Clock::now());
}

bool GamepadHostManager::HandleGamepadState(const std::string& remote_id,
                                            const GamepadState& state,
                                            Clock::time_point now) {
  if (remote_id.empty() || !ValidGamepadState(state)) {
    return false;
  }

  const uint8_t slot = state.slot;
  bool handled = true;
  bool status_changed = false;
  GamepadHostCapability cap_snapshot{};
  uint8_t active_mask_snapshot = 0u;

  {
    std::lock_guard<std::mutex> io_lock(io_mutex_);

    bool need_plugin = false;
    bool need_unplug = false;
    {
      std::lock_guard<std::mutex> state_lock(state_mutex_);
      const auto& record = slots_[slot];

      if (!record.plugged) {
        if (!state.connected) {
          return true;
        }
        need_plugin = true;
      } else {
        // Strict single-controller ownership per slot.
        if (record.owner_id != remote_id) {
          return false;
        }
        // Reject stale or duplicate packets using wrap-safe sequence check.
        if (record.has_sequence) {
          if (state.sequence != 0u) {
            if (!IsNewerGamepadSequence(state.sequence, record.last_sequence)) {
              return false;
            }
          } else if (state.connected && record.last_sequence != 0u) {
            return false;
          }
        }
        if (!state.connected) {
          need_unplug = true;
        }
      }
    }

    if (need_plugin) {
      std::string driver_status;
      std::string reason;
      if (!backend_->PlugIn(slot, &driver_status, &reason)) {
        handled = false;
        std::lock_guard<std::mutex> state_lock(state_mutex_);
        if (!driver_status.empty()) {
          last_capability_.supported = false;
          last_capability_.max_slots = 0;
          last_capability_.driver_status = driver_status;
          last_capability_.reason = reason;
          cap_snapshot = last_capability_;
          for (uint8_t i = 0; i < kMaxGamepadSlots; ++i) {
            if (slots_[i].plugged) {
              active_mask_snapshot =
                  static_cast<uint8_t>(active_mask_snapshot | (1u << i));
            }
          }
          status_changed = true;
        }
      } else {
        if (!backend_->SubmitState(slot, state)) {
          backend_->Unplug(slot);
          handled = false;
        } else {
          std::lock_guard<std::mutex> state_lock(state_mutex_);
          auto& record = slots_[slot];
          record.plugged = true;
          record.owner_id = remote_id;
          record.has_sequence = (state.sequence != 0u);
          record.last_sequence = state.sequence;
          record.last_activity = now;
          record.neutralized = IsNeutralInput(state);
          record.rumble_active = false;
          last_capability_.supported = true;
          last_capability_.max_slots = static_cast<int>(kMaxGamepadSlots);
          last_capability_.driver_status = kGamepadDriverStatusReady;
          last_capability_.reason.clear();
          cap_snapshot = last_capability_;
          for (uint8_t i = 0; i < kMaxGamepadSlots; ++i) {
            if (slots_[i].plugged) {
              active_mask_snapshot =
                  static_cast<uint8_t>(active_mask_snapshot | (1u << i));
            }
          }
          status_changed = true;
        }
      }
    } else if (need_unplug) {
      const GamepadState neutral =
          MakeNeutralGamepadState(slot, /*connected=*/false, state.sequence);
      backend_->SubmitState(slot, neutral);

      {
        std::lock_guard<std::mutex> state_lock(state_mutex_);
        slots_[slot] = SlotRecord{};
        cap_snapshot = last_capability_;
        for (uint8_t i = 0; i < kMaxGamepadSlots; ++i) {
          if (slots_[i].plugged) {
            active_mask_snapshot =
                static_cast<uint8_t>(active_mask_snapshot | (1u << i));
          }
        }
        status_changed = true;
      }

      // Unplug outside state_mutex_ so notification threads can never deadlock.
      backend_->Unplug(slot);
    } else {
      if (!backend_->SubmitState(slot, state)) {
        handled = false;
        {
          std::lock_guard<std::mutex> state_lock(state_mutex_);
          slots_[slot] = SlotRecord{};
          cap_snapshot = last_capability_;
          for (uint8_t i = 0; i < kMaxGamepadSlots; ++i) {
            if (slots_[i].plugged) {
              active_mask_snapshot =
                  static_cast<uint8_t>(active_mask_snapshot | (1u << i));
            }
          }
          status_changed = true;
        }
        backend_->Unplug(slot);
      } else {
        std::lock_guard<std::mutex> state_lock(state_mutex_);
        auto& record = slots_[slot];
        if (state.sequence != 0u) {
          record.has_sequence = true;
          record.last_sequence = state.sequence;
        }
        record.last_activity = now;
        record.neutralized = IsNeutralInput(state);
      }
    }
  }

  if (status_changed) {
    EmitStatusChange(cap_snapshot, active_mask_snapshot);
  }
  return handled;
}

void GamepadHostManager::Tick() { Tick(Clock::now()); }

void GamepadHostManager::Tick(Clock::time_point now) {
  std::vector<std::pair<std::string, GamepadRumble>> stop_rumbles;

  {
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    backend_->PollEvents();

    std::vector<std::pair<uint8_t, uint32_t>> slots_to_neutralize;
    {
      std::lock_guard<std::mutex> state_lock(state_mutex_);
      for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
        auto& record = slots_[slot];
        if (!record.plugged) {
          continue;
        }
        if (now < record.last_activity) {
          continue;
        }
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now - record.last_activity);
        if (elapsed < heartbeat_timeout_) {
          continue;
        }
        if (!record.neutralized) {
          slots_to_neutralize.emplace_back(slot, record.last_sequence);
          record.neutralized = true;
        }
        if (record.rumble_active && !record.owner_id.empty()) {
          record.rumble_active = false;
          stop_rumbles.emplace_back(record.owner_id,
                                    GamepadRumble{slot, 0u, 0u, 0u});
        }
      }
    }

    for (const auto& entry : slots_to_neutralize) {
      const GamepadState neutral = MakeNeutralGamepadState(
          entry.first, /*connected=*/true, entry.second);
      backend_->SubmitState(entry.first, neutral);
    }
  }

  if (!stop_rumbles.empty()) {
    RumbleCallback cb;
    {
      std::lock_guard<std::mutex> state_lock(state_mutex_);
      cb = rumble_callback_;
    }
    if (cb) {
      for (const auto& item : stop_rumbles) {
        cb(item.first, item.second);
      }
    }
  }
}

void GamepadHostManager::OnControllerDisconnected(
    const std::string& remote_id) {
  if (remote_id.empty()) {
    return;
  }

  bool status_changed = false;
  GamepadHostCapability cap_snapshot{};
  uint8_t active_mask_snapshot = 0u;

  {
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    std::vector<uint8_t> slots_to_unplug;

    {
      std::lock_guard<std::mutex> state_lock(state_mutex_);
      for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
        if (slots_[slot].plugged && slots_[slot].owner_id == remote_id) {
          slots_to_unplug.push_back(slot);
          slots_[slot] = SlotRecord{};
        }
      }
      if (!slots_to_unplug.empty()) {
        cap_snapshot = last_capability_;
        for (uint8_t i = 0; i < kMaxGamepadSlots; ++i) {
          if (slots_[i].plugged) {
            active_mask_snapshot =
                static_cast<uint8_t>(active_mask_snapshot | (1u << i));
          }
        }
        status_changed = true;
      }
    }

    for (uint8_t slot : slots_to_unplug) {
      const GamepadState neutral =
          MakeNeutralGamepadState(slot, /*connected=*/false, 0u);
      backend_->SubmitState(slot, neutral);
      backend_->Unplug(slot);
    }
  }

  if (status_changed) {
    EmitStatusChange(cap_snapshot, active_mask_snapshot);
  }
}

void GamepadHostManager::ResetAll() {
  bool status_changed = false;
  GamepadHostCapability cap_snapshot{};

  {
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    std::vector<uint8_t> active_slots;

    {
      std::lock_guard<std::mutex> state_lock(state_mutex_);
      for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
        if (slots_[slot].plugged) {
          active_slots.push_back(slot);
          slots_[slot] = SlotRecord{};
        }
      }
      if (!active_slots.empty()) {
        cap_snapshot = last_capability_;
        status_changed = true;
      }
    }

    for (uint8_t slot : active_slots) {
      const GamepadState neutral =
          MakeNeutralGamepadState(slot, /*connected=*/false, 0u);
      backend_->SubmitState(slot, neutral);
    }
    backend_->UnplugAll();
  }

  if (status_changed) {
    EmitStatusChange(cap_snapshot, 0u);
  }
}

void GamepadHostManager::SetRumbleCallback(RumbleCallback callback) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  rumble_callback_ = std::move(callback);
}

void GamepadHostManager::SetStatusCallback(StatusCallback callback) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  status_callback_ = std::move(callback);
}

uint8_t GamepadHostManager::ActiveSlotMask() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  uint8_t mask = 0u;
  for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
    if (slots_[slot].plugged) {
      mask = static_cast<uint8_t>(mask | (1u << slot));
    }
  }
  return mask;
}

bool GamepadHostManager::HasActiveGamepads() const {
  return ActiveSlotMask() != 0u;
}

bool GamepadHostManager::IsSlotActive(uint8_t slot) const {
  if (!ValidGamepadSlot(slot)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(state_mutex_);
  return slots_[slot].plugged;
}

std::string GamepadHostManager::SlotOwner(uint8_t slot) const {
  if (!ValidGamepadSlot(slot)) {
    return {};
  }
  std::lock_guard<std::mutex> lock(state_mutex_);
  return slots_[slot].plugged ? slots_[slot].owner_id : std::string{};
}

bool GamepadHostManager::IsNeutralInput(const GamepadState& state) noexcept {
  return (state.buttons & GamepadButton::kKnownMask) == 0u &&
         state.left_x == 0 && state.left_y == 0 && state.right_x == 0 &&
         state.right_y == 0 && state.left_trigger == 0u &&
         state.right_trigger == 0u;
}

void GamepadHostManager::OnDriverRumble(const GamepadRumble& rumble) {
  if (!ValidGamepadRumble(rumble)) {
    return;
  }

  GamepadRumble normalized = rumble;
  if (normalized.large_motor == 0u && normalized.small_motor == 0u) {
    normalized.duration_ms = 0u;
  } else if (normalized.duration_ms == 0u) {
    normalized.duration_ms = kMaxGamepadRumbleDurationMs;
  } else {
    normalized.duration_ms = ClampGamepadRumbleDuration(normalized.duration_ms);
  }

  std::string owner_id;
  RumbleCallback cb;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    auto& record = slots_[normalized.slot];
    if (!record.plugged || record.owner_id.empty()) {
      return;
    }
    record.rumble_active = !IsGamepadRumbleStop(normalized);
    owner_id = record.owner_id;
    cb = rumble_callback_;
  }

  if (cb) {
    cb(owner_id, normalized);
  }
}

void GamepadHostManager::EmitStatusChange(const GamepadHostCapability& cap,
                                          uint8_t active_mask) {
  StatusCallback cb;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cb = status_callback_;
  }
  if (!cb) {
    return;
  }
  GamepadHostStatus status{};
  status.supported = cap.supported;
  status.driver_status = cap.driver_status;
  status.active_slots =
      static_cast<uint8_t>(active_mask & kGamepadActiveSlotsMask);
  status.reason = cap.reason;
  cb(status);
}

}  // namespace crossdesk
