#ifndef CROSSDESK_WINDOWS_VIGEM_GAMEPAD_DRIVER_H_
#define CROSSDESK_WINDOWS_VIGEM_GAMEPAD_DRIVER_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <SetupAPI.h>
#include <winioctl.h>
#endif

namespace crossdesk {
namespace vigem {

inline constexpr uint8_t kMaxGamepadSlots = 4;
inline constexpr uint32_t kMaxSerialProbe = 32;
inline constexpr uint32_t kVigemCommonVersion = 0x0001u;

// Windows CTL_CODE parameters matching ViGEmBus BusShared.h.
inline constexpr uint32_t kFileDeviceBusExtender = 0x0000002Au;
inline constexpr uint32_t kMethodBuffered = 0u;
inline constexpr uint32_t kFileReadData = 0x0001u;
inline constexpr uint32_t kFileWriteData = 0x0002u;
inline constexpr uint32_t kIoctlVigemBase = 0x801u;

inline constexpr uint32_t MakeCtlCode(uint32_t device_type,
                                      uint32_t function,
                                      uint32_t method,
                                      uint32_t access) noexcept {
  return (device_type << 16) | (access << 14) | (function << 2) | method;
}

// Verified against ViGEmBus / ViGEmClient km/BusShared.h:
//   FILE_DEVICE_BUSENUM = FILE_DEVICE_BUS_EXTENDER (0x2A)
//   BUSENUM_W_IOCTL(idx)  = CTL_CODE(0x2A, idx, METHOD_BUFFERED, FILE_WRITE_DATA)
//   BUSENUM_RW_IOCTL(idx) = CTL_CODE(0x2A, idx, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
//   IOCTL_VIGEM_BASE = 0x801
inline constexpr uint32_t kIoctlVigemPluginTarget =
    MakeCtlCode(kFileDeviceBusExtender, kIoctlVigemBase + 0x000u,
                kMethodBuffered, kFileWriteData);
inline constexpr uint32_t kIoctlVigemUnplugTarget =
    MakeCtlCode(kFileDeviceBusExtender, kIoctlVigemBase + 0x001u,
                kMethodBuffered, kFileWriteData);
inline constexpr uint32_t kIoctlVigemCheckVersion =
    MakeCtlCode(kFileDeviceBusExtender, kIoctlVigemBase + 0x002u,
                kMethodBuffered, kFileWriteData);
inline constexpr uint32_t kIoctlVigemWaitDeviceReady =
    MakeCtlCode(kFileDeviceBusExtender, kIoctlVigemBase + 0x003u,
                kMethodBuffered, kFileWriteData);
inline constexpr uint32_t kIoctlXusbRequestNotification =
    MakeCtlCode(kFileDeviceBusExtender, kIoctlVigemBase + 0x200u,
                kMethodBuffered, kFileReadData | kFileWriteData);
inline constexpr uint32_t kIoctlXusbSubmitReport =
    MakeCtlCode(kFileDeviceBusExtender, kIoctlVigemBase + 0x201u,
                kMethodBuffered, kFileWriteData);
inline constexpr uint32_t kIoctlXusbGetUserIndex =
    MakeCtlCode(kFileDeviceBusExtender, kIoctlVigemBase + 0x206u,
                kMethodBuffered, kFileReadData | kFileWriteData);

static_assert(kIoctlVigemPluginTarget == 0x002AA004u,
              "IOCTL_VIGEM_PLUGIN_TARGET mismatch");
static_assert(kIoctlVigemUnplugTarget == 0x002AA008u,
              "IOCTL_VIGEM_UNPLUG_TARGET mismatch");
static_assert(kIoctlVigemCheckVersion == 0x002AA00Cu,
              "IOCTL_VIGEM_CHECK_VERSION mismatch");
static_assert(kIoctlVigemWaitDeviceReady == 0x002AA010u,
              "IOCTL_VIGEM_WAIT_DEVICE_READY mismatch");
static_assert(kIoctlXusbRequestNotification == 0x002AE804u,
              "IOCTL_XUSB_REQUEST_NOTIFICATION mismatch");
static_assert(kIoctlXusbSubmitReport == 0x002AA808u,
              "IOCTL_XUSB_SUBMIT_REPORT mismatch");
static_assert(kIoctlXusbGetUserIndex == 0x002AE81Cu,
              "IOCTL_XUSB_GET_USER_INDEX mismatch");

#if defined(_WIN32)
static_assert(kIoctlVigemPluginTarget ==
                  CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x801, METHOD_BUFFERED,
                           FILE_WRITE_DATA),
              "Win32 CTL_CODE mismatch for IOCTL_VIGEM_PLUGIN_TARGET");
static_assert(kIoctlVigemUnplugTarget ==
                  CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x802, METHOD_BUFFERED,
                           FILE_WRITE_DATA),
              "Win32 CTL_CODE mismatch for IOCTL_VIGEM_UNPLUG_TARGET");
static_assert(kIoctlVigemCheckVersion ==
                  CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x803, METHOD_BUFFERED,
                           FILE_WRITE_DATA),
              "Win32 CTL_CODE mismatch for IOCTL_VIGEM_CHECK_VERSION");
static_assert(kIoctlVigemWaitDeviceReady ==
                  CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x804, METHOD_BUFFERED,
                           FILE_WRITE_DATA),
              "Win32 CTL_CODE mismatch for IOCTL_VIGEM_WAIT_DEVICE_READY");
static_assert(kIoctlXusbRequestNotification ==
                  CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0xA01, METHOD_BUFFERED,
                           FILE_READ_DATA | FILE_WRITE_DATA),
              "Win32 CTL_CODE mismatch for IOCTL_XUSB_REQUEST_NOTIFICATION");
