#include "raw_mouse_mac.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "rd_log.h"

namespace crossdesk {

namespace {

using IOHIDManagerRef = void*;
using IOHIDValueRef = void*;
using IOHIDElementRef = void*;
using IOReturn = int32_t;
using IOOptionBits = uint32_t;
using IOHIDRequestType = uint32_t;
using IOHIDAccessType = uint32_t;
using IOHIDValueCallback = void (*)(void* context, IOReturn result,
                                    void* sender, IOHIDValueRef value);

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOOptionBits kIOHIDOptionsTypeNone = 0;
constexpr IOHIDRequestType kIOHIDRequestTypeListenEvent = 1;
constexpr IOHIDAccessType kIOHIDAccessTypeGranted = 0;

constexpr uint32_t kHIDPage_GenericDesktop = 0x01;
constexpr uint32_t kHIDUsage_GD_Mouse = 0x02;
constexpr uint32_t kHIDUsage_GD_X = 0x30;
constexpr uint32_t kHIDUsage_GD_Y = 0x31;

constexpr uint32_t kIOHIDElementTypeInput_Misc = 1;
constexpr uint32_t kIOHIDElementTypeInput_Axis = 3;

constexpr int64_t kRawMouseActiveWindowMs = 250;
constexpr int64_t kMaxSingleReportDelta = 4096;

int64_t MonotonicNowMs() {
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
  return std::max<int64_t>(1, ms);
}

struct IOKitHidApi {
  using CheckAccessFn = IOHIDAccessType (*)(IOHIDRequestType);
  using ManagerCreateFn = IOHIDManagerRef (*)(CFAllocatorRef, IOOptionBits);
  using ManagerSetDeviceMatchingFn = void (*)(IOHIDManagerRef, CFDictionaryRef);
  using ManagerRegisterInputValueCallbackFn =
      void (*)(IOHIDManagerRef, IOHIDValueCallback, void*);
  using ManagerScheduleWithRunLoopFn =
      void (*)(IOHIDManagerRef, CFRunLoopRef, CFStringRef);
  using ManagerUnscheduleFromRunLoopFn =
      void (*)(IOHIDManagerRef, CFRunLoopRef, CFStringRef);
  using ManagerOpenFn = IOReturn (*)(IOHIDManagerRef, IOOptionBits);
  using ManagerCloseFn = IOReturn (*)(IOHIDManagerRef, IOOptionBits);
  using ValueGetElementFn = IOHIDElementRef (*)(IOHIDValueRef);
  using ValueGetIntegerValueFn = CFIndex (*)(IOHIDValueRef);
  using ElementGetUsagePageFn = uint32_t (*)(IOHIDElementRef);
  using ElementGetUsageFn = uint32_t (*)(IOHIDElementRef);
  using ElementGetTypeFn = uint32_t (*)(IOHIDElementRef);
  using ElementIsRelativeFn = Boolean (*)(IOHIDElementRef);

  CheckAccessFn check_access = nullptr;
  ManagerCreateFn manager_create = nullptr;
  ManagerSetDeviceMatchingFn manager_set_device_matching = nullptr;
  ManagerRegisterInputValueCallbackFn manager_register_input_value_callback =
      nullptr;
  ManagerScheduleWithRunLoopFn manager_schedule_with_run_loop = nullptr;
  ManagerUnscheduleFromRunLoopFn manager_unschedule_from_run_loop = nullptr;
  ManagerOpenFn manager_open = nullptr;
  ManagerCloseFn manager_close = nullptr;
  ValueGetElementFn value_get_element = nullptr;
  ValueGetIntegerValueFn value_get_integer_value = nullptr;
  ElementGetUsagePageFn element_get_usage_page = nullptr;
  ElementGetUsageFn element_get_usage = nullptr;
  ElementGetTypeFn element_get_type = nullptr;
  ElementIsRelativeFn element_is_relative = nullptr;
  bool loaded = false;

  static const IOKitHidApi& Get() {
    static const IOKitHidApi api = Load();
    return api;
  }

 private:
  template <typename Fn>
  static bool Resolve(void* handle, const char* symbol, Fn& out) {
    out = reinterpret_cast<Fn>(dlsym(handle, symbol));
    return out != nullptr;
  }

