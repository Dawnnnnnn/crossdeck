#ifndef CROSSDESK_LINUX_UINPUT_GAMEPAD_DRIVER_H_
#define CROSSDESK_LINUX_UINPUT_GAMEPAD_DRIVER_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace crossdesk {
namespace uinput_gamepad {

inline constexpr uint8_t kMaxGamepadSlots = 4;
inline constexpr uint16_t kXbox360VendorId = 0x045Eu;
inline constexpr uint16_t kXbox360ProductId = 0x028Eu;
inline constexpr uint16_t kXbox360Version = 0x0110u;
inline constexpr uint32_t kFfEffectsMax = 16u;
inline constexpr uint16_t kMaxRumbleDurationMs = 5000u;
inline constexpr uint16_t kDefaultInfiniteRumbleMs = 5000u;

// Standard XInput-aligned button bitmask for UinputGamepadReport.
namespace button {
inline constexpr uint16_t kDpadUp = 0x0001u;
inline constexpr uint16_t kDpadDown = 0x0002u;
inline constexpr uint16_t kDpadLeft = 0x0004u;
inline constexpr uint16_t kDpadRight = 0x0008u;
inline constexpr uint16_t kStart = 0x0010u;
inline constexpr uint16_t kBack = 0x0020u;
inline constexpr uint16_t kLeftThumb = 0x0040u;
inline constexpr uint16_t kRightThumb = 0x0080u;
inline constexpr uint16_t kLeftShoulder = 0x0100u;
inline constexpr uint16_t kRightShoulder = 0x0200u;
inline constexpr uint16_t kGuide = 0x0400u;
inline constexpr uint16_t kA = 0x1000u;
inline constexpr uint16_t kB = 0x2000u;
inline constexpr uint16_t kX = 0x4000u;
inline constexpr uint16_t kY = 0x8000u;
}  // namespace button

// Input state using XInput/CrossDeck axis conventions (+32767 = up for Y axes).
struct UinputGamepadReport {
  uint16_t buttons = 0;
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
  int16_t left_x = 0;
  int16_t left_y = 0;
  int16_t right_x = 0;
  int16_t right_y = 0;
};

struct UinputRumbleEvent {
  uint8_t slot = 0;
  uint8_t large_motor = 0;
  uint8_t small_motor = 0;
  uint16_t duration_ms = 0;
};

enum class UinputStatus {
  kOk = 0,
  kPermissionDenied,
  kUnsupported,
  kOpenFailed,
};

using RumbleCallback = std::function<void(const UinputRumbleEvent&)>;

// Linux evdev / xpad specification uses negative Y for up and positive Y for
// down, opposite to XInput (+32767 = up). Clamp -32768 to +32767 without UB.
inline constexpr int16_t InvertYAxisForEvdev(int16_t xinput_y) noexcept {
  if (xinput_y == -32768) {
    return 32767;
  }
  return static_cast<int16_t>(-static_cast<int32_t>(xinput_y));
}

inline constexpr int32_t ComputeHatAxis(bool negative_pressed,
                                        bool positive_pressed) noexcept {
  return (positive_pressed ? 1 : 0) - (negative_pressed ? 1 : 0);
}

inline constexpr uint8_t ScaleFfMagnitudeToByte(uint16_t magnitude,
                                                uint16_t gain) noexcept {
  if (magnitude == 0 || gain == 0) {
    return 0;
  }
  const uint64_t scaled =
      (static_cast<uint64_t>(magnitude) * static_cast<uint64_t>(gain)) /
      65535ull;
  const uint64_t byte_val = (scaled * 255ull + 32767ull) / 65535ull;
  return static_cast<uint8_t>(byte_val > 255ull ? 255ull : byte_val);
}

inline constexpr uint16_t NormalizeFfDurationMs(
    uint16_t replay_length_ms) noexcept {
  if (replay_length_ms == 0u) {
    return kDefaultInfiniteRumbleMs;
  }
  return replay_length_ms > kMaxRumbleDurationMs ? kMaxRumbleDurationMs
                                                 : replay_length_ms;
}

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)

// Abstract Linux uinput syscall backend for deterministic unit testing.
class UinputIoBackend {
 public:
  virtual ~UinputIoBackend() = default;

