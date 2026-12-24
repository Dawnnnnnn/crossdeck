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

bool CrossDeskWgcFrameIsRepeat() {
  return crossdesk::current_capture_frame.repeated;
}

bool CrossDeskWgcFrameCapturesCursor() {
  return crossdesk::current_capture_frame.cursor_embedded;
}
}