static_assert(kIoctlXusbSubmitReport ==
                  CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0xA02, METHOD_BUFFERED,
                           FILE_WRITE_DATA),
              "Win32 CTL_CODE mismatch for IOCTL_XUSB_SUBMIT_REPORT");
static_assert(kIoctlXusbGetUserIndex ==
                  CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0xA07, METHOD_BUFFERED,
                           FILE_READ_DATA | FILE_WRITE_DATA),
              "Win32 CTL_CODE mismatch for IOCTL_XUSB_GET_USER_INDEX");
#endif

// GUID_DEVINTERFACE_BUSENUM_VIGEM = {96E42B22-F5E9-42F8-B043-ED0F932F014F}
struct VigemGuidFields {
  uint32_t data1;
  uint16_t data2;
  uint16_t data3;
  uint8_t data4[8];
};

inline constexpr VigemGuidFields kBusInterfaceGuidFields = {
    0x96E42B22u,
    0xF5E9u,
    0x42F8u,
    {0xB0u, 0x43u, 0xEDu, 0x0Fu, 0x93u, 0x2Fu, 0x01u, 0x4Fu},
};

#if defined(_WIN32)
inline constexpr GUID kBusInterfaceGuid = {
    0x96E42B22u,
    0xF5E9u,
    0x42F8u,
    {0xB0u, 0x43u, 0xEDu, 0x0Fu, 0x93u, 0x2Fu, 0x01u, 0x4Fu},
};
#endif

enum class VigemTargetType : uint32_t {
  kXbox360Wired = 0,
  kDualShock4Wired = 2,
};

// Standard XUSB / XInput button bitmask (matches ViGEm Common.h _XUSB_BUTTON).
namespace xusb_button {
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
inline constexpr uint16_t kValidMask = 0xF7FFu;
}  // namespace xusb_button

// Binary IOCTL wire structs matching BusShared.h & Common.h natural alignment.
struct VigemCheckVersion {
  uint32_t size;
  uint32_t version;
};

struct VigemPluginTarget {
  uint32_t size;
  uint32_t serial_no;
  uint32_t target_type;
  uint16_t vendor_id;
  uint16_t product_id;
};

struct VigemUnplugTarget {
  uint32_t size;
  uint32_t serial_no;
};

struct VigemWaitDeviceReady {
  uint32_t size;
  uint32_t serial_no;
};

struct XusbReport {
  uint16_t buttons;
  uint8_t left_trigger;
  uint8_t right_trigger;
  int16_t thumb_lx;
  int16_t thumb_ly;
  int16_t thumb_rx;
  int16_t thumb_ry;
};

struct XusbSubmitReport {
  uint32_t size;
  uint32_t serial_no;
  XusbReport report;
};

struct XusbRequestNotification {
  uint32_t size;
  uint32_t serial_no;
  uint8_t large_motor;
  uint8_t small_motor;
  uint8_t led_number;
  uint8_t padding;
};

struct XusbGetUserIndex {
  uint32_t size;
  uint32_t serial_no;
  uint32_t user_index;
};

static_assert(std::is_trivially_copyable_v<VigemCheckVersion>);
static_assert(sizeof(VigemCheckVersion) == 8);
static_assert(offsetof(VigemCheckVersion, size) == 0);
static_assert(offsetof(VigemCheckVersion, version) == 4);

static_assert(std::is_trivially_copyable_v<VigemPluginTarget>);
static_assert(sizeof(VigemPluginTarget) == 16);
static_assert(offsetof(VigemPluginTarget, size) == 0);
static_assert(offsetof(VigemPluginTarget, serial_no) == 4);
static_assert(offsetof(VigemPluginTarget, target_type) == 8);
static_assert(offsetof(VigemPluginTarget, vendor_id) == 12);
static_assert(offsetof(VigemPluginTarget, product_id) == 14);

static_assert(std::is_trivially_copyable_v<VigemUnplugTarget>);
static_assert(sizeof(VigemUnplugTarget) == 8);
static_assert(offsetof(VigemUnplugTarget, size) == 0);
static_assert(offsetof(VigemUnplugTarget, serial_no) == 4);

static_assert(std::is_trivially_copyable_v<VigemWaitDeviceReady>);
static_assert(sizeof(VigemWaitDeviceReady) == 8);
static_assert(offsetof(VigemWaitDeviceReady, size) == 0);
static_assert(offsetof(VigemWaitDeviceReady, serial_no) == 4);

static_assert(std::is_trivially_copyable_v<XusbReport>);
static_assert(sizeof(XusbReport) == 12);
static_assert(offsetof(XusbReport, buttons) == 0);
static_assert(offsetof(XusbReport, left_trigger) == 2);
static_assert(offsetof(XusbReport, right_trigger) == 3);
static_assert(offsetof(XusbReport, thumb_lx) == 4);
static_assert(offsetof(XusbReport, thumb_ly) == 6);
static_assert(offsetof(XusbReport, thumb_rx) == 8);
static_assert(offsetof(XusbReport, thumb_ry) == 10);

static_assert(std::is_trivially_copyable_v<XusbSubmitReport>);
static_assert(sizeof(XusbSubmitReport) == 20);
static_assert(offsetof(XusbSubmitReport, size) == 0);
static_assert(offsetof(XusbSubmitReport, serial_no) == 4);
static_assert(offsetof(XusbSubmitReport, report) == 8);

static_assert(std::is_trivially_copyable_v<XusbRequestNotification>);
static_assert(sizeof(XusbRequestNotification) == 12);
static_assert(offsetof(XusbRequestNotification, size) == 0);
static_assert(offsetof(XusbRequestNotification, serial_no) == 4);
static_assert(offsetof(XusbRequestNotification, large_motor) == 8);
static_assert(offsetof(XusbRequestNotification, small_motor) == 9);
static_assert(offsetof(XusbRequestNotification, led_number) == 10);

