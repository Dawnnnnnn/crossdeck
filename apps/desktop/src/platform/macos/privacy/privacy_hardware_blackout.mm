/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "privacy_hardware_blackout.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <crt_externs.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <spawn.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <thread>
#include <utility>

#include "rd_log.h"

namespace crossdesk {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kCrossDeckVirtualVendor = 0x4352;
constexpr uint32_t kCrossDeckVirtualProduct = 1;
constexpr uint32_t kSystemPlaceholderVendor = 0x756e6b6e;  // 'unkn'
constexpr uint32_t kSystemPlaceholderModel = 0x76697274;   // 'virt'
constexpr float kBrightnessDriftThreshold = 0.005f;

struct DisplayServicesApi {
  using GetFn = int (*)(CGDirectDisplayID, float*);
  using SetFn = int (*)(CGDirectDisplayID, float);
  using CanChangeFn = bool (*)(CGDirectDisplayID);

  void* handle = nullptr;
  GetFn get_brightness = nullptr;
  SetFn set_brightness = nullptr;
  CanChangeFn can_change = nullptr;

  DisplayServicesApi() {
    handle = dlopen(
        "/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices",
        RTLD_LAZY | RTLD_LOCAL);
    if (!handle) return;
    get_brightness =
        reinterpret_cast<GetFn>(dlsym(handle, "DisplayServicesGetBrightness"));
    set_brightness =
        reinterpret_cast<SetFn>(dlsym(handle, "DisplayServicesSetBrightness"));
    can_change = reinterpret_cast<CanChangeFn>(
        dlsym(handle, "DisplayServicesCanChangeBrightness"));
  }
};

struct CoreDisplayApi {
  using GetFn = double (*)(CGDirectDisplayID);
  using SetFn = void (*)(CGDirectDisplayID, double);

  void* handle = nullptr;
  GetFn get_brightness = nullptr;
  SetFn set_brightness = nullptr;

  CoreDisplayApi() {
    handle = dlopen(
        "/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay",
        RTLD_LAZY | RTLD_LOCAL);
    if (!handle) return;
    get_brightness = reinterpret_cast<GetFn>(
        dlsym(handle, "CoreDisplay_Display_GetUserBrightness"));
    set_brightness = reinterpret_cast<SetFn>(
        dlsym(handle, "CoreDisplay_Display_SetUserBrightness"));
  }
};

const DisplayServicesApi& GetDisplayServicesApi() {
  static const DisplayServicesApi api;
  return api;
}

const CoreDisplayApi& GetCoreDisplayApi() {
  static const CoreDisplayApi api;
  return api;
}

io_service_t FindIODisplayService(CGDirectDisplayID id) {
  io_iterator_t iter = IO_OBJECT_NULL;
  CFMutableDictionaryRef matching = IOServiceMatching("IODisplayConnect");
  if (!matching) return IO_OBJECT_NULL;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) !=
      KERN_SUCCESS) {
    return IO_OBJECT_NULL;
  }

  const uint32_t target_vendor = CGDisplayVendorNumber(id);
  const uint32_t target_model = CGDisplayModelNumber(id);
  const uint32_t target_serial = CGDisplaySerialNumber(id);
  io_service_t best = IO_OBJECT_NULL;
  io_service_t serv = IO_OBJECT_NULL;
  while ((serv = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
    CFDictionaryRef info =
        IODisplayCreateInfoDictionary(serv, kIODisplayOnlyPreferredName);
    bool matched = false;
    bool exact_serial = false;
    if (info) {
      auto vendor_ref = static_cast<CFNumberRef>(
          CFDictionaryGetValue(info, CFSTR(kDisplayVendorID)));
      auto product_ref = static_cast<CFNumberRef>(
          CFDictionaryGetValue(info, CFSTR(kDisplayProductID)));
      auto serial_ref = static_cast<CFNumberRef>(
          CFDictionaryGetValue(info, CFSTR(kDisplaySerialNumber)));
      uint32_t vendor = 0;
      uint32_t product = 0;
      uint32_t serial = 0;
      if (vendor_ref && product_ref &&
          CFNumberGetValue(vendor_ref, kCFNumberIntType, &vendor) &&
          CFNumberGetValue(product_ref, kCFNumberIntType, &product) &&
          vendor == target_vendor && product == target_model) {
        matched = true;
        if (serial_ref &&
            CFNumberGetValue(serial_ref, kCFNumberIntType, &serial) &&
            serial == target_serial) {
          exact_serial = true;
        }
      }
      CFRelease(info);
    }
    if (matched) {
      if (best != IO_OBJECT_NULL) IOObjectRelease(best);
      best = serv;
      if (exact_serial || target_serial == 0) break;
    } else {
      IOObjectRelease(serv);
    }
  }
  IOObjectRelease(iter);
  return best;
}