  virtual UinputStatus ProbeAccess() = 0;
  virtual int OpenUinput(int* out_errno) = 0;
  virtual int Close(int fd) = 0;
  virtual int IoctlInt(int fd, unsigned long request, int value) = 0;
  virtual int IoctlPtr(int fd, unsigned long request, void* arg) = 0;
  virtual ssize_t Write(int fd, const void* data, size_t size) = 0;
  virtual ssize_t Read(int fd, void* data, size_t size, int* out_errno) = 0;
  virtual int Poll(struct pollfd* fds, unsigned long nfds, int timeout_ms) = 0;
};

class PosixUinputIoBackend final : public UinputIoBackend {
 public:
  UinputStatus ProbeAccess() override {
    int err = 0;
    const int fd = OpenUinput(&err);
    if (fd >= 0) {
      ::close(fd);
      return UinputStatus::kOk;
    }
    return ClassifyOpenErrno(err);
  }

  int OpenUinput(int* out_errno) override {
    static constexpr std::array<const char*, 2> kPaths = {
        "/dev/uinput",
        "/dev/input/uinput",
    };

    int last_errno = ENOENT;
    for (const char* path : kPaths) {
      const int fd = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
      if (fd >= 0) {
        if (out_errno != nullptr) {
          *out_errno = 0;
        }
        return fd;
      }
      const int err = errno;
      if (err == EACCES || err == EPERM) {
        if (out_errno != nullptr) {
          *out_errno = err;
        }
        return -1;
      }
      last_errno = err;
    }

    if (out_errno != nullptr) {
      *out_errno = last_errno;
    }
    return -1;
  }

  int Close(int fd) override { return ::close(fd); }

  int IoctlInt(int fd, unsigned long request, int value) override {
    return ::ioctl(fd, request, value);
  }

  int IoctlPtr(int fd, unsigned long request, void* arg) override {
    return ::ioctl(fd, request, arg);
  }

  ssize_t Write(int fd, const void* data, size_t size) override {
    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t written = 0;
    while (written < size) {
      const ssize_t rc = ::write(fd, bytes + written, size - written);
      if (rc < 0) {
        if (errno == EINTR) {
          continue;
        }
        return -1;
      }
      if (rc == 0) {
        return -1;
      }
      written += static_cast<size_t>(rc);
    }
    return static_cast<ssize_t>(written);
  }

  ssize_t Read(int fd, void* data, size_t size, int* out_errno) override {
    for (;;) {
      const ssize_t rc = ::read(fd, data, size);
      if (rc < 0 && errno == EINTR) {
        continue;
      }
      if (out_errno != nullptr) {
        *out_errno = rc < 0 ? errno : 0;
      }
      return rc;
    }
  }

  int Poll(struct pollfd* fds, unsigned long nfds, int timeout_ms) override {
    for (;;) {
      const int rc = ::poll(fds, static_cast<nfds_t>(nfds), timeout_ms);
      if (rc < 0 && errno == EINTR) {
        continue;
      }
      return rc;
    }
  }

  static UinputStatus ClassifyOpenErrno(int err) noexcept {
    if (err == EACCES || err == EPERM) {
      return UinputStatus::kPermissionDenied;
    }
    if (err == ENOENT || err == ENODEV || err == ENXIO || err == ENOSYS) {
      return UinputStatus::kUnsupported;
    }
    return UinputStatus::kOpenFailed;
  }
};

class UinputGamepadDriver {
 public:
  struct Options {
    bool start_poll_thread = true;
  };

  UinputGamepadDriver()
      : UinputGamepadDriver(std::make_unique<PosixUinputIoBackend>(),
                            Options{}) {}

  explicit UinputGamepadDriver(std::unique_ptr<UinputIoBackend> backend)
      : UinputGamepadDriver(std::move(backend), Options{}) {}

  UinputGamepadDriver(std::unique_ptr<UinputIoBackend> backend, Options options)
      : backend_(std::move(backend)), options_(options) {
    if (options_.start_poll_thread && backend_) {
      StartPollThread();
    }
  }

  ~UinputGamepadDriver() {
    UnplugAll();
    StopPollThread();
  }

  UinputGamepadDriver(const UinputGamepadDriver&) = delete;
  UinputGamepadDriver& operator=(const UinputGamepadDriver&) = delete;

