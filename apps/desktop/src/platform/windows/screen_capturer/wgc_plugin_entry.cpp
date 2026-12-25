#include <mutex>

#include "captured_cursor_state.h"
#include "path_manager.h"
#include "rd_log.h"
#include "screen_capturer_wgc.h"
#include "wgc_plugin_api.h"

namespace {

void InitializePluginLogger() {
  static std::once_flag once;
  std::call_once(once, []() {
    crossdesk::PathManager path_manager("CrossDeck");
    crossdesk::InitLogger(path_manager.GetLogPath(), "crossdesk-wgc");
  });
}

}  // namespace

extern "C" {

crossdesk::ScreenCapturer* CrossDeskCreateWgcCapturer() {
  return CrossDeskCreateWgcCapturerWithFrameRate(nullptr, nullptr);
}

crossdesk::ScreenCapturer* CrossDeskCreateWgcCapturerWithFrameRate(
    CrossDeskWgcReadFrameRate read_rate, const void* context) {
  InitializePluginLogger();
  return new crossdesk::ScreenCapturerWgc(read_rate, context);
}

crossdesk::ScreenCapturer* CrossDeskCreateWgcWindowCapturer(
    uint64_t hwnd, CrossDeskWgcReadFrameRate read_rate, const void* context) {
  InitializePluginLogger();
  const auto target =
      reinterpret_cast<HWND>(static_cast<uintptr_t>(hwnd));
  return new crossdesk::ScreenCapturerWgc(read_rate, context, target);
}

int CrossDeskSetWgcTargetWindow(crossdesk::ScreenCapturer* capturer,
                                uint64_t hwnd) {
  if (!capturer) return -1;
  const auto target =
      reinterpret_cast<HWND>(static_cast<uintptr_t>(hwnd));
  return static_cast<crossdesk::ScreenCapturerWgc*>(capturer)->SetTargetWindow(
      target);
}

bool CrossDeskGetWgcWindowState(crossdesk::ScreenCapturer* capturer,
                                CrossDeskWgcWindowState* out_state) {
  if (!capturer || !out_state) return false;
  return static_cast<crossdesk::ScreenCapturerWgc*>(capturer)->GetWindowState(
      out_state);
}

void CrossDeskDestroyWgcCapturer(crossdesk::ScreenCapturer* capturer) {
  delete capturer;
}

int CrossDeskSetWgcCursorCapture(crossdesk::ScreenCapturer* capturer, bool enabled) {
  return static_cast<crossdesk::ScreenCapturerWgc*>(capturer)->SetCursorCapture(enabled);
}

void CrossDeskSetWgcPointerRefresh(crossdesk::ScreenCapturer* capturer, bool enabled) {
  static_cast<crossdesk::ScreenCapturerWgc*>(capturer)->SetPointerRefresh(enabled);
}

void CrossDeskSetWgcNativeOutput(crossdesk::ScreenCapturer* capturer, bool enabled) {
  static_cast<crossdesk::ScreenCapturerWgc*>(capturer)->SetNativeOutput(enabled);
}

void CrossDeskSetWgcSoftwareDevice(crossdesk::ScreenCapturer* capturer,
                                   bool enabled) {
  if (!capturer) return;
  static_cast<crossdesk::ScreenCapturerWgc*>(capturer)->SetSoftwareDevice(
      enabled);
}

bool CrossDeskSetWgcTrueColor444(crossdesk::ScreenCapturer* capturer,
                                 bool enabled) {
  if (!capturer) return false;
  return static_cast<crossdesk::ScreenCapturerWgc*>(capturer)
      ->SetTrueColor444Enabled(enabled);
}

bool CrossDeskSupportsWgcTrueColor444(crossdesk::ScreenCapturer* capturer) {
  if (!capturer) return false;
  return static_cast<crossdesk::ScreenCapturerWgc*>(capturer)
      ->SupportsTrueColor444Capture();
}

bool CrossDeskSetWgcHdrPassthrough(crossdesk::ScreenCapturer* capturer,
                                   bool enabled) {
  if (!capturer) return false;
  return static_cast<crossdesk::ScreenCapturerWgc*>(capturer)
      ->SetHdrPassthroughEnabled(enabled);
}

bool CrossDeskGetWgcHdrMetadata(crossdesk::ScreenCapturer* capturer,
                                MiniRtcHdrMetadata* out_metadata) {
  if (!capturer) return false;
  if (!out_metadata) {
    return static_cast<crossdesk::ScreenCapturerWgc*>(capturer)
        ->IsCurrentDisplayHdr();
  }
  return static_cast<crossdesk::ScreenCapturerWgc*>(capturer)
      ->GetCurrentDisplayHdrMetadata(out_metadata);
}

bool CrossDeskConsumeWgcDirtyRects(crossdesk::ScreenCapturer* capturer,
                                   CrossDeskCaptureDirtyRect* out_rects,
                                   uint32_t capacity, uint32_t* out_count) {
  if (out_count) *out_count = 0;
  if (!capturer || !out_count) return false;
  std::vector<crossdesk::CaptureDirtyRect> rects;
  if (!static_cast<crossdesk::ScreenCapturerWgc*>(capturer)
           ->ConsumeLatestDirtyRects(rects) ||
      rects.empty()) {
    return false;
  }
  const uint32_t total = static_cast<uint32_t>(rects.size());
  *out_count = total;
  if (out_rects && capacity > 0) {
    const uint32_t copy_count = total < capacity ? total : capacity;
    for (uint32_t i = 0; i < copy_count; ++i) {
      out_rects[i] = {rects[i].left, rects[i].top, rects[i].right,
                      rects[i].bottom};
    }
  }
  return true;
}

bool CrossDeskWgcFrameIsRepeat() {
  return crossdesk::current_capture_frame.repeated;
}

bool CrossDeskWgcFrameCapturesCursor() {
  return crossdesk::current_capture_frame.cursor_embedded;
}

bool CrossDeskWgcFrameBounds(int32_t* left, int32_t* top, int32_t* width,
                             int32_t* height, bool* has_popup) {
  const auto& bounds = crossdesk::current_wgc_frame_bounds;
  if (!bounds.valid || bounds.width <= 0 || bounds.height <= 0) {
    if (has_popup) *has_popup = false;
    return false;
  }
  if (left) *left = bounds.left;
  if (top) *top = bounds.top;
  if (width) *width = bounds.width;
  if (height) *height = bounds.height;
  if (has_popup) *has_popup = bounds.has_popup;
  return true;
}
}