bool TryGetBrightnessIOKit(CGDirectDisplayID id, float& brightness) {
  io_service_t serv = FindIODisplayService(id);
  if (serv == IO_OBJECT_NULL) return false;
  float value = 0.0f;
  const kern_return_t kr = IODisplayGetFloatParameter(
      serv, kNilOptions, CFSTR(kIODisplayBrightnessKey), &value);
  IOObjectRelease(serv);
  if (kr != kIOReturnSuccess || !std::isfinite(value)) return false;
  brightness = ClampMacBrightness(value);
  return true;
}

bool TrySetBrightnessIOKit(CGDirectDisplayID id, float brightness) {
  io_service_t serv = FindIODisplayService(id);
  if (serv == IO_OBJECT_NULL) return false;
  const kern_return_t kr = IODisplaySetFloatParameter(
      serv, kNilOptions, CFSTR(kIODisplayBrightnessKey),
      ClampMacBrightness(brightness));
  IOObjectRelease(serv);
  return kr == kIOReturnSuccess;
}

bool GuardSocketAlive(int fd) {
  if (fd < 0) return false;
  pollfd channel{fd, POLLIN, 0};
  int result = 0;
  do {
    result = poll(&channel, 1, 0);
  } while (result < 0 && errno == EINTR);
  if (result < 0) return false;
  if (result == 0) return true;
  if (channel.revents & (POLLHUP | POLLERR | POLLNVAL)) return false;
  // Unexpected readable data or EOF when parent is not waiting for ACK.
  char probe = 0;
  const ssize_t peek = recv(fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
  return peek > 0 || (peek < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

bool ReadExactWatchingOwner(int kq_events, int fd, void* data, size_t size,
                            int timeout_ms) {
  auto* dst = static_cast<uint8_t*>(data);
  size_t offset = 0;
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  while (offset < size) {
    const ssize_t n = recv(fd, dst + offset, size - offset, MSG_DONTWAIT);
    if (n > 0) {
      offset += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) return false;
    if (errno == EINTR) continue;
    if (errno != EAGAIN && errno != EWOULDBLOCK) return false;

    const auto now = Clock::now();
    if (now >= deadline) return false;
    const auto rem_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now)
            .count();
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(rem_ns / 1000000000LL);
    ts.tv_nsec = static_cast<long>(rem_ns % 1000000000LL);
    struct kevent ev{};
    int count = 0;
    do {
      count = kevent(kq_events, nullptr, 0, &ev, 1, &ts);
    } while (count < 0 && errno == EINTR);
    if (count <= 0) return false;
    if (ev.filter == EVFILT_PROC) return false;
  }
  return true;
}

}  // namespace

bool IsPhysicalMacDisplay(CGDirectDisplayID id) {
  if (id == kCGNullDirectDisplay) return false;
  const uint32_t vendor = CGDisplayVendorNumber(id);
  const uint32_t model = CGDisplayModelNumber(id);
  if (vendor == kCrossDeckVirtualVendor && model == kCrossDeckVirtualProduct) {
    return false;
  }
  if (!CGDisplayIsBuiltin(id) && vendor == kSystemPlaceholderVendor &&
      model == kSystemPlaceholderModel) {
    return false;
  }
  return true;
}

bool EnumerateOnlinePhysicalMacDisplays(std::vector<CGDirectDisplayID>& out) {
  out.clear();
  std::vector<CGDirectDisplayID> online(128);
  uint32_t count = 0;
  if (CGGetOnlineDisplayList(static_cast<uint32_t>(online.size()),
                             online.data(), &count) != kCGErrorSuccess ||
      count == online.size()) {
    return false;
  }
  online.resize(count);
  for (CGDirectDisplayID id : online) {
    if (CGDisplayIsOnline(id) == 1 && IsPhysicalMacDisplay(id)) {
      out.push_back(id);
    }
  }
  return true;
}

bool HasOnlinePhysicalMacDisplays() {
  std::vector<CGDirectDisplayID> displays;
  return EnumerateOnlinePhysicalMacDisplays(displays) && !displays.empty();
}

bool HasMacHardwareBlackoutSupport() {
  // CGSetDisplayTransferByFormula and CGDisplayRestoreColorSyncSettings are
  // core Quartz Display Services APIs always present on macOS.
  return true;
}

bool TryGetMacDisplayBrightness(CGDirectDisplayID id, float& brightness,
                                MacBrightnessBackend& backend) {
  backend = MacBrightnessBackend::kNone;
  const auto& ds = GetDisplayServicesApi();
  if (ds.get_brightness && ds.set_brightness) {
    if (!ds.can_change || ds.can_change(id)) {
      float value = 0.0f;
      if (ds.get_brightness(id, &value) == 0 && std::isfinite(value)) {
        brightness = ClampMacBrightness(value);
        backend = MacBrightnessBackend::kDisplayServices;
        return true;
      }
    }
  }

  const auto& cd = GetCoreDisplayApi();
  if (cd.get_brightness && cd.set_brightness && CGDisplayIsBuiltin(id) == 1) {
    const double value = cd.get_brightness(id);
    if (std::isfinite(value) && value >= 0.0 && value <= 1.0) {
      brightness = ClampMacBrightness(static_cast<float>(value));
      backend = MacBrightnessBackend::kCoreDisplay;
      return true;
    }
  }

  if (TryGetBrightnessIOKit(id, brightness)) {
    backend = MacBrightnessBackend::kIOKit;
    return true;
  }

  return false;
}

bool SetMacDisplayBrightness(CGDirectDisplayID id, float brightness,
                             MacBrightnessBackend preferred) {
  const float clamped = ClampMacBrightness(brightness);
  const auto try_backend = [&](MacBrightnessBackend kind) -> bool {
    switch (kind) {
      case MacBrightnessBackend::kDisplayServices: {
        const auto& ds = GetDisplayServicesApi();
        if (!ds.set_brightness) return false;
        if (ds.can_change && !ds.can_change(id)) return false;
        return ds.set_brightness(id, clamped) == 0;
      }
      case MacBrightnessBackend::kCoreDisplay: {
        const auto& cd = GetCoreDisplayApi();
        if (!cd.set_brightness || CGDisplayIsBuiltin(id) != 1) return false;
        cd.set_brightness(id, static_cast<double>(clamped));
        return true;
      }
      case MacBrightnessBackend::kIOKit:
        return TrySetBrightnessIOKit(id, clamped);
      case MacBrightnessBackend::kNone:
        return false;
    }
    return false;
  };

  if (preferred != MacBrightnessBackend::kNone && try_backend(preferred)) {
    return true;
  }
  if (preferred != MacBrightnessBackend::kDisplayServices &&
      try_backend(MacBrightnessBackend::kDisplayServices)) {
    return true;
  }
  if (preferred != MacBrightnessBackend::kCoreDisplay &&
      try_backend(MacBrightnessBackend::kCoreDisplay)) {
    return true;
  }
  if (preferred != MacBrightnessBackend::kIOKit &&
      try_backend(MacBrightnessBackend::kIOKit)) {
    return true;
  }
  return false;
}

bool ApplyMacDisplayBlackGamma(CGDirectDisplayID id) {
  return CGSetDisplayTransferByFormula(id, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                                       0.0f, 0.0f, 1.0f) == kCGErrorSuccess;
}

void RestoreMacDisplayGamma() { CGDisplayRestoreColorSyncSettings(); }

void WakeMacDisplaysAfterPrivacy(const char* reason) {
  IOPMAssertionID assertion = kIOPMNullAssertionID;
  CFStringRef cf_reason = nullptr;
  if (reason && reason[0] != '\0') {
    cf_reason = CFStringCreateWithCString(kCFAllocatorDefault, reason,
                                          kCFStringEncodingUTF8);
  }
  const IOReturn kr = IOPMAssertionDeclareUserActivity(
      cf_reason ? cf_reason : CFSTR("CrossDeck privacy screen disabled"),
      kIOPMUserActiveLocal, &assertion);
  if (cf_reason) CFRelease(cf_reason);
  if (kr != kIOReturnSuccess) {
    LOG_WARN("macOS privacy: IOPMAssertionDeclareUserActivity failed: {}", kr);
  } else if (assertion != kIOPMNullAssertionID) {
    IOPMAssertionRelease(assertion);
  }
}

void RestoreMacHardwareBlackoutDisplays(
    const std::vector<MacSavedDisplayBrightness>& saved,
    const char* wake_reason) {
  // Wake displays FIRST so display brightness commands are not dropped while
  // a display is still asleep.
  WakeMacDisplaysAfterPrivacy(wake_reason);

  auto restore_pass = [&](bool only_unrestored, bool log_failure) -> bool {
    bool needs_retry = false;
    for (const auto& entry : saved) {
      if (!entry.has_brightness || entry.display_id == 0) continue;
      const auto id = static_cast<CGDirectDisplayID>(entry.display_id);
      if (CGDisplayIsOnline(id) != 1) continue;
      const float expected = ClampMacBrightness(entry.brightness);
      if (only_unrestored) {
        float current = 0.0f;
        MacBrightnessBackend read_backend = MacBrightnessBackend::kNone;
        if (TryGetMacDisplayBrightness(id, current, read_backend) &&
            std::fabs(current - expected) <= 0.05f &&
            (expected <= kBrightnessDriftThreshold ||
             current > kBrightnessDriftThreshold)) {
          continue;
        }
      }
      if (!SetMacDisplayBrightness(
              id, expected,
              static_cast<MacBrightnessBackend>(entry.backend))) {
        needs_retry = true;
        if (log_failure) {
          LOG_WARN("macOS privacy: failed to restore brightness for display {}",
                   entry.display_id);
        }
        continue;
      }
      float readback = 0.0f;
      MacBrightnessBackend read_backend = MacBrightnessBackend::kNone;
      const bool display_asleep = (CGDisplayIsAsleep(id) == 1);
      if (display_asleep ||
          !TryGetMacDisplayBrightness(id, readback, read_backend) ||
          std::fabs(readback - expected) > 0.05f ||
          (expected > kBrightnessDriftThreshold &&
           readback <= kBrightnessDriftThreshold)) {
        needs_retry = true;
      }
    }
    RestoreMacDisplayGamma();
    return needs_retry;
  };

  if (restore_pass(/*only_unrestored=*/false, /*log_failure=*/false)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    WakeMacDisplaysAfterPrivacy(wake_reason);
    (void)restore_pass(/*only_unrestored=*/true, /*log_failure=*/true);
  }
}

bool WriteAllToGuardSocket(int fd, const void* data, size_t size,
                           int timeout_ms) {
  const auto* src = static_cast<const uint8_t*>(data);
  size_t offset = 0;
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  while (offset < size) {
    const ssize_t n = send(fd, src + offset, size - offset, MSG_DONTWAIT);
    if (n > 0) {
      offset += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const auto now = Clock::now();
      if (now >= deadline) return false;
      const int rem_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      pollfd pfd{fd, POLLOUT, 0};
      int r = 0;
      do {
        r = poll(&pfd, 1, std::max(1, rem_ms));
      } while (r < 0 && errno == EINTR);
      if (r <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        return false;
      }
      continue;
    }
    return false;
  }
  return true;
}

bool ReadExactFromGuardSocket(int fd, void* data, size_t size, int timeout_ms) {
  auto* dst = static_cast<uint8_t*>(data);
  size_t offset = 0;
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  while (offset < size) {
    const ssize_t n = recv(fd, dst + offset, size - offset, MSG_DONTWAIT);
    if (n > 0) {
      offset += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) return false;
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      const auto now = Clock::now();
      if (now >= deadline) return false;
      const int rem_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      pollfd pfd{fd, POLLIN, 0};
      int r = 0;
      do {
        r = poll(&pfd, 1, std::max(1, rem_ms));
      } while (r < 0 && errno == EINTR);
      if (r <= 0) return false;
      continue;
    }
    return false;
  }
  return true;
}