  static IOKitHidApi Load() {
    IOKitHidApi api{};
    void* handle = dlopen(
        "/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!handle) {
      return api;
    }
    api.loaded =
        Resolve(handle, "IOHIDCheckAccess", api.check_access) &&
        Resolve(handle, "IOHIDManagerCreate", api.manager_create) &&
        Resolve(handle, "IOHIDManagerSetDeviceMatching",
                api.manager_set_device_matching) &&
        Resolve(handle, "IOHIDManagerRegisterInputValueCallback",
                api.manager_register_input_value_callback) &&
        Resolve(handle, "IOHIDManagerScheduleWithRunLoop",
                api.manager_schedule_with_run_loop) &&
        Resolve(handle, "IOHIDManagerUnscheduleFromRunLoop",
                api.manager_unschedule_from_run_loop) &&
        Resolve(handle, "IOHIDManagerOpen", api.manager_open) &&
        Resolve(handle, "IOHIDManagerClose", api.manager_close) &&
        Resolve(handle, "IOHIDValueGetElement", api.value_get_element) &&
        Resolve(handle, "IOHIDValueGetIntegerValue",
                api.value_get_integer_value) &&
        Resolve(handle, "IOHIDElementGetUsagePage",
                api.element_get_usage_page) &&
        Resolve(handle, "IOHIDElementGetUsage", api.element_get_usage) &&
        Resolve(handle, "IOHIDElementGetType", api.element_get_type) &&
        Resolve(handle, "IOHIDElementIsRelative", api.element_is_relative);
    return api;
  }
};

}  // namespace

struct MacRawMouseCapture::Impl {
  std::mutex mutex;
  std::condition_variable cv;
  std::thread worker;
  CFRunLoopRef run_loop = nullptr;
  bool initialized = false;
  bool open_succeeded = false;
  std::atomic<bool> active{false};
  std::atomic<bool> stop_requested{false};
  std::atomic<int64_t> delta_x{0};
  std::atomic<int64_t> delta_y{0};
  std::atomic<int64_t> last_event_ms{0};

  static void OnInputValue(void* context, IOReturn result, void* /*sender*/,
                           IOHIDValueRef value) {
    if (!context || result != kIOReturnSuccess || !value) {
      return;
    }
    auto* self = static_cast<Impl*>(context);
    if (self->stop_requested.load(std::memory_order_relaxed)) {
      return;
    }

    const auto& api = IOKitHidApi::Get();
    IOHIDElementRef element = api.value_get_element(value);
    if (!element) {
      return;
    }
    if (api.element_get_usage_page(element) != kHIDPage_GenericDesktop) {
      return;
    }
    const uint32_t usage = api.element_get_usage(element);
    if (usage != kHIDUsage_GD_X && usage != kHIDUsage_GD_Y) {
      return;
    }
    const uint32_t type = api.element_get_type(element);
    if (type != kIOHIDElementTypeInput_Misc &&
        type != kIOHIDElementTypeInput_Axis) {
      return;
    }
    // Skip absolute-coordinate digitizers/tablets/touchscreens.
    if (!api.element_is_relative(element)) {
      return;
    }

    const int64_t raw_delta =
        static_cast<int64_t>(api.value_get_integer_value(value));
    if (raw_delta == 0) {
      return;
    }
    const int64_t clamped = std::clamp<int64_t>(
        raw_delta, -kMaxSingleReportDelta, kMaxSingleReportDelta);
    if (usage == kHIDUsage_GD_X) {
      self->delta_x.fetch_add(clamped, std::memory_order_relaxed);
    } else {
      self->delta_y.fetch_add(clamped, std::memory_order_relaxed);
    }
    self->last_event_ms.store(MonotonicNowMs(), std::memory_order_release);
  }