static_assert(std::is_trivially_copyable_v<XusbGetUserIndex>);
static_assert(sizeof(XusbGetUserIndex) == 12);
static_assert(offsetof(XusbGetUserIndex, size) == 0);
static_assert(offsetof(XusbGetUserIndex, serial_no) == 4);
static_assert(offsetof(XusbGetUserIndex, user_index) == 8);

inline constexpr VigemCheckVersion MakeCheckVersion(
    uint32_t version = kVigemCommonVersion) noexcept {
  return VigemCheckVersion{
      static_cast<uint32_t>(sizeof(VigemCheckVersion)),
      version,
  };
}

inline constexpr VigemPluginTarget MakePluginTarget(
    uint32_t serial_no,
    VigemTargetType target_type = VigemTargetType::kXbox360Wired,
    uint16_t vendor_id = 0, uint16_t product_id = 0) noexcept {
  return VigemPluginTarget{
      static_cast<uint32_t>(sizeof(VigemPluginTarget)),
      serial_no,
      static_cast<uint32_t>(target_type),
      vendor_id,
      product_id,
  };
}

inline constexpr VigemUnplugTarget MakeUnplugTarget(
    uint32_t serial_no) noexcept {
  return VigemUnplugTarget{
      static_cast<uint32_t>(sizeof(VigemUnplugTarget)),
      serial_no,
  };
}

inline constexpr VigemWaitDeviceReady MakeWaitDeviceReady(
    uint32_t serial_no) noexcept {
  return VigemWaitDeviceReady{
      static_cast<uint32_t>(sizeof(VigemWaitDeviceReady)),
      serial_no,
  };
}

inline constexpr XusbReport MakeNeutralXusbReport() noexcept {
  return XusbReport{0u, 0u, 0u, 0, 0, 0, 0};
}

inline constexpr XusbSubmitReport MakeSubmitReport(
    uint32_t serial_no, const XusbReport& report) noexcept {
  XusbReport sanitized = report;
  sanitized.buttons = static_cast<uint16_t>(sanitized.buttons &
                                            xusb_button::kValidMask);
  return XusbSubmitReport{
      static_cast<uint32_t>(sizeof(XusbSubmitReport)),
      serial_no,
      sanitized,
  };
}

inline constexpr XusbRequestNotification MakeRequestNotification(
    uint32_t serial_no) noexcept {
  return XusbRequestNotification{
      static_cast<uint32_t>(sizeof(XusbRequestNotification)),
      serial_no,
      0u,
      0u,
      0u,
      0u,
  };
}

enum class VigemOpenStatus {
  kOk = 0,
  kDriverMissing,
  kPermissionDenied,
  kVersionMismatch,
  kOpenFailed,
};

enum class VigemIoResult {
  kOk = 0,
  kCancelled,
  kDisconnected,
  kInvalidParameter,
  kTimeout,
  kError,
};

struct XusbRumbleEvent {
  uint8_t slot = 0;
  uint8_t large_motor = 0;
  uint8_t small_motor = 0;
  uint8_t led_number = 0;
};

using RumbleCallback = std::function<void(const XusbRumbleEvent&)>;

// Abstract IOCTL backend enabling byte-exact cross-platform unit tests.
class VigemIoBackend {
 public:
  virtual ~VigemIoBackend() = default;

  virtual VigemOpenStatus Probe() = 0;
  virtual VigemOpenStatus Open() = 0;
  virtual void Close() = 0;
  virtual bool IsOpen() const = 0;

  virtual VigemIoResult SyncIoctl(uint32_t ioctl_code, const void* in_buf,
                                  uint32_t in_size, void* out_buf,
                                  uint32_t out_size, uint32_t* bytes_returned,
                                  uint32_t timeout_ms) = 0;

  virtual VigemIoResult WaitNotification(uint8_t slot, uint32_t ioctl_code,
                                         const void* in_buf, uint32_t in_size,
                                         void* out_buf, uint32_t out_size,
                                         uint32_t* bytes_returned) = 0;

  virtual void ResetSlotCancel(uint8_t slot) = 0;
  virtual void CancelSlotNotifications(uint8_t slot) = 0;
  virtual void CancelAllNotifications() = 0;
};

#if defined(_WIN32)

class Win32VigemIoBackend final : public VigemIoBackend {
 public:
  Win32VigemIoBackend() {
    for (auto& state : slot_cancel_) {
      state.abort_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
  }

  ~Win32VigemIoBackend() override {
    Close();
    for (auto& state : slot_cancel_) {
      if (state.abort_event != nullptr) {
        CloseHandle(state.abort_event);
        state.abort_event = nullptr;
      }
    }
  }

  Win32VigemIoBackend(const Win32VigemIoBackend&) = delete;
  Win32VigemIoBackend& operator=(const Win32VigemIoBackend&) = delete;

  VigemOpenStatus Probe() override {
    HANDLE probe_handle = INVALID_HANDLE_VALUE;
    const VigemOpenStatus status =
        OpenCompatibleBusHandle(&probe_handle, /*verify_version=*/true);
    if (probe_handle != INVALID_HANDLE_VALUE) {
      CloseHandle(probe_handle);
    }
    return status;
  }

  VigemOpenStatus Open() override {
    if (IsOpen()) {
      return VigemOpenStatus::kOk;
    }
    HANDLE new_handle = INVALID_HANDLE_VALUE;
    const VigemOpenStatus status =
        OpenCompatibleBusHandle(&new_handle, /*verify_version=*/false);
    if (status != VigemOpenStatus::kOk) {
      return status;
    }
    {
      std::lock_guard<std::mutex> lock(handle_mutex_);
      bus_handle_ = new_handle;
    }
    for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
      ResetSlotCancel(slot);
    }
    return VigemOpenStatus::kOk;
  }

