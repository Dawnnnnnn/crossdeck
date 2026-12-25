/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-27
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _HEADLESS_DISPLAY_H_
#define _HEADLESS_DISPLAY_H_

#include <CoreGraphics/CGDirectDisplay.h>

#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

namespace crossdesk {

// Owned by the desktop device manager. All operations run on its UI thread.
class MacHeadlessDisplay {
 public:
  MacHeadlessDisplay() = default;
  ~MacHeadlessDisplay();
  MacHeadlessDisplay(const MacHeadlessDisplay&) = delete;
  MacHeadlessDisplay& operator=(const MacHeadlessDisplay&) = delete;

  static const char* NameFor(CGDirectDisplayID id);
  static bool IsPrivacyDisplay(CGDirectDisplayID id);
  // Dynamically injects an arbitrary aspect-ratio or HiDPI 2x Retina mode into
  // CrossDeck's active headless CGVirtualDisplay (callable from display
  // resolution matching on any thread; applies settings synchronously).
  static bool InjectCustomModeForDisplay(CGDirectDisplayID id, uint32_t width,
                                         uint32_t height, int refresh_hz = 60,
                                         bool hidpi = true);

  void SetHiDpiEnabled(bool enabled);
  bool IsHiDpiEnabled() const { return hidpi_enabled_; }
  bool RequestCustomMode(uint32_t width, uint32_t height, int refresh_hz = 60,
                         bool hidpi = true);
  void Update(bool enabled, bool capturing, int frame_rate = 60);
  void Release();

 private:
  CFTypeRef display_ = nullptr;
  CGDirectDisplayID display_id_ = kCGNullDirectDisplay;
  bool hidpi_enabled_ = true;
  uint32_t preferred_width_ = 1920u;
  uint32_t preferred_height_ = 1080u;
  int preferred_refresh_hz_ = 60;
  std::vector<std::pair<uint32_t, uint32_t>> custom_resolutions_;
  std::chrono::steady_clock::time_point next_check_{};
  std::chrono::steady_clock::time_point release_after_{};
};

// Caller owns the returned display until CFRelease.
CFTypeRef CreateMacPrivacyVirtualDisplay(CGDirectDisplayID& id,
                                         bool hidpi = false);

}  // namespace crossdesk

#endif
