/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-03
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "privacy_display_off.h"

#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <dlfcn.h>
#include <poll.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <thread>
#include <utility>
#include <vector>

#include "../virtual_display/headless_display.h"
#include "privacy_guard_protocol.h"
#include "privacy_hardware_blackout.h"
#include "rd_log.h"

namespace crossdesk {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kSetupTimeout = std::chrono::seconds(10);
constexpr auto kRestoreFastInterval = std::chrono::milliseconds(300);
constexpr auto kRestoreSlowInterval = std::chrono::seconds(1);
// Slow DisplayPort/USB-C external displays can take >6s to re-train link after
// CGSConfigureDisplayEnabled(false -> true). Wait up to 18s before assuming an
// external display was physically unplugged.
constexpr auto kExternalDetachGrace = std::chrono::seconds(18);
constexpr auto kGuardRestoreDeadline = std::chrono::seconds(5);

bool OnlineDisplays(std::vector<CGDirectDisplayID>& displays) {
  // One call prevents a newly connected mirror from being truncated between
  // count and enumeration. A full buffer is inconclusive.
  displays.resize(128);
  uint32_t count = 0;
  if (CGGetOnlineDisplayList(static_cast<uint32_t>(displays.size()),
                             displays.data(), &count) != kCGErrorSuccess ||
      count == 0 || count == displays.size()) {
    return false;
  }
  displays.resize(count);
  return true;
}

bool GetEnabledDisplays(std::vector<MacPrivacyOutput>& displays,
                        CGDirectDisplayID exclude = kCGNullDirectDisplay) {
  std::vector<CGDirectDisplayID> online;
  if (!OnlineDisplays(online)) return false;
  for (auto id : online) {
    if (id == exclude || CGDisplayIsOnline(id) != 1) continue;
    const bool asleep = CGDisplayIsAsleep(id) == 1;
    if (asleep || CGDisplayIsActive(id) == 1 || CGDisplayIsInMirrorSet(id) == 1)
      displays.push_back({id, CGDisplayIsBuiltin(id) == 1, asleep});
  }
  return true;
}

bool LidClosed() {
  const auto root = IOServiceGetMatchingService(
      kIOMainPortDefault, IOServiceMatching("IOPMrootDomain"));
  if (!root) return false;
  CFTypeRef closed = IORegistryEntryCreateCFProperty(
      root, CFSTR(kAppleClamshellStateKey), kCFAllocatorDefault, 0);
  IOObjectRelease(root);
  const bool result = closed == kCFBooleanTrue;
  if (closed) CFRelease(closed);
  return result;
}

void RemoveRestoredDisplays(std::vector<MacPrivacyOutput>& displays,
                            bool check_detached = false) {
  std::vector<CGDirectDisplayID> online;
  const bool known_topology = check_detached && OnlineDisplays(online);
  bool saw_asleep_online = false;
  displays.erase(
      std::remove_if(displays.begin(), displays.end(),
                     [&](const auto& display) {
                       if (display.built_in && LidClosed()) return true;
                       if (CGDisplayIsOnline(display.id) == 1) {
                         const bool asleep = CGDisplayIsAsleep(display.id) == 1;
                         const bool active_or_mirrored =
                             CGDisplayIsActive(display.id) == 1 ||
                             CGDisplayIsInMirrorSet(display.id) == 1;
                         if (!asleep && active_or_mirrored) return true;
                         if (asleep) {
                           saw_asleep_online = true;
                           if (check_detached && display.was_asleep) return true;
                         }
                         return false;
                       }
                       if (!known_topology) return false;
                       // Disabling a panel can temporarily remove its ID from
                       // the online list. A built-in panel cannot be unplugged.
                       if (display.built_in) return false;
                       return std::find(online.begin(), online.end(),
                                        display.id) == online.end();
                     }),
      displays.end());
  if (saw_asleep_online) {
    WakeMacDisplaysAfterPrivacy("CrossDeck waking restored macOS display");
  }
}

CGError SetDisplaysEnabled(const std::vector<MacPrivacyOutput>& displays,
                           bool enabled, CGConfigureOption scope) {
  if (displays.empty()) return kCGErrorSuccess;
  using SetEnabled = CGError (*)(CGDisplayConfigRef, CGDirectDisplayID, bool);
  static const auto set_enabled = reinterpret_cast<SetEnabled>(
      dlsym(RTLD_DEFAULT, "CGSConfigureDisplayEnabled"));
  if (!set_enabled) return kCGErrorNotImplemented;
  CGDisplayConfigRef config = nullptr;
  auto result = CGBeginDisplayConfiguration(&config);
  if (result != kCGErrorSuccess) return result;
  for (const auto& display : displays) {
    result = set_enabled(config, display.id, enabled);
    if (result != kCGErrorSuccess) {
      CGCancelDisplayConfiguration(config);
      return result;
    }
  }
  return CGCompleteDisplayConfiguration(config, scope);
}

void RestoreDisplays(const std::vector<MacPrivacyOutput>& displays,
                     CGConfigureOption scope) {
  if (displays.empty()) return;
  const auto result = SetDisplaysEnabled(displays, true, scope);
  if (result == kCGErrorSuccess) return;
  // If a monitor was unplugged, recover the remaining outputs individually.
  for (const auto& display : displays) {
    const auto retry = SetDisplaysEnabled({display}, true, scope);
    if (retry != kCGErrorSuccess) {
      LOG_WARN("Could not restore macOS display {} after privacy: {}",
               display.id, static_cast<int>(retry));
    }
  }
}

// Used when this process is about to exit and has no controller to schedule
// further recovery ticks. Give WindowServer time to apply accepted changes
// and wake physical panels.
void FinishDisplayRestore(std::vector<MacPrivacyOutput>& displays,
                          CGConfigureOption preferred_scope) {
  const auto deadline = Clock::now() + kGuardRestoreDeadline;
  bool tried_session_fallback = false;
  for (;;) {
    RemoveRestoredDisplays(displays);
    if (displays.empty() || Clock::now() >= deadline) break;
    WakeMacDisplaysAfterPrivacy("CrossDeck privacy display restore finish");
    if (!tried_session_fallback) {
      RestoreDisplays(displays, preferred_scope);
      tried_session_fallback = (preferred_scope == kCGConfigureForSession);
    } else {
      RestoreDisplays(displays, kCGConfigureForSession);
    }
    if (preferred_scope != kCGConfigureForSession &&
        Clock::now() + std::chrono::seconds(2) >= deadline) {
      preferred_scope = kCGConfigureForSession;
    }
    std::this_thread::sleep_for(kRestoreFastInterval);
  }
  if (!displays.empty()) {
    LOG_WARN("Could not confirm recovery of {} macOS privacy outputs",
             displays.size());
  }
}

bool Isolated(CGDirectDisplayID target) {
  std::vector<CGDirectDisplayID> displays;
  if (!target || !OnlineDisplays(displays) || CGDisplayIsActive(target) != 1 ||
      CGDisplayIsInMirrorSet(target) != 0) {
    return false;
  }
  const auto session = CGSessionCopyCurrentDictionary();
  if (!session) return false;
  const bool on_console =
      CFDictionaryGetValue(session, kCGSessionOnConsoleKey) == kCFBooleanTrue;
  CFRelease(session);
  if (!on_console) return false;
  for (auto id : displays) {
    if (id != target && (CGDisplayIsActive(id) || CGDisplayIsInMirrorSet(id)))
      return false;
  }
  return true;
}

bool GuardConnected(int socket) {
  pollfd channel{socket, POLLIN, 0};
  int result;
  do {
    result = poll(&channel, 1, 0);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}

// Either a normal socket close or the original owner's death ends privacy.
// A forked child can retain the socket after the GUI has crashed.
int WatchGuardOwner() {
  const auto owner = getppid();
  if (owner <= 1) return -1;
  const int events = kqueue();
  if (events < 0) return -1;
  struct kevent changes[2]{};
  EV_SET(&changes[0], owner, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0,
         nullptr);
  EV_SET(&changes[1], kMacPrivacyGuardSocketFd, EVFILT_READ, EV_ADD, 0, 0,
         nullptr);
  if (kevent(events, changes, 2, nullptr, 0, nullptr) < 0 ||
      getppid() != owner) {
    close(events);
    return -1;
  }
  return events;
}

bool GuardReleased(int events, const timespec* timeout) {
  struct kevent event{};
  int count;
  do {
    count = kevent(events, nullptr, 0, &event, 1, timeout);
  } while (count < 0 && errno == EINTR);
  return count != 0;
}

// WindowServer publishes virtual targets and applies topology asynchronously.
template <class Predicate>
bool AwaitDisplay(int events, Clock::time_point deadline, Predicate ready) {
  const timespec no_wait{};
  while (!GuardReleased(events, &no_wait)) {
    if (ready()) return true;
    if (Clock::now() >= deadline) break;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.025, false);
  }
  return false;
}

int RunVirtualDisplayGuard(int events) {
  const auto deadline = Clock::now() + kSetupTimeout;
  CGDirectDisplayID target = 0;
  CFTypeRef owned_display = CreateMacPrivacyVirtualDisplay(target);
  if (!owned_display) return 1;

  std::vector<MacPrivacyOutput> displays;
  if (AwaitDisplay(events, deadline,
                   [&] { return CGDisplayIsOnline(target) == 1; }) &&
      GetEnabledDisplays(displays, target)) {
    // Use kCGConfigureForAppOnly consistently for both disable and in-guard
    // restore so WindowServer does not experience cross-scope tearing while
    // retaining automatic rollback if this guard process is SIGKILLed.
    if (SetDisplaysEnabled(displays, false, kCGConfigureForAppOnly) ==
            kCGErrorSuccess &&
        AwaitDisplay(events, deadline, [&] { return Isolated(target); }) &&
        WriteAllToGuardSocket(kMacPrivacyGuardSocketFd, &target, sizeof(target),
                              2000)) {
      GuardReleased(events, nullptr);
    }
    RestoreDisplays(displays, kCGConfigureForAppOnly);
    WakeMacDisplaysAfterPrivacy("CrossDeck privacy display guard restoring");
  }
  CFRelease(owned_display);
  // The GUI may already have exited. Verify physical outputs are online and
  // awake after retiring the virtual screen.
  FinishDisplayRestore(displays, kCGConfigureForAppOnly);
  return 0;
}
}  // namespace