bool SpawnMacPrivacyGuardProcess(int& out_socket, pid_t& out_child,
                                 std::string& error) {
  out_socket = -1;
  out_child = -1;
  char executable[PROC_PIDPATHINFO_MAXSIZE]{};
  int sockets[2] = {-1, -1};
  if (!proc_pidpath(getpid(), executable, sizeof(executable)) ||
      socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
    error = "Cannot prepare macOS display guard";
    return false;
  }
  int no_sigpipe = 1;
  setsockopt(sockets[0], SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe,
             sizeof(no_sigpipe));
  setsockopt(sockets[1], SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe,
             sizeof(no_sigpipe));
  if (fcntl(sockets[0], F_SETFD, FD_CLOEXEC) < 0 ||
      fcntl(sockets[1], F_SETFD, FD_CLOEXEC) < 0) {
    close(sockets[0]);
    close(sockets[1]);
    error = "Cannot isolate the macOS display guard socket";
    return false;
  }

  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attributes;
  pid_t child = -1;
  int result = posix_spawn_file_actions_init(&actions);
  if (!result) {
    result = posix_spawnattr_init(&attributes);
    if (!result) {
      result = posix_spawnattr_setpgroup(&attributes, 0);
      if (!result) {
        result = posix_spawnattr_setflags(
            &attributes, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETPGROUP);
      }
      if (!result) {
        result = posix_spawn_file_actions_adddup2(&actions, sockets[1],
                                                  kMacPrivacyGuardSocketFd);
      }
      char flag[] = "--mac-privacy-display-guard";
      char* args[] = {executable, flag, nullptr};
      if (!result) {
        result = posix_spawn(&child, executable, &actions, &attributes, args,
                             *_NSGetEnviron());
      }
      posix_spawnattr_destroy(&attributes);
    }
    posix_spawn_file_actions_destroy(&actions);
  }
  close(sockets[1]);
  if (result != 0 || child <= 0) {
    close(sockets[0]);
    error = "Cannot start macOS display guard";
    return false;
  }
  out_socket = sockets[0];
  out_child = child;
  return true;
}

