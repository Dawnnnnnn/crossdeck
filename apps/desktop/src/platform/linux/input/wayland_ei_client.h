#ifndef _CROSSDESK_WAYLAND_EI_CLIENT_H_
#define _CROSSDESK_WAYLAND_EI_CLIENT_H_

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace crossdesk {

// Minimal C ABI declarations matching upstream libei 1.x (<libei.h>), enabling
// runtime dlopen("libei.so.1") with zero compile-time libei-dev dependency.
struct ei;
struct ei_seat;
struct ei_device;
struct ei_event;
struct ei_region;
struct ei_touch;

enum EiDeviceCapability : uint32_t {
  kEiCapPointer = 1u << 0,
  kEiCapPointerAbsolute = 1u << 1,
  kEiCapKeyboard = 1u << 2,
  kEiCapTouch = 1u << 3,
  kEiCapScroll = 1u << 4,
  kEiCapButton = 1u << 5,
};

enum EiEventType : int {
  kEiEventConnect = 1,
  kEiEventDisconnect = 2,
  kEiEventSeatAdded = 3,
  kEiEventSeatRemoved = 4,
  kEiEventDeviceAdded = 5,
  kEiEventDeviceRemoved = 6,
  kEiEventDevicePaused = 7,
  kEiEventDeviceResumed = 8,
  kEiEventKeyboardModifiers = 9,
};

struct LibEiApi {
  void* library = nullptr;
  bool available = false;

  ei* (*ei_new_sender)(void* user_data) = nullptr;
  ei* (*ei_unref)(ei* ctx) = nullptr;
  void (*ei_configure_name)(ei* ctx, const char* name) = nullptr;
  int (*ei_setup_backend_fd)(ei* ctx, int fd) = nullptr;
  int (*ei_get_fd)(ei* ctx) = nullptr;
  void (*ei_dispatch)(ei* ctx) = nullptr;
  ei_event* (*ei_get_event)(ei* ctx) = nullptr;
  uint64_t (*ei_now)(ei* ctx) = nullptr;

  ei_event* (*ei_event_unref)(ei_event* event) = nullptr;
  int (*ei_event_get_type)(ei_event* event) = nullptr;
  ei_seat* (*ei_event_get_seat)(ei_event* event) = nullptr;
  ei_device* (*ei_event_get_device)(ei_event* event) = nullptr;

  ei_seat* (*ei_seat_ref)(ei_seat* seat) = nullptr;
  ei_seat* (*ei_seat_unref)(ei_seat* seat) = nullptr;
  bool (*ei_seat_has_capability)(ei_seat* seat, uint32_t cap) = nullptr;
  void (*ei_seat_bind_capabilities)(ei_seat* seat, ...) = nullptr;

  ei_device* (*ei_device_ref)(ei_device* device) = nullptr;
  ei_device* (*ei_device_unref)(ei_device* device) = nullptr;
  bool (*ei_device_has_capability)(ei_device* device, uint32_t cap) = nullptr;
  ei_region* (*ei_device_get_region)(ei_device* device, size_t index) = nullptr;
  void (*ei_device_start_emulating)(ei_device* device,
                                    uint32_t sequence) = nullptr;
  void (*ei_device_stop_emulating)(ei_device* device) = nullptr;
  void (*ei_device_frame)(ei_device* device, uint64_t time) = nullptr;

  void (*ei_device_pointer_motion)(ei_device* device, double x,
                                   double y) = nullptr;
  void (*ei_device_pointer_motion_absolute)(ei_device* device, double x,
                                            double y) = nullptr;
  void (*ei_device_button_button)(ei_device* device, uint32_t button,
                                  bool is_press) = nullptr;
  void (*ei_device_scroll_discrete)(ei_device* device, int32_t x,
                                    int32_t y) = nullptr;
  void (*ei_device_scroll_delta)(ei_device* device, double x,
                                 double y) = nullptr;
  void (*ei_device_keyboard_key)(ei_device* device, uint32_t keycode,
                                 bool is_press) = nullptr;

  // Optional touch symbols (libei >= 1.0; ei_touch_cancel >= 1.4).
  ei_touch* (*ei_device_touch_new)(ei_device* device) = nullptr;
  void (*ei_touch_down)(ei_touch* touch, double x, double y) = nullptr;
  void (*ei_touch_motion)(ei_touch* touch, double x, double y) = nullptr;
  void (*ei_touch_up)(ei_touch* touch) = nullptr;
  void (*ei_touch_cancel)(ei_touch* touch) = nullptr;
  ei_touch* (*ei_touch_unref)(ei_touch* touch) = nullptr;

  // Optional region accessors (present in libei >= 1.0 / mapping_id >= 1.1).
  uint32_t (*ei_region_get_x)(ei_region* region) = nullptr;
  uint32_t (*ei_region_get_y)(ei_region* region) = nullptr;
  uint32_t (*ei_region_get_width)(ei_region* region) = nullptr;
  uint32_t (*ei_region_get_height)(ei_region* region) = nullptr;
  double (*ei_region_get_physical_scale)(ei_region* region) = nullptr;
  const char* (*ei_region_get_mapping_id)(ei_region* region) = nullptr;
};

struct WaylandEiRegion {
  uint32_t x = 0;
  uint32_t y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  double physical_scale = 1.0;
  std::string mapping_id;
};

// libei discrete scroll uses v120 units (120 per wheel detent).
inline int32_t ScaleWheelStepsToEiV120(int32_t steps) noexcept {
  constexpr int64_t kDetent = 120;
  const int64_t scaled = static_cast<int64_t>(steps) * kDetent;
  if (scaled > static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
    return std::numeric_limits<int32_t>::max();
  }
  if (scaled < static_cast<int64_t>(std::numeric_limits<int32_t>::min())) {
    return std::numeric_limits<int32_t>::min();
  }
  return static_cast<int32_t>(scaled);
}

inline bool MapNormalizedToEiRegion(double norm_x, double norm_y,
                                    const WaylandEiRegion& region,
                                    double* out_x, double* out_y) noexcept {
  if (!out_x || !out_y || region.width == 0u || region.height == 0u ||
      !std::isfinite(norm_x) || !std::isfinite(norm_y)) {
    return false;
  }
  const double cx = std::clamp(norm_x, 0.0, 1.0);
  const double cy = std::clamp(norm_y, 0.0, 1.0);
  // libei region coordinates lie in [x, x + width) x [y, y + height).
  const double max_dx =
      region.width > 1u ? static_cast<double>(region.width) - 1.0 : 0.0;
  const double max_dy =
      region.height > 1u ? static_cast<double>(region.height) - 1.0 : 0.0;
  *out_x = static_cast<double>(region.x) + cx * max_dx;
  *out_y = static_cast<double>(region.y) + cy * max_dy;
  return true;
}

namespace detail {

template <typename Fn>
inline bool LoadLibEiSymbol(void* library, Fn* out, const char* name) {
  *out = reinterpret_cast<Fn>(dlsym(library, name));
  return *out != nullptr;
}

inline bool LoadLibEiLibrary(const char* const* library_names,
                             size_t library_count, LibEiApi* api) {
  if (!api) return false;
  *api = LibEiApi{};

  for (size_t i = 0; i < library_count; ++i) {
    if (!library_names[i] || library_names[i][0] == '\0') continue;
    api->library = dlopen(library_names[i], RTLD_LAZY | RTLD_LOCAL);
    if (api->library) break;
  }
  if (!api->library) {
    return false;
  }

  const bool required_ok =
      LoadLibEiSymbol(api->library, &api->ei_new_sender, "ei_new_sender") &&
      LoadLibEiSymbol(api->library, &api->ei_unref, "ei_unref") &&
      LoadLibEiSymbol(api->library, &api->ei_setup_backend_fd,
                      "ei_setup_backend_fd") &&
      LoadLibEiSymbol(api->library, &api->ei_get_fd, "ei_get_fd") &&
      LoadLibEiSymbol(api->library, &api->ei_dispatch, "ei_dispatch") &&
      LoadLibEiSymbol(api->library, &api->ei_get_event, "ei_get_event") &&
      LoadLibEiSymbol(api->library, &api->ei_event_unref, "ei_event_unref") &&
      LoadLibEiSymbol(api->library, &api->ei_event_get_type,
                      "ei_event_get_type") &&
      LoadLibEiSymbol(api->library, &api->ei_event_get_seat,
                      "ei_event_get_seat") &&
      LoadLibEiSymbol(api->library, &api->ei_event_get_device,
                      "ei_event_get_device") &&
      LoadLibEiSymbol(api->library, &api->ei_seat_ref, "ei_seat_ref") &&
      LoadLibEiSymbol(api->library, &api->ei_seat_unref, "ei_seat_unref") &&
      LoadLibEiSymbol(api->library, &api->ei_seat_has_capability,
                      "ei_seat_has_capability") &&
      LoadLibEiSymbol(api->library, &api->ei_seat_bind_capabilities,
                      "ei_seat_bind_capabilities") &&
      LoadLibEiSymbol(api->library, &api->ei_device_ref, "ei_device_ref") &&
      LoadLibEiSymbol(api->library, &api->ei_device_unref, "ei_device_unref") &&
      LoadLibEiSymbol(api->library, &api->ei_device_has_capability,
                      "ei_device_has_capability") &&
      LoadLibEiSymbol(api->library, &api->ei_device_start_emulating,
                      "ei_device_start_emulating") &&
      LoadLibEiSymbol(api->library, &api->ei_device_stop_emulating,
                      "ei_device_stop_emulating") &&
      LoadLibEiSymbol(api->library, &api->ei_device_frame, "ei_device_frame") &&
      LoadLibEiSymbol(api->library, &api->ei_device_pointer_motion,
                      "ei_device_pointer_motion") &&
      LoadLibEiSymbol(api->library, &api->ei_device_pointer_motion_absolute,
                      "ei_device_pointer_motion_absolute") &&
      LoadLibEiSymbol(api->library, &api->ei_device_button_button,
                      "ei_device_button_button") &&
      LoadLibEiSymbol(api->library, &api->ei_device_scroll_discrete,
                      "ei_device_scroll_discrete") &&
      LoadLibEiSymbol(api->library, &api->ei_device_keyboard_key,
                      "ei_device_keyboard_key");

  if (!required_ok) {
    dlclose(api->library);
    *api = LibEiApi{};
    return false;
  }

  // Optional symbols.
  LoadLibEiSymbol(api->library, &api->ei_configure_name, "ei_configure_name");
  LoadLibEiSymbol(api->library, &api->ei_now, "ei_now");
  LoadLibEiSymbol(api->library, &api->ei_device_get_region,
                  "ei_device_get_region");
  LoadLibEiSymbol(api->library, &api->ei_device_scroll_delta,
                  "ei_device_scroll_delta");
  LoadLibEiSymbol(api->library, &api->ei_device_touch_new,
                  "ei_device_touch_new");
  LoadLibEiSymbol(api->library, &api->ei_touch_down, "ei_touch_down");
  LoadLibEiSymbol(api->library, &api->ei_touch_motion, "ei_touch_motion");
  LoadLibEiSymbol(api->library, &api->ei_touch_up, "ei_touch_up");
  LoadLibEiSymbol(api->library, &api->ei_touch_cancel, "ei_touch_cancel");
  LoadLibEiSymbol(api->library, &api->ei_touch_unref, "ei_touch_unref");
  LoadLibEiSymbol(api->library, &api->ei_region_get_x, "ei_region_get_x");
  LoadLibEiSymbol(api->library, &api->ei_region_get_y, "ei_region_get_y");
  LoadLibEiSymbol(api->library, &api->ei_region_get_width,
                  "ei_region_get_width");
  LoadLibEiSymbol(api->library, &api->ei_region_get_height,
                  "ei_region_get_height");
  LoadLibEiSymbol(api->library, &api->ei_region_get_physical_scale,
                  "ei_region_get_physical_scale");
  LoadLibEiSymbol(api->library, &api->ei_region_get_mapping_id,
                  "ei_region_get_mapping_id");

  api->available = true;
  return true;
}

inline const LibEiApi* GetDefaultLibEiApi() {
  static LibEiApi api;
  static std::once_flag once;
  std::call_once(once, []() {
    const char* disabled = std::getenv("CROSSDESK_DISABLE_LIBEI");
    if (disabled && disabled[0] != '\0' && std::strcmp(disabled, "0") != 0) {
      return;
    }
    static constexpr const char* kCandidates[] = {"libei.so.1", "libei.so"};
    LoadLibEiLibrary(kCandidates, 2, &api);
  });
  return api.available ? &api : nullptr;
}

}  // namespace detail

class WaylandEiClient {
 public:
  WaylandEiClient() : api_(detail::GetDefaultLibEiApi()) {}
  explicit WaylandEiClient(const LibEiApi* api)
      : api_(api && api->available ? api : nullptr) {}

  WaylandEiClient(const WaylandEiClient&) = delete;
  WaylandEiClient& operator=(const WaylandEiClient&) = delete;

  ~WaylandEiClient() { Disconnect(); }

  // Wayland EIS disables D-Bus NotifyKeyboardKeysym on the same portal session
  // per xdg-desktop-portal spec, which would drop CJK/Unicode keysym text input
  // on GNOME/KDE unless Unicode hex input is enabled. Keep EIS explicit opt-in
  // via CROSSDESK_ENABLE_LIBEI=1 (while honoring CROSSDESK_DISABLE_LIBEI).
  static bool IsOptInEnabled() {
    const char* disabled = std::getenv("CROSSDESK_DISABLE_LIBEI");
    if (disabled && disabled[0] != '\0' && std::strcmp(disabled, "0") != 0) {
      return false;
    }
    const char* enabled = std::getenv("CROSSDESK_ENABLE_LIBEI");
    return enabled && enabled[0] != '\0' && std::strcmp(enabled, "0") != 0;
  }

  static bool IsRuntimeAvailable() {
    return detail::GetDefaultLibEiApi() != nullptr;
  }

  static bool TryLoadCustomLibrary(const char* library_name, LibEiApi* out) {
    const char* candidates[] = {library_name};
    return detail::LoadLibEiLibrary(candidates, 1, out);
  }

  // Connects to an EIS fd returned by RemoteDesktop.ConnectToEIS.
  // Takes ownership of `eis_fd` (closes it if setup fails before libei takes
  // ownership, or lets libei close it on ei_unref once setup succeeds).
  bool ConnectFd(int eis_fd, uint32_t requested_caps,
                 int handshake_timeout_ms = 500) {
    if (eis_fd < 0) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    DisconnectLocked();
    if (!api_) {
      close(eis_fd);
      return false;
    }

    requested_caps_ = requested_caps;
    ctx_ = api_->ei_new_sender(nullptr);
    if (!ctx_) {
      close(eis_fd);
      return false;
    }

    if (api_->ei_configure_name) {
      api_->ei_configure_name(ctx_, "CrossDeck");
    }

    // Ensure the EIS socket never blocks inside ei_setup_backend_fd or
    // ei_dispatch and cannot leak across exec().
    const int fd_flags = fcntl(eis_fd, F_GETFD);
    if (fd_flags >= 0) {
      (void)fcntl(eis_fd, F_SETFD, fd_flags | FD_CLOEXEC);
    }
    const int fl_flags = fcntl(eis_fd, F_GETFL);
    if (fl_flags >= 0) {
      (void)fcntl(eis_fd, F_SETFL, fl_flags | O_NONBLOCK);
    }

    if (api_->ei_setup_backend_fd(ctx_, eis_fd) < 0) {
      // Only close eis_fd explicitly if libei did not attach it to ctx_;
      // otherwise ei_unref() inside DisconnectLocked() owns closing it.
      const int owned_fd = api_->ei_get_fd ? api_->ei_get_fd(ctx_) : -1;
      DisconnectLocked();
      if (fd_flags >= 0 && owned_fd != eis_fd) {
        close(eis_fd);
      }
      return false;
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(
                              std::max(0, handshake_timeout_ms));
    for (;;) {
      api_->ei_dispatch(ctx_);
      ProcessEventsLocked();
      if (disconnected_) {
        DisconnectLocked();
        return false;
      }
      if (connected_ && HasAnyReadyDeviceLocked()) {
        return true;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        break;
      }
      const int fd = api_->ei_get_fd ? api_->ei_get_fd(ctx_) : -1;
      if (fd < 0) {
        // Injectable mock backend without a pollable fd: one more dispatch
        // round is enough to drain queued synthetic events.
        break;
      }
      const int remaining_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      pollfd pfd{fd, POLLIN, 0};
      const int pr = poll(&pfd, 1, std::min(std::max(remaining_ms, 1), 50));
      if (pr < 0 && errno != EINTR) {
        break;
      }
      if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        api_->ei_dispatch(ctx_);
        ProcessEventsLocked();
        if (disconnected_) {
          DisconnectLocked();
          return false;
        }
        break;
      }
    }

    // Even if devices arrive asynchronously shortly after Connect, keep the
    // context alive as long as EIS accepted the handshake (EI_EVENT_CONNECT).
    if (!connected_) {
      DisconnectLocked();
      return false;
    }
    return true;
  }

  void Disconnect() {
    std::lock_guard<std::mutex> lock(mutex_);
    DisconnectLocked();
  }

  bool IsConnected() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ctx_ || !api_) return false;
    PumpLocked();
    return connected_ && !disconnected_;
  }

  bool HasRelativePointer() {
    std::lock_guard<std::mutex> lock(mutex_);
    PumpLocked();
    return FindDeviceLocked(kEiCapPointer) != nullptr;
  }

  bool HasAbsolutePointer() {
    std::lock_guard<std::mutex> lock(mutex_);
    PumpLocked();
    return FindDeviceLocked(kEiCapPointerAbsolute) != nullptr;
  }

  bool HasButton() {
    std::lock_guard<std::mutex> lock(mutex_);
    PumpLocked();
    return FindDeviceLocked(kEiCapButton) != nullptr;
  }

  bool HasScroll() {
    std::lock_guard<std::mutex> lock(mutex_);
    PumpLocked();
    return FindDeviceLocked(kEiCapScroll) != nullptr;
  }

  bool HasKeyboard() {
    std::lock_guard<std::mutex> lock(mutex_);
    PumpLocked();
    return FindDeviceLocked(kEiCapKeyboard) != nullptr;
  }

  bool HasTouch() {
    std::lock_guard<std::mutex> lock(mutex_);
    PumpLocked();
    return HasTouchApiLocked() && FindDeviceLocked(kEiCapTouch) != nullptr;
  }

  bool SendPointerMotion(double dx, double dy) {
    if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked()) return false;
    DeviceEntry* entry = FindDeviceLocked(kEiCapPointer);
    if (!entry) return false;
    api_->ei_device_pointer_motion(entry->device, dx, dy);
    api_->ei_device_frame(entry->device, TimestampUsLocked());
    return true;
  }

  bool SendPointerMotionAbsolute(double norm_x, double norm_y,
                                 const std::string& mapping_id,
                                 int fallback_width, int fallback_height) {
    if (!std::isfinite(norm_x) || !std::isfinite(norm_y)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked()) return false;
    DeviceEntry* entry = FindDeviceLocked(kEiCapPointerAbsolute);
    if (!entry) return false;

    WaylandEiRegion region;
    if (!ResolveTargetRegionLocked(*entry, mapping_id, fallback_width,
                                   fallback_height, &region)) {
      return false;
    }
    double abs_x = 0.0;
    double abs_y = 0.0;
    if (!MapNormalizedToEiRegion(norm_x, norm_y, region, &abs_x, &abs_y)) {
      return false;
    }
    api_->ei_device_pointer_motion_absolute(entry->device, abs_x, abs_y);
    api_->ei_device_frame(entry->device, TimestampUsLocked());
    return true;
  }

  bool SendPointerButton(uint32_t linux_button, bool is_press) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked()) return false;
    DeviceEntry* entry =
        FindDeviceLocked(kEiCapButton, kEiCapPointerAbsolute | kEiCapPointer);
    if (!entry) return false;
    api_->ei_device_button_button(entry->device, linux_button, is_press);
    api_->ei_device_frame(entry->device, TimestampUsLocked());
    return true;
  }

  bool SendPointerScrollDiscrete(int32_t x_steps, int32_t y_steps) {
    if (x_steps == 0 && y_steps == 0) return true;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked()) return false;
    DeviceEntry* entry =
        FindDeviceLocked(kEiCapScroll, kEiCapPointerAbsolute | kEiCapPointer);
    if (!entry) return false;
    api_->ei_device_scroll_discrete(entry->device,
                                    ScaleWheelStepsToEiV120(x_steps),
                                    ScaleWheelStepsToEiV120(y_steps));
    api_->ei_device_frame(entry->device, TimestampUsLocked());
    return true;
  }

  bool SendKeyboardKey(uint32_t evdev_keycode, bool is_press) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked()) return false;
    DeviceEntry* entry = FindDeviceLocked(kEiCapKeyboard);
    if (!entry) return false;
    api_->ei_device_keyboard_key(entry->device, evdev_keycode, is_press);
    api_->ei_device_frame(entry->device, TimestampUsLocked());
    return true;
  }

  bool SendTouchDown(uint32_t contact_id, double norm_x, double norm_y,
                     const std::string& mapping_id, int fallback_width,
                     int fallback_height) {
    if (!std::isfinite(norm_x) || !std::isfinite(norm_y)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked() || !HasTouchApiLocked()) return false;
    DeviceEntry* entry = FindDeviceLocked(kEiCapTouch);
    if (!entry) return false;

    WaylandEiRegion region;
    if (!ResolveTargetRegionLocked(*entry, mapping_id, fallback_width,
                                   fallback_height, &region)) {
      return false;
    }
    double abs_x = 0.0;
    double abs_y = 0.0;
    if (!MapNormalizedToEiRegion(norm_x, norm_y, region, &abs_x, &abs_y)) {
      return false;
    }

    auto existing = active_touches_.find(contact_id);
    if (existing != active_touches_.end()) {
      EndTouchEntryLocked(existing, /*cancel=*/true);
    }

    ei_touch* touch = api_->ei_device_touch_new(entry->device);
    if (!touch) return false;
    api_->ei_touch_down(touch, abs_x, abs_y);
    api_->ei_device_frame(entry->device, TimestampUsLocked());
    active_touches_[contact_id] = ActiveTouch{entry->device, touch};
    return true;
  }

  bool SendTouchMotion(uint32_t contact_id, double norm_x, double norm_y,
                       const std::string& mapping_id, int fallback_width,
                       int fallback_height) {
    if (!std::isfinite(norm_x) || !std::isfinite(norm_y)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked() || !HasTouchApiLocked()) return false;
    auto it = active_touches_.find(contact_id);
    if (it == active_touches_.end() || !it->second.touch) return false;

    DeviceEntry* entry = FindDeviceEntryLocked(it->second.device);
    if (!entry || !entry->resumed || !entry->emulating) {
      api_->ei_touch_unref(it->second.touch);
      active_touches_.erase(it);
      return false;
    }

    WaylandEiRegion region;
    if (!ResolveTargetRegionLocked(*entry, mapping_id, fallback_width,
                                   fallback_height, &region)) {
      return false;
    }
    double abs_x = 0.0;
    double abs_y = 0.0;
    if (!MapNormalizedToEiRegion(norm_x, norm_y, region, &abs_x, &abs_y)) {
      return false;
    }

    api_->ei_touch_motion(it->second.touch, abs_x, abs_y);
    api_->ei_device_frame(entry->device, TimestampUsLocked());
    return true;
  }

  bool SendTouchUp(uint32_t contact_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked() || !HasTouchApiLocked()) return false;
    auto it = active_touches_.find(contact_id);
    if (it == active_touches_.end()) return false;
    return EndTouchEntryLocked(it, /*cancel=*/false);
  }

  bool SendTouchCancel(uint32_t contact_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!PumpLocked() || !HasTouchApiLocked()) return false;
    auto it = active_touches_.find(contact_id);
    if (it == active_touches_.end()) return false;
    return EndTouchEntryLocked(it, /*cancel=*/true);
  }

 private:
  struct DeviceEntry {
    ei_device* device = nullptr;
    uint32_t caps = 0;
    bool resumed = false;
    bool emulating = false;
    std::vector<WaylandEiRegion> regions;
  };

  struct ActiveTouch {
    ei_device* device = nullptr;
    ei_touch* touch = nullptr;
  };

  bool HasTouchApiLocked() const {
    return api_ && api_->ei_device_touch_new && api_->ei_touch_down &&
           api_->ei_touch_motion && api_->ei_touch_up && api_->ei_touch_unref;
  }

  DeviceEntry* FindDeviceEntryLocked(ei_device* dev) {
    if (!dev) return nullptr;
    for (auto& entry : devices_) {
      if (entry.device == dev) return &entry;
    }
    return nullptr;
  }

  bool EndTouchEntryLocked(
      std::unordered_map<uint32_t, ActiveTouch>::iterator it, bool cancel) {
    ei_device* dev = it->second.device;
    ei_touch* touch = it->second.touch;
    active_touches_.erase(it);
    if (!touch || !api_) return false;
    DeviceEntry* entry = FindDeviceEntryLocked(dev);
    const bool can_emit =
        !disconnected_ && entry && entry->resumed && entry->emulating;
    if (can_emit) {
      if (cancel && api_->ei_touch_cancel) {
        api_->ei_touch_cancel(touch);
      } else if (api_->ei_touch_up) {
        api_->ei_touch_up(touch);
      }
      api_->ei_device_frame(dev, TimestampUsLocked());
    }
    if (api_->ei_touch_unref) {
      api_->ei_touch_unref(touch);
    }
    return can_emit;
  }

  void ReleaseDeviceTouchesLocked(ei_device* dev, bool emit_cancel) {
    if (!api_) {
      active_touches_.clear();
      return;
    }
    bool framed = false;
    for (auto it = active_touches_.begin(); it != active_touches_.end();) {
      if (dev && it->second.device != dev) {
        ++it;
        continue;
      }
      if (it->second.touch) {
        if (emit_cancel && !disconnected_) {
          if (api_->ei_touch_cancel) {
            api_->ei_touch_cancel(it->second.touch);
          } else if (api_->ei_touch_up) {
            api_->ei_touch_up(it->second.touch);
          }
          framed = true;
        }
        if (api_->ei_touch_unref) {
          api_->ei_touch_unref(it->second.touch);
        }
      }
      it = active_touches_.erase(it);
    }
    if (framed && dev && !disconnected_ && api_->ei_device_frame) {
      api_->ei_device_frame(dev, TimestampUsLocked());
    }
  }

  uint64_t TimestampUsLocked() const {
    if (api_ && ctx_ && api_->ei_now) {
      return api_->ei_now(ctx_);
    }
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  }

  bool PumpLocked() {
    if (!ctx_ || !api_ || disconnected_) return false;
    const int fd = api_->ei_get_fd ? api_->ei_get_fd(ctx_) : -1;
    if (fd >= 0) {
      pollfd pfd{fd, POLLIN, 0};
      const int pr = poll(&pfd, 1, 0);
      if (pr > 0) {
        api_->ei_dispatch(ctx_);
        ProcessEventsLocked();
      }
    } else {
      api_->ei_dispatch(ctx_);
      ProcessEventsLocked();
    }
    return connected_ && !disconnected_;
  }

  void BindSeatCapabilitiesLocked(ei_seat* seat) {
    if (!seat || !api_) return;
    static constexpr uint32_t kAllCaps[] = {
        kEiCapPointer, kEiCapPointerAbsolute, kEiCapKeyboard,
        kEiCapTouch,   kEiCapScroll,          kEiCapButton,
    };
    uint32_t to_bind[6]{};
    size_t count = 0;
    for (uint32_t cap : kAllCaps) {
      if ((requested_caps_ & cap) != 0u &&
          api_->ei_seat_has_capability(seat, cap)) {
        to_bind[count++] = cap;
      }
    }
    // Bind all requested capabilities in a single call; repeated calls risk
    // overwriting previously bound capabilities or churning virtual devices.
    switch (count) {
      case 0:
        break;
      case 1:
        api_->ei_seat_bind_capabilities(seat, to_bind[0],
                                        static_cast<void*>(nullptr));
        break;
      case 2:
        api_->ei_seat_bind_capabilities(seat, to_bind[0], to_bind[1],
                                        static_cast<void*>(nullptr));
        break;
      case 3:
        api_->ei_seat_bind_capabilities(seat, to_bind[0], to_bind[1],
                                        to_bind[2],
                                        static_cast<void*>(nullptr));
        break;
      case 4:
        api_->ei_seat_bind_capabilities(seat, to_bind[0], to_bind[1],
                                        to_bind[2], to_bind[3],
                                        static_cast<void*>(nullptr));
        break;
      case 5:
        api_->ei_seat_bind_capabilities(seat, to_bind[0], to_bind[1],
                                        to_bind[2], to_bind[3], to_bind[4],
                                        static_cast<void*>(nullptr));
        break;
      case 6:
        api_->ei_seat_bind_capabilities(seat, to_bind[0], to_bind[1],
                                        to_bind[2], to_bind[3], to_bind[4],
                                        to_bind[5],
                                        static_cast<void*>(nullptr));
        break;
      default:
        break;
    }
  }

  void RefreshDeviceRegionsLocked(DeviceEntry& entry) {
    entry.regions.clear();
    if (!api_ || !api_->ei_device_get_region || !api_->ei_region_get_width ||
        !api_->ei_region_get_height) {
      return;
    }
    constexpr size_t kMaxRegions = 32;
    for (size_t i = 0; i < kMaxRegions; ++i) {
      ei_region* r = api_->ei_device_get_region(entry.device, i);
      if (!r) break;
      WaylandEiRegion info;
      info.x = api_->ei_region_get_x ? api_->ei_region_get_x(r) : 0u;
      info.y = api_->ei_region_get_y ? api_->ei_region_get_y(r) : 0u;
      info.width = api_->ei_region_get_width(r);
      info.height = api_->ei_region_get_height(r);
      if (api_->ei_region_get_physical_scale) {
        const double scale = api_->ei_region_get_physical_scale(r);
        if (std::isfinite(scale) && scale > 0.0) {
          info.physical_scale = scale;
        }
      }
      if (api_->ei_region_get_mapping_id) {
        if (const char* mid = api_->ei_region_get_mapping_id(r)) {
          info.mapping_id = mid;
        }
      }
      entry.regions.push_back(std::move(info));
    }
  }

  void ProcessEventsLocked() {
    if (!ctx_ || !api_) return;
    while (ei_event* ev = api_->ei_get_event(ctx_)) {
      const int type = api_->ei_event_get_type(ev);
      switch (type) {
        case kEiEventConnect:
          connected_ = true;
          break;
        case kEiEventDisconnect:
          connected_ = false;
          disconnected_ = true;
          ClearDevicesAndSeatsLocked();
          break;
        case kEiEventSeatAdded: {
          ei_seat* seat = api_->ei_event_get_seat(ev);
          if (seat) {
            seats_.push_back(api_->ei_seat_ref(seat));
            BindSeatCapabilitiesLocked(seat);
          }
          break;
        }
        case kEiEventSeatRemoved: {
          ei_seat* seat = api_->ei_event_get_seat(ev);
          auto it = std::find(seats_.begin(), seats_.end(), seat);
          if (it != seats_.end()) {
            api_->ei_seat_unref(*it);
            seats_.erase(it);
          }
          break;
        }
        case kEiEventDeviceAdded: {
          ei_device* dev = api_->ei_event_get_device(ev);
          if (dev) {
            DeviceEntry entry;
            entry.device = api_->ei_device_ref(dev);
            static constexpr uint32_t kAllCaps[] = {
                kEiCapPointer, kEiCapPointerAbsolute, kEiCapKeyboard,
                kEiCapTouch,   kEiCapScroll,          kEiCapButton,
            };
            for (uint32_t cap : kAllCaps) {
              if (api_->ei_device_has_capability(dev, cap)) {
                entry.caps |= cap;
              }
            }
            RefreshDeviceRegionsLocked(entry);
            devices_.push_back(std::move(entry));
          }
          break;
        }
        case kEiEventDeviceRemoved: {
          ei_device* dev = api_->ei_event_get_device(ev);
          for (auto it = devices_.begin(); it != devices_.end(); ++it) {
            if (it->device == dev) {
              ReleaseDeviceTouchesLocked(it->device, /*emit_cancel=*/false);
              if (it->emulating) {
                api_->ei_device_stop_emulating(it->device);
              }
              api_->ei_device_unref(it->device);
              devices_.erase(it);
              break;
            }
          }
          break;
        }
        case kEiEventDevicePaused: {
          ei_device* dev = api_->ei_event_get_device(ev);
          for (auto& entry : devices_) {
            if (entry.device == dev) {
              ReleaseDeviceTouchesLocked(entry.device, entry.emulating);
              if (entry.emulating) {
                api_->ei_device_stop_emulating(entry.device);
                entry.emulating = false;
              }
              entry.resumed = false;
              break;
            }
          }
          break;
        }
        case kEiEventDeviceResumed: {
          ei_device* dev = api_->ei_event_get_device(ev);
          for (auto& entry : devices_) {
            if (entry.device == dev) {
              entry.resumed = true;
              RefreshDeviceRegionsLocked(entry);
              if (!entry.emulating) {
                api_->ei_device_start_emulating(entry.device,
                                                ++emulating_sequence_);
                entry.emulating = true;
              }
              break;
            }
          }
          break;
        }
        default:
          break;
      }
      api_->ei_event_unref(ev);
    }
  }

  bool HasAnyReadyDeviceLocked() const {
    for (const auto& entry : devices_) {
      if (entry.resumed && entry.emulating && (entry.caps & requested_caps_)) {
        return true;
      }
    }
    return false;
  }

  DeviceEntry* FindDeviceLocked(uint32_t required_cap,
                                uint32_t preferred_caps = 0u) {
    DeviceEntry* fallback = nullptr;
    for (auto& entry : devices_) {
      if (!entry.resumed || !entry.emulating ||
          (entry.caps & required_cap) == 0u) {
        continue;
      }
      if (preferred_caps != 0u && (entry.caps & preferred_caps) != 0u) {
        return &entry;
      }
      if (!fallback) {
        fallback = &entry;
      }
    }
    return fallback;
  }

  bool ResolveTargetRegionLocked(const DeviceEntry& entry,
                                 const std::string& mapping_id,
                                 int fallback_width, int fallback_height,
                                 WaylandEiRegion* out) const {
    if (!out) return false;
    if (!mapping_id.empty()) {
      for (const auto& region : entry.regions) {
        if (region.mapping_id == mapping_id && region.width > 0u &&
            region.height > 0u) {
          *out = region;
          return true;
        }
      }
    }
    if (entry.regions.size() == 1 && entry.regions[0].width > 0u &&
        entry.regions[0].height > 0u) {
      *out = entry.regions[0];
      return true;
    }
    if (fallback_width > 0 && fallback_height > 0) {
      for (const auto& region : entry.regions) {
        if (region.width == static_cast<uint32_t>(fallback_width) &&
            region.height == static_cast<uint32_t>(fallback_height)) {
          *out = region;
          return true;
        }
      }
    }
    for (const auto& region : entry.regions) {
      if (region.width > 0u && region.height > 0u) {
        *out = region;
        return true;
      }
    }
    if (fallback_width > 0 && fallback_height > 0) {
      out->x = 0u;
      out->y = 0u;
      out->width = static_cast<uint32_t>(fallback_width);
      out->height = static_cast<uint32_t>(fallback_height);
      out->physical_scale = 1.0;
      out->mapping_id.clear();
      return true;
    }
    return false;
  }

  void ClearDevicesAndSeatsLocked() {
    if (!api_) {
      active_touches_.clear();
      return;
    }
    for (auto& entry : devices_) {
      if (entry.device) {
        ReleaseDeviceTouchesLocked(entry.device,
                                   entry.emulating && !disconnected_);
        if (entry.emulating && !disconnected_) {
          api_->ei_device_stop_emulating(entry.device);
        }
        api_->ei_device_unref(entry.device);
      }
    }
    ReleaseDeviceTouchesLocked(nullptr, /*emit_cancel=*/false);
    devices_.clear();
    for (ei_seat* seat : seats_) {
      if (seat) {
        api_->ei_seat_unref(seat);
      }
    }
    seats_.clear();
  }

  void DisconnectLocked() {
    if (!ctx_) return;
    ClearDevicesAndSeatsLocked();
    if (api_ && api_->ei_unref) {
      api_->ei_unref(ctx_);
    }
    ctx_ = nullptr;
    connected_ = false;
    disconnected_ = false;
    emulating_sequence_ = 0;
  }

  const LibEiApi* api_ = nullptr;
  std::mutex mutex_;
  ei* ctx_ = nullptr;
  uint32_t requested_caps_ = 0;
  uint32_t emulating_sequence_ = 0;
  bool connected_ = false;
  bool disconnected_ = false;
  std::vector<ei_seat*> seats_;
  std::vector<DeviceEntry> devices_;
  std::unordered_map<uint32_t, ActiveTouch> active_touches_;
};

}  // namespace crossdesk

#endif  // _CROSSDESK_WAYLAND_EI_CLIENT_H_
