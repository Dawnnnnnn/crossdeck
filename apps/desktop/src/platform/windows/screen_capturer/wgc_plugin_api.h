/*
 * @Author: DI JUNKUN
 * @Date: 2026-03-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WGC_PLUGIN_API_H_
#define _WGC_PLUGIN_API_H_

#include <cstddef>
#include <cstdint>

#include "screen_capturer.h"

namespace crossdesk {
class ScreenCapturer;
}

#if defined(_WIN32) && defined(CROSSDESK_WGC_PLUGIN_BUILD)
#define CROSSDESK_WGC_PLUGIN_API __declspec(dllexport)
#else
#define CROSSDESK_WGC_PLUGIN_API
#endif

extern "C" {
using CrossDeskWgcReadFrameRate = int (*)(const void* context);

// POD snapshot exchanged across the wgc_plugin.dll boundary for single-window
// RemoteApp capture without altering ScreenCapturer's virtual ABI.
struct CrossDeskWgcWindowState {
  uint32_t struct_size;
  uint64_t hwnd;
  // DWMWA_EXTENDED_FRAME_BOUNDS in physical virtual-desktop pixels.
  int32_t left;
  int32_t top;
  int32_t width;
  int32_t height;
  // Raw GetWindowRect in physical virtual-desktop pixels.
  int32_t raw_left;
  int32_t raw_top;
  int32_t raw_width;
  int32_t raw_height;
  // Latest even-aligned encoded output frame dimensions.
  int32_t frame_width;
  int32_t frame_height;
  bool closed;
  bool minimized;
  bool active;
  bool maximized;
  int32_t frame_left;
  int32_t frame_top;
  int32_t frame_bounds_width;
  int32_t frame_bounds_height;
  bool has_popup;
};

// POD dirty rectangle exchanged across the wgc_plugin.dll C ABI boundary.
struct CrossDeskCaptureDirtyRect {
  int32_t left;
  int32_t top;
  int32_t right;
  int32_t bottom;
};

CROSSDESK_WGC_PLUGIN_API crossdesk::ScreenCapturer*
CrossDeskCreateWgcCapturer();
CROSSDESK_WGC_PLUGIN_API void CrossDeskDestroyWgcCapturer(
    crossdesk::ScreenCapturer* capturer);
// Optional extensions; they do not change ScreenCapturer's virtual ABI.
CROSSDESK_WGC_PLUGIN_API crossdesk::ScreenCapturer*
CrossDeskCreateWgcCapturerWithFrameRate(CrossDeskWgcReadFrameRate read_rate,
                                        const void* context);
CROSSDESK_WGC_PLUGIN_API crossdesk::ScreenCapturer*
CrossDeskCreateWgcWindowCapturer(uint64_t hwnd,
                                 CrossDeskWgcReadFrameRate read_rate,
                                 const void* context);
CROSSDESK_WGC_PLUGIN_API int CrossDeskSetWgcTargetWindow(
    crossdesk::ScreenCapturer* capturer, uint64_t hwnd);
CROSSDESK_WGC_PLUGIN_API bool CrossDeskGetWgcWindowState(
    crossdesk::ScreenCapturer* capturer, CrossDeskWgcWindowState* out_state);
CROSSDESK_WGC_PLUGIN_API int CrossDeskSetWgcCursorCapture(
    crossdesk::ScreenCapturer* capturer, bool enabled);
CROSSDESK_WGC_PLUGIN_API bool CrossDeskWgcFrameCapturesCursor();
CROSSDESK_WGC_PLUGIN_API bool CrossDeskWgcFrameIsRepeat();
CROSSDESK_WGC_PLUGIN_API bool CrossDeskWgcFrameBounds(
    int32_t* left, int32_t* top, int32_t* width, int32_t* height,
    bool* has_popup);
CROSSDESK_WGC_PLUGIN_API void CrossDeskSetWgcPointerRefresh(
    crossdesk::ScreenCapturer* capturer, bool enabled);
CROSSDESK_WGC_PLUGIN_API void CrossDeskSetWgcNativeOutput(
    crossdesk::ScreenCapturer* capturer, bool enabled);
CROSSDESK_WGC_PLUGIN_API void CrossDeskSetWgcSoftwareDevice(
    crossdesk::ScreenCapturer* capturer, bool enabled);
CROSSDESK_WGC_PLUGIN_API bool CrossDeskSetWgcTrueColor444(
    crossdesk::ScreenCapturer* capturer, bool enabled);
CROSSDESK_WGC_PLUGIN_API bool CrossDeskSupportsWgcTrueColor444(
    crossdesk::ScreenCapturer* capturer);
CROSSDESK_WGC_PLUGIN_API bool CrossDeskSetWgcHdrPassthrough(
    crossdesk::ScreenCapturer* capturer, bool enabled);
CROSSDESK_WGC_PLUGIN_API bool CrossDeskGetWgcHdrMetadata(
    crossdesk::ScreenCapturer* capturer, MiniRtcHdrMetadata* out_metadata);
CROSSDESK_WGC_PLUGIN_API bool CrossDeskConsumeWgcDirtyRects(
    crossdesk::ScreenCapturer* capturer, CrossDeskCaptureDirtyRect* out_rects,
    uint32_t capacity, uint32_t* out_count);
}

namespace crossdesk {
inline bool CrossDeskWgcWindowStateHasMaximized(
    const CrossDeskWgcWindowState& state) {
  return state.struct_size >=
         offsetof(CrossDeskWgcWindowState, maximized) + sizeof(bool);
}
inline bool CrossDeskWgcWindowStateHasFrameBounds(
    const CrossDeskWgcWindowState& state) {
  return state.struct_size >=
         offsetof(CrossDeskWgcWindowState, has_popup) + sizeof(bool);
}
}  // namespace crossdesk

#endif