  void Close() override {
    CancelAllNotifications();
    HANDLE to_close = INVALID_HANDLE_VALUE;
    {
      std::lock_guard<std::mutex> lock(handle_mutex_);
      to_close = bus_handle_;
      bus_handle_ = INVALID_HANDLE_VALUE;
    }
    if (to_close != INVALID_HANDLE_VALUE) {
      CancelIoEx(to_close, nullptr);
      CloseHandle(to_close);
    }
  }

  bool IsOpen() const override {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    return bus_handle_ != INVALID_HANDLE_VALUE;
  }

  VigemIoResult SyncIoctl(uint32_t ioctl_code, const void* in_buf,
                          uint32_t in_size, void* out_buf, uint32_t out_size,
                          uint32_t* bytes_returned,
                          uint32_t timeout_ms) override {
    const HANDLE handle = CurrentHandle();
    if (handle == INVALID_HANDLE_VALUE) {
      return VigemIoResult::kDisconnected;
    }
    return SyncIoctlOnHandle(handle, ioctl_code, in_buf, in_size, out_buf,
                             out_size, bytes_returned, timeout_ms);
  }

  VigemIoResult WaitNotification(uint8_t slot, uint32_t ioctl_code,
                                 const void* in_buf, uint32_t in_size,
                                 void* out_buf, uint32_t out_size,
                                 uint32_t* bytes_returned) override {
    if (slot >= kMaxGamepadSlots) {
      return VigemIoResult::kInvalidParameter;
    }
    const HANDLE handle = CurrentHandle();
    if (handle == INVALID_HANDLE_VALUE) {
      return VigemIoResult::kDisconnected;
    }

    auto& cancel = slot_cancel_[slot];
    if (cancel.abort_event == nullptr) {
      return VigemIoResult::kError;
    }

    {
      std::lock_guard<std::mutex> lock(cancel.mutex);
      if (cancel.cancelled) {
        return VigemIoResult::kCancelled;
      }
    }

    ScopedEvent io_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!io_event.Valid()) {
      return VigemIoResult::kError;
    }

    OVERLAPPED overlapped{};
    overlapped.hEvent = io_event.Get();
    DWORD transferred = 0;

    const BOOL immediate = DeviceIoControl(
        handle, static_cast<DWORD>(ioctl_code), const_cast<void*>(in_buf),
        static_cast<DWORD>(in_size), out_buf, static_cast<DWORD>(out_size),
        &transferred, &overlapped);

