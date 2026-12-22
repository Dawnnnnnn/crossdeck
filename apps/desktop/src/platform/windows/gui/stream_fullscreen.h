/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-05
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _STREAM_FULLSCREEN_H_
#define _STREAM_FULLSCREEN_H_

#include <windows.h>

namespace crossdesk {

class WindowsStreamFullscreen {
 public:
  template <typename Component>
  void Set(Component& component, bool fullscreen,
           bool direct_scanout_active = false) {
    auto& window = component.window();
    if (!fullscreen)
      component.set_fullscreen_top_padding(
          Update(window.win32_hwnd(), false, false));
    window.set_fullscreen(fullscreen);
    if (fullscreen)
      component.set_fullscreen_top_padding(
          Update(window.win32_hwnd(), true, direct_scanout_active));
  }

  // Returns true when the first physical row of the client area is clipped.
  // When DirectScanout is active (explicitly or via SetDirectScanoutBypass),
  // clears SetWindowRgn and snaps to exact monitor bounds to unlock D3D11
  // Hardware Independent Flip.
  bool Update(HWND window, bool fullscreen, bool direct_scanout_active = false);

  // Registers or clears the DirectScanout bypass flag for |window|.
  static void SetDirectScanoutBypass(HWND window, bool active);
  static bool IsDirectScanoutBypassActive(HWND window);

  // Immediately updates the bypass registry and removes/restores the 1px
  // fullscreen SetWindowRgn clip for |window|. Returns true if the 1px clip
  // is currently applied after the call.
  static bool SyncFullscreenRegionForDirectScanout(HWND window,
                                                   bool direct_scanout_active);

 private:
  HWND clipped_window_ = nullptr;
  RECT clipped_bounds_{};
};

}  // namespace crossdesk

#endif