bool IsMacVirtualDisplayOffSupported() {
  static const bool supported = []() -> bool {
    const bool has_cgs =
        dlsym(RTLD_DEFAULT, "CGSConfigureDisplayEnabled") != nullptr;
    const bool has_virtual_classes =
        NSClassFromString(@"CGVirtualDisplay") != nil &&
        NSClassFromString(@"CGVirtualDisplayDescriptor") != nil &&
        NSClassFromString(@"CGVirtualDisplayMode") != nil &&
        NSClassFromString(@"CGVirtualDisplaySettings") != nil;
    return has_cgs && has_virtual_classes;
  }();
  return supported;
}

bool MacPrivacyDisplayOff::Supported() {
  return IsMacVirtualDisplayOffSupported();
}

// Entry point for --mac-privacy-display-guard subprocess. Routes between
// zero-topology hardware blackout crash recovery and legacy virtual-display
// isolation based on the initial packet header sent by the parent process.
int RunMacPrivacyDisplayGuard() {
  int kind = 0;
  socklen_t size = sizeof(kind);
  if (getsockopt(kMacPrivacyGuardSocketFd, SOL_SOCKET, SO_TYPE, &kind, &size) ||
      kind != SOCK_STREAM) {
    return 1;
  }
  int no_sigpipe = 1;
  if (setsockopt(kMacPrivacyGuardSocketFd, SOL_SOCKET, SO_NOSIGPIPE,
                 &no_sigpipe, sizeof(no_sigpipe))) {
    return 1;
  }
  const int events = WatchGuardOwner();
  if (events < 0) return 1;

  MacGuardPacketHeader header{};
  int exit_code = 1;
  if (ReadExactFromGuardSocket(kMacPrivacyGuardSocketFd, &header,
                               sizeof(header), 5000) &&
      IsValidMacGuardPacketHeader(header)) {
    if (header.mode == kMacGuardModeHardwareBlackout) {
      exit_code = RunMacHardwareBlackoutGuard(events, kMacPrivacyGuardSocketFd,
                                              header.count);
    } else if (header.mode == kMacGuardModeVirtualDisplay) {
      exit_code = RunVirtualDisplayGuard(events);
    }
  }
  close(events);
  return exit_code;
}