  void RunWorker() {
    const auto& api = IOKitHidApi::Get();
    IOHIDManagerRef manager =
        api.manager_create(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!manager) {
      {
        std::lock_guard lock(mutex);
        open_succeeded = false;
        initialized = true;
      }
      cv.notify_all();
      return;
    }

    const int32_t usage_page = static_cast<int32_t>(kHIDPage_GenericDesktop);
    const int32_t usage = static_cast<int32_t>(kHIDUsage_GD_Mouse);
    CFNumberRef page_num =
        CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &usage_page);
    CFNumberRef usage_num =
        CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &usage);
    CFDictionaryRef matching = nullptr;
    if (page_num && usage_num) {
      const void* keys[2] = {CFSTR("DeviceUsagePage"), CFSTR("DeviceUsage")};
      const void* values[2] = {page_num, usage_num};
      matching = CFDictionaryCreate(
          kCFAllocatorDefault, keys, values, 2,
          &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    if (page_num) CFRelease(page_num);
    if (usage_num) CFRelease(usage_num);
    if (!matching) {
      CFRelease(manager);
      {
        std::lock_guard lock(mutex);
        open_succeeded = false;
        initialized = true;
      }
      cv.notify_all();
      return;
    }

    api.manager_set_device_matching(manager, matching);
    CFRelease(matching);

    api.manager_register_input_value_callback(manager, &OnInputValue, this);

    CFRunLoopRef rl = CFRunLoopGetCurrent();
    api.manager_schedule_with_run_loop(manager, rl, kCFRunLoopDefaultMode);

    const IOReturn open_ret = api.manager_open(manager, kIOHIDOptionsTypeNone);
    if (open_ret != kIOReturnSuccess) {
      api.manager_register_input_value_callback(manager, nullptr, nullptr);
      api.manager_unschedule_from_run_loop(manager, rl, kCFRunLoopDefaultMode);
      CFRelease(manager);
      LOG_WARN("macOS raw HID mouse open failed: status={}", open_ret);
      {
        std::lock_guard lock(mutex);
        open_succeeded = false;
        initialized = true;
      }
      cv.notify_all();
      return;
    }

    {
      std::lock_guard lock(mutex);
      CFRetain(rl);
      run_loop = rl;
      open_succeeded = true;
      initialized = true;
      active.store(true, std::memory_order_release);
    }
    cv.notify_all();

    while (!stop_requested.load(std::memory_order_acquire)) {
      const CFRunLoopRunResult run_result =
          CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
      if (run_result == kCFRunLoopRunFinished &&
          !stop_requested.load(std::memory_order_acquire)) {
        std::unique_lock lock(mutex);
        cv.wait_for(lock, std::chrono::milliseconds(50), [&] {
          return stop_requested.load(std::memory_order_acquire);
        });
      }
    }

    {
      std::lock_guard lock(mutex);
      if (run_loop) {
        CFRelease(run_loop);
        run_loop = nullptr;
      }
    }

    api.manager_register_input_value_callback(manager, nullptr, nullptr);
    api.manager_unschedule_from_run_loop(manager, rl, kCFRunLoopDefaultMode);
    api.manager_close(manager, kIOHIDOptionsTypeNone);
    CFRelease(manager);
  }
};

MacRawMouseCapture::MacRawMouseCapture() : impl_(std::make_unique<Impl>()) {}

MacRawMouseCapture::~MacRawMouseCapture() { Stop(); }

bool MacRawMouseCapture::Start() {
  if (!impl_) {
    return false;
  }
  if (impl_->active.load(std::memory_order_acquire)) {
    impl_->delta_x.store(0, std::memory_order_relaxed);
    impl_->delta_y.store(0, std::memory_order_relaxed);
    impl_->last_event_ms.store(0, std::memory_order_release);
    return true;
  }

  Stop();

  const auto& api = IOKitHidApi::Get();
  if (!api.loaded) {
    return false;
  }
  // Never trigger a TCC prompt; only open IOHIDManager when Input Monitoring
  // has already been granted.
  if (api.check_access(kIOHIDRequestTypeListenEvent) !=
      kIOHIDAccessTypeGranted) {
    return false;
  }

  impl_->delta_x.store(0, std::memory_order_relaxed);
  impl_->delta_y.store(0, std::memory_order_relaxed);
  impl_->last_event_ms.store(0, std::memory_order_release);
  impl_->stop_requested.store(false, std::memory_order_release);
  impl_->initialized = false;
  impl_->open_succeeded = false;

  impl_->worker = std::thread([this] { impl_->RunWorker(); });

  bool started = false;
  {
    std::unique_lock lock(impl_->mutex);
    impl_->cv.wait(lock, [this] { return impl_->initialized; });
    started = impl_->open_succeeded;
  }
  if (!started) {
    Stop();
    return false;
  }
  return true;
}

void MacRawMouseCapture::Stop() {
  if (!impl_) {
    return;
  }
  impl_->active.store(false, std::memory_order_release);
  CFRunLoopRef rl = nullptr;
  {
    std::lock_guard lock(impl_->mutex);
    impl_->stop_requested.store(true, std::memory_order_release);
    if (impl_->run_loop) {
      rl = impl_->run_loop;
      CFRetain(rl);
    }
  }
  impl_->cv.notify_all();
  if (rl) {
    CFRunLoopStop(rl);
    CFRunLoopWakeUp(rl);
    CFRelease(rl);
  }
  if (impl_->worker.joinable()) {
    impl_->worker.join();
  }
  impl_->delta_x.store(0, std::memory_order_relaxed);
  impl_->delta_y.store(0, std::memory_order_relaxed);
  impl_->last_event_ms.store(0, std::memory_order_release);
  impl_->initialized = false;
  impl_->open_succeeded = false;
}

bool MacRawMouseCapture::TakeDelta(double& dx, double& dy) {
  dx = 0.0;
  dy = 0.0;
  if (!impl_ || !impl_->active.load(std::memory_order_acquire)) {
    return false;
  }
  const int64_t last_ms =
      impl_->last_event_ms.load(std::memory_order_acquire);
  if (last_ms <= 0) {
    return false;
  }
  const int64_t now_ms = MonotonicNowMs();
  if (now_ms < last_ms || now_ms - last_ms > kRawMouseActiveWindowMs) {
    impl_->delta_x.store(0, std::memory_order_relaxed);
    impl_->delta_y.store(0, std::memory_order_relaxed);
    return false;
  }
  const int64_t x = impl_->delta_x.exchange(0, std::memory_order_acq_rel);
  const int64_t y = impl_->delta_y.exchange(0, std::memory_order_acq_rel);
  dx = static_cast<double>(x);
  dy = static_cast<double>(y);
  return true;
}

}  // namespace crossdesk