int RunMacHardwareBlackoutGuard(int kq_events, int guard_socket,
                                uint32_t initial_count) {
  std::vector<MacSavedDisplayBrightness> saved;
  if (initial_count > kMacGuardMaxDisplays) return 1;
  if (initial_count > 0) {
    saved.resize(initial_count);
    if (!ReadExactWatchingOwner(kq_events, guard_socket, saved.data(),
                                saved.size() * sizeof(MacSavedDisplayBrightness),
                                3000)) {
      return 1;
    }
  }
  const uint8_t ack = kMacGuardAckByte;
  if (!WriteAllToGuardSocket(guard_socket, &ack, sizeof(ack), 1000)) {
    if (!saved.empty()) {
      RestoreMacHardwareBlackoutDisplays(
          saved, "CrossDeck privacy blackout guard early recovery");
    }
    return 1;
  }

  bool disarmed = false;
  for (;;) {
    struct kevent ev{};
    int count = 0;
    do {
      count = kevent(kq_events, nullptr, 0, &ev, 1, nullptr);
    } while (count < 0 && errno == EINTR);
    if (count <= 0) break;
    if (ev.filter == EVFILT_PROC) {
      // Parent process terminated unexpectedly.
      break;
    }
    if (ev.filter == EVFILT_READ) {
      MacGuardPacketHeader header{};
      if (!ReadExactWatchingOwner(kq_events, guard_socket, &header,
                                  sizeof(header), 1000)) {
        // Parent closed socket without disarming (crash / abnormal exit).
        break;
      }
      if (!IsValidMacGuardPacketHeader(header)) break;
      if (header.mode == kMacGuardModeDisarm) {
        disarmed = true;
        WriteAllToGuardSocket(guard_socket, &ack, sizeof(ack), 200);
        break;
      }
      if (header.mode == kMacGuardModeHardwareBlackout) {
        std::vector<MacSavedDisplayBrightness> updated(header.count);
        if (header.count > 0 &&
            !ReadExactWatchingOwner(
                kq_events, guard_socket, updated.data(),
                updated.size() * sizeof(MacSavedDisplayBrightness), 2000)) {
          break;
        }
        saved = std::move(updated);
        if (!WriteAllToGuardSocket(guard_socket, &ack, sizeof(ack), 1000)) {
          break;
        }
      } else {
        break;
      }
    }
  }

  if (!disarmed && !saved.empty()) {
    LOG_WARN(
        "macOS hardware blackout guard recovering {} displays after unexpected parent exit",
        saved.size());
    RestoreMacHardwareBlackoutDisplays(
        saved, "CrossDeck privacy blackout guard crash recovery");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    RestoreMacHardwareBlackoutDisplays(
        saved, "CrossDeck privacy blackout guard crash recovery verify");
  }
  return 0;
}