MacPrivacyDisplayOff::~MacPrivacyDisplayOff() {
  Stop();
  FinishDisplayRestore(previous_displays_, kCGConfigureForSession);
}

bool MacPrivacyDisplayOff::Start(std::string& error) {
  if (!IsMacVirtualDisplayOffSupported()) {
    error = "macOS virtual display isolation API is unavailable on this system";
    return false;
  }
  if (!recovered()) {
    error = "Previous macOS privacy display cleanup is still pending";
    return false;
  }
  // The parent can repair the outputs even if the guard dies during setup.
  std::vector<MacPrivacyOutput> displays;
  if (!GetEnabledDisplays(displays)) {
    error = "Cannot enumerate macOS displays before privacy";
    return false;
  }
  int fd = -1;
  pid_t child = -1;
  if (!SpawnMacPrivacyGuardProcess(fd, child, error)) return false;

  const MacGuardPacketHeader header{kMacGuardModeVirtualDisplay, 0};
  if (!WriteAllToGuardSocket(fd, &header, sizeof(header), 2000)) {
    shutdown(fd, SHUT_RDWR);
    close(fd);
    kill(child, SIGKILL);
    while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
    error = "Cannot hand off mode to macOS display guard";
    return false;
  }

  previous_displays_ = std::move(displays);
  child_ = child;
  socket_ = fd;
  target_ = 0;
  guard_target_ = 0;
  target_bytes_ = 0;
  start_deadline_ = Clock::now() + kSetupTimeout;
  return true;
}

