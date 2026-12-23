/*
 *  Copyright (c) 2024 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "screen_capturer_sck.h"
#include "display_topology_mac.h"
#include "../virtual_display/headless_display.h"

#include <AppKit/AppKit.h>
#include <ApplicationServices/ApplicationServices.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <IOSurface/IOSurface.h>
#include <ScreenCaptureKit/ScreenCaptureKit.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <unordered_set>
#include <vector>
#include "display_info.h"
#include <display_stream_id.h>
#include "rd_log.h"
#include "sdr_color.h"
#include "video_resolution_limit.h"
#include "privacy_controller.h"
#include "../privacy/privacy_capture_state.h"
#include <algorithm>

using namespace crossdesk;

class ScreenCapturerSckImpl;

static const int kFullDesktopScreenId = -1;
static constexpr auto kCaptureStartTimeout = std::chrono::seconds(5);

enum class CaptureInterruption { failure, display_loss, user_stop };

static CaptureInterruption ClassifyCaptureError(NSError* error) {
  if ([error.domain isEqualToString:SCStreamErrorDomain]) {
    if (error.code == SCStreamErrorUserStopped) return CaptureInterruption::user_stop;
    if (error.code == SCStreamErrorNoCaptureSource || error.code == SCStreamErrorNoDisplayList)
      return CaptureInterruption::display_loss;
  }
  return CaptureInterruption::failure;
}

static std::string NSErrorToString(NSError *error) {
  if (!error) {
    return "";
  }

  const char *description = [error.localizedDescription UTF8String];
  const char *domain = [error.domain UTF8String];
  return std::string(domain ? domain : "NSError") + ":" +
      std::to_string(error.code) + " " + (description ? description : "");
}

static void RetainCapturedPixelBuffer(void *owner) {
  if (owner) {
    CVPixelBufferRetain(static_cast<CVPixelBufferRef>(owner));
  }
}

static void ReleaseCapturedPixelBuffer(void *owner) {
  if (owner) {
    CVPixelBufferRelease(static_cast<CVPixelBufferRef>(owner));
  }
}

static int CopyCapturedPixelBufferToNv12(void *owner, uint8_t *destination,
                                         size_t destination_size) {
  auto pixel_buffer = static_cast<CVPixelBufferRef>(owner);
  if (!pixel_buffer || !destination ||
      !CVPixelBufferIsPlanar(pixel_buffer) ||
      CVPixelBufferGetPlaneCount(pixel_buffer) < 2) {
    return -1;
  }
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(pixel_buffer);
  if (pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
      pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
    return -1;
  }

  const size_t width = CVPixelBufferGetWidth(pixel_buffer);
  const size_t height = CVPixelBufferGetHeight(pixel_buffer);
  const size_t required_size = width * height * 3U / 2U;
  if (destination_size < required_size ||
      CVPixelBufferLockBaseAddress(pixel_buffer,
                                   kCVPixelBufferLock_ReadOnly) !=
          kCVReturnSuccess) {
    return -1;
  }

  const auto *y_plane = static_cast<const uint8_t *>(
      CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
  const auto *uv_plane = static_cast<const uint8_t *>(
      CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
  const size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
  const size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
  int result = 0;
  if (!y_plane || !uv_plane || y_stride < width || uv_stride < width) {
    result = -1;
  } else {
    for (size_t row = 0; row < height; ++row) {
      std::memcpy(destination + row * width, y_plane + row * y_stride, width);
    }
    uint8_t *uv_destination = destination + width * height;
    for (size_t row = 0; row < height / 2U; ++row) {
      std::memcpy(uv_destination + row * width,
                  uv_plane + row * uv_stride, width);
    }
  }
  CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
  if (result == 0) {
    CFTypeRef matrix = CVBufferCopyAttachment(
        pixel_buffer, kCVImageBufferYCbCrMatrixKey, nullptr);
    const minirtc::SdrColor color{
        pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        matrix && CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)};
    if (matrix) CFRelease(matrix);
    color.Normalize(destination, width, height);
  }
  return result;
}

// The ScreenCaptureKit API was available in macOS 12.3, but full-screen capture
// was reported to be broken before macOS 13 - see http://crbug.com/40234870.
// `SCContentFilter.contentRect`, `SCContentFilter.pointPixelScale`, and
// `SCStreamConfiguration.captureResolution` require macOS 14. This capturer
// runs on macOS 13+, so derive display geometry from CoreGraphics instead.
@interface SckHelper : NSObject <SCStreamDelegate, SCStreamOutput>

- (instancetype)initWithCapturer:(ScreenCapturerSckImpl *)capturer;

- (void)onShareableContentCreated:(SCShareableContent *)content generation:(uint64_t)generation
                       revision:(uint64_t)revision error:(NSError*)error;

// Called just before the capturer is destroyed. This avoids a dangling pointer,
// and prevents any new calls into a deleted capturer. If any method-call on the
// capturer is currently running on a different thread, this blocks until it
// completes.
- (void)releaseCapturer;
- (void)privacyCoversChanged:(NSNotification*)notification;
- (void)scheduleHealthCheck:(uint64_t)session;
- (void)scheduleDeferredFlush:(uint64_t)generation
                      delayNs:(int64_t)delay_ns
                      onQueue:(dispatch_queue_t)queue;
- (void)configurationFinished:(SCStream*)stream generation:(uint64_t)generation
                     revision:(uint64_t)revision complete:(BOOL)complete
                configuration:(SCStreamConfiguration*)configuration error:(NSError*)error;
@end

class ScreenCapturerSckImpl : public ScreenCapturerSckBackend {
 public:
  explicit ScreenCapturerSckImpl();

  ScreenCapturerSckImpl(const ScreenCapturerSckImpl &) = delete;
  ScreenCapturerSckImpl &operator=(const ScreenCapturerSckImpl &) = delete;
  ~ScreenCapturerSckImpl();

 public:
  int Init(const int fps, cb_desktop_data cb) override;
  void SetCaptureFrameRate(int fps) override;
  void SetPrivacyController(PrivacyController* privacy) override { privacy_ = privacy; }

  int Start(bool show_cursor) override;

  int SwitchTo(int monitor_index) override;

  int Destroy() override;

  int Stop() override;

  int Pause(int monitor_index) override { return 0; }

  int Resume(int monitor_index) override { return 0; }

  std::vector<DisplayInfo> GetDisplayInfoList() override {
    std::lock_guard<std::mutex> lock(lock_);
    auto displays = display_info_list_;
    if (capture_requested_ && !stream_running_ && !displays.empty()) {
      // Preserve the negotiated slot, but suspend input until SCK has a target.
      auto& target = displays[current_monitor_index_];
      target = DisplayInfo(nullptr, target.name, false, 0, 0, 0, 0);
    }
    return displays;
  }
  int ResetToInitialMonitor() override;
  bool RefreshIdleDisplays(const std::function<bool(size_t)>& accept) override;
  int SetTargetWindow(uint64_t window_id) override;
  uint64_t TargetWindowId() const override;
  bool GetWindowState(MacRemoteAppWindowState* out_state) const override;

 private:
  std::vector<DisplayInfo> display_info_list_;
  std::map<int, CGDirectDisplayID> display_id_map_;
  int fps_ = 60;
  bool show_cursor_ = false;
  bool capture_requested_ = false;
  // Start() accepts an asynchronous request. Only its completion marks the
  // native stream running; recovery stays active until Stop()/Destroy().
  bool stream_running_ = false;
  bool received_frame_ = false;
  bool recovery_pending_ = false;
  bool awaiting_recovery_filter_ = false;
  unsigned recovery_attempt_ = 0;
  uint64_t capture_session_ = 0;
  using Clock = std::chrono::steady_clock;
  Clock::time_point capture_attempt_started_{};
  Clock::time_point configuration_started_{};
  Clock::time_point suspended_since_{};
  Clock::time_point next_recovery_{};
  Clock::time_point refresh_displays_after_{};
  // ARC holds one SCK surface for late viewers and receiver recovery.
  id __strong idle_image_ = nil;
  Clock::time_point last_delivery_{};
  bool software_pacing_ = false;
  double pacing_tokens_ = 1.0;
  Clock::time_point pacing_last_update_{};
  id __strong deferred_image_ = nil;
  uint64_t deferred_generation_ = 0;
  uint64_t scheduled_flush_generation_ = 0;
  dispatch_queue_t sample_queue_ = nil;
  void SetCaptureDisplays(const std::vector<CGDirectDisplayID>& display_ids);
  bool invalid_stream_id_logged_ = false;
  bool native_output_logged_ = false;
  // Only the primary capturer owns privacy transitions. Independent streams
  // follow the published covers and must keep their requested physical target.
  PrivacyController* privacy_ = nullptr;
  uint64_t configuration_generation_ = 0;
  bool configuration_in_flight_ = false;
  bool reconfigure_pending_ = false;
  SCStreamConfiguration* __strong applied_configuration_ = nil;
  uint64_t applied_filter_revision_ = 0;

 public:
  // Called by SckHelper when shareable content is returned by ScreenCaptureKit. `content` will be
  // nil if an error occurred. May run on an arbitrary thread.
  void OnShareableContentCreated(SCShareableContent *content, uint64_t generation,
                                uint64_t revision, NSError* error);
  void ConfigurationFinished(SCStream* source, uint64_t generation, uint64_t revision,
                             bool complete, SCStreamConfiguration* configuration,
                             NSError* error);
  void RetryPrivacyFilter();
  bool CheckCaptureHealth(uint64_t session);
  void CaptureConfigurationChanged() { StartOrReconfigureCapturer(); }
  void ScreenParametersChanged(CGDirectDisplayID retired) {
    {
      std::lock_guard lock(lock_);
      refresh_displays_after_ = Clock::now() + std::chrono::seconds(2);
      idle_image_ = nil;
      deferred_image_ = nil;
      ++deferred_generation_;
      pacing_tokens_ = 1.0;
      pacing_last_update_ = {};
      // Drop the retired input target even if SCK is stopped or still
      // enumerating. Keep the negotiated slots until the idle refresh.
      if (retired && CGDisplayIsOnline(retired) != 1) {
        if (current_display_ == retired) current_display_ = kCGNullDirectDisplay;
        for (auto& [slot, mapped] : display_id_map_) {
          if (mapped == retired) mapped = kCGNullDirectDisplay;
          auto& info = display_info_list_[slot];
          if (reinterpret_cast<uintptr_t>(info.handle) == retired)
            info = DisplayInfo(nullptr, MakeDisplayStreamId(slot), false, 0, 0, 0, 0);
        }
      }
    }
    StartOrReconfigureCapturer();
  }
  void CaptureStopped(SCStream* source, NSError* error);
  void CaptureSuspended(SCStream* source);
  // Called by SckHelper to notify of a newly captured frame. May run on an arbitrary thread.
  void OnNewCVPixelBuffer(SCStream* source, CVPixelBufferRef pixelBuffer);
  void FlushDeferredFrame(uint64_t generation);

 private:
  // Called when starting the capturer or the configuration has changed (either from a
  // SwitchTo() call, or the screen-resolution has changed). This tells SCK to fetch new
  // shareable content, and the completion-handler will either start a new stream, or reconfigure
  // the existing stream. Runs on the caller's thread.
  void StartOrReconfigureCapturer();
  void RecoverCapture(uint64_t generation, const std::string& reason,
                      CaptureInterruption cause = CaptureInterruption::failure,
                      SCStream* stopped_stream = nil);
  // Helper object to receive Objective-C callbacks from ScreenCaptureKit and call into this C++
  // object. The helper may outlive this C++ instance, if a completion-handler is passed to
  // ScreenCaptureKit APIs and the C++ object is deleted before the handler executes.
  SckHelper *__strong helper_ = nil;
  // Callback for returning captured frames to the caller. ScreenCaptureKit may
  // invoke it on its sample-handler queue.
  cb_desktop_data _on_data = nullptr;
  // Guards some variables that may be accessed on different threads.
  mutable std::mutex lock_;
  // Provides captured desktop frames.
  SCStream *__strong stream_ = nil;
  // Currently selected display, or 0 if the full desktop is selected. This capturer does not
  // support full-desktop capture, and will fall back to the first display.
  CGDirectDisplayID current_display_ = 0;
  bool capturing_privacy_display_ = false;
  int initial_monitor_index_ = 0;
  int current_monitor_index_ = 0;
  std::string current_stream_id_;
  // Single-window RemoteApp state (0 means regular display capture).
  uint64_t target_window_id_ = 0;
  MacRemoteAppWindowState window_state_{};
  Clock::time_point last_window_bounds_poll_{};

  void HandleWindowClosedLocked(SCStream *__strong& stream_to_stop,
                                cb_desktop_data& callback_to_notify);
};

static std::string NSStringToUtf8(NSString *value) {
  if (!value || value.length == 0) return "";
  const char *utf8 = value.UTF8String;
  return utf8 ? utf8 : "";
}

static double GetDisplayRefreshRate(CGDirectDisplayID display_id,
                                    CGDisplayModeRef mode);

struct ScopedCFRef {
  CFTypeRef ref = nullptr;
  explicit ScopedCFRef(CFTypeRef value = nullptr) : ref(value) {}
  ~ScopedCFRef() {
    if (ref) CFRelease(ref);
  }
  ScopedCFRef(const ScopedCFRef&) = delete;
  ScopedCFRef& operator=(const ScopedCFRef&) = delete;
  explicit operator bool() const { return ref != nullptr; }
};

static int ClampMacCoord(double value) {
  return static_cast<int>(std::clamp<int64_t>(
      static_cast<int64_t>(std::llround(value)), kMinRemoteAppCoord,
      kMaxRemoteAppCoord));
}

static int ClampMacDimension(double value) {
  return static_cast<int>(std::clamp<int64_t>(
      static_cast<int64_t>(std::llround(value)), 0, kMaxRemoteAppDimension));
}

static CGDirectDisplayID FindMacDisplayForRect(CGRect rect) {
  std::vector<CGDirectDisplayID> online;
  if (GetMacOnlineDisplays(online) && !online.empty()) {
    const CGPoint center =
        CGPointMake(CGRectGetMidX(rect), CGRectGetMidY(rect));
    CGDirectDisplayID best_id = kCGNullDirectDisplay;
    CGFloat best_area = -1.0;
    for (CGDirectDisplayID id : online) {
      const CGRect bounds = CGDisplayBounds(id);
      if (CGRectContainsPoint(bounds, center)) return id;
      const CGRect inter = CGRectIntersection(bounds, rect);
      const CGFloat area =
          CGRectIsNull(inter) ? 0.0 : inter.size.width * inter.size.height;
      if (area > best_area) {
        best_area = area;
        best_id = id;
      }
    }
    if (best_id != kCGNullDirectDisplay) return best_id;
  }
  return CGMainDisplayID();
}

static double GetMacBackingScaleForDisplay(CGDirectDisplayID display_id,
                                           double* out_refresh_hz = nullptr) {
  double scale = 1.0;
  double hz = 60.0;
  if (display_id != kCGNullDirectDisplay) {
    if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id)) {
      const size_t mode_width = CGDisplayModeGetWidth(mode);
      const size_t pixel_width = CGDisplayModeGetPixelWidth(mode);
      if (mode_width > 0 && pixel_width > 0) {
        scale = static_cast<double>(pixel_width) /
                static_cast<double>(mode_width);
      }
      hz = GetDisplayRefreshRate(display_id, mode);
      CGDisplayModeRelease(mode);
    } else {
      hz = GetDisplayRefreshRate(display_id, nullptr);
    }
  }
  if (!(scale >= 1.0 && std::isfinite(scale))) {
    @autoreleasepool {
      for (NSScreen *screen in NSScreen.screens) {
        NSNumber *screen_number = screen.deviceDescription[@"NSScreenNumber"];
        if (screen_number && screen_number.unsignedIntValue == display_id) {
          if (screen.backingScaleFactor > 0.0) {
            scale = static_cast<double>(screen.backingScaleFactor);
          }
          break;
        }
      }
    }
  }
  if (!(scale > 0.0 && std::isfinite(scale))) scale = 1.0;
  if (out_refresh_hz) *out_refresh_hz = hz;
  return scale;
}

static bool IsExcludedMacOverlayApp(NSString* bundle_id, NSString* app_name) {
  if (bundle_id) {
    if ([bundle_id isEqualToString:@"com.apple.dock"] ||
        [bundle_id isEqualToString:@"com.apple.WindowManager"] ||
        [bundle_id isEqualToString:@"com.apple.controlcenter"] ||
        [bundle_id isEqualToString:@"com.apple.notificationcenterui"] ||
        [bundle_id isEqualToString:@"com.apple.Spotlight"] ||
        [bundle_id isEqualToString:@"com.apple.systemuiserver"]) {
      return true;
    }
  }
  if (app_name) {
    if ([app_name isEqualToString:@"Window Server"] ||
        [app_name isEqualToString:@"Dock"] ||
        [app_name isEqualToString:@"SystemUIServer"] ||
        [app_name isEqualToString:@"Control Center"] ||
        [app_name isEqualToString:@"Notification Center"] ||
        [app_name isEqualToString:@"Spotlight"]) {
      return true;
    }
  }
  return false;
}

static std::unordered_set<uint32_t> CollectMacPrivacyExcludedWindowIds() {
  const auto privacy = GetMacPrivacyCaptureState();
  std::unordered_set<uint32_t> ids(privacy.excluded_windows.begin(),
                                   privacy.excluded_windows.end());
  if (privacy.cursor_window != 0) ids.insert(privacy.cursor_window);
  return ids;
}

static std::string CopyAxStringAttr(AXUIElementRef element, CFStringRef attr) {
  CFTypeRef raw = nullptr;
  if (AXUIElementCopyAttributeValue(element, attr, &raw) != kAXErrorSuccess ||
      !raw) {
    return {};
  }
  ScopedCFRef owned(raw);
  if (CFGetTypeID(raw) != CFStringGetTypeID()) return {};
  return NSStringToUtf8((__bridge NSString*)static_cast<CFStringRef>(raw));
}

static bool CopyAxBoolAttr(AXUIElementRef element, CFStringRef attr,
                           bool* out) {
  CFTypeRef raw = nullptr;
  if (AXUIElementCopyAttributeValue(element, attr, &raw) != kAXErrorSuccess ||
      !raw) {
    return false;
  }
  ScopedCFRef owned(raw);
  if (CFGetTypeID(raw) != CFBooleanGetTypeID()) return false;
  if (out) *out = (raw == kCFBooleanTrue);
  return true;
}

static bool CopyAxWindowFrame(AXUIElementRef element, CGRect* out_frame) {
  CFTypeRef pos_raw = nullptr;
  CFTypeRef size_raw = nullptr;
  if (AXUIElementCopyAttributeValue(element, kAXPositionAttribute, &pos_raw) !=
          kAXErrorSuccess ||
      !pos_raw) {
    return false;
  }
  ScopedCFRef owned_pos(pos_raw);
  if (AXUIElementCopyAttributeValue(element, kAXSizeAttribute, &size_raw) !=
          kAXErrorSuccess ||
      !size_raw) {
    return false;
  }
  ScopedCFRef owned_size(size_raw);
  if (CFGetTypeID(pos_raw) != AXValueGetTypeID() ||
      CFGetTypeID(size_raw) != AXValueGetTypeID()) {
    return false;
  }
  CGPoint origin{};
  CGSize size{};
  if (!AXValueGetValue(static_cast<AXValueRef>(pos_raw), kAXValueTypeCGPoint,
                       &origin) ||
      !AXValueGetValue(static_cast<AXValueRef>(size_raw), kAXValueTypeCGSize,
                       &size)) {
    return false;
  }
  if (out_frame) *out_frame = CGRectMake(origin.x, origin.y, size.width, size.height);
  return true;
}

// Finds the best matching AX window element for a given PID + optional title
// and CGWindow frame (without private SPI). Caller must CFRelease the returned
// AXUIElementRef if non-null.
static AXUIElementRef CopyMatchingAxWindow(pid_t pid,
                                           const std::string& target_title,
                                           const CGRect& target_frame,
                                           bool have_frame) {
  if (pid <= 0 || !AXIsProcessTrusted()) return nullptr;
  ScopedCFRef app(AXUIElementCreateApplication(pid));
  if (!app) return nullptr;
  AXUIElementSetMessagingTimeout(static_cast<AXUIElementRef>(app.ref), 0.1f);

  CFTypeRef windows_raw = nullptr;
  if (AXUIElementCopyAttributeValue(static_cast<AXUIElementRef>(app.ref),
                                    kAXWindowsAttribute,
                                    &windows_raw) != kAXErrorSuccess ||
      !windows_raw) {
    return nullptr;
  }
  ScopedCFRef owned_windows(windows_raw);
  if (CFGetTypeID(windows_raw) != CFArrayGetTypeID()) return nullptr;
  auto windows = static_cast<CFArrayRef>(windows_raw);
  const CFIndex count = CFArrayGetCount(windows);
  AXUIElementRef best = nullptr;
  int best_score = -1;
  for (CFIndex i = 0; i < count; ++i) {
    auto candidate =
        static_cast<AXUIElementRef>(CFArrayGetValueAtIndex(windows, i));
    if (!candidate || CFGetTypeID(candidate) != AXUIElementGetTypeID()) {
      continue;
    }
    int score = 0;
    if (!target_title.empty()) {
      const std::string ax_title =
          CopyAxStringAttr(candidate, kAXTitleAttribute);
      if (ax_title == target_title) score += 4;
    }
    CGRect ax_frame{};
    if (have_frame && CopyAxWindowFrame(candidate, &ax_frame)) {
      const double delta =
          std::abs(ax_frame.origin.x - target_frame.origin.x) +
          std::abs(ax_frame.origin.y - target_frame.origin.y) +
          std::abs(ax_frame.size.width - target_frame.size.width) +
          std::abs(ax_frame.size.height - target_frame.size.height);
      if (delta <= 4.0) {
        score += 8;
      } else if (delta <= 32.0) {
        score += 3;
      }
    }
    if (score > best_score || (!best && count == 1)) {
      best = candidate;
      best_score = score;
    }
  }
  if (!best) return nullptr;
  CFRetain(best);
  return best;
}

struct MacCgWindowSnapshot {
  bool exists = false;
  uint32_t pid = 0;
  std::string title;
  std::string app_name;
  CGRect bounds = CGRectZero;
  int layer = 0;
  bool on_screen = false;
  double alpha = 1.0;
};

static MacCgWindowSnapshot QueryMacCgWindowSnapshot(uint64_t window_id) {
  MacCgWindowSnapshot snap{};
  if (window_id == 0 ||
      window_id > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())) {
    return snap;
  }
  @autoreleasepool {
    NSArray *list = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionIncludingWindow,
        static_cast<CGWindowID>(window_id)));
    if (!list || list.count == 0) return snap;
    NSDictionary *entry = list.firstObject;
    if (![entry isKindOfClass:[NSDictionary class]]) return snap;
    snap.exists = true;
    NSNumber *pid_num = entry[(__bridge NSString *)kCGWindowOwnerPID];
    if (pid_num) snap.pid = static_cast<uint32_t>(pid_num.intValue);
    NSNumber *layer_num = entry[(__bridge NSString *)kCGWindowLayer];
    if (layer_num) snap.layer = layer_num.intValue;
    NSNumber *onscreen_num = entry[(__bridge NSString *)kCGWindowIsOnscreen];
    snap.on_screen = onscreen_num ? onscreen_num.boolValue : false;
    NSNumber *alpha_num = entry[(__bridge NSString *)kCGWindowAlpha];
    snap.alpha = alpha_num ? alpha_num.doubleValue : 1.0;
    NSString *title = entry[(__bridge NSString *)kCGWindowName];
    NSString *owner = entry[(__bridge NSString *)kCGWindowOwnerName];
    snap.title = SanitizeRemoteAppText(NSStringToUtf8(title),
                                       kMaxRemoteAppTitleBytes);
    snap.app_name = SanitizeRemoteAppText(NSStringToUtf8(owner),
                                          kMaxRemoteAppNameBytes);
    NSDictionary *bounds_dict = entry[(__bridge NSString *)kCGWindowBounds];
    if (bounds_dict) {
      CGRectMakeWithDictionaryRepresentation(
          (__bridge CFDictionaryRef)bounds_dict, &snap.bounds);
    }
  }
  return snap;
}

static bool IsMacWindowMinimized(pid_t pid, const std::string& title,
                                 const CGRect& frame, bool on_screen) {
  if (on_screen) return false;
  if (pid > 0 && AXIsProcessTrusted()) {
    ScopedCFRef win(CopyMatchingAxWindow(pid, title, frame, true));
    if (win) {
      bool minimized = false;
      if (CopyAxBoolAttr(static_cast<AXUIElementRef>(win.ref),
                         kAXMinimizedAttribute, &minimized)) {
        return minimized;
      }
    }
  }
  // Without Accessibility permission, an off-screen window may either be
  // minimized or on another Space; report false unless AX confirms minimized
  // (SCK desktop-independent capture can still capture other Spaces).
  return false;
}

static bool GetMacDisplayVisibleFrameQuartz(CGDirectDisplayID display_id,
                                            CGRect* out_visible) {
  if (!out_visible || display_id == kCGNullDirectDisplay) return false;
  const CGRect main_bounds = CGDisplayBounds(CGMainDisplayID());
  const double primary_height = main_bounds.size.height;
  @autoreleasepool {
    for (NSScreen *screen in NSScreen.screens) {
      NSNumber *screen_number = screen.deviceDescription[@"NSScreenNumber"];
      if (screen_number && screen_number.unsignedIntValue == display_id) {
        const NSRect vf = screen.visibleFrame;
        if (vf.size.width < 2.0 || vf.size.height < 2.0) return false;
        *out_visible = CGRectMake(
            vf.origin.x,
            primary_height - (vf.origin.y + vf.size.height),
            vf.size.width,
            vf.size.height);
        return true;
      }
    }
  }
  return false;
}

static bool IsMacWindowMaximized(const CGRect& frame, bool minimized) {
  if (minimized || frame.size.width < 2.0 || frame.size.height < 2.0) {
    return false;
  }
  const CGDirectDisplayID display_id = FindMacDisplayForRect(frame);
  if (display_id == kCGNullDirectDisplay) return false;
  const auto rect_matches = [&](const CGRect& target) {
    if (target.size.width < 2.0 || target.size.height < 2.0) return false;
    constexpr double kTol = 4.0;
    return std::abs(frame.origin.x - target.origin.x) <= kTol &&
           std::abs(frame.origin.y - target.origin.y) <= kTol &&
           std::abs(frame.size.width - target.size.width) <= kTol &&
           std::abs(frame.size.height - target.size.height) <= kTol;
  };
  if (rect_matches(CGDisplayBounds(display_id))) return true;
  CGRect visible_frame = CGRectZero;
  return GetMacDisplayVisibleFrameQuartz(display_id, &visible_frame) &&
         rect_matches(visible_frame);
}

static double GetDisplayRefreshRate(CGDirectDisplayID display_id, CGDisplayModeRef mode) {
  const double mode_hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0.0;
  if (mode_hz > 1.0) return mode_hz;
  if (@available(macOS 12.0, *)) {
    @autoreleasepool {
      for (NSScreen *screen in NSScreen.screens) {
        NSNumber *screen_number = screen.deviceDescription[@"NSScreenNumber"];
        if (screen_number && screen_number.unsignedIntValue == display_id) {
          const NSInteger max_fps = screen.maximumFramesPerSecond;
          if (max_fps > 1) return static_cast<double>(max_fps);
        }
      }
    }
  }
  return 60.0;
}

static std::string GetAppKitDisplayName(CGDirectDisplayID display_id) {
  if (@available(macOS 10.15, *)) {
    @autoreleasepool {
      for (NSScreen *screen in NSScreen.screens) {
        NSNumber *screen_number = screen.deviceDescription[@"NSScreenNumber"];
        if (screen_number && screen_number.unsignedIntValue == display_id) {
          return NSStringToUtf8(screen.localizedName);
        }
      }
    }
  }
  return "";
}

std::string GetDisplayName(CGDirectDisplayID display_id) {
  // WindowServer can publish the new ID before NSScreen updates its names.
  if (const char* name = MacHeadlessDisplay::NameFor(display_id)) return name;

  // IODisplayConnect is no longer exposed for some external displays on
  // modern Apple Silicon Macs. NSScreen is the system-owned source for the
  // user-visible name and maps directly to CGDirectDisplayID.
  std::string appkit_name = GetAppKitDisplayName(display_id);
  if (!appkit_name.empty()) return appkit_name;

  // Keep the IOKit path for older macOS versions and display drivers.
  io_iterator_t iter;
  io_service_t serv = 0, matched_serv = 0;

  CFMutableDictionaryRef matching = IOServiceMatching("IODisplayConnect");
  if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != KERN_SUCCESS) {
    return "";
  }

  while ((serv = IOIteratorNext(iter)) != 0) {
    CFDictionaryRef info = IODisplayCreateInfoDictionary(serv, kIODisplayOnlyPreferredName);
    if (info) {
      CFNumberRef vendorID = (CFNumberRef)CFDictionaryGetValue(info, CFSTR(kDisplayVendorID));
      CFNumberRef productID = (CFNumberRef)CFDictionaryGetValue(info, CFSTR(kDisplayProductID));
      uint32_t vID = 0, pID = 0;
      if (vendorID && productID && CFNumberGetValue(vendorID, kCFNumberIntType, &vID) &&
          CFNumberGetValue(productID, kCFNumberIntType, &pID) &&
          vID == CGDisplayVendorNumber(display_id) && pID == CGDisplayModelNumber(display_id)) {
        matched_serv = serv;
        CFRelease(info);
        break;
      }
      CFRelease(info);
    }
    IOObjectRelease(serv);
  }
  IOObjectRelease(iter);

  if (!matched_serv) return "";

  CFDictionaryRef display_info =
      IODisplayCreateInfoDictionary(matched_serv, kIODisplayOnlyPreferredName);
  IOObjectRelease(matched_serv);
  if (!display_info) return "";

  CFDictionaryRef product_name_dict =
      (CFDictionaryRef)CFDictionaryGetValue(display_info, CFSTR(kDisplayProductName));
  std::string result;
  if (product_name_dict) {
    CFIndex count = CFDictionaryGetCount(product_name_dict);
    if (count > 0) {
      std::vector<const void *> keys(count);
      std::vector<const void *> values(count);
      CFDictionaryGetKeysAndValues(product_name_dict, keys.data(), values.data());
      CFStringRef name_ref = (CFStringRef)values[0];
      if (name_ref) {
        CFIndex maxSize =
            CFStringGetMaximumSizeForEncoding(CFStringGetLength(name_ref), kCFStringEncodingUTF8) +
            1;
        std::vector<char> buffer(maxSize);
        if (CFStringGetCString(name_ref, buffer.data(), buffer.size(), kCFStringEncodingUTF8)) {
          result = buffer.data();
        }
      }
    }
  }
  CFRelease(display_info);
  return result;
}

ScreenCapturerSckImpl::ScreenCapturerSckImpl() {
  helper_ = [[SckHelper alloc] initWithCapturer:this];
}

ScreenCapturerSckImpl::~ScreenCapturerSckImpl() {
  Destroy();
}

static bool GetOnlineCaptureDisplays(std::vector<CGDirectDisplayID>& displays) {
  if (!GetMacOnlineDisplays(displays)) return false;
  displays.erase(std::remove_if(displays.begin(), displays.end(),
                                [](CGDirectDisplayID id) {
                                  return CGDisplayMirrorsDisplay(id) != kCGNullDirectDisplay;
                                }),
                 displays.end());
  return true;
}

int ScreenCapturerSckImpl::Init(const int fps, cb_desktop_data cb) {
  if (!cb) {
    LOG_ERROR("Screen capturer callback is null");
    return -1;
  }

  _on_data = cb;
  fps_ = fps > 0 ? fps : 60;
  native_output_logged_ = false;

  if (@available(macOS 10.15, *)) {
    bool has_permission = CGPreflightScreenCaptureAccess();
    if (!has_permission) {
      LOG_ERROR("Screen recording permission not granted");
      return -1;
    }
  }

  dispatch_semaphore_t sema = dispatch_semaphore_create(0);
  __block SCShareableContent *content = nil;
  __block NSError *capture_error = nil;

  [SCShareableContent
      getShareableContentWithCompletionHandler:^(SCShareableContent *result, NSError *error) {
        if (error) {
          capture_error = error;
          LOG_ERROR("Failed to get shareable content: {}", NSErrorToString(error));
        } else {
          content = result;
        }
        dispatch_semaphore_signal(sema);
      }];
  const bool completed = dispatch_semaphore_wait(
      sema, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
  if (completed && [capture_error.domain isEqualToString:SCStreamErrorDomain] &&
      capture_error.code == SCStreamErrorUserDeclined) {
    return -1;
  }

  std::vector<CGDirectDisplayID> display_ids;
  if (completed && !capture_error) {
    for (SCDisplay *display in content.displays) {
      if (display.displayID && CGDisplayIsOnline(display.displayID) == 1)
        display_ids.push_back(display.displayID);
    }
  }

  if (display_ids.empty()) {
    // Sleeping displays can disappear from ScreenCaptureKit before a peer
    // negotiates its streams. CoreGraphics can still enumerate online outputs.
    GetOnlineCaptureDisplays(display_ids);
    LOG_WARN("ScreenCaptureKit display enumeration unavailable; found {} online displays",
             display_ids.size());
  } else {
    // During wake, ScreenCaptureKit may list only a secondary display.
    // Reserve the primary built-in display's slot before negotiating streams.
    const CGDirectDisplayID primary = CGMainDisplayID();
    if (CGDisplayIsBuiltin(primary) == 1 && CGDisplayIsOnline(primary) == 1 &&
        CGDisplayMirrorsDisplay(primary) == kCGNullDirectDisplay &&
        std::find(display_ids.begin(), display_ids.end(), primary) ==
            display_ids.end()) {
      display_ids.insert(display_ids.begin(), primary);
    }
  }
  std::lock_guard lock(lock_);
  SetCaptureDisplays(display_ids);
  return 0;
}

void ScreenCapturerSckImpl::SetCaptureDisplays(const std::vector<CGDirectDisplayID>& display_ids) {
  display_info_list_.clear();
  display_id_map_.clear();
  if (display_ids.empty()) {
    // Reserve Display1 even when WindowServer exposes no physical display.
    // The first successful refresh binds this slot to its real ID and bounds.
    display_id_map_[0] = kCGNullDirectDisplay;
    display_info_list_.emplace_back(nullptr, MakeDisplayStreamId(0), true,
                                    0, 0, 0, 0);
  }
  for (CGDirectDisplayID display_id : display_ids) {
    CGRect bounds = CGDisplayBounds(display_id);
    bool is_primary = CGDisplayIsMain(display_id) == 1;

    std::string name = GetDisplayName(display_id);
    if (name.empty()) {
      name = MakeDisplayStreamId(display_info_list_.size());
    }

    LOG_INFO("macOS display discovered: index={}, display_id={}, name='{}'",
             display_info_list_.size(), display_id, name);

    DisplayInfo info((void *)(uintptr_t)display_id, name, is_primary,
                     static_cast<int>(bounds.origin.x), static_cast<int>(bounds.origin.y),
                     static_cast<int>(bounds.origin.x + bounds.size.width),
                     static_cast<int>(bounds.origin.y + bounds.size.height));

    display_info_list_.push_back(info);
    display_id_map_[display_info_list_.size() - 1] = display_id;
  }

  initial_monitor_index_ = 0;
  current_monitor_index_ = initial_monitor_index_;
  current_display_ = display_id_map_[current_monitor_index_];
  current_stream_id_ = MakeDisplayStreamId(current_monitor_index_);
}

bool ScreenCapturerSckImpl::RefreshIdleDisplays(const std::function<bool(size_t)>& accept) {
  std::lock_guard lock(lock_);
  const auto now = Clock::now();
  if (capture_requested_ || refresh_displays_after_ == Clock::time_point{} ||
      now < refresh_displays_after_) return false;

  // WindowServer can report several intermediate layouts during a mode switch.
  // Keep the previous snapshot on enumeration failure or concurrent admission.
  refresh_displays_after_ = now + std::chrono::seconds(1);
  std::vector<CGDirectDisplayID> ids;
  if (!GetOnlineCaptureDisplays(ids) || !accept(std::max<size_t>(1, ids.size()))) return false;
  // Keep surviving displays in their previous slots when WindowServer changes
  // enumeration order. Fill a vacated slot with a replacement or a new screen.
  for (size_t slot = 0; slot < ids.size() && slot < display_info_list_.size(); ++slot) {
    const auto previous = display_id_map_.at(slot);
    const auto found = std::find(ids.begin(), ids.end(), previous);
    if (found != ids.end()) std::iter_swap(ids.begin() + slot, found);
  }
  SetCaptureDisplays(ids);
  refresh_displays_after_ = {};
  return true;
}

int ScreenCapturerSckImpl::Start(bool show_cursor) {
  SckHelper* helper;
  uint64_t session;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (display_info_list_.empty() || !helper_) {
      LOG_ERROR("Cannot start capturer: display info not initialized");
      return -1;
    }
    if (capture_requested_) return 0;
    show_cursor_ = show_cursor;
    capture_requested_ = true;
    stream_running_ = received_frame_ = recovery_pending_ = false;
    recovery_attempt_ = 0;
    suspended_since_ = {};
    capture_attempt_started_ = Clock::now();
    session = ++capture_session_;
    helper = helper_;
    invalid_stream_id_logged_ = false;
    native_output_logged_ = false;
  }
  [helper scheduleHealthCheck:session];
  StartOrReconfigureCapturer();
  return 0;
}

int ScreenCapturerSckImpl::SwitchTo(int monitor_index) {
  bool should_reconfigure = false;
  {
    std::lock_guard<std::mutex> lock(lock_);
    auto display_it = display_id_map_.find(monitor_index);
    if (display_it == display_id_map_.end() || monitor_index < 0 ||
        monitor_index >= static_cast<int>(display_info_list_.size())) {
      LOG_WARN("SwitchTo skipped, invalid monitor_index={}, displays={}",
               monitor_index, display_id_map_.size());
      return -1;
    }
    if (current_monitor_index_ != monitor_index || current_display_ != display_it->second) {
      idle_image_ = nil;
      deferred_image_ = nil;
      ++deferred_generation_;
      pacing_tokens_ = 1.0;
      pacing_last_update_ = {};
    }
    current_monitor_index_ = monitor_index;
    current_display_ = display_it->second;
    current_stream_id_ = MakeDisplayStreamId(monitor_index);
    should_reconfigure = capture_requested_;
  }
  if (should_reconfigure) {
    StartOrReconfigureCapturer();
  }
  return 0;
}

int ScreenCapturerSckImpl::ResetToInitialMonitor() {
  const int target = initial_monitor_index_;
  bool should_reconfigure = false;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (display_info_list_.empty()) return -1;
    auto display_it = display_id_map_.find(target);
    if (display_it == display_id_map_.end()) {
      LOG_WARN("ResetToInitialMonitor skipped, invalid monitor_index={}", target);
      return -1;
    }
    const CGDirectDisplayID target_display = display_it->second;
    if (current_display_ == target_display &&
        current_monitor_index_ == target) {
      return 0;
    }
    current_monitor_index_ = target;
    idle_image_ = nil;
    deferred_image_ = nil;
    ++deferred_generation_;
    pacing_tokens_ = 1.0;
    pacing_last_update_ = {};
    current_display_ = target_display;
    current_stream_id_ = MakeDisplayStreamId(target);
    should_reconfigure = capture_requested_ && stream_ != nil;
  }

  // Resetting session state must not create a capture stream. Preserve the
  // selected monitor for the next Start(), and only reconfigure an active one.
  if (should_reconfigure) {
    StartOrReconfigureCapturer();
  }
  return 0;
}

int ScreenCapturerSckImpl::SetTargetWindow(uint64_t window_id) {
  bool should_reconfigure = false;
  uint64_t session = 0;
  SckHelper* helper = nil;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (target_window_id_ == window_id &&
        (window_id == 0 || !window_state_.closed)) {
      return 0;
    }
    target_window_id_ = window_id;
    window_state_ = {};
    window_state_.window_id = window_id;
    last_window_bounds_poll_ = {};
    idle_image_ = nil;
    deferred_image_ = nil;
    ++deferred_generation_;
    pacing_tokens_ = 1.0;
    pacing_last_update_ = {};
    recovery_pending_ = false;
    recovery_attempt_ = 0;
    suspended_since_ = {};
    if (window_id != 0) {
      current_stream_id_ = MakeDisplayStreamId(0);
    } else if (current_monitor_index_ >= 0 &&
               current_monitor_index_ <
                   static_cast<int>(display_info_list_.size())) {
      current_stream_id_ = MakeDisplayStreamId(current_monitor_index_);
    }
    should_reconfigure = capture_requested_;
    if (should_reconfigure) {
      capture_attempt_started_ = Clock::now();
      session = ++capture_session_;
      helper = helper_;
    }
  }
  if (should_reconfigure) {
    if (helper) [helper scheduleHealthCheck:session];
    StartOrReconfigureCapturer();
  }
  return 0;
}

uint64_t ScreenCapturerSckImpl::TargetWindowId() const {
  std::lock_guard<std::mutex> lock(lock_);
  return target_window_id_;
}

bool ScreenCapturerSckImpl::GetWindowState(
    MacRemoteAppWindowState* out_state) const {
  if (!out_state) return false;
  uint64_t target_id = 0;
  MacRemoteAppWindowState snapshot{};
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (target_window_id_ == 0) return false;
    target_id = target_window_id_;
    snapshot = window_state_;
  }
  const auto cg = QueryMacCgWindowSnapshot(target_id);
  if (!cg.exists) {
    snapshot.closed = true;
    snapshot.minimized = false;
    snapshot.active = false;
    snapshot.maximized = false;
  } else {
    snapshot.closed = false;
    snapshot.pid = cg.pid;
    if (!cg.title.empty()) snapshot.title = cg.title;
    if (!cg.app_name.empty()) snapshot.app_name = cg.app_name;
    if (cg.bounds.size.width >= 2.0 && cg.bounds.size.height >= 2.0) {
      snapshot.left = ClampMacCoord(cg.bounds.origin.x);
      snapshot.top = ClampMacCoord(cg.bounds.origin.y);
      snapshot.width = ClampMacDimension(cg.bounds.size.width);
      snapshot.height = ClampMacDimension(cg.bounds.size.height);
      const CGDirectDisplayID display_id = FindMacDisplayForRect(cg.bounds);
      snapshot.scale_factor = GetMacBackingScaleForDisplay(display_id);
    }
    snapshot.minimized = IsMacWindowMinimized(
        static_cast<pid_t>(cg.pid), snapshot.title, cg.bounds, cg.on_screen);
    snapshot.maximized = IsMacWindowMaximized(cg.bounds, snapshot.minimized);
    @autoreleasepool {
      const pid_t front_pid =
          NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
      snapshot.active = !snapshot.minimized && cg.on_screen &&
                        static_cast<pid_t>(cg.pid) == front_pid;
    }
  }
  snapshot.window_id = target_id;
  *out_state = std::move(snapshot);
  return true;
}

void ScreenCapturerSckImpl::HandleWindowClosedLocked(
    SCStream *__strong& stream_to_stop, cb_desktop_data& callback_to_notify) {
  const bool first_close = !window_state_.closed;
  window_state_.closed = true;
  window_state_.minimized = false;
  window_state_.active = false;
  window_state_.maximized = false;
  stream_to_stop = stream_;
  stream_ = nil;
  sample_queue_ = nil;
  stream_running_ = received_frame_ = recovery_pending_ = false;
  idle_image_ = nil;
  deferred_image_ = nil;
  ++deferred_generation_;
  configuration_in_flight_ = reconfigure_pending_ = false;
  applied_configuration_ = nil;
  suspended_since_ = {};
  ++configuration_generation_;
  ++capture_session_;
  if (first_close) callback_to_notify = _on_data;
}

int ScreenCapturerSckImpl::Destroy() {
  Stop();
  SckHelper *helper_to_release = nil;
  {
    std::lock_guard<std::mutex> lock(lock_);
    current_display_ = 0;
    current_stream_id_.clear();
    _on_data = nullptr;
    helper_to_release = helper_;
    helper_ = nil;
  }

  [helper_to_release releaseCapturer];

  return 0;
}

void ScreenCapturerSckImpl::SetCaptureFrameRate(int fps) {
  {
    std::lock_guard lock(lock_);
    if (fps <= 0 || fps_ == fps) return;
    fps_ = fps;
  }
  StartOrReconfigureCapturer();
}

int ScreenCapturerSckImpl::Stop() {
  std::lock_guard<std::mutex> lock(lock_);
  capture_requested_ = false;
  awaiting_recovery_filter_ = false;
  stream_running_ = received_frame_ = recovery_pending_ = false;
  idle_image_ = nil;
  deferred_image_ = nil;
  ++deferred_generation_;
  software_pacing_ = false;
  pacing_tokens_ = 1.0;
  pacing_last_update_ = {};
  sample_queue_ = nil;
  recovery_attempt_ = 0;
  suspended_since_ = {};
  ++capture_session_;
  configuration_in_flight_ = reconfigure_pending_ = false;
  applied_configuration_ = nil;
  ++configuration_generation_;
  if (stream_) {
    LOG_INFO("Stopping stream");
    [stream_ stopCaptureWithCompletionHandler:nil];
    stream_ = nil;
  }
  if (privacy_) privacy_->CaptureChanged(false);

  return 0;
}

void ScreenCapturerSckImpl::OnShareableContentCreated(SCShareableContent *content,
                                                     uint64_t generation, uint64_t revision,
                                                     NSError* error) {
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!capture_requested_ || generation != configuration_generation_) {
      LOG_INFO("Ignoring stale ScreenCaptureKit display refresh after stop");
      return;
    }
    configuration_in_flight_ = false;
  }

  // The window list belongs to the privacy revision present when the request
  // was issued. A newer cover must be enumerated by a new request.
  if (GetMacPrivacyCaptureState().revision != revision) {
    StartOrReconfigureCapturer();
    return;
  }

  if (error || !content) {
    RecoverCapture(generation, "getShareableContent failed: " + NSErrorToString(error),
                   ClassifyCaptureError(error));
    return;
  }

  uint64_t target_window_id = 0;
  bool window_show_cursor = false;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!capture_requested_ || generation != configuration_generation_) return;
    target_window_id = target_window_id_;
    window_show_cursor = show_cursor_;
  }

  if (target_window_id != 0) {
    SCWindow* target_window = nil;
    for (SCWindow* window in content.windows) {
      if (static_cast<uint64_t>(window.windowID) == target_window_id) {
        target_window = window;
        break;
      }
    }
    if (!target_window) {
      SCStream* old_stream = nil;
      cb_desktop_data notify_cb = nullptr;
      {
        std::lock_guard<std::mutex> lock(lock_);
        if (!capture_requested_ || generation != configuration_generation_ ||
            target_window_id_ != target_window_id) {
          return;
        }
        HandleWindowClosedLocked(old_stream, notify_cb);
      }
      LOG_INFO("ScreenCaptureKit target window {} closed", target_window_id);
      if (old_stream) [old_stream stopCaptureWithCompletionHandler:nil];
      if (notify_cb) notify_cb(nullptr, kBackendReset, 0, 0, "", nullptr);
      return;
    }

    const CGRect window_frame = target_window.frame;
    const CGDirectDisplayID display_id = FindMacDisplayForRect(window_frame);
    double display_hz = 60.0;
    const double scale = GetMacBackingScaleForDisplay(display_id, &display_hz);
    const double physical_width = window_frame.size.width * scale;
    const double physical_height = window_frame.size.height * scale;
    const int floored_width =
        static_cast<int>(std::floor(physical_width)) & ~1;
    const int floored_height =
        static_cast<int>(std::floor(physical_height)) & ~1;
    if (floored_width < 2 || floored_height < 2 ||
        floored_width > kMaxRemoteAppDimension ||
        floored_height > kMaxRemoteAppDimension) {
      std::lock_guard<std::mutex> lock(lock_);
      if (capture_requested_ && generation == configuration_generation_ &&
          target_window_id_ == target_window_id) {
        window_state_.minimized = true;
        window_state_.maximized = false;
      }
      return;
    }

    SCContentFilter* filter =
        [[SCContentFilter alloc] initWithDesktopIndependentWindow:target_window];
    if (!filter) {
      RecoverCapture(generation,
                     "Failed to create desktop-independent SCContentFilter");
      return;
    }

    SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
    if (!config) {
      RecoverCapture(generation, "Failed to create SCStreamConfiguration");
      return;
    }

    const auto [width, height] =
        minirtc::FitVideoResolution(floored_width, floored_height, 0, 0);
    config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    config.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_601_4;
    config.colorSpaceName = kCGColorSpaceSRGB;
    config.showsCursor = window_show_cursor;
    config.queueDepth = 2;
    config.width = width;
    config.height = height;
    const bool needs_scale =
        width != static_cast<int>(std::lround(physical_width)) ||
        height != static_cast<int>(std::lround(physical_height));
    config.scalesToFit = needs_scale ? YES : NO;
    if (@available(macOS 14.0, *)) {
      config.captureResolution = SCCaptureResolutionAutomatic;
    }

    const uint32_t owner_pid =
        target_window.owningApplication
            ? static_cast<uint32_t>(target_window.owningApplication.processID)
            : 0;
    const std::string title = SanitizeRemoteAppText(
        NSStringToUtf8(target_window.title), kMaxRemoteAppTitleBytes);
    const std::string app_name = SanitizeRemoteAppText(
        target_window.owningApplication
            ? NSStringToUtf8(target_window.owningApplication.applicationName)
            : std::string{},
        kMaxRemoteAppNameBytes);
    const bool on_screen = target_window.isOnScreen ? true : false;
    const bool minimized = IsMacWindowMinimized(
        static_cast<pid_t>(owner_pid), title, window_frame, on_screen);
    bool is_active = false;
    @autoreleasepool {
      const pid_t front_pid =
          NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
      is_active = !minimized && on_screen &&
                  static_cast<pid_t>(owner_pid) == front_pid;
    }

    std::unique_lock<std::mutex> lock(lock_);
    if (!capture_requested_ || generation != configuration_generation_ ||
        target_window_id_ != target_window_id) {
      return;
    }
    const int target_fps = std::clamp(fps_, 1, 1000);
    const bool use_uncapped_sck =
        static_cast<double>(target_fps) * 2.0 >= display_hz;
    config.minimumFrameInterval =
        use_uncapped_sck ? kCMTimeZero : CMTimeMake(1, target_fps + 1);
    const bool enable_pacing =
        use_uncapped_sck && static_cast<double>(target_fps) < display_hz - 0.5;
    if (software_pacing_ != enable_pacing) {
      software_pacing_ = enable_pacing;
      deferred_image_ = nil;
      ++deferred_generation_;
      pacing_tokens_ = 1.0;
      pacing_last_update_ = {};
    }
    if (configuration_in_flight_) {
      reconfigure_pending_ = true;
      return;
    }
    configuration_in_flight_ = true;
    current_stream_id_ = MakeDisplayStreamId(0);
    window_state_.window_id = target_window_id;
    window_state_.pid = owner_pid;
    window_state_.title = title;
    window_state_.app_name = app_name;
    window_state_.left = ClampMacCoord(window_frame.origin.x);
    window_state_.top = ClampMacCoord(window_frame.origin.y);
    window_state_.width = ClampMacDimension(window_frame.size.width);
    window_state_.height = ClampMacDimension(window_frame.size.height);
    window_state_.frame_width = width;
    window_state_.frame_height = height;
    window_state_.scale_factor = scale;
    window_state_.closed = false;
    window_state_.minimized = minimized;
    window_state_.active = is_active;
    window_state_.maximized = IsMacWindowMaximized(window_frame, minimized);

    if (stream_) {
      SckHelper* helper = helper_;
      SCStream* source = stream_;
      auto finished = ^(NSError* err) {
        [helper configurationFinished:source generation:generation
                             revision:revision complete:YES
                        configuration:config error:err];
      };
      idle_image_ = nil;
      deferred_image_ = nil;
      ++deferred_generation_;
      [source updateConfiguration:config completionHandler:^(NSError* err) {
        if (err) finished(err);
        else [source updateContentFilter:filter completionHandler:finished];
      }];
    } else {
      stream_ = [[SCStream alloc] initWithFilter:filter
                                   configuration:config
                                        delegate:helper_];
      NSError* add_err = nil;
      dispatch_queue_attr_t queue_attr =
          dispatch_queue_attr_make_with_autorelease_frequency(
              dispatch_queue_attr_make_with_qos_class(
                  DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0),
              DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
      sample_queue_ =
          dispatch_queue_create("ScreenCaptureKit.WindowQueue", queue_attr);
      const bool added = [stream_ addStreamOutput:helper_
                                             type:SCStreamOutputTypeScreen
                               sampleHandlerQueue:sample_queue_
                                            error:&add_err];
      if (!added) {
        lock.unlock();
        RecoverCapture(generation, "addStreamOutput(window) failed: " +
                                       NSErrorToString(add_err));
        return;
      }
      SckHelper* helper = helper_;
      SCStream* source = stream_;
      auto handler = ^(NSError* err) {
        [helper configurationFinished:source generation:generation
                             revision:revision complete:YES
                        configuration:config error:err];
      };
      [stream_ startCaptureWithCompletionHandler:handler];
    }
    return;
  }

  if (!content.displays || content.displays.count == 0) {
    RecoverCapture(generation, "getShareableContent returned no displays",
                   CaptureInterruption::display_loss);
    return;
  }

  // SCK can still return a detached display alongside its replacement. Never
  // select an offline entry, even by index or as the first-display fallback.
  std::vector<CGDirectDisplayID> online;
  if (!GetMacOnlineDisplays(online)) {
    RecoverCapture(generation, "Could not verify online displays", CaptureInterruption::display_loss);
    return;
  }
  const auto is_online = [&](CGDirectDisplayID id) {
    return id && std::find(online.begin(), online.end(), id) != online.end();
  };
  SCDisplay *captured_display = nil;
  bool show_cursor = false;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!capture_requested_ || generation != configuration_generation_) return;

    int logical_index = current_monitor_index_;
    if (logical_index < 0 ||
        logical_index >= static_cast<int>(display_info_list_.size())) {
      logical_index = 0;
    }

    const auto privacy_display = GetMacPrivacyCaptureState().display_off_target;
    if (capturing_privacy_display_ && !privacy_display)
      current_display_ = display_id_map_[logical_index];
    capturing_privacy_display_ = privacy_display != 0;
    const bool current_online = is_online(current_display_);
    const CGDirectDisplayID mirror_source = current_online
        ? CGDisplayMirrorsDisplay(current_display_) : kCGNullDirectDisplay;
    SCDisplay* fallback = nil;
    int slot = 0;
    for (SCDisplay *display in content.displays) {
      if (!is_online(display.displayID)) continue;
      if (privacy_display) {
        if (privacy_ && display.displayID == privacy_display) { captured_display = display; break; }
        continue;
      }
      if (MacHeadlessDisplay::IsPrivacyDisplay(display.displayID)) continue;
      if (mirror_source != kCGNullDirectDisplay && mirror_source == display.displayID) {
        captured_display = display;
        break;
      }
      if (current_display_ == display.displayID) {
        captured_display = display;
      }
      if (!fallback || slot == logical_index) fallback = display;
      ++slot;
    }
    if (privacy_ && !privacy_display && !captured_display && mirror_source == kCGNullDirectDisplay) {
      const bool waking_panel = current_online && CGDisplayIsBuiltin(current_display_) == 1;
      if (!waking_panel) captured_display = fallback;
    }

    CGRect bounds = CGRectZero;
    if (captured_display) {
      bounds = CGDisplayBounds(captured_display.displayID);
      if (CGRectIsEmpty(bounds)) captured_display = nil;
    }
    if (captured_display) {
      auto& info = display_info_list_[logical_index];
      const auto old_display =
          static_cast<CGDirectDisplayID>(reinterpret_cast<uintptr_t>(info.handle));
      const CGDirectDisplayID new_display = captured_display.displayID;
      const std::string stable_stream_id = ResolveDisplayStreamId(
          current_stream_id_.c_str(), display_info_list_.size(), logical_index);
      if (stable_stream_id.empty()) {
        LOG_ERROR("Cannot map macOS display {} to a registered video stream",
                  new_display);
        return;
      }

      current_monitor_index_ = logical_index;
      // Only a permanent replacement changes the target used by SwitchTo
      // and ResetToInitialMonitor. Mirrors and privacy screens are temporary.
      if (new_display != mirror_source) {
        current_display_ = new_display;
        auto& mapped = display_id_map_[logical_index];
        if (!privacy_display && !is_online(mapped)) {
          // A fallback that already owns a slot is temporary. Keep the
          // original panel's identity in case it returns after wake.
          const bool assigned = std::any_of(display_id_map_.begin(), display_id_map_.end(),
              [&](const auto& entry) { return entry.second == new_display; });
          if (!assigned) mapped = new_display;
        }
      }
      current_stream_id_ = stable_stream_id;

      info.handle = (void *)(uintptr_t)new_display;
      info.is_primary = CGDisplayIsMain(new_display) == 1;
      info.left = static_cast<int>(bounds.origin.x);
      info.top = static_cast<int>(bounds.origin.y);
      info.right = static_cast<int>(bounds.origin.x + bounds.size.width);
      info.bottom = static_cast<int>(bounds.origin.y + bounds.size.height);
      info.width = info.right - info.left;
      info.height = info.bottom - info.top;
      const std::string refreshed_name = GetDisplayName(new_display);
      if (!refreshed_name.empty()) {
        info.name = refreshed_name;
      } else if (old_display != new_display) {
        info.name = stable_stream_id;
      }

      if (old_display != new_display) {
        idle_image_ = nil;
        LOG_INFO("macOS display mapping refreshed: slot={}, old_id={}, "
                 "new_id={}, stream='{}'",
                 logical_index, old_display, new_display, stable_stream_id);
      }
    }
    show_cursor = show_cursor_;
  }

  if (!captured_display) {
    RecoverCapture(generation, "Failed to find valid display", CaptureInterruption::display_loss);
    return;
  }

  const auto privacy_capture = GetMacPrivacyCaptureState();
  // The cursor sprite is included only when this stream embeds the cursor.
  // Other controllers receive the unchanged cursor metadata separately.
  auto missing_ids = privacy_capture.excluded_windows;
  if (!show_cursor && privacy_capture.cursor_window)
    missing_ids.push_back(privacy_capture.cursor_window);
  const auto requested = missing_ids.size();
  NSMutableArray<SCWindow*>* excluded = [NSMutableArray array];
  for (SCWindow* window in content.windows) {
    auto it = std::find(missing_ids.begin(), missing_ids.end(), window.windowID);
    if (it == missing_ids.end()) continue;
    [excluded addObject:window];
    missing_ids.erase(it);
    if (missing_ids.empty()) break;
  }
  // Newly registered transparent covers may need another enumeration. Never
  // acknowledge a partial exclusion or remove an active cover's filter.
  const bool privacy_filter_complete = missing_ids.empty();
  LOG_INFO("macOS privacy filter: generation={}, revision={}, requested={}, excluded={}",
           generation, privacy_capture.revision, requested,
           excluded.count);
  if (!privacy_filter_complete) {
    if (!privacy_) {
      // A detached window can open after the local covers are already opaque.
      // Start its stream only with a complete exclusion, even on its first frame.
      RetryPrivacyFilter();
      return;
    }
    RetryMacPrivacyCoverDiscovery(revision, missing_ids);
    bool wait_for_windows, layout_settling;
    {
      std::lock_guard lock(lock_);
      wait_for_windows = stream_ != nil || awaiting_recovery_filter_;
      layout_settling = Clock::now() < refresh_displays_after_;
    }
    // A departing display may take its window out of SCK's list before
    // AppKit publishes the replacement covers. Keep the last complete filter.
    if (privacy_capture.applied_revision == privacy_capture.revision && !layout_settling) {
      privacy_->Fail("ScreenCaptureKit could not enumerate every privacy cover");
      return; // Preserve the existing exclusion until recovery removes covers.
    }
    if (wait_for_windows) {
      RetryPrivacyFilter();
      return;
    }
    // Start ordinary capture even if a newly created, still-transparent cover
    // is not enumerable yet. Retry exclusion after start; never acknowledge it.
    [excluded removeAllObjects];
  }
  SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:captured_display
                                                    excludingWindows:excluded];
  if (!filter) {
    RecoverCapture(generation, "Failed to create SCContentFilter");
    return;
  }

  SCStreamConfiguration *config = [[SCStreamConfiguration alloc] init];
  if (!config) {
    RecoverCapture(generation, "Failed to create SCStreamConfiguration");
    return;
  }

  config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  config.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_601_4;
  config.colorSpaceName = kCGColorSpaceSRGB;
  config.showsCursor = show_cursor;
  config.queueDepth = 2;
  // Replaces SCContentFilter.contentRect / pointPixelScale (macOS 14+):
  // CGDisplayBounds is the full-display logical size in points, and the ratio
  // between the mode's pixel width and point width is the backing scale.
  const CGDirectDisplayID display_id = captured_display.displayID;
  const CGSize points = CGDisplayBounds(display_id).size;
  CGFloat scale = 1.0;
  double display_hz = 60.0;
  if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id)) {
    const size_t mode_width = CGDisplayModeGetWidth(mode);
    const size_t pixel_width = CGDisplayModeGetPixelWidth(mode);
    if (mode_width > 0 && pixel_width > 0) {
      scale = static_cast<CGFloat>(pixel_width) / static_cast<CGFloat>(mode_width);
    }
    display_hz = GetDisplayRefreshRate(display_id, mode);
    CGDisplayModeRelease(mode);
  } else {
    display_hz = GetDisplayRefreshRate(display_id, nullptr);
  }
  const CGFloat physical_width = points.width * scale;
  const CGFloat physical_height = points.height * scale;
  constexpr int kMaxDimension = std::numeric_limits<int>::max();
  if (!(physical_width >= 2 && physical_width <= kMaxDimension &&
        physical_height >= 2 && physical_height <= kMaxDimension)) {
    RecoverCapture(generation, "Invalid ScreenCaptureKit display dimensions");
    return;
  }
  // Ask SCK for an even NV12 surface within the same pixel budget as the encoder.
  const auto [width, height] = minirtc::FitVideoResolution(
      static_cast<int>(physical_width), static_cast<int>(physical_height), 0, 0);
  config.width = width;
  config.height = height;
  const bool needs_scale =
      width != static_cast<int>(std::lround(physical_width)) ||
      height != static_cast<int>(std::lround(physical_height));
  config.scalesToFit = needs_scale ? YES : NO;
  if (@available(macOS 14.0, *)) {
    config.captureResolution = SCCaptureResolutionAutomatic;
  }
  std::unique_lock<std::mutex> lock(lock_);
  // When target fps is at least half the display refresh rate (e.g. 60/90/120fps
  // on 120Hz, 100fps on 144Hz, or 60fps on 60Hz), SCK's minimumFrameInterval
  // can add extra wait or collapse cadence on minor VSync jitter. Run SCK at
  // native display cadence and pace fractionally whenever fps_ < display_hz.
  // For lower-rate tiers, request 1/(fps + 1) to compensate for timer
  // quantization and prevent frame-rate under-delivery.
  const int target_fps = std::clamp(fps_, 1, 1000);
  const bool use_uncapped_sck = static_cast<double>(target_fps) * 2.0 >= display_hz;
  config.minimumFrameInterval =
      use_uncapped_sck ? kCMTimeZero : CMTimeMake(1, target_fps + 1);
  const bool enable_pacing =
      use_uncapped_sck && static_cast<double>(target_fps) < display_hz - 0.5;
  if (software_pacing_ != enable_pacing) {
    software_pacing_ = enable_pacing;
    deferred_image_ = nil;
    ++deferred_generation_;
    pacing_tokens_ = 1.0;
    pacing_last_update_ = {};
  }
  if (!capture_requested_ || generation != configuration_generation_) return;
  if (configuration_in_flight_) { reconfigure_pending_ = true; return; }
  if (GetMacPrivacyCaptureState().revision != revision) {
    lock.unlock();
    RetryPrivacyFilter();
    return;
  }
  configuration_in_flight_ = true;

  if ((width != physical_width || height != physical_height) &&
      (!applied_configuration_ || config.width != applied_configuration_.width ||
       config.height != applied_configuration_.height)) {
    LOG_INFO("Requesting macOS capture at {}x{} for a {}x{} display",
             width, height, physical_width, physical_height);
  }

  if (stream_) {
    SckHelper* helper = helper_;
    SCStream* source = stream_;
    auto finished = ^(NSError* error) {
      [helper configurationFinished:source generation:generation revision:revision
                            complete:privacy_filter_complete configuration:config error:error];
    };
    // Apply configuration before its filter and acknowledge the final update.
    // Privacy-only toggles do not need a configuration change.
    const bool same_image_config = applied_configuration_ &&
        applied_configuration_.width == config.width &&
        applied_configuration_.height == config.height &&
        applied_configuration_.showsCursor == config.showsCursor &&
        applied_configuration_.pixelFormat == config.pixelFormat &&
        applied_configuration_.scalesToFit == config.scalesToFit &&
        applied_configuration_.queueDepth == config.queueDepth;
    if (!same_image_config || applied_filter_revision_ != revision) {
      idle_image_ = nil;
      deferred_image_ = nil;
      ++deferred_generation_;
    }
    const bool same_config = same_image_config &&
        CMTimeCompare(applied_configuration_.minimumFrameInterval, config.minimumFrameInterval) == 0;
    if (same_config) {
      [source updateContentFilter:filter completionHandler:finished];
    } else {
      [source updateConfiguration:config completionHandler:^(NSError* error) {
        if (error) finished(error);
        else [source updateContentFilter:filter completionHandler:finished];
      }];
    }
  } else {
    stream_ = [[SCStream alloc] initWithFilter:filter configuration:config delegate:helper_];

    NSError *add_stream_output_error = nil;
    dispatch_queue_attr_t queue_attr =
        dispatch_queue_attr_make_with_autorelease_frequency(
            dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0),
            DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
    sample_queue_ = dispatch_queue_create("ScreenCaptureKit.Queue", queue_attr);
    bool add_stream_output_result = [stream_ addStreamOutput:helper_
                                                        type:SCStreamOutputTypeScreen
                                          sampleHandlerQueue:sample_queue_
                                                       error:&add_stream_output_error];

    if (!add_stream_output_result) {
      lock.unlock();
      RecoverCapture(generation, "addStreamOutput failed: " +
                                    NSErrorToString(add_stream_output_error));
      return;
    }

    SckHelper* helper = helper_;
    SCStream* source = stream_;
    auto handler = ^(NSError *error) {
      [helper configurationFinished:source generation:generation revision:revision
                            complete:privacy_filter_complete configuration:config error:error];
    };

    [stream_ startCaptureWithCompletionHandler:handler];
  }
}

void ScreenCapturerSckImpl::RetryPrivacyFilter() {
  SckHelper* helper;
  {
    std::lock_guard lock(lock_);
    if (!capture_requested_) return;
    helper = helper_;
  }
  // The retained helper safely ignores this callback after Destroy().
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                 dispatch_get_main_queue(), ^{ [helper privacyCoversChanged:nil]; });
}

void ScreenCapturerSckImpl::ConfigurationFinished(SCStream* source, uint64_t generation,
                                                  uint64_t revision, bool complete,
                                                  SCStreamConfiguration* configuration,
                                                  NSError* error) {
  bool refresh = false;
  {
    std::lock_guard lock(lock_);
    if (!capture_requested_ || source != stream_ ||
        generation != configuration_generation_) return;
    configuration_in_flight_ = false;
    const auto current = GetMacPrivacyCaptureState();
    refresh = reconfigure_pending_ || current.revision != revision;
    reconfigure_pending_ = false;
    if (!error) {
      stream_running_ = true;
      applied_configuration_ = configuration;
      applied_filter_revision_ = revision;
      if (privacy_) privacy_->CaptureChanged(true);
      if (complete && !refresh) {
        if (!privacy_ || AcknowledgeMacPrivacyCapture(revision))
          awaiting_recovery_filter_ = false;
        else
          refresh = true;
      }
      refresh = refresh || !complete;
      if (refresh) {
        idle_image_ = nil;
        deferred_image_ = nil;
        ++deferred_generation_;
      }
    }
    LOG_INFO("macOS privacy filter completed: generation={}, revision={}, complete={}, refresh={}, error={}",
             generation, revision, complete, refresh, NSErrorToString(error));
  }
  if (error) {
    RecoverCapture(generation, "ScreenCaptureKit configuration failed: " +
                                  NSErrorToString(error), ClassifyCaptureError(error));
    return;
  }
  if (refresh) RetryPrivacyFilter();
}

void ScreenCapturerSckImpl::RecoverCapture(uint64_t generation,
                                          const std::string& reason,
                                          CaptureInterruption cause, SCStream* stopped_stream) {
  SCStream* old_stream;
  {
    std::lock_guard lock(lock_);
    // A stop invalidates the whole stream, including any newer configuration
    // request. Enumeration/operation failures only invalidate their generation.
    if (!capture_requested_ ||
        (stopped_stream ? stopped_stream != stream_
                        : generation != configuration_generation_)) return;
    old_stream = stream_;
    stream_ = nil;
    sample_queue_ = nil;
    stream_running_ = received_frame_ = false;
    idle_image_ = nil;
    deferred_image_ = nil;
    ++deferred_generation_;
    software_pacing_ = false;
    pacing_tokens_ = 1.0;
    pacing_last_update_ = {};
    configuration_in_flight_ = reconfigure_pending_ = false;
    applied_configuration_ = nil;
    suspended_since_ = {};
    ++configuration_generation_; // Revoke pending completions and frames.
    recovery_pending_ = cause != CaptureInterruption::user_stop;
    if (recovery_pending_) {
      const auto delay = std::chrono::seconds(
          std::min(1u << std::min(recovery_attempt_, 3u), 5u));
      recovery_attempt_ = std::min(recovery_attempt_ + 1, 4u);
      next_recovery_ = Clock::now() + delay;
      LOG_WARN("ScreenCaptureKit recovery: {}; retry in {} s", reason, delay.count());
    } else {
      capture_requested_ = false;
      ++capture_session_;
      LOG_INFO("ScreenCaptureKit capture ended: {}", reason);
    }
    if (privacy_) {
      // The enumeration or reconfiguration failure can beat didStopWithError.
      // Check the old target as well as SCK's specific no-source error.
      const bool lost_target = cause == CaptureInterruption::failure && current_display_ &&
          (CGDisplayIsOnline(current_display_) != 1 ||
           CGRectIsEmpty(CGDisplayBounds(current_display_))) &&
          CGPreflightScreenCaptureAccess();
      if (privacy_->Engaged() && (cause == CaptureInterruption::display_loss || lost_target)) {
        // SCK destroyed the filtered stream. Keep the local covers and require
        // the replacement stream to acknowledge its own complete filter.
        if (!awaiting_recovery_filter_) {
          InvalidateMacPrivacyCaptureFilter();
          awaiting_recovery_filter_ = true;
        }
        privacy_->CaptureDisplayLost();
      } else {
        privacy_->Fail(reason);
        privacy_->CaptureChanged(false);
      }
    }
  }
  [old_stream stopCaptureWithCompletionHandler:nil];
}

static void DeliverPixelBuffer(const ScreenCapturer::cb_desktop_data& callback,
                               const std::string& stream_id, CVPixelBufferRef image) {
  MiniRtcNativeVideoFrame frame{};
  frame.struct_size = sizeof(frame);
  frame.type = MiniRtcNativeVideoFrameCVPixelBuffer;
  frame.width = static_cast<uint32_t>(CVPixelBufferGetWidth(image));
  frame.height = static_cast<uint32_t>(CVPixelBufferGetHeight(image));
  frame.payload.cv_pixel_buffer = image;
  frame.owner = image;
  frame.retain = &RetainCapturedPixelBuffer;
  frame.release = &ReleaseCapturedPixelBuffer;
  frame.copy_to_nv12 = &CopyCapturedPixelBufferToNv12;
  const size_t size = static_cast<size_t>(frame.width) * frame.height * 3U / 2U;
  callback(nullptr, static_cast<int>(size), frame.width, frame.height, stream_id.c_str(), &frame);
}

bool ScreenCapturerSckImpl::CheckCaptureHealth(uint64_t session) {
  uint64_t generation = 0;
  uint64_t window_id = 0;
  int applied_w = 0;
  int applied_h = 0;
  bool window_already_closed = false;
  {
    std::lock_guard lock(lock_);
    if (!capture_requested_ || session != capture_session_) return false;
    window_id = target_window_id_;
    window_already_closed = window_state_.closed;
    if (applied_configuration_) {
      applied_w = static_cast<int>(applied_configuration_.width);
      applied_h = static_cast<int>(applied_configuration_.height);
    }
  }

  if (window_id != 0) {
    if (window_already_closed) return false;
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    if (!cg.exists) {
      SCStream* old_stream = nil;
      cb_desktop_data notify_cb = nullptr;
      {
        std::lock_guard lock(lock_);
        if (!capture_requested_ || session != capture_session_ ||
            target_window_id_ != window_id) {
          return false;
        }
        HandleWindowClosedLocked(old_stream, notify_cb);
      }
      LOG_INFO("ScreenCaptureKit target window {} closed during capture",
               window_id);
      if (old_stream) [old_stream stopCaptureWithCompletionHandler:nil];
      if (notify_cb) notify_cb(nullptr, kBackendReset, 0, 0, "", nullptr);
      return false;
    }

    const bool minimized = IsMacWindowMinimized(
        static_cast<pid_t>(cg.pid), cg.title, cg.bounds, cg.on_screen);
    bool needs_resize_reconfigure = false;
    if (!minimized && cg.bounds.size.width >= 2.0 &&
        cg.bounds.size.height >= 2.0) {
      const CGDirectDisplayID display_id = FindMacDisplayForRect(cg.bounds);
      const double scale = GetMacBackingScaleForDisplay(display_id);
      const int floored_w =
          static_cast<int>(std::floor(cg.bounds.size.width * scale)) & ~1;
      const int floored_h =
          static_cast<int>(std::floor(cg.bounds.size.height * scale)) & ~1;
      if (floored_w >= 2 && floored_h >= 2) {
        const auto [fit_w, fit_h] =
            minirtc::FitVideoResolution(floored_w, floored_h, 0, 0);
        if (applied_w > 0 && applied_h > 0 &&
            (fit_w != applied_w || fit_h != applied_h)) {
          needs_resize_reconfigure = true;
        }
      }
      std::lock_guard lock(lock_);
      if (target_window_id_ == window_id) {
        window_state_.left = ClampMacCoord(cg.bounds.origin.x);
        window_state_.top = ClampMacCoord(cg.bounds.origin.y);
        window_state_.width = ClampMacDimension(cg.bounds.size.width);
        window_state_.height = ClampMacDimension(cg.bounds.size.height);
        window_state_.scale_factor = scale;
        window_state_.minimized = false;
        window_state_.maximized = IsMacWindowMaximized(cg.bounds, false);
        if (!cg.title.empty()) window_state_.title = cg.title;
      }
    } else if (minimized) {
      std::lock_guard lock(lock_);
      if (target_window_id_ == window_id) {
        window_state_.minimized = true;
        window_state_.maximized = false;
        suspended_since_ = {};
      }
    }
    if (needs_resize_reconfigure) StartOrReconfigureCapturer();
  }

  bool retry = false;
  const char* failure = nullptr;
  __attribute__((objc_precise_lifetime)) id image = nil;
  cb_desktop_data callback;
  std::string stream_id;
  {
    std::lock_guard lock(lock_);
    if (!capture_requested_ || session != capture_session_) return false;
    generation = configuration_generation_;
    const auto now = Clock::now();
    const bool window_minimized =
        target_window_id_ != 0 && window_state_.minimized;
    if (recovery_pending_) {
      if (now >= next_recovery_) {
        recovery_pending_ = false;
        capture_attempt_started_ = now;
        retry = true;
      }
    } else if (configuration_in_flight_ &&
               now - configuration_started_ >= kCaptureStartTimeout) {
      failure = "ScreenCaptureKit configuration timed out";
    } else if (!window_minimized && (!stream_running_ || !received_frame_) &&
               now - capture_attempt_started_ >= kCaptureStartTimeout) {
      failure = "ScreenCaptureKit did not deliver its first frame";
    } else if (!window_minimized && suspended_since_ != Clock::time_point{} &&
               now - suspended_since_ >= kCaptureStartTimeout) {
      failure = "ScreenCaptureKit frame updates remained suspended";
    } else if (stream_running_ && !configuration_in_flight_ && !awaiting_recovery_filter_ &&
               !window_minimized &&
               idle_image_ && now - last_delivery_ >= kIdleRefreshInterval &&
               (target_window_id_ != 0 ||
                applied_filter_revision_ == GetMacPrivacyCaptureState().revision)) {
      image = idle_image_;
      callback = _on_data;
      stream_id = current_stream_id_;
      last_delivery_ = now;
    }
  }
  if (failure) RecoverCapture(generation, failure);
  if (retry) StartOrReconfigureCapturer();
  if (image) DeliverPixelBuffer(callback, stream_id, (__bridge CVPixelBufferRef)image);
  return true;
}

void ScreenCapturerSckImpl::CaptureStopped(SCStream* source, NSError* error) {
  if (!source) return;
  uint64_t window_id = 0;
  {
    std::lock_guard lock(lock_);
    if (source == stream_) window_id = target_window_id_;
  }
  if (window_id != 0) {
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    if (!cg.exists || ClassifyCaptureError(error) == CaptureInterruption::display_loss) {
      SCStream* old_stream = nil;
      cb_desktop_data notify_cb = nullptr;
      {
        std::lock_guard lock(lock_);
        if (source == stream_ && target_window_id_ == window_id) {
          HandleWindowClosedLocked(old_stream, notify_cb);
        }
      }
      LOG_INFO("ScreenCaptureKit window {} stream stopped (closed): {}",
               window_id, NSErrorToString(error));
      if (old_stream) [old_stream stopCaptureWithCompletionHandler:nil];
      if (notify_cb) notify_cb(nullptr, kBackendReset, 0, 0, "", nullptr);
      return;
    }
  }
  // The system's explicit Stop Sharing action cancels capture until the next
  // connection. Only unexpected/system interruptions should restart it.
  RecoverCapture(0, "ScreenCaptureKit stream stopped: " + NSErrorToString(error),
                 ClassifyCaptureError(error), source);
}

void ScreenCapturerSckImpl::CaptureSuspended(SCStream* source) {
  uint64_t window_id = 0;
  {
    std::lock_guard lock(lock_);
    if (capture_requested_ && source == stream_) {
      window_id = target_window_id_;
      if (suspended_since_ == Clock::time_point{}) {
        idle_image_ = nil;
        deferred_image_ = nil;
        ++deferred_generation_;
        pacing_tokens_ = 1.0;
        pacing_last_update_ = {};
        suspended_since_ = Clock::now();
      }
    }
  }
  if (window_id != 0) {
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    SCStream* old_stream = nil;
    cb_desktop_data notify_cb = nullptr;
    {
      std::lock_guard lock(lock_);
      if (!capture_requested_ || source != stream_ ||
          target_window_id_ != window_id) {
        return;
      }
      if (!cg.exists) {
        HandleWindowClosedLocked(old_stream, notify_cb);
      } else if (!cg.on_screen) {
        window_state_.minimized = true;
        window_state_.maximized = false;
      }
    }
    if (old_stream) [old_stream stopCaptureWithCompletionHandler:nil];
    if (notify_cb) notify_cb(nullptr, kBackendReset, 0, 0, "", nullptr);
  }
}

void ScreenCapturerSckImpl::OnNewCVPixelBuffer(SCStream* source,
                                              CVPixelBufferRef pixelBuffer) {
  if (!pixelBuffer) {
    return;
  }

  const size_t width = CVPixelBufferGetWidth(pixelBuffer);
  const size_t height = CVPixelBufferGetHeight(pixelBuffer);
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(pixelBuffer);
  if (width == 0 || height == 0 || (width & 1U) != 0 ||
      (height & 1U) != 0 || !CVPixelBufferIsPlanar(pixelBuffer) ||
      CVPixelBufferGetPlaneCount(pixelBuffer) < 2 ||
      (pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
       pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)) {
    LOG_ERROR("Invalid CVPixelBuffer: width={}, height={}, format={}, planes={}",
              width, height, pixel_format,
              CVPixelBufferGetPlaneCount(pixelBuffer));
    return;
  }

  const size_t required_size = width * height * 3U / 2U;
  if (required_size > static_cast<size_t>((std::numeric_limits<int>::max)())) {
    LOG_ERROR("Captured frame is too large: {} bytes", required_size);
    return;
  }

  cb_desktop_data callback;
  std::string stream_id;
  bool log_native_output = false;
  bool restarted = false;
  bool deliver_now = true;
  int64_t defer_delay_ns = 0;
  uint64_t flush_generation = 0;
  dispatch_queue_t flush_queue = nil;
  SckHelper* flush_helper = nil;
  uint64_t poll_window_id = 0;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!_on_data || !capture_requested_ || source != stream_ || awaiting_recovery_filter_) {
      return;
    }
    if (target_window_id_ != 0) {
      stream_id = MakeDisplayStreamId(0);
      window_state_.frame_width = static_cast<int>(width);
      window_state_.frame_height = static_cast<int>(height);
      window_state_.minimized = false;
      const auto now_poll = Clock::now();
      if (last_window_bounds_poll_ == Clock::time_point{} ||
          now_poll - last_window_bounds_poll_ >= std::chrono::milliseconds(100)) {
        last_window_bounds_poll_ = now_poll;
        poll_window_id = target_window_id_;
      }
    } else {
      stream_id = ResolveDisplayStreamId(current_stream_id_.c_str(),
                                         display_info_list_.size(),
                                         current_monitor_index_);
    }
    if (stream_id.empty()) {
      if (!invalid_stream_id_logged_) {
        LOG_ERROR("Dropping macOS frames without a registered stream id, "
                  "display_id={}",
                  current_display_);
        invalid_stream_id_logged_ = true;
      }
      return;
    }
    invalid_stream_id_logged_ = false;
    restarted = !received_frame_ || suspended_since_ != Clock::time_point{};
    received_frame_ = true;
    if (capturing_privacy_display_ && privacy_) {
      const auto state = GetMacPrivacyCaptureState();
      if (state.display_off_target == current_display_ && current_display_ &&
          applied_filter_revision_ == state.revision) privacy_->NoteDisplayOffFrame();
    }
    suspended_since_ = {};
    recovery_attempt_ = 0;
    callback = _on_data;
    // Keep the latest image through a rate-only update. After a display or
    // filter change, start caching again once SCK acknowledges the update.
    if (!configuration_in_flight_ || !applied_configuration_ || idle_image_)
      idle_image_ = (__bridge id)pixelBuffer;
    const auto now = Clock::now();
    if (software_pacing_ && fps_ > 0) {
      constexpr double kPhaseTolerance = 0.15;
      constexpr double kMaxTokens = 1.99;
      if (restarted || pacing_last_update_ == Clock::time_point{}) {
        pacing_tokens_ = 1.0;
      } else {
        const double elapsed_sec =
            std::chrono::duration<double>(now - pacing_last_update_).count();
        const double added = std::max(0.0, elapsed_sec) * static_cast<double>(fps_);
        if (added >= 1.5) {
          pacing_tokens_ = 1.0;
        } else {
          pacing_tokens_ = std::min(pacing_tokens_ + added, kMaxTokens);
        }
      }
      pacing_last_update_ = now;
      if (restarted || pacing_tokens_ >= 1.0 - kPhaseTolerance) {
        pacing_tokens_ -= 1.0;
        deferred_image_ = nil;
        ++deferred_generation_;
      } else {
        deliver_now = false;
        deferred_image_ = (__bridge id)pixelBuffer;
        if (scheduled_flush_generation_ != deferred_generation_ &&
            sample_queue_ && helper_) {
          scheduled_flush_generation_ = deferred_generation_;
          flush_generation = deferred_generation_;
          const double remaining_sec =
              std::max(0.001, (1.0 - pacing_tokens_) / static_cast<double>(fps_));
          defer_delay_ns = static_cast<int64_t>(remaining_sec * 1e9);
          flush_queue = sample_queue_;
          flush_helper = helper_;
        }
      }
    }
    if (deliver_now) {
      last_delivery_ = now;
    }
    if (!native_output_logged_) {
      native_output_logged_ = true;
      log_native_output = true;
    }
  }

  if (log_native_output) {
    LOG_INFO("macOS ScreenCaptureKit native CVPixelBuffer output enabled");
  }
  if (poll_window_id != 0) {
    const auto cg = QueryMacCgWindowSnapshot(poll_window_id);
    if (cg.exists && cg.bounds.size.width >= 2.0 &&
        cg.bounds.size.height >= 2.0) {
      const CGDirectDisplayID display_id = FindMacDisplayForRect(cg.bounds);
      const double scale = GetMacBackingScaleForDisplay(display_id);
      std::lock_guard<std::mutex> lock(lock_);
      if (target_window_id_ == poll_window_id) {
        window_state_.left = ClampMacCoord(cg.bounds.origin.x);
        window_state_.top = ClampMacCoord(cg.bounds.origin.y);
        window_state_.width = ClampMacDimension(cg.bounds.size.width);
        window_state_.height = ClampMacDimension(cg.bounds.size.height);
        window_state_.scale_factor = scale;
        if (!cg.title.empty()) window_state_.title = cg.title;
      }
    }
  }
  if (!deliver_now) {
    if (flush_helper && flush_queue && defer_delay_ns > 0) {
      [flush_helper scheduleDeferredFlush:flush_generation
                                  delayNs:defer_delay_ns
                                  onQueue:flush_queue];
    }
    return;
  }
  if (restarted) callback(nullptr, kBackendReset, 0, 0, "", nullptr);
  DeliverPixelBuffer(callback, stream_id, pixelBuffer);
}

void ScreenCapturerSckImpl::FlushDeferredFrame(uint64_t generation) {
  __attribute__((objc_precise_lifetime)) id image = nil;
  cb_desktop_data callback;
  std::string stream_id;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!capture_requested_ || !stream_ || awaiting_recovery_filter_ ||
        !_on_data || generation != deferred_generation_ || !deferred_image_) {
      return;
    }
    stream_id = target_window_id_ != 0
                    ? MakeDisplayStreamId(0)
                    : ResolveDisplayStreamId(current_stream_id_.c_str(),
                                             display_info_list_.size(),
                                             current_monitor_index_);
    if (stream_id.empty()) return;
    image = deferred_image_;
    deferred_image_ = nil;
    ++deferred_generation_;
    callback = _on_data;
    const auto now = Clock::now();
    if (pacing_last_update_ != Clock::time_point{} && fps_ > 0) {
      const double elapsed_sec =
          std::chrono::duration<double>(now - pacing_last_update_).count();
      pacing_tokens_ = std::min(
          pacing_tokens_ + std::max(0.0, elapsed_sec) * static_cast<double>(fps_),
          1.99);
    } else {
      pacing_tokens_ = 1.0;
    }
    pacing_tokens_ = std::max(0.0, pacing_tokens_ - 1.0);
    pacing_last_update_ = now;
    last_delivery_ = now;
  }
  if (image) {
    DeliverPixelBuffer(callback, stream_id, (__bridge CVPixelBufferRef)image);
  }
}

void ScreenCapturerSckImpl::StartOrReconfigureCapturer() {
  SckHelper *local_helper;
  uint64_t generation;
  uint64_t revision;
  {
    std::lock_guard lock(lock_);
    if (!capture_requested_ || recovery_pending_) return;
    if (configuration_in_flight_) { reconfigure_pending_ = true; return; }
    // Include content enumeration in the in-flight operation so screen-change
    // notifications cannot keep superseding a slow request while locked.
    configuration_in_flight_ = true;
    configuration_started_ = Clock::now();
    reconfigure_pending_ = false;
    local_helper = helper_;
    generation = ++configuration_generation_;
    revision = GetMacPrivacyCaptureState().revision;
  }
  if (!local_helper) {
    LOG_ERROR("Cannot reconfigure capturer: helper is null");
    return;
  }

  if (!CGPreflightScreenCaptureAccess()) {
    RecoverCapture(generation, "Screen recording permission not granted");
    return;
  }

  auto handler = ^(SCShareableContent *content, NSError *error) {
    [local_helper onShareableContentCreated:content generation:generation
                                    revision:revision error:error];
  };
  [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                           onScreenWindowsOnly:NO
                                             completionHandler:handler];
}

@implementation SckHelper {
  // This lock is to prevent the capturer being destroyed while an instance
  // method is still running on another thread.
  std::mutex _capturer_lock;
  ScreenCapturerSckImpl *_capturer;
  dispatch_queue_t _completion_queue;
}

- (instancetype)initWithCapturer:(ScreenCapturerSckImpl *)capturer {
  self = [super init];
  if (self) {
    _capturer = capturer;
    _completion_queue = dispatch_queue_create("CrossDeck.ScreenCaptureKit.Completions",
                                              DISPATCH_QUEUE_SERIAL);
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(privacyCoversChanged:)
        name:@"CrossDeskPrivacyCoversChanged" object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(screenParametersChanged:)
        name:NSApplicationDidChangeScreenParametersNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(screenParametersChanged:)
        name:@"CrossDeskHeadlessDisplayLost" object:nil];
  }
  return self;
}

- (void)privacyCoversChanged:(NSNotification*)notification {
  std::lock_guard<std::mutex> lock(_capturer_lock);
  if (_capturer) _capturer->CaptureConfigurationChanged();
}
- (void)scheduleDeferredFlush:(uint64_t)generation
                      delayNs:(int64_t)delay_ns
                      onQueue:(dispatch_queue_t)queue {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns), queue, ^{
    std::lock_guard<std::mutex> lock(self->_capturer_lock);
    if (self->_capturer) self->_capturer->FlushDeferredFrame(generation);
  });
}
- (void)scheduleHealthCheck:(uint64_t)session {
  // Use the completion queue rather than the UI queue: capture recovery must
  // also progress while the app is in the background or the screen is locked.
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                 _completion_queue, ^{
    std::lock_guard<std::mutex> lock(self->_capturer_lock);
    if (self->_capturer && self->_capturer->CheckCaptureHealth(session))
      [self scheduleHealthCheck:session];
  });
}
- (void)screenParametersChanged:(NSNotification*)notification {
  // Defer until the mode switch has completed, then fetch fresh SCDisplay
  // geometry and update the stream's pixel dimensions and input bounds.
  const CGDirectDisplayID retired = [notification.userInfo[@"retiredDisplayID"] unsignedIntValue];
  dispatch_async(_completion_queue, ^{
    std::lock_guard<std::mutex> lock(self->_capturer_lock);
    if (self->_capturer) self->_capturer->ScreenParametersChanged(retired);
  });
}
- (void)configurationFinished:(SCStream*)stream generation:(uint64_t)generation
                     revision:(uint64_t)revision complete:(BOOL)complete
                configuration:(SCStreamConfiguration*)configuration error:(NSError*)error {
  // SCK may call a completion inline (notably updateContentFilter when nothing
  // changed). The caller can still hold both _capturer_lock and the capturer's
  // state lock. Always defer before acquiring either lock, including errors.
  // The block retains this helper; releaseCapturer revokes queued callbacks
  // before the C++ capturer is destroyed.
  dispatch_async(_completion_queue, ^{
    std::lock_guard<std::mutex> lock(self->_capturer_lock);
    if (self->_capturer)
      self->_capturer->ConfigurationFinished(stream, generation, revision, complete,
                                             configuration, error);
  });
}
- (void)onShareableContentCreated:(SCShareableContent *)content generation:(uint64_t)generation
                       revision:(uint64_t)revision error:(NSError*)error {
  dispatch_async(_completion_queue, ^{
    std::lock_guard<std::mutex> lock(self->_capturer_lock);
    if (self->_capturer)
      self->_capturer->OnShareableContentCreated(content, generation, revision, error);
  });
}

- (void)stream:(SCStream *)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
  if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sampleBuffer)) return;
  CFArrayRef attachmentsArray = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
  if (!attachmentsArray || CFArrayGetCount(attachmentsArray) == 0) {
    return;
  }

  CFDictionaryRef attachment =
      static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachmentsArray, 0));
  NSNumber* status = (__bridge NSNumber*)CFDictionaryGetValue(
      attachment, (__bridge CFStringRef)SCStreamFrameInfoStatus);
  if (!status) return;

  std::lock_guard<std::mutex> lock(_capturer_lock);
  if (!_capturer) return;
  // Status-only buffers may have no image. Observe suspension before asking
  // for a pixel buffer; ordinary idle frames must not trigger recovery.
  switch (status.integerValue) {
    case SCFrameStatusBlank:
    case SCFrameStatusSuspended:
    case SCFrameStatusStopped:
      _capturer->CaptureSuspended(stream);
      return;
    case SCFrameStatusComplete:
      break;
    default:
      return;
  }
  // The sample buffer owns its image for the duration of this callback.
  _capturer->OnNewCVPixelBuffer(stream, CMSampleBufferGetImageBuffer(sampleBuffer));
}

- (void)releaseCapturer {
  [NSNotificationCenter.defaultCenter removeObserver:self];
  std::lock_guard<std::mutex> lock(_capturer_lock);
  _capturer = nullptr;
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
  dispatch_async(_completion_queue, ^{
    std::lock_guard<std::mutex> lock(self->_capturer_lock);
    if (self->_capturer) self->_capturer->CaptureStopped(stream, error);
  });
}

@end

std::unique_ptr<ScreenCapturerSckBackend>
ScreenCapturerSck::CreateScreenCapturerSck() {
  return std::make_unique<ScreenCapturerSckImpl>();
}

namespace crossdesk {

std::vector<RemoteAppWindowInfo> EnumerateMacRemoteAppWindows(
    bool exclude_current_process) {
  std::vector<RemoteAppWindowInfo> result;
  @autoreleasepool {
    const auto excluded_ids = CollectMacPrivacyExcludedWindowIds();
    const pid_t self_pid = getpid();
    const pid_t front_pid =
        NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;

    // Prefer SCShareableContent when Screen Recording access is available so
    // returned IDs match SCContentFilter initWithDesktopIndependentWindow:.
    bool used_sck = false;
    if (CGPreflightScreenCaptureAccess()) {
      dispatch_semaphore_t sema = dispatch_semaphore_create(0);
      __block SCShareableContent* sck_content = nil;
      [SCShareableContent
          getShareableContentExcludingDesktopWindows:YES
                                 onScreenWindowsOnly:NO
                                   completionHandler:^(SCShareableContent* c,
                                                       NSError* err) {
                                     if (!err) sck_content = c;
                                     dispatch_semaphore_signal(sema);
                                   }];
      if (dispatch_semaphore_wait(
              sema, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0 &&
          sck_content && sck_content.windows) {
        used_sck = true;
        bool front_marked = false;
        for (SCWindow* window in sck_content.windows) {
          if (result.size() >= kMaxRemoteAppWindows) break;
          if (window.windowLayer != 0) continue;
          const uint32_t win_id = static_cast<uint32_t>(window.windowID);
          if (win_id == 0 || excluded_ids.count(win_id) != 0) continue;
          SCRunningApplication* sc_app = window.owningApplication;
          if (!sc_app) continue;
          const pid_t pid = sc_app.processID;
          if (pid <= 0 || (exclude_current_process && pid == self_pid)) {
            continue;
          }
          if (IsExcludedMacOverlayApp(sc_app.bundleIdentifier,
                                      sc_app.applicationName)) {
            continue;
          }
          NSRunningApplication* running_app =
              [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
          if (!running_app ||
              running_app.activationPolicy !=
                  NSApplicationActivationPolicyRegular) {
            continue;
          }
          const CGRect frame = window.frame;
          if (frame.size.width < 2.0 || frame.size.height < 2.0) continue;

          std::string title = SanitizeRemoteAppText(
              NSStringToUtf8(window.title), kMaxRemoteAppTitleBytes);
          std::string app_name = SanitizeRemoteAppText(
              NSStringToUtf8(sc_app.applicationName), kMaxRemoteAppNameBytes);
          if (title.empty() && app_name.empty()) continue;
          if (title.empty()) title = app_name;

          const bool on_screen = window.isOnScreen ? true : false;
          const bool minimized =
              IsMacWindowMinimized(pid, title, frame, on_screen);
          bool active = false;
          if (!front_marked && !minimized && on_screen && pid == front_pid) {
            active = true;
            front_marked = true;
          }

          RemoteAppWindowInfo info{};
          info.window_id = static_cast<uint64_t>(win_id);
          info.title = std::move(title);
          info.app_name = std::move(app_name);
          info.pid = static_cast<uint32_t>(pid);
          info.left = ClampMacCoord(frame.origin.x);
          info.top = ClampMacCoord(frame.origin.y);
          info.width = ClampMacDimension(frame.size.width);
          info.height = ClampMacDimension(frame.size.height);
          info.minimized = minimized;
          info.active = active;
          info.maximized = IsMacWindowMaximized(frame, minimized);
          if (ValidateRemoteAppWindowInfo(info)) {
            result.push_back(std::move(info));
          }
        }
      }
    }

    if (!used_sck) {
      NSArray* list = CFBridgingRelease(CGWindowListCopyWindowInfo(
          kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements,
          kCGNullWindowID));
      bool front_marked = false;
      for (id raw_entry in list) {
        if (result.size() >= kMaxRemoteAppWindows) break;
        if (![raw_entry isKindOfClass:[NSDictionary class]]) continue;
        NSDictionary* entry = (NSDictionary*)raw_entry;
        NSNumber* layer_num = entry[(__bridge NSString*)kCGWindowLayer];
        if (!layer_num || layer_num.intValue != 0) continue;
        NSNumber* win_num = entry[(__bridge NSString*)kCGWindowNumber];
        const uint32_t win_id = win_num ? win_num.unsignedIntValue : 0;
        if (win_id == 0 || excluded_ids.count(win_id) != 0) continue;
        NSNumber* alpha_num = entry[(__bridge NSString*)kCGWindowAlpha];
        if (alpha_num && alpha_num.doubleValue <= 0.01) continue;
        NSNumber* pid_num = entry[(__bridge NSString*)kCGWindowOwnerPID];
        const pid_t pid = pid_num ? static_cast<pid_t>(pid_num.intValue) : 0;
        if (pid <= 0 || (exclude_current_process && pid == self_pid)) continue;

        NSRunningApplication* running_app =
            [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        if (!running_app ||
            running_app.activationPolicy !=
                NSApplicationActivationPolicyRegular) {
          continue;
        }
        NSString* owner_name = entry[(__bridge NSString*)kCGWindowOwnerName];
        if (IsExcludedMacOverlayApp(running_app.bundleIdentifier, owner_name)) {
          continue;
        }
        NSDictionary* bounds_dict = entry[(__bridge NSString*)kCGWindowBounds];
        CGRect frame = CGRectZero;
        if (!bounds_dict ||
            !CGRectMakeWithDictionaryRepresentation(
                (__bridge CFDictionaryRef)bounds_dict, &frame) ||
            frame.size.width < 2.0 || frame.size.height < 2.0) {
          continue;
        }

        NSString* title_ns = entry[(__bridge NSString*)kCGWindowName];
        std::string title = SanitizeRemoteAppText(NSStringToUtf8(title_ns),
                                                  kMaxRemoteAppTitleBytes);
        std::string app_name = SanitizeRemoteAppText(
            NSStringToUtf8(owner_name ? owner_name : running_app.localizedName),
            kMaxRemoteAppNameBytes);
        if (title.empty() && app_name.empty()) continue;
        if (title.empty()) title = app_name;

        NSNumber* onscreen_num = entry[(__bridge NSString*)kCGWindowIsOnscreen];
        const bool on_screen = onscreen_num ? onscreen_num.boolValue : false;
        const bool minimized =
            IsMacWindowMinimized(pid, title, frame, on_screen);
        bool active = false;
        if (!front_marked && !minimized && on_screen && pid == front_pid) {
          active = true;
          front_marked = true;
        }

        RemoteAppWindowInfo info{};
        info.window_id = static_cast<uint64_t>(win_id);
        info.title = std::move(title);
        info.app_name = std::move(app_name);
        info.pid = static_cast<uint32_t>(pid);
        info.left = ClampMacCoord(frame.origin.x);
        info.top = ClampMacCoord(frame.origin.y);
        info.width = ClampMacDimension(frame.size.width);
        info.height = ClampMacDimension(frame.size.height);
        info.minimized = minimized;
        info.active = active;
        info.maximized = IsMacWindowMaximized(frame, minimized);
        if (ValidateRemoteAppWindowInfo(info)) {
          result.push_back(std::move(info));
        }
      }
    }
  }
  return result;
}

bool QueryMacRemoteAppWindowInfo(uint64_t window_id,
                                 RemoteAppWindowInfo* out_info) {
  if (!out_info || window_id == 0) return false;
  const auto cg = QueryMacCgWindowSnapshot(window_id);
  if (!cg.exists) return false;
  @autoreleasepool {
    const pid_t front_pid =
        NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
    RemoteAppWindowInfo info{};
    info.window_id = window_id;
    info.pid = cg.pid;
    info.title = cg.title.empty() ? cg.app_name : cg.title;
    info.app_name = cg.app_name;
    info.left = ClampMacCoord(cg.bounds.origin.x);
    info.top = ClampMacCoord(cg.bounds.origin.y);
    info.width = ClampMacDimension(cg.bounds.size.width);
    info.height = ClampMacDimension(cg.bounds.size.height);
    info.minimized = IsMacWindowMinimized(
        static_cast<pid_t>(cg.pid), info.title, cg.bounds, cg.on_screen);
    info.active = !info.minimized && cg.on_screen &&
                  static_cast<pid_t>(cg.pid) == front_pid;
    info.maximized = IsMacWindowMaximized(cg.bounds, info.minimized);
    *out_info = std::move(info);
  }
  return true;
}

bool ActivateMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint) {
  @autoreleasepool {
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    const pid_t pid =
        cg.exists && cg.pid != 0 ? static_cast<pid_t>(cg.pid)
                                 : static_cast<pid_t>(pid_hint);
    if (pid <= 0) return false;

    NSRunningApplication* app =
        [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    bool activated = false;
    if (app) {
      if (@available(macOS 14.0, *)) {
        activated = [app activateWithOptions:0] ? true : false;
      } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        activated =
            [app activateWithOptions:NSApplicationActivateIgnoringOtherApps]
                ? true
                : false;
#pragma clang diagnostic pop
      }
    }

    if (AXIsProcessTrusted()) {
      ScopedCFRef win(
          CopyMatchingAxWindow(pid, cg.title, cg.bounds, cg.exists));
      if (win) {
        auto ax_win = static_cast<AXUIElementRef>(win.ref);
        bool minimized = false;
        if (CopyAxBoolAttr(ax_win, kAXMinimizedAttribute, &minimized) &&
            minimized) {
          AXUIElementSetAttributeValue(ax_win, kAXMinimizedAttribute,
                                       kCFBooleanFalse);
        }
        AXUIElementSetAttributeValue(ax_win, kAXMainAttribute, kCFBooleanTrue);
        if (AXUIElementPerformAction(ax_win, kAXRaiseAction) ==
            kAXErrorSuccess) {
          activated = true;
        }
      }
    }
    return activated;
  }
}

bool RestoreMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint) {
  return ActivateMacRemoteAppWindow(window_id, pid_hint);
}

bool MaximizeMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint) {
  @autoreleasepool {
    if (!AXIsProcessTrusted()) return false;
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    const pid_t pid =
        cg.exists && cg.pid != 0 ? static_cast<pid_t>(cg.pid)
                                 : static_cast<pid_t>(pid_hint);
    if (pid <= 0) return false;

    const CGDirectDisplayID display_id =
        cg.exists ? FindMacDisplayForRect(cg.bounds) : CGMainDisplayID();
    CGRect target_frame = CGRectZero;
    if (!GetMacDisplayVisibleFrameQuartz(display_id, &target_frame)) {
      target_frame = CGDisplayBounds(display_id);
    }
    if (target_frame.size.width < 2.0 || target_frame.size.height < 2.0) {
      return false;
    }

    ScopedCFRef win(CopyMatchingAxWindow(pid, cg.title, cg.bounds, cg.exists));
    if (!win) return false;
    auto ax_win = static_cast<AXUIElementRef>(win.ref);
    bool minimized = false;
    if (CopyAxBoolAttr(ax_win, kAXMinimizedAttribute, &minimized) && minimized) {
      AXUIElementSetAttributeValue(ax_win, kAXMinimizedAttribute,
                                   kCFBooleanFalse);
    }
    CGPoint origin = target_frame.origin;
    CGSize size = target_frame.size;
    ScopedCFRef pos_val(AXValueCreate(kAXValueTypeCGPoint, &origin));
    ScopedCFRef size_val(AXValueCreate(kAXValueTypeCGSize, &size));
    if (!pos_val || !size_val) return false;
    const AXError pos_err =
        AXUIElementSetAttributeValue(ax_win, kAXPositionAttribute, pos_val.ref);
    const AXError size_err =
        AXUIElementSetAttributeValue(ax_win, kAXSizeAttribute, size_val.ref);
    return pos_err == kAXErrorSuccess || size_err == kAXErrorSuccess;
  }
}

bool CloseMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint) {
  @autoreleasepool {
    if (!AXIsProcessTrusted()) return false;
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    const pid_t pid =
        cg.exists && cg.pid != 0 ? static_cast<pid_t>(cg.pid)
                                 : static_cast<pid_t>(pid_hint);
    if (pid <= 0) return false;

    ScopedCFRef win(CopyMatchingAxWindow(pid, cg.title, cg.bounds, cg.exists));
    if (!win) return false;
    CFTypeRef close_raw = nullptr;
    if (AXUIElementCopyAttributeValue(static_cast<AXUIElementRef>(win.ref),
                                      kAXCloseButtonAttribute,
                                      &close_raw) != kAXErrorSuccess ||
        !close_raw) {
      return false;
    }
    ScopedCFRef owned_close(close_raw);
    if (CFGetTypeID(close_raw) != AXUIElementGetTypeID()) return false;
    return AXUIElementPerformAction(static_cast<AXUIElementRef>(close_raw),
                                    kAXPressAction) == kAXErrorSuccess;
  }
}

}  // namespace crossdesk