MacPrivacyHardwareBlackout::~MacPrivacyHardwareBlackout() { Stop(); }

bool MacPrivacyHardwareBlackout::StartGuard(std::string& error) {
  if (!recovered()) {
    Stop();
  }
  int fd = -1;
  pid_t child = -1;
  if (!SpawnMacPrivacyGuardProcess(fd, child, error)) return false;

  const MacGuardPacketHeader init_header{kMacGuardModeHardwareBlackout, 0};
  uint8_t ack = 0;
  if (!WriteAllToGuardSocket(fd, &init_header, sizeof(init_header), 2000) ||
      !ReadExactFromGuardSocket(fd, &ack, sizeof(ack), 2000) ||
      ack != kMacGuardAckByte) {
    shutdown(fd, SHUT_RDWR);
    close(fd);
    kill(child, SIGKILL);
    while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
    error = "macOS hardware blackout guard failed to initialize";
    return false;
  }

  socket_ = fd;
  child_ = child;
  engaged_ = false;
  saved_.clear();
  return true;
}

bool MacPrivacyHardwareBlackout::SyncSavedDisplaysToGuard(int timeout_ms) {
  if (socket_ < 0 || saved_.size() > kMacGuardMaxDisplays) return false;
  const MacGuardPacketHeader header{
      kMacGuardModeHardwareBlackout, static_cast<uint32_t>(saved_.size())};
  if (!WriteAllToGuardSocket(socket_, &header, sizeof(header), timeout_ms)) {
    return false;
  }
  if (!saved_.empty() &&
      !WriteAllToGuardSocket(
          socket_, saved_.data(),
          saved_.size() * sizeof(MacSavedDisplayBrightness), timeout_ms)) {
    return false;
  }
  uint8_t ack = 0;
  return ReadExactFromGuardSocket(socket_, &ack, sizeof(ack), timeout_ms) &&
         ack == kMacGuardAckByte;
}