  void SetRumbleCallback(RumbleCallback callback) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    rumble_callback_ = std::move(callback);
  }

  UinputStatus Probe() const {
    if (!backend_) {
      return UinputStatus::kUnsupported;
    }
    if (ActiveSlotMask() != 0) {
      return UinputStatus::kOk;
    }
    return backend_->ProbeAccess();
  }

  UinputStatus PlugIn(uint8_t slot) {
    if (slot >= kMaxGamepadSlots) {
      return UinputStatus::kOpenFailed;
    }
    if (!backend_) {
      return UinputStatus::kUnsupported;
    }

    {
      std::lock_guard<std::mutex> lock(slots_mutex_);
      if (slots_[slot].plugged) {
        return UinputStatus::kOk;
      }
    }

    int open_errno = 0;
    const int fd = backend_->OpenUinput(&open_errno);
    if (fd < 0) {
      return PosixUinputIoBackend::ClassifyOpenErrno(open_errno);
    }

    if (!ConfigureVirtualXbox360Device(fd, slot)) {
      backend_->Close(fd);
      return UinputStatus::kOpenFailed;
    }

    {
      std::lock_guard<std::mutex> lock(slots_mutex_);
      auto& state = slots_[slot];
      if (state.plugged) {
        backend_->IoctlPtr(fd, UI_DEV_DESTROY, nullptr);
        backend_->Close(fd);
        return UinputStatus::kOk;
      }
      state.plugged = true;
      state.poll_enabled = true;
      state.fd = fd;
      state.has_last_report = false;
      state.last_report = UinputGamepadReport{};
      state.ff_gain = 0xFFFFu;
      state.active_effect_id = -1;
      state.effects.clear();
    }

    // Push clean neutral state immediately after device creation.
    SubmitReport(slot, UinputGamepadReport{});
    WakePollThread();
    return UinputStatus::kOk;
  }

  bool Unplug(uint8_t slot) {
    if (slot >= kMaxGamepadSlots || !backend_) {
      return false;
    }

    int fd_to_close = -1;
    bool emit_stop_rumble = false;
    {
      std::unique_lock<std::mutex> lock(slots_mutex_);
      auto& state = slots_[slot];
      if (!state.plugged) {
        return true;
      }

      // Reset all buttons and axes to neutral before removing the device.
      if (state.fd >= 0) {
        EmitReportLocked(state, UinputGamepadReport{}, /*force_all=*/true);
      }

      emit_stop_rumble = (state.active_effect_id >= 0);
      state.poll_enabled = false;
      state.plugged = false;
      fd_to_close = state.fd;
      state.fd = -1;
      state.has_last_report = false;
      state.last_report = UinputGamepadReport{};
      state.active_effect_id = -1;
      state.effects.clear();

      // Synchronize with the poll thread before closing fd to prevent
      // closing an fd that poll()/read() is actively touching.
      if (poll_running_) {
        const uint64_t target_epoch = poll_epoch_ + 1u;
        WakePollThread();
        poll_cv_.wait(lock, [this, target_epoch]() {
          return !poll_running_ || poll_epoch_ >= target_epoch;
        });
      }
    }

    if (fd_to_close >= 0) {
      backend_->IoctlPtr(fd_to_close, UI_DEV_DESTROY, nullptr);
      backend_->Close(fd_to_close);
    }

    if (emit_stop_rumble) {
      DispatchRumble(UinputRumbleEvent{slot, 0u, 0u, 0u});
    }
    return true;
  }

  void UnplugAll() {
    for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
      Unplug(slot);
    }
  }

  bool SubmitReport(uint8_t slot, const UinputGamepadReport& report) {
    if (slot >= kMaxGamepadSlots || !backend_) {
      return false;
    }
    std::lock_guard<std::mutex> lock(slots_mutex_);
    auto& state = slots_[slot];
    if (!state.plugged || state.fd < 0) {
      return false;
    }
    const bool force_all = !state.has_last_report;
    return EmitReportLocked(state, report, force_all);
  }

  // Non-blocking drain of EV_UINPUT (FF upload/erase) and EV_FF events across
  // all active slots. Safe to call both from the internal poll thread and from
  // deterministic unit tests with start_poll_thread = false.
  size_t PollEvents() {
    if (!backend_) {
      return 0;
    }
    std::vector<UinputRumbleEvent> pending_rumbles;
    size_t processed = 0;

    {
      std::lock_guard<std::mutex> lock(slots_mutex_);
      for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
        auto& state = slots_[slot];
        if (!state.plugged || state.fd < 0) {
          continue;
        }
        processed += DrainSlotEventsLocked(slot, state, &pending_rumbles);
      }
    }

    for (const auto& rumble : pending_rumbles) {
      DispatchRumble(rumble);
    }
    return processed;
  }

  bool IsSlotPlugged(uint8_t slot) const {
    if (slot >= kMaxGamepadSlots) {
      return false;
    }
    std::lock_guard<std::mutex> lock(slots_mutex_);
    return slots_[slot].plugged;
  }

  uint8_t ActiveSlotMask() const {
    std::lock_guard<std::mutex> lock(slots_mutex_);
    uint8_t mask = 0;
    for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
      if (slots_[slot].plugged) {
        mask = static_cast<uint8_t>(mask | (1u << slot));
      }
    }
    return mask;
  }

 private:
  struct UploadedRumbleEffect {
    uint16_t strong_magnitude = 0;
    uint16_t weak_magnitude = 0;
    uint16_t duration_ms = 0;
  };

  struct SlotState {
    bool plugged = false;
    bool poll_enabled = false;
    int fd = -1;
    bool has_last_report = false;
    UinputGamepadReport last_report{};
    uint16_t ff_gain = 0xFFFFu;
    int16_t active_effect_id = -1;
    std::unordered_map<int16_t, UploadedRumbleEffect> effects;
  };

  struct ButtonMapping {
    uint16_t mask;
    uint16_t linux_code;
  };

  static constexpr std::array<ButtonMapping, 11> kButtonMappings = {{
      {button::kA, BTN_SOUTH},
      {button::kB, BTN_EAST},
      {button::kX, BTN_NORTH},
      {button::kY, BTN_WEST},
      {button::kLeftShoulder, BTN_TL},
      {button::kRightShoulder, BTN_TR},
      {button::kBack, BTN_SELECT},
      {button::kStart, BTN_START},
      {button::kGuide, BTN_MODE},
      {button::kLeftThumb, BTN_THUMBL},
      {button::kRightThumb, BTN_THUMBR},
  }};

  bool ConfigureAbsAxis(int fd, uint16_t code, int32_t minimum, int32_t maximum,
                        int32_t fuzz, int32_t flat) {
    if (backend_->IoctlInt(fd, UI_SET_ABSBIT, static_cast<int>(code)) < 0) {
      return false;
    }
    struct uinput_abs_setup abs_setup {};
    abs_setup.code = code;
    abs_setup.absinfo.minimum = minimum;
    abs_setup.absinfo.maximum = maximum;
    abs_setup.absinfo.fuzz = fuzz;
    abs_setup.absinfo.flat = flat;
    abs_setup.absinfo.value = 0;
    abs_setup.absinfo.resolution = 0;
    return backend_->IoctlPtr(fd, UI_ABS_SETUP, &abs_setup) >= 0;
  }

  bool ConfigureVirtualXbox360Device(int fd, uint8_t slot) {
    if (backend_->IoctlInt(fd, UI_SET_EVBIT, EV_SYN) < 0 ||
        backend_->IoctlInt(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        backend_->IoctlInt(fd, UI_SET_EVBIT, EV_ABS) < 0 ||
        backend_->IoctlInt(fd, UI_SET_EVBIT, EV_FF) < 0) {
      return false;
    }

    for (const auto& mapping : kButtonMappings) {
      if (backend_->IoctlInt(fd, UI_SET_KEYBIT,
                             static_cast<int>(mapping.linux_code)) < 0) {
        return false;
      }
    }

    if (!ConfigureAbsAxis(fd, ABS_X, -32768, 32767, 16, 128) ||
        !ConfigureAbsAxis(fd, ABS_Y, -32768, 32767, 16, 128) ||
        !ConfigureAbsAxis(fd, ABS_RX, -32768, 32767, 16, 128) ||
        !ConfigureAbsAxis(fd, ABS_RY, -32768, 32767, 16, 128) ||
        !ConfigureAbsAxis(fd, ABS_Z, 0, 255, 0, 0) ||
        !ConfigureAbsAxis(fd, ABS_RZ, 0, 255, 0, 0) ||
        !ConfigureAbsAxis(fd, ABS_HAT0X, -1, 1, 0, 0) ||
        !ConfigureAbsAxis(fd, ABS_HAT0Y, -1, 1, 0, 0)) {
      return false;
    }

    if (backend_->IoctlInt(fd, UI_SET_FFBIT, FF_RUMBLE) < 0 ||
        backend_->IoctlInt(fd, UI_SET_FFBIT, FF_GAIN) < 0) {
      return false;
    }

    struct uinput_setup setup {};
    setup.id.bustype = BUS_USB;
    setup.id.vendor = kXbox360VendorId;
    setup.id.product = kXbox360ProductId;
    setup.id.version = kXbox360Version;
    setup.ff_effects_max = kFfEffectsMax;
    std::snprintf(setup.name, sizeof(setup.name),
                  "CrossDeck Virtual Xbox 360 Pad %u",
                  static_cast<unsigned>(slot + 1u));

    if (backend_->IoctlPtr(fd, UI_DEV_SETUP, &setup) < 0) {
      return false;
    }
    if (backend_->IoctlPtr(fd, UI_DEV_CREATE, nullptr) < 0) {
      return false;
    }
    return true;
  }

  static void PushEvent(std::array<struct input_event, 20>& batch,
                        size_t& count, uint16_t type, uint16_t code,
                        int32_t value) noexcept {
    struct input_event ev {};
    ev.type = type;
    ev.code = code;
    ev.value = value;
    batch[count++] = ev;
  }

  bool EmitReportLocked(SlotState& state, const UinputGamepadReport& report,
                        bool force_all) {
    constexpr size_t kMaxBatchEvents = kButtonMappings.size() + 8u + 1u;
    static_assert(kMaxBatchEvents == 20u,
                  "Batch capacity must cover 11 buttons + 8 axes + SYN_REPORT");
    std::array<struct input_event, kMaxBatchEvents> batch{};
    size_t count = 0;

    const auto& prev = state.last_report;

    for (const auto& mapping : kButtonMappings) {
      const int32_t cur_val = (report.buttons & mapping.mask) != 0 ? 1 : 0;
      const int32_t prev_val = (prev.buttons & mapping.mask) != 0 ? 1 : 0;
      if (force_all || cur_val != prev_val) {
        PushEvent(batch, count, EV_KEY, mapping.linux_code, cur_val);
      }
    }

    const int32_t hat_x = ComputeHatAxis(
        (report.buttons & button::kDpadLeft) != 0,
        (report.buttons & button::kDpadRight) != 0);
    const int32_t prev_hat_x = ComputeHatAxis(
        (prev.buttons & button::kDpadLeft) != 0,
        (prev.buttons & button::kDpadRight) != 0);
    if (force_all || hat_x != prev_hat_x) {
      PushEvent(batch, count, EV_ABS, ABS_HAT0X, hat_x);
    }

    const int32_t hat_y = ComputeHatAxis(
        (report.buttons & button::kDpadUp) != 0,
        (report.buttons & button::kDpadDown) != 0);
    const int32_t prev_hat_y = ComputeHatAxis(
        (prev.buttons & button::kDpadUp) != 0,
        (prev.buttons & button::kDpadDown) != 0);
    if (force_all || hat_y != prev_hat_y) {
      PushEvent(batch, count, EV_ABS, ABS_HAT0Y, hat_y);
    }

    const int32_t abs_x = static_cast<int32_t>(report.left_x);
    const int32_t prev_abs_x = static_cast<int32_t>(prev.left_x);
    if (force_all || abs_x != prev_abs_x) {
      PushEvent(batch, count, EV_ABS, ABS_X, abs_x);
    }

    const int32_t abs_y = static_cast<int32_t>(InvertYAxisForEvdev(report.left_y));
    const int32_t prev_abs_y =
        static_cast<int32_t>(InvertYAxisForEvdev(prev.left_y));
    if (force_all || abs_y != prev_abs_y) {
      PushEvent(batch, count, EV_ABS, ABS_Y, abs_y);
    }

    const int32_t abs_rx = static_cast<int32_t>(report.right_x);
    const int32_t prev_abs_rx = static_cast<int32_t>(prev.right_x);
    if (force_all || abs_rx != prev_abs_rx) {
      PushEvent(batch, count, EV_ABS, ABS_RX, abs_rx);
    }

    const int32_t abs_ry =
        static_cast<int32_t>(InvertYAxisForEvdev(report.right_y));
    const int32_t prev_abs_ry =
        static_cast<int32_t>(InvertYAxisForEvdev(prev.right_y));
    if (force_all || abs_ry != prev_abs_ry) {
      PushEvent(batch, count, EV_ABS, ABS_RY, abs_ry);
    }

    const int32_t abs_z = static_cast<int32_t>(report.left_trigger);
    const int32_t prev_abs_z = static_cast<int32_t>(prev.left_trigger);
    if (force_all || abs_z != prev_abs_z) {
      PushEvent(batch, count, EV_ABS, ABS_Z, abs_z);
    }

    const int32_t abs_rz = static_cast<int32_t>(report.right_trigger);
    const int32_t prev_abs_rz = static_cast<int32_t>(prev.right_trigger);
    if (force_all || abs_rz != prev_abs_rz) {
      PushEvent(batch, count, EV_ABS, ABS_RZ, abs_rz);
    }

    if (count == 0) {
      return true;
    }

    PushEvent(batch, count, EV_SYN, SYN_REPORT, 0);

    const size_t byte_len = count * sizeof(struct input_event);
    const ssize_t written = backend_->Write(state.fd, batch.data(), byte_len);
    if (written != static_cast<ssize_t>(byte_len)) {
      return false;
    }

    state.last_report = report;
    state.has_last_report = true;
    return true;
  }

  size_t DrainSlotEventsLocked(uint8_t slot, SlotState& state,
                               std::vector<UinputRumbleEvent>* out_rumbles) {
    constexpr size_t kMaxEventsPerSlotPass = 128u;
    size_t handled = 0;

    for (; handled < kMaxEventsPerSlotPass; ++handled) {
      struct input_event ev {};
      int read_errno = 0;
      const ssize_t rc =
          backend_->Read(state.fd, &ev, sizeof(ev), &read_errno);
      if (rc != static_cast<ssize_t>(sizeof(ev))) {
        break;
      }

      if (ev.type == EV_UINPUT) {
        if (ev.code == UI_FF_UPLOAD) {
          struct uinput_ff_upload upload {};
          upload.request_id = static_cast<uint32_t>(ev.value);
          if (backend_->IoctlPtr(state.fd, UI_BEGIN_FF_UPLOAD, &upload) == 0) {
            if (upload.effect.type == FF_RUMBLE && upload.effect.id >= 0 &&
                (state.effects.size() < 64u ||
                 state.effects.count(upload.effect.id) != 0)) {
              state.effects[upload.effect.id] = UploadedRumbleEffect{
                  upload.effect.u.rumble.strong_magnitude,
                  upload.effect.u.rumble.weak_magnitude,
                  NormalizeFfDurationMs(upload.effect.replay.length),
              };
              upload.retval = 0;
            } else {
              upload.retval = -ENOSYS;
            }
            backend_->IoctlPtr(state.fd, UI_END_FF_UPLOAD, &upload);
          }
        } else if (ev.code == UI_FF_ERASE) {
          struct uinput_ff_erase erase {};
          erase.request_id = static_cast<uint32_t>(ev.value);
          if (backend_->IoctlPtr(state.fd, UI_BEGIN_FF_ERASE, &erase) == 0) {
            const int16_t erased_id = static_cast<int16_t>(erase.effect_id);
            state.effects.erase(erased_id);
            if (state.active_effect_id == erased_id) {
              state.active_effect_id = -1;
              out_rumbles->push_back(UinputRumbleEvent{slot, 0u, 0u, 0u});
            }
            erase.retval = 0;
            backend_->IoctlPtr(state.fd, UI_END_FF_ERASE, &erase);
          }
        }
      } else if (ev.type == EV_FF) {
        if (ev.code == FF_GAIN) {
          const int32_t clamped =
              (std::max)(0, (std::min)(ev.value, 0xFFFF));
          state.ff_gain = static_cast<uint16_t>(clamped);
        } else {
          const int16_t effect_id = static_cast<int16_t>(ev.code);
          if (ev.value > 0) {
            const auto it = state.effects.find(effect_id);
            if (it != state.effects.end()) {
              state.active_effect_id = effect_id;
              out_rumbles->push_back(UinputRumbleEvent{
                  slot,
                  ScaleFfMagnitudeToByte(it->second.strong_magnitude,
                                         state.ff_gain),
                  ScaleFfMagnitudeToByte(it->second.weak_magnitude,
                                         state.ff_gain),
                  it->second.duration_ms,
              });
            }
          } else {
            if (state.active_effect_id == effect_id ||
                state.active_effect_id >= 0) {
              state.active_effect_id = -1;
            }
            out_rumbles->push_back(UinputRumbleEvent{slot, 0u, 0u, 0u});
          }
        }
      }
    }

    return handled;
  }

  void DispatchRumble(const UinputRumbleEvent& event) {
    RumbleCallback cb;
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      cb = rumble_callback_;
    }
    if (cb) {
      cb(event);
    }
  }

  void StartPollThread() {
    if (::pipe(wakeup_pipe_.data()) != 0) {
      wakeup_pipe_ = {-1, -1};
      return;
    }
    for (int fd : wakeup_pipe_) {
      const int flags = ::fcntl(fd, F_GETFL, 0);
      if (flags >= 0) {
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
      }
      ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    {
      std::lock_guard<std::mutex> lock(slots_mutex_);
      stop_poll_ = false;
      poll_running_ = true;
    }
    poll_thread_ = std::thread(&UinputGamepadDriver::PollLoop, this);
  }

  void StopPollThread() {
    {
      std::lock_guard<std::mutex> lock(slots_mutex_);
      stop_poll_ = true;
    }
    WakePollThread();
    if (poll_thread_.joinable()) {
      poll_thread_.join();
    }
    for (int& fd : wakeup_pipe_) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }

  void WakePollThread() {
    if (wakeup_pipe_[1] >= 0) {
      const uint8_t byte = 1u;
      const ssize_t ignored = ::write(wakeup_pipe_[1], &byte, sizeof(byte));
      (void)ignored;
    }
  }

  void DrainWakeupPipe() {
    if (wakeup_pipe_[0] < 0) {
      return;
    }
    uint8_t drain_buf[32];
    while (::read(wakeup_pipe_[0], drain_buf, sizeof(drain_buf)) > 0) {
    }
  }

  void PollLoop() {
    for (;;) {
      std::array<struct pollfd, kMaxGamepadSlots + 1> fds{};
      unsigned long nfds = 0;

      if (wakeup_pipe_[0] >= 0) {
        fds[nfds].fd = wakeup_pipe_[0];
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        ++nfds;
      }

      {
        std::lock_guard<std::mutex> lock(slots_mutex_);
        ++poll_epoch_;
        poll_cv_.notify_all();
        if (stop_poll_) {
          poll_running_ = false;
          poll_cv_.notify_all();
          return;
        }
        for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
          if (slots_[slot].poll_enabled && slots_[slot].fd >= 0) {
            fds[nfds].fd = slots_[slot].fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
          }
        }
      }

      const int rc = backend_->Poll(fds.data(), nfds, /*timeout_ms=*/200);
      if (rc > 0) {
        if (wakeup_pipe_[0] >= 0 && (fds[0].revents & POLLIN) != 0) {
          DrainWakeupPipe();
        }
        bool any_slot_ready = false;
        for (unsigned long i = 1; i < nfds; ++i) {
          if ((fds[i].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
            any_slot_ready = true;
            break;
          }
        }
        if (any_slot_ready) {
          PollEvents();
        }
      }
    }
  }

  std::unique_ptr<UinputIoBackend> backend_;
  Options options_{};
  mutable std::mutex slots_mutex_;
  std::condition_variable poll_cv_;
  std::array<SlotState, kMaxGamepadSlots> slots_{};
  bool stop_poll_ = false;
  bool poll_running_ = false;
  uint64_t poll_epoch_ = 0;
  std::array<int, 2> wakeup_pipe_{-1, -1};
  std::thread poll_thread_;
  std::mutex callback_mutex_;
  RumbleCallback rumble_callback_;
};

#endif  // defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)

}  // namespace uinput_gamepad
}  // namespace crossdesk

#endif  // CROSSDESK_LINUX_UINPUT_GAMEPAD_DRIVER_H_