    if (immediate != FALSE) {
      if (bytes_returned != nullptr) {
        *bytes_returned = static_cast<uint32_t>(transferred);
      }
      return VigemIoResult::kOk;
    }

    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
      return ClassifyWin32Error(err);
    }

    bool cancel_immediately = false;
    {
      std::lock_guard<std::mutex> lock(cancel.mutex);
      if (cancel.cancelled) {
        cancel_immediately = true;
      } else {
        cancel.active_overlapped = &overlapped;
      }
    }

    if (cancel_immediately) {
      CancelIoEx(handle, &overlapped);
      DWORD dummy = 0;
      GetOverlappedResult(handle, &overlapped, &dummy, TRUE);
      return VigemIoResult::kCancelled;
    }

    const HANDLE wait_handles[2] = {cancel.abort_event, io_event.Get()};
    const DWORD wait_rc =
        WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);

    if (wait_rc == WAIT_OBJECT_0) {
      CancelIoEx(handle, &overlapped);
      DWORD dummy = 0;
      // Wait for kernel IRP cancellation so stack OVERLAPPED/out_buf stay valid.
      GetOverlappedResult(handle, &overlapped, &dummy, TRUE);
      {
        std::lock_guard<std::mutex> lock(cancel.mutex);
        cancel.active_overlapped = nullptr;
      }
      return VigemIoResult::kCancelled;
    }

    {
      std::lock_guard<std::mutex> lock(cancel.mutex);
      cancel.active_overlapped = nullptr;
    }

    if (wait_rc != WAIT_OBJECT_0 + 1) {
      CancelIoEx(handle, &overlapped);
      DWORD dummy = 0;
      GetOverlappedResult(handle, &overlapped, &dummy, TRUE);
      return VigemIoResult::kError;
    }

    if (GetOverlappedResult(handle, &overlapped, &transferred, FALSE) ==
        FALSE) {
      return ClassifyWin32Error(GetLastError());
    }

    if (bytes_returned != nullptr) {
      *bytes_returned = static_cast<uint32_t>(transferred);
    }
    return VigemIoResult::kOk;
  }

  void ResetSlotCancel(uint8_t slot) override {
    if (slot >= kMaxGamepadSlots) {
      return;
    }
    auto& cancel = slot_cancel_[slot];
    std::lock_guard<std::mutex> lock(cancel.mutex);
    cancel.cancelled = false;
    cancel.active_overlapped = nullptr;
    if (cancel.abort_event != nullptr) {
      ResetEvent(cancel.abort_event);
    }
  }

  void CancelSlotNotifications(uint8_t slot) override {
    if (slot >= kMaxGamepadSlots) {
      return;
    }
    const HANDLE handle = CurrentHandle();
    auto& cancel = slot_cancel_[slot];
    std::lock_guard<std::mutex> lock(cancel.mutex);
    cancel.cancelled = true;
    if (cancel.abort_event != nullptr) {
      SetEvent(cancel.abort_event);
    }
    if (handle != INVALID_HANDLE_VALUE && cancel.active_overlapped != nullptr) {
      CancelIoEx(handle, cancel.active_overlapped);
    }
  }

  void CancelAllNotifications() override {
    for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
      CancelSlotNotifications(slot);
    }
  }

 private:
  class ScopedEvent {
   public:
    explicit ScopedEvent(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedEvent() {
      if (handle_ != nullptr) {
        CloseHandle(handle_);
      }
    }
    ScopedEvent(const ScopedEvent&) = delete;
    ScopedEvent& operator=(const ScopedEvent&) = delete;
    bool Valid() const noexcept { return handle_ != nullptr; }
    HANDLE Get() const noexcept { return handle_; }

   private:
    HANDLE handle_ = nullptr;
  };

  struct SlotCancelState {
    std::mutex mutex;
    HANDLE abort_event = nullptr;
    OVERLAPPED* active_overlapped = nullptr;
    bool cancelled = false;
  };

  static constexpr DWORD kWin32ErrorInvalidDeviceObjectParam = 0x0000028Au;

  static VigemIoResult ClassifyWin32Error(DWORD err) noexcept {
    if (err == ERROR_OPERATION_ABORTED) {
      return VigemIoResult::kCancelled;
    }
    if (err == ERROR_INVALID_PARAMETER) {
      return VigemIoResult::kInvalidParameter;
    }
    if (err == ERROR_ACCESS_DENIED || err == ERROR_DEVICE_NOT_CONNECTED ||
        err == ERROR_INVALID_HANDLE || err == ERROR_GEN_FAILURE ||
        err == kWin32ErrorInvalidDeviceObjectParam) {
      return VigemIoResult::kDisconnected;
    }
    return VigemIoResult::kError;
  }

  static VigemIoResult SyncIoctlOnHandle(HANDLE handle, uint32_t ioctl_code,
                                         const void* in_buf, uint32_t in_size,
                                         void* out_buf, uint32_t out_size,
                                         uint32_t* bytes_returned,
                                         uint32_t timeout_ms) {
    ScopedEvent io_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!io_event.Valid()) {
      return VigemIoResult::kError;
    }

    OVERLAPPED overlapped{};
    overlapped.hEvent = io_event.Get();
    DWORD transferred = 0;

    const BOOL immediate = DeviceIoControl(
        handle, static_cast<DWORD>(ioctl_code), const_cast<void*>(in_buf),
        static_cast<DWORD>(in_size), out_buf, static_cast<DWORD>(out_size),
        &transferred, &overlapped);

    if (immediate != FALSE) {
      if (bytes_returned != nullptr) {
        *bytes_returned = static_cast<uint32_t>(transferred);
      }
      return VigemIoResult::kOk;
    }

    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
      return ClassifyWin32Error(err);
    }

    const DWORD wait_ms = timeout_ms == 0 ? INFINITE : static_cast<DWORD>(timeout_ms);
    const DWORD wait_rc = WaitForSingleObject(io_event.Get(), wait_ms);
    if (wait_rc == WAIT_TIMEOUT) {
      CancelIoEx(handle, &overlapped);
      DWORD dummy = 0;
      GetOverlappedResult(handle, &overlapped, &dummy, TRUE);
      return VigemIoResult::kTimeout;
    }
    if (wait_rc != WAIT_OBJECT_0) {
      CancelIoEx(handle, &overlapped);
      DWORD dummy = 0;
      GetOverlappedResult(handle, &overlapped, &dummy, TRUE);
      return VigemIoResult::kError;
    }

    if (GetOverlappedResult(handle, &overlapped, &transferred, FALSE) ==
        FALSE) {
      return ClassifyWin32Error(GetLastError());
    }

    if (bytes_returned != nullptr) {
      *bytes_returned = static_cast<uint32_t>(transferred);
    }
    return VigemIoResult::kOk;
  }

  static VigemOpenStatus OpenCompatibleBusHandle(HANDLE* out_handle,
                                                 bool verify_version) {
    *out_handle = INVALID_HANDLE_VALUE;
    HDEVINFO dev_info = SetupDiGetClassDevsW(
        &kBusInterfaceGuid, nullptr, nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (dev_info == INVALID_HANDLE_VALUE) {
      return VigemOpenStatus::kDriverMissing;
    }

    SP_DEVICE_INTERFACE_DATA interface_data{};
    interface_data.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);

    bool found_interface = false;
    bool saw_permission_denied = false;
    bool saw_version_mismatch = false;

    for (DWORD index = 0;
         SetupDiEnumDeviceInterfaces(dev_info, nullptr, &kBusInterfaceGuid,
                                     index, &interface_data) != FALSE;
         ++index) {
      found_interface = true;

      DWORD required_size = 0;
      SetupDiGetDeviceInterfaceDetailW(dev_info, &interface_data, nullptr, 0,
                                       &required_size, nullptr);
      if (required_size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
        continue;
      }

      std::vector<uint8_t> detail_storage(required_size, 0);
      auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(
          detail_storage.data());
      detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

      if (SetupDiGetDeviceInterfaceDetailW(dev_info, &interface_data, detail,
                                           required_size, &required_size,
                                           nullptr) == FALSE) {
        continue;
      }

      HANDLE handle = CreateFileW(
          detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING |
              FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OVERLAPPED,
          nullptr);
      if (handle == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_ACCESS_DENIED) {
          saw_permission_denied = true;
        }
        continue;
      }

      if (verify_version) {
        const VigemCheckVersion version = MakeCheckVersion(kVigemCommonVersion);
        uint32_t returned = 0;
        const VigemIoResult check_rc = SyncIoctlOnHandle(
            handle, kIoctlVigemCheckVersion, &version, version.size, nullptr, 0,
            &returned, /*timeout_ms=*/3000u);
        if (check_rc != VigemIoResult::kOk) {
          CloseHandle(handle);
          saw_version_mismatch = true;
          continue;
        }
      }

      SetupDiDestroyDeviceInfoList(dev_info);
      *out_handle = handle;
      return VigemOpenStatus::kOk;
    }

    SetupDiDestroyDeviceInfoList(dev_info);

    if (!found_interface) {
      return VigemOpenStatus::kDriverMissing;
    }
    if (saw_version_mismatch) {
      return VigemOpenStatus::kVersionMismatch;
    }
    if (saw_permission_denied) {
      return VigemOpenStatus::kPermissionDenied;
    }
    return VigemOpenStatus::kOpenFailed;
  }

  HANDLE CurrentHandle() const {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    return bus_handle_;
  }

  mutable std::mutex handle_mutex_;
  HANDLE bus_handle_ = INVALID_HANDLE_VALUE;
  std::array<SlotCancelState, kMaxGamepadSlots> slot_cancel_{};
};

