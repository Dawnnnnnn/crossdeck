/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PRIVACY_HARDWARE_BLACKOUT_H_
#define _PRIVACY_HARDWARE_BLACKOUT_H_

#include <CoreGraphics/CoreGraphics.h>
#include <sys/types.h>

#include <string>
#include <vector>

#include "privacy_guard_protocol.h"

namespace crossdesk {

bool IsPhysicalMacDisplay(CGDirectDisplayID id);
bool EnumerateOnlinePhysicalMacDisplays(std::vector<CGDirectDisplayID>& out);
bool HasOnlinePhysicalMacDisplays();
bool HasMacHardwareBlackoutSupport();
bool HasMacAppleSiliconDdcSupport();
size_t PowerOffExternalMacDisplaysDdc();
size_t WakeExternalMacDisplaysDdc();

bool TryGetMacDisplayBrightness(CGDirectDisplayID id, float& brightness,
                                MacBrightnessBackend& backend);
bool SetMacDisplayBrightness(
    CGDirectDisplayID id, float brightness,
    MacBrightnessBackend preferred = MacBrightnessBackend::kNone);
bool ApplyMacDisplayBlackGamma(CGDirectDisplayID id);
void RestoreMacDisplayGamma();
void WakeMacDisplaysAfterPrivacy(const char* reason);
void RestoreMacHardwareBlackoutDisplays(
    const std::vector<MacSavedDisplayBrightness>& saved,
    const char* wake_reason);

// Runs inside the --mac-privacy-display-guard subprocess when started in
// hardware-blackout mode. Restores original brightness and ColorSync gamma
// immediately if the parent process exits or crashes without disarming.
int RunMacHardwareBlackoutGuard(int kq_events, int guard_socket,
                                uint32_t initial_count);

// Shared socket I/O helpers for the macOS privacy guard subprocess.
bool WriteAllToGuardSocket(int fd, const void* data, size_t size,
                           int timeout_ms);
bool ReadExactFromGuardSocket(int fd, void* data, size_t size, int timeout_ms);
bool SpawnMacPrivacyGuardProcess(int& out_socket, pid_t& out_child,
                                 std::string& error);

// Zero-topology hardware display blackout engine for macOS display_off mode:
// lowers panel backlight brightness to 0.0, zeroes hardware output LUT gamma
// across all online physical displays, and arms an out-of-process crash guard
// to guarantee full restoration on parent crash or SIGKILL.
class MacPrivacyHardwareBlackout {
 public:
  ~MacPrivacyHardwareBlackout();

  bool StartGuard(std::string& error);
  bool Engage(std::string& error);
  bool Maintain();
  void ReapplyGammaNow();
  void Stop();

  bool guard_running() const { return socket_ >= 0; }
  bool engaged() const { return engaged_; }
  bool recovered() const { return !engaged_ && socket_ < 0 && child_ <= 0; }

 private:
  bool SyncSavedDisplaysToGuard(int timeout_ms);
  void CleanupGuardProcess(bool disarm);

  int socket_ = -1;
  pid_t child_ = -1;
  bool engaged_ = false;
  std::vector<MacSavedDisplayBrightness> saved_;
};

}  // namespace crossdesk

#endif  // _PRIVACY_HARDWARE_BLACKOUT_H_