bool MacPrivacyDisplayOff::PollStart() {
  // Return to the input tap's run loop between reads, even for a partial ID.
  if (target_bytes_ < sizeof(guard_target_)) {
    auto* bytes = reinterpret_cast<char*>(&guard_target_);
    const auto count = recv(socket_, bytes + target_bytes_,
                            sizeof(guard_target_) - target_bytes_,
                            MSG_DONTWAIT);
    if (count < 0) {
      const bool pending =
          errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
      return pending && Clock::now() < start_deadline_;
    }
    if (count == 0) return false;
    target_bytes_ += static_cast<size_t>(count);
    if (target_bytes_ < sizeof(guard_target_))
      return Clock::now() < start_deadline_;
  }
  // The parent's topology can still be settling when the guard sends its ID.
  if (!guard_target_ || !GuardConnected(socket_)) return false;
  if (!Isolated(guard_target_)) return Clock::now() < start_deadline_;
  target_ = guard_target_;
  return true;
}

bool MacPrivacyDisplayOff::Healthy() const {
  return running() && GuardConnected(socket_) && Isolated(target_);
}

void MacPrivacyDisplayOff::Stop() {
  if (socket_ >= 0) {
    shutdown(socket_, SHUT_RDWR);
    close(socket_);
    socket_ = -1;
    target_ = 0;
    guard_target_ = 0;
    target_bytes_ = 0;
  }
  if (child_ > 0) {
    const auto deadline = Clock::now() + std::chrono::seconds(7);
    while (true) {
      const auto result = waitpid(child_, nullptr, WNOHANG);
      if (result == child_ || (result < 0 && errno != EINTR)) break;
      if (Clock::now() >= deadline) {
        kill(child_, SIGKILL);
        while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
        break;
      }
      usleep(10000);
    }
    child_ = -1;
    recovery_started_ = Clock::now();
    next_restore_ = recovery_started_;
    WakeMacDisplaysAfterPrivacy("CrossDeck privacy display stop");
  }
  const auto now = Clock::now();
  if (previous_displays_.empty() || now < next_restore_) return;
  const bool settled = now - recovery_started_ >= kExternalDetachGrace;
  RemoveRestoredDisplays(previous_displays_, settled);
  if (!previous_displays_.empty()) {
    RestoreDisplays(previous_displays_, kCGConfigureForSession);
    WakeMacDisplaysAfterPrivacy("CrossDeck privacy display restore retry");
  }
  const bool fast_phase = now - recovery_started_ < std::chrono::seconds(6);
  next_restore_ = Clock::now() + (settled ? kExternalDetachGrace
                                          : (fast_phase ? kRestoreFastInterval
                                                        : kRestoreSlowInterval));
}
}  // namespace crossdesk