#endif  // defined(_WIN32)

class VigemGamepadDriver {
 public:
  struct Options {
    bool start_notification_threads = true;
    uint32_t control_timeout_ms = 5000u;
    uint32_t report_timeout_ms = 1000u;
  };

  VigemGamepadDriver()
      : VigemGamepadDriver(CreateDefaultBackend(), Options{}) {}

  explicit VigemGamepadDriver(std::unique_ptr<VigemIoBackend> backend)
      : VigemGamepadDriver(std::move(backend), Options{}) {}

  VigemGamepadDriver(std::unique_ptr<VigemIoBackend> backend, Options options)
      : backend_(std::move(backend)), options_(options) {}

  ~VigemGamepadDriver() { Disconnect(); }

  VigemGamepadDriver(const VigemGamepadDriver&) = delete;
  VigemGamepadDriver& operator=(const VigemGamepadDriver&) = delete;

  static std::unique_ptr<VigemIoBackend> CreateDefaultBackend() {
#if defined(_WIN32)
    return std::make_unique<Win32VigemIoBackend>();
#else
    return nullptr;
#endif
  }

  void SetRumbleCallback(RumbleCallback callback) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    rumble_callback_ = std::move(callback);
  }

  VigemOpenStatus Probe() {
    JoinRetiredThreads();
    if (!backend_) {
      return VigemOpenStatus::kDriverMissing;
    }
    if (IsConnected()) {
      return VigemOpenStatus::kOk;
    }
    return backend_->Probe();
  }

  VigemOpenStatus Connect() {
    JoinRetiredThreads();
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!backend_) {
      return VigemOpenStatus::kDriverMissing;
    }
    if (connected_ && backend_->IsOpen()) {
      return VigemOpenStatus::kOk;
    }

    const VigemOpenStatus open_status = backend_->Open();
    if (open_status != VigemOpenStatus::kOk) {
      connected_ = false;
      return open_status;
    }

    const VigemCheckVersion version = MakeCheckVersion(kVigemCommonVersion);
    uint32_t returned = 0;
    const VigemIoResult check_rc = backend_->SyncIoctl(
        kIoctlVigemCheckVersion, &version, version.size, nullptr, 0, &returned,
        options_.control_timeout_ms);
    if (check_rc != VigemIoResult::kOk) {
      backend_->Close();
      connected_ = false;
      return VigemOpenStatus::kVersionMismatch;
    }

    connected_ = true;
    return VigemOpenStatus::kOk;
  }

  void Disconnect() {
    UnplugAll();
    JoinRetiredThreads();
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (backend_) {
      backend_->CancelAllNotifications();
      backend_->Close();
    }
    connected_ = false;
  }

  bool IsConnected() const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return connected_ && backend_ && backend_->IsOpen();
  }

  bool PlugIn(uint8_t slot) {
    if (slot >= kMaxGamepadSlots) {
      return false;
    }

    JoinRetiredThreads();
    bool saw_disconnected = false;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (!backend_) {
        return false;
      }
      if (!connected_ || !backend_->IsOpen()) {
        if (ConnectLocked() != VigemOpenStatus::kOk) {
          return false;
        }
      }

      auto& state = slots_[slot];
      if (state.plugged) {
        return true;
      }

      uint32_t assigned_serial = 0;
      const uint32_t preferred_serial = static_cast<uint32_t>(slot) + 1u;

      auto try_plug_serial = [this, &saw_disconnected](uint32_t candidate) -> bool {
        if (candidate == 0 || IsSerialInUseLocked(candidate)) {
          return false;
        }
        const VigemPluginTarget req =
            MakePluginTarget(candidate, VigemTargetType::kXbox360Wired, 0u, 0u);
        uint32_t returned = 0;
        const VigemIoResult rc = backend_->SyncIoctl(
            kIoctlVigemPluginTarget, &req, req.size, nullptr, 0, &returned,
            options_.control_timeout_ms);
        if (rc == VigemIoResult::kDisconnected) {
          saw_disconnected = true;
          return false;
        }
        if (rc != VigemIoResult::kOk) {
          return false;
        }

        const VigemWaitDeviceReady wait_req = MakeWaitDeviceReady(candidate);
        uint32_t wait_returned = 0;
        const VigemIoResult wait_rc = backend_->SyncIoctl(
            kIoctlVigemWaitDeviceReady, &wait_req, wait_req.size, nullptr, 0,
            &wait_returned, options_.control_timeout_ms);
        if (wait_rc == VigemIoResult::kDisconnected) {
          saw_disconnected = true;
          return false;
        }
        // Pre-v1.17 drivers do not implement WAIT_DEVICE_READY and return
        // ERROR_INVALID_PARAMETER, which indicates the PDO is already active.
        if (wait_rc == VigemIoResult::kOk ||
            wait_rc == VigemIoResult::kInvalidParameter) {
          return true;
        }

        const VigemUnplugTarget cleanup = MakeUnplugTarget(candidate);
        uint32_t cleanup_returned = 0;
        backend_->SyncIoctl(kIoctlVigemUnplugTarget, &cleanup, cleanup.size,
                            nullptr, 0, &cleanup_returned,
                            options_.control_timeout_ms);
        return false;
      };

      if (try_plug_serial(preferred_serial)) {
        assigned_serial = preferred_serial;
      } else if (!saw_disconnected) {
        for (uint32_t candidate = 1u; candidate <= kMaxSerialProbe; ++candidate) {
          if (candidate == preferred_serial) {
            continue;
          }
          if (try_plug_serial(candidate)) {
            assigned_serial = candidate;
            break;
          }
          if (saw_disconnected) {
            break;
          }
        }
      }

      if (assigned_serial != 0) {
        // Push a clean neutral state immediately after plug-in.
        const XusbSubmitReport neutral =
            MakeSubmitReport(assigned_serial, MakeNeutralXusbReport());
        uint32_t neutral_returned = 0;
        const VigemIoResult neutral_rc = backend_->SyncIoctl(
            kIoctlXusbSubmitReport, &neutral, neutral.size, nullptr, 0,
            &neutral_returned, options_.report_timeout_ms);
        if (neutral_rc == VigemIoResult::kDisconnected) {
          saw_disconnected = true;
        } else {
          state.plugged = true;
          state.serial_no = assigned_serial;
          state.stop_notification.store(false, std::memory_order_release);
          backend_->ResetSlotCancel(slot);
          if (options_.start_notification_threads) {
            state.notification_thread = std::thread(
                &VigemGamepadDriver::NotificationLoop, this, slot,
                assigned_serial);
          }
          return true;
        }
      }
    }

    if (saw_disconnected) {
      ResetDisconnectedBus();
    }
    return false;
  }

  bool Unplug(uint8_t slot) {
    if (slot >= kMaxGamepadSlots) {
      return false;
    }

    std::thread thread_to_join;
    uint32_t serial_to_unplug = 0;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      auto& state = slots_[slot];
      if (!state.plugged) {
        return true;
      }
      serial_to_unplug = state.serial_no;
      state.plugged = false;
      state.serial_no = 0;
      state.stop_notification.store(true, std::memory_order_release);

      if (backend_ && backend_->IsOpen()) {
        // Send a neutral report before unplugging to eliminate stuck inputs.
        const XusbSubmitReport neutral =
            MakeSubmitReport(serial_to_unplug, MakeNeutralXusbReport());
        uint32_t returned = 0;
        backend_->SyncIoctl(kIoctlXusbSubmitReport, &neutral, neutral.size,
                            nullptr, 0, &returned, options_.report_timeout_ms);
        backend_->CancelSlotNotifications(slot);
      }
      thread_to_join = std::move(state.notification_thread);
    }

    if (thread_to_join.joinable()) {
      thread_to_join.join();
    }

    bool saw_disconnected = false;
    VigemIoResult rc = VigemIoResult::kOk;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (!backend_ || !backend_->IsOpen()) {
        return true;
      }

      const VigemUnplugTarget unplug = MakeUnplugTarget(serial_to_unplug);
      uint32_t returned = 0;
      rc = backend_->SyncIoctl(
          kIoctlVigemUnplugTarget, &unplug, unplug.size, nullptr, 0, &returned,
          options_.control_timeout_ms);
      saw_disconnected = (rc == VigemIoResult::kDisconnected);
    }
    if (saw_disconnected) {
      ResetDisconnectedBus();
      return true;
    }
    return rc == VigemIoResult::kOk;
  }

  void UnplugAll() {
    for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
      Unplug(slot);
    }
  }

  bool SubmitReport(uint8_t slot, const XusbReport& report) {
    if (slot >= kMaxGamepadSlots) {
      return false;
    }

    bool saw_disconnected = false;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (!connected_ || !backend_ || !backend_->IsOpen()) {
        return false;
      }
      const auto& state = slots_[slot];
      if (!state.plugged || state.serial_no == 0) {
        return false;
      }

      const XusbSubmitReport req = MakeSubmitReport(state.serial_no, report);
      uint32_t returned = 0;
      const VigemIoResult rc = backend_->SyncIoctl(
          kIoctlXusbSubmitReport, &req, req.size, nullptr, 0, &returned,
          options_.report_timeout_ms);
      if (rc == VigemIoResult::kOk) {
        return true;
      }
      saw_disconnected = (rc == VigemIoResult::kDisconnected);
    }

    if (saw_disconnected) {
      ResetDisconnectedBus();
    }
    return false;
  }

  bool IsSlotPlugged(uint8_t slot) const {
    if (slot >= kMaxGamepadSlots) {
      return false;
    }
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return slots_[slot].plugged;
  }

  uint32_t SlotSerial(uint8_t slot) const {
    if (slot >= kMaxGamepadSlots) {
      return 0;
    }
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return slots_[slot].serial_no;
  }

  uint8_t ActiveSlotMask() const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    uint8_t mask = 0;
    for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
      if (slots_[slot].plugged) {
        mask = static_cast<uint8_t>(mask | (1u << slot));
      }
    }
    return mask;
  }

 private:
  struct SlotState {
    bool plugged = false;
    uint32_t serial_no = 0;
    std::atomic<bool> stop_notification{false};
    std::thread notification_thread;
  };

  VigemOpenStatus ConnectLocked() {
    if (!backend_) {
      return VigemOpenStatus::kDriverMissing;
    }
    if (connected_ && backend_->IsOpen()) {
      return VigemOpenStatus::kOk;
    }
    const VigemOpenStatus open_status = backend_->Open();
    if (open_status != VigemOpenStatus::kOk) {
      connected_ = false;
      return open_status;
    }
    const VigemCheckVersion version = MakeCheckVersion(kVigemCommonVersion);
    uint32_t returned = 0;
    const VigemIoResult check_rc = backend_->SyncIoctl(
        kIoctlVigemCheckVersion, &version, version.size, nullptr, 0, &returned,
        options_.control_timeout_ms);
    if (check_rc != VigemIoResult::kOk) {
      backend_->Close();
      connected_ = false;
      return VigemOpenStatus::kVersionMismatch;
    }
    connected_ = true;
    return VigemOpenStatus::kOk;
  }

  bool IsSerialInUseLocked(uint32_t serial_no) const {
    for (const auto& slot : slots_) {
      if (slot.plugged && slot.serial_no == serial_no) {
        return true;
      }
    }
    return false;
  }

  void NotificationLoop(uint8_t slot, uint32_t serial_no) {
    uint32_t consecutive_errors = 0;
    constexpr uint32_t kMaxConsecutiveErrors = 8u;
    constexpr uint32_t kMinNotificationBytes =
        static_cast<uint32_t>(offsetof(XusbRequestNotification, led_number) +
                              sizeof(uint8_t));

    while (!slots_[slot].stop_notification.load(std::memory_order_acquire)) {
      XusbRequestNotification req = MakeRequestNotification(serial_no);
      uint32_t returned = 0;

      const VigemIoResult rc = backend_->WaitNotification(
          slot, kIoctlXusbRequestNotification, &req, req.size, &req, req.size,
          &returned);

      if (slots_[slot].stop_notification.load(std::memory_order_acquire)) {
        break;
      }

      if (rc == VigemIoResult::kOk) {
        consecutive_errors = 0;
        if (returned >= kMinNotificationBytes) {
          RumbleCallback callback_copy;
          {
            std::lock_guard<std::mutex> cb_lock(callback_mutex_);
            callback_copy = rumble_callback_;
          }
          if (callback_copy) {
            callback_copy(XusbRumbleEvent{
                slot,
                req.large_motor,
                req.small_motor,
                req.led_number,
            });
          }
        }
        continue;
      }

      if (rc == VigemIoResult::kDisconnected) {
        HandleDisconnectedFromNotificationThread();
        break;
      }

      if (rc == VigemIoResult::kCancelled ||
          rc == VigemIoResult::kInvalidParameter) {
        break;
      }

      ++consecutive_errors;
      if (consecutive_errors >= kMaxConsecutiveErrors) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  void JoinRetiredThreads() {
    std::vector<std::thread> to_join;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      const auto self_id = std::this_thread::get_id();
      auto it = retired_threads_.begin();
      while (it != retired_threads_.end()) {
        if (!it->joinable()) {
          it = retired_threads_.erase(it);
        } else if (it->get_id() != self_id) {
          to_join.push_back(std::move(*it));
          it = retired_threads_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto& t : to_join) {
      if (t.joinable()) {
        t.join();
      }
    }
  }

  // Called by external threads (SubmitReport/PlugIn/Unplug) when the ViGEmBus
  // device handle becomes disconnected (e.g. driver reset/sleep). Stops and
  // joins notification threads outside lifecycle_mutex_ before closing the dead
  // handle so Probe() and subsequent PlugIn() reconnect cleanly.
  void ResetDisconnectedBus() {
    std::vector<std::thread> threads_to_join;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      connected_ = false;
      for (auto& state : slots_) {
        state.plugged = false;
        state.serial_no = 0;
        state.stop_notification.store(true, std::memory_order_release);
        if (state.notification_thread.joinable()) {
          threads_to_join.push_back(std::move(state.notification_thread));
        }
      }
      for (auto& retired : retired_threads_) {
        if (retired.joinable()) {
          threads_to_join.push_back(std::move(retired));
        }
      }
      retired_threads_.clear();
      if (backend_) {
        backend_->CancelAllNotifications();
      }
    }

    const auto self_id = std::this_thread::get_id();
    for (auto& t : threads_to_join) {
      if (t.joinable() && t.get_id() != self_id) {
        t.join();
      }
    }

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!connected_ && backend_) {
      backend_->CancelAllNotifications();
      backend_->Close();
    }
  }

  // Called inside NotificationLoop when WaitNotification observes
  // kDisconnected. Clears connected_ and closes the dead handle immediately
  // without self-joining; external calls or Disconnect() join retired_threads_.
  void HandleDisconnectedFromNotificationThread() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    connected_ = false;
    for (auto& state : slots_) {
      state.plugged = false;
      state.serial_no = 0;
      state.stop_notification.store(true, std::memory_order_release);
      if (state.notification_thread.joinable()) {
        retired_threads_.push_back(std::move(state.notification_thread));
      }
    }
    if (backend_) {
      backend_->CancelAllNotifications();
      backend_->Close();
    }
  }

  std::unique_ptr<VigemIoBackend> backend_;
  Options options_{};
  mutable std::mutex lifecycle_mutex_;
  bool connected_ = false;
  std::array<SlotState, kMaxGamepadSlots> slots_{};
  std::vector<std::thread> retired_threads_;
  std::mutex callback_mutex_;
  RumbleCallback rumble_callback_;
};

}  // namespace vigem
}  // namespace crossdesk

#endif  // CROSSDESK_WINDOWS_VIGEM_GAMEPAD_DRIVER_H_