bool MacPrivacyHardwareBlackout::Engage(std::string& error) {
  if (engaged_) return true;
  if (socket_ < 0 && !StartGuard(error)) return false;

  std::vector<CGDirectDisplayID> online;
  if (!EnumerateOnlinePhysicalMacDisplays(online) || online.empty()) {
    error = "No online physical macOS displays available for hardware blackout";
    return false;
  }

  saved_.clear();
  saved_.reserve(std::min<size_t>(online.size(), kMacGuardMaxDisplays));
  for (CGDirectDisplayID id : online) {
    if (saved_.size() >= kMacGuardMaxDisplays) break;
    MacSavedDisplayBrightness entry{};
    entry.display_id = static_cast<uint32_t>(id);
    float brightness = 1.0f;
    MacBrightnessBackend backend = MacBrightnessBackend::kNone;
    if (TryGetMacDisplayBrightness(id, brightness, backend)) {
      entry.brightness = brightness;
      entry.has_brightness = 1;
      entry.backend = static_cast<uint8_t>(backend);
    }
    saved_.push_back(entry);
  }

  // Arm crash guard BEFORE dimming any physical display.
  if (!SyncSavedDisplaysToGuard(2000)) {
    saved_.clear();
    error = "Could not arm macOS hardware blackout recovery guard";
    CleanupGuardProcess(false);
    return false;
  }

  size_t brightness_dimmed = 0;
  size_t gamma_blacked = 0;
  for (const auto& entry : saved_) {
    const auto id = static_cast<CGDirectDisplayID>(entry.display_id);
    if (entry.has_brightness) {
      if (SetMacDisplayBrightness(
              id, 0.0f, static_cast<MacBrightnessBackend>(entry.backend))) {
        ++brightness_dimmed;
      }
    }
    if (ApplyMacDisplayBlackGamma(id)) {
      ++gamma_blacked;
    }
  }

  if (brightness_dimmed == 0 && gamma_blacked == 0) {
    RestoreMacHardwareBlackoutDisplays(
        saved_, "CrossDeck privacy hardware blackout rollback");
    saved_.clear();
    CleanupGuardProcess(true);
    error = "Failed to dim or black out any physical macOS display";
    return false;
  }

  engaged_ = true;
  LOG_INFO(
      "macOS zero-topology hardware blackout engaged: displays={}, backlight_zeroed={}, gamma_zeroed={}",
      saved_.size(), brightness_dimmed, gamma_blacked);
  return true;
}

bool MacPrivacyHardwareBlackout::Maintain() {
  if (!engaged_) return true;
  if (!GuardSocketAlive(socket_)) {
    LOG_WARN("macOS hardware blackout guard disconnected; restoring displays");
    Stop();
    return false;
  }

  std::vector<CGDirectDisplayID> online;
  if (!EnumerateOnlinePhysicalMacDisplays(online)) return true;

  bool added_display = false;
  for (CGDirectDisplayID id : online) {
    const auto it = std::find_if(
        saved_.begin(), saved_.end(),
        [id](const MacSavedDisplayBrightness& e) { return e.display_id == id; });
    if (it == saved_.end() && saved_.size() < kMacGuardMaxDisplays) {
      MacSavedDisplayBrightness entry{};
      entry.display_id = static_cast<uint32_t>(id);
      float brightness = 1.0f;
      MacBrightnessBackend backend = MacBrightnessBackend::kNone;
      if (TryGetMacDisplayBrightness(id, brightness, backend)) {
        entry.brightness = brightness;
        entry.has_brightness = 1;
        entry.backend = static_cast<uint8_t>(backend);
      }
      saved_.push_back(entry);
      added_display = true;
    }
  }

  if (added_display && !SyncSavedDisplaysToGuard(500)) {
    LOG_WARN("macOS hardware blackout guard failed to sync hotplugged display");
    Stop();
    return false;
  }

  for (const auto& entry : saved_) {
    const auto id = static_cast<CGDirectDisplayID>(entry.display_id);
    if (CGDisplayIsOnline(id) != 1) continue;
    if (entry.has_brightness) {
      float current = 0.0f;
      MacBrightnessBackend backend = MacBrightnessBackend::kNone;
      if (!TryGetMacDisplayBrightness(id, current, backend) ||
          current > kBrightnessDriftThreshold) {
        SetMacDisplayBrightness(
            id, 0.0f, static_cast<MacBrightnessBackend>(entry.backend));
      }
    }
    ApplyMacDisplayBlackGamma(id);
  }
  return true;
}

void MacPrivacyHardwareBlackout::ReapplyGammaNow() {
  if (!engaged_) return;
  for (const auto& entry : saved_) {
    const auto id = static_cast<CGDirectDisplayID>(entry.display_id);
    if (CGDisplayIsOnline(id) != 1) continue;
    if (entry.has_brightness) {
      SetMacDisplayBrightness(
          id, 0.0f, static_cast<MacBrightnessBackend>(entry.backend));
    }
    ApplyMacDisplayBlackGamma(id);
  }
}

void MacPrivacyHardwareBlackout::CleanupGuardProcess(bool disarm) {
  if (socket_ >= 0) {
    if (disarm) {
      const MacGuardPacketHeader header{kMacGuardModeDisarm, 0};
      uint8_t ack = 0;
      if (WriteAllToGuardSocket(socket_, &header, sizeof(header), 300)) {
        ReadExactFromGuardSocket(socket_, &ack, sizeof(ack), 300);
      }
    }
    shutdown(socket_, SHUT_RDWR);
    close(socket_);
    socket_ = -1;
  }
  if (child_ > 0) {
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (true) {
      const pid_t result = waitpid(child_, nullptr, WNOHANG);
      if (result == child_ || (result < 0 && errno != EINTR)) break;
      if (Clock::now() >= deadline) {
        kill(child_, SIGKILL);
        while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
        break;
      }
      usleep(10000);
    }
    child_ = -1;
  }
}

void MacPrivacyHardwareBlackout::Stop() {
  const bool was_engaged = engaged_;
  if (was_engaged) {
    RestoreMacHardwareBlackoutDisplays(saved_,
                                       "CrossDeck privacy screen disabled");
    engaged_ = false;
  }
  CleanupGuardProcess(/*disarm=*/true);
  saved_.clear();
  if (was_engaged) {
    LOG_INFO("macOS zero-topology hardware blackout stopped and displays restored");
  }
}

}  // namespace crossdesk
