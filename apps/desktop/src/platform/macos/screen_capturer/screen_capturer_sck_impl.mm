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
#include <dlfcn.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "display_info.h"
#include <display_stream_id.h>
#include "rd_log.h"
#include "sck_capture_policy.h"
#include "sck_remote_app_popup_policy.h"
#include "sdr_color.h"
#include "video_resolution_limit.h"
#include "privacy_controller.h"
#include "../privacy/privacy_capture_state.h"
#include <algorithm>

using namespace crossdesk;

class ScreenCapturerSckImpl;

static const int kFullDesktopScreenId = -1;

struct MacRemoteAppFrameBounds {
  bool valid = false;
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  bool has_popup = false;
};

static thread_local MacRemoteAppFrameBounds
    g_current_mac_remote_app_frame_bounds{};

class ScopedMacRemoteAppFrameBounds {
 public:
  explicit ScopedMacRemoteAppFrameBounds(const MacRemoteAppFrameBounds& bounds)
      : previous_(g_current_mac_remote_app_frame_bounds) {
    g_current_mac_remote_app_frame_bounds = bounds;
  }
  ~ScopedMacRemoteAppFrameBounds() {
    g_current_mac_remote_app_frame_bounds = previous_;
  }
  ScopedMacRemoteAppFrameBounds(const ScopedMacRemoteAppFrameBounds&) = delete;
  ScopedMacRemoteAppFrameBounds& operator=(
      const ScopedMacRemoteAppFrameBounds&) = delete;

 private:
  MacRemoteAppFrameBounds previous_;
};

enum class CaptureInterruption { failure, display_loss, user_stop, stream_stall };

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

static bool IsSck8BitBiPlanarFormat(OSType pixel_format) {
  return pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
         pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

static bool IsSck10BitBiPlanarFormat(OSType pixel_format) {
  return pixel_format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
         pixel_format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
}

static bool IsSupportedSckPixelFormat(OSType pixel_format) {
  return IsSck8BitBiPlanarFormat(pixel_format) ||
         IsSck10BitBiPlanarFormat(pixel_format);
}

// Runtime-only probe for macOS 15+ SCStreamConfiguration.captureDynamicRange.
// Uses NSSelectorFromString + respondsToSelector: so builds on both macOS 14
// SDK and macOS 15/26 SDK compile with zero warnings or errors.
static bool SupportsSckHdrDynamicRangeRuntime() {
  if (@available(macOS 15.0, *)) {
    static const bool supported = []() -> bool {
      @autoreleasepool {
        SCStreamConfiguration* probe = [[SCStreamConfiguration alloc] init];
        if (!probe) return false;
        SEL getter = NSSelectorFromString(@"captureDynamicRange");
        SEL setter = NSSelectorFromString(@"setCaptureDynamicRange:");
        return [probe respondsToSelector:getter] &&
               [probe respondsToSelector:setter];
      }
    }();
    return supported;
  }
  return false;
}

static bool ApplySckCaptureDynamicRange(SCStreamConfiguration* config,
                                        int64_t dynamic_range) {
  if (!config) return false;
  if (@available(macOS 15.0, *)) {
    SEL setter = NSSelectorFromString(@"setCaptureDynamicRange:");
    if (![config respondsToSelector:setter]) return false;
    @try {
      using SetDynamicRangeImp = void (*)(id, SEL, NSInteger);
      auto imp = reinterpret_cast<SetDynamicRangeImp>(
          [config methodForSelector:setter]);
      if (imp) {
        imp(config, setter, static_cast<NSInteger>(dynamic_range));
        return true;
      }
      [config setValue:@(static_cast<NSInteger>(dynamic_range))
                forKey:@"captureDynamicRange"];
      return true;
    } @catch (NSException* exception) {
      LOG_WARN("ScreenCaptureKit captureDynamicRange update failed: {}",
               exception.name ? exception.name.UTF8String : "unknown");
      return false;
    }
  }
  return false;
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
  if (!IsSupportedSckPixelFormat(pixel_format)) {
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

  int result = 0;
  const bool is_10bit = IsSck10BitBiPlanarFormat(pixel_format);
  if (is_10bit) {
    const auto* y_plane = static_cast<const uint8_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
    const auto* uv_plane = static_cast<const uint8_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
    const size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
    const size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
    const size_t row_bytes = ComputeBiPlanarRowBytes(width, true);
    if (!y_plane || !uv_plane || y_stride < row_bytes ||
        uv_stride < row_bytes) {
      result = -1;
    } else {
      // P010 / 'x420' / 'xf20' stores 10-bit samples in the upper bits of each
      // little-endian uint16_t; shifting right by 8 extracts the 8-bit MSB.
      for (size_t row = 0; row < height; ++row) {
        const auto* src = reinterpret_cast<const uint16_t*>(
            y_plane + row * y_stride);
        uint8_t* dst = destination + row * width;
        for (size_t col = 0; col < width; ++col) {
          dst[col] = static_cast<uint8_t>(src[col] >> 8);
        }
      }
      uint8_t* uv_destination = destination + width * height;
      for (size_t row = 0; row < height / 2U; ++row) {
        const auto* src = reinterpret_cast<const uint16_t*>(
            uv_plane + row * uv_stride);
        uint8_t* dst = uv_destination + row * width;
        for (size_t col = 0; col < width; ++col) {
          dst[col] = static_cast<uint8_t>(src[col] >> 8);
        }
      }
    }
  } else {
    const auto *y_plane = static_cast<const uint8_t *>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
    const auto *uv_plane = static_cast<const uint8_t *>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
    const size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
    const size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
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
  }
  CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
  if (result == 0 && !is_10bit) {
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

// Dynamically resolved VideoToolbox VTPixelTransferSession API so the desktop
// screen_capturer target does not require an explicit VideoToolbox link entry
// (preserving CI cache keys while keeping full GPU-accelerated IOSurface blits).
namespace {
using VTPixelTransferSessionRefCompat = CFTypeRef;
struct VideoToolboxTransferApi {
  using CreateFn = OSStatus (*)(CFAllocatorRef,
                                VTPixelTransferSessionRefCompat*);
  using TransferFn = OSStatus (*)(VTPixelTransferSessionRefCompat,
                                  CVPixelBufferRef, CVPixelBufferRef);
  using InvalidateFn = void (*)(VTPixelTransferSessionRefCompat);

  CreateFn create = nullptr;
  TransferFn transfer = nullptr;
  InvalidateFn invalidate = nullptr;

  bool available() const noexcept { return create && transfer && invalidate; }
};

const VideoToolboxTransferApi& ResolveVideoToolboxTransferApi() {
  static const VideoToolboxTransferApi api = []() {
    VideoToolboxTransferApi loaded{};
    void* handle = dlopen(
        "/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox",
        RTLD_LAZY);
    if (!handle) return loaded;
    loaded.create = reinterpret_cast<VideoToolboxTransferApi::CreateFn>(
        dlsym(handle, "VTPixelTransferSessionCreate"));
    loaded.transfer = reinterpret_cast<VideoToolboxTransferApi::TransferFn>(
        dlsym(handle, "VTPixelTransferSessionTransferImage"));
    loaded.invalidate =
        reinterpret_cast<VideoToolboxTransferApi::InvalidateFn>(
            dlsym(handle, "VTPixelTransferSessionInvalidate"));
    return loaded;
  }();
  return api;
}
}  // namespace

// GPU-accelerated IOSurface-to-IOSurface idle snapshot blitter using
// VTPixelTransferSession (supports both 8-bit NV12 and 10-bit 420YpCbCr10),
// with a safe CPU plane-copy fallback if VideoToolbox transfer is unavailable.
class SckGpuPixelBufferBlitter {
 public:
  SckGpuPixelBufferBlitter() = default;
  ~SckGpuPixelBufferBlitter() { Reset(); }
  SckGpuPixelBufferBlitter(const SckGpuPixelBufferBlitter&) = delete;
  SckGpuPixelBufferBlitter& operator=(const SckGpuPixelBufferBlitter&) = delete;

  void Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (transfer_session_) {
      const auto& vt = ResolveVideoToolboxTransferApi();
      if (vt.invalidate) vt.invalidate(transfer_session_);
      CFRelease(transfer_session_);
      transfer_session_ = nullptr;
    }
  }

  id CreateIndependentCopy(CVPixelBufferRef source) {
    if (!source || !CVPixelBufferIsPlanar(source) ||
        CVPixelBufferGetPlaneCount(source) < 2) {
      return nil;
    }
    const size_t width = CVPixelBufferGetWidth(source);
    const size_t height = CVPixelBufferGetHeight(source);
    const OSType pixel_format = CVPixelBufferGetPixelFormatType(source);
    if (width == 0 || height == 0 || (width & 1U) != 0 || (height & 1U) != 0 ||
        !IsSupportedSckPixelFormat(pixel_format)) {
      return nil;
    }
    NSDictionary* attrs = @{
      (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
      (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey : @YES,
    };
    CVPixelBufferRef copy = nullptr;
    if (CVPixelBufferCreate(kCFAllocatorDefault, width, height, pixel_format,
                            (__bridge CFDictionaryRef)attrs, &copy) !=
            kCVReturnSuccess ||
        !copy) {
      return nil;
    }

    // Fast path: GPU/Media-Engine IOSurface-to-IOSurface blit (zero CPU memcpy).
    if (TryGpuBlit(source, copy)) {
      CVBufferPropagateAttachments(source, copy);
      return CFBridgingRelease(copy);
    }

    // Safe fallback: CPU plane copy supporting both 8-bit and 10-bit formats.
    if (!CopyPlanesCpuFallback(source, copy, width,
                               IsSck10BitBiPlanarFormat(pixel_format))) {
      CVPixelBufferRelease(copy);
      return nil;
    }
    CVBufferPropagateAttachments(source, copy);
    return CFBridgingRelease(copy);
  }

 private:
  bool TryGpuBlit(CVPixelBufferRef source, CVPixelBufferRef destination) {
    const auto& vt = ResolveVideoToolboxTransferApi();
    if (!vt.available()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!transfer_session_) {
      if (vt.create(kCFAllocatorDefault, &transfer_session_) != noErr ||
          !transfer_session_) {
        transfer_session_ = nullptr;
        return false;
      }
    }
    const OSStatus status =
        vt.transfer(transfer_session_, source, destination);
    if (status == noErr) {
      return true;
    }
    if (!blit_fallback_logged_) {
      blit_fallback_logged_ = true;
      LOG_WARN("ScreenCaptureKit VTPixelTransferSession blit failed ({}); "
               "falling back to CPU plane copy for idle snapshots",
               static_cast<int>(status));
    }
    vt.invalidate(transfer_session_);
    CFRelease(transfer_session_);
    transfer_session_ = nullptr;
    return false;
  }

  static bool CopyPlanesCpuFallback(CVPixelBufferRef source,
                                    CVPixelBufferRef destination, size_t width,
                                    bool is_10bit) {
    if (CVPixelBufferLockBaseAddress(source, kCVPixelBufferLock_ReadOnly) !=
        kCVReturnSuccess) {
      return false;
    }
    if (CVPixelBufferLockBaseAddress(destination, 0) != kCVReturnSuccess) {
      CVPixelBufferUnlockBaseAddress(source, kCVPixelBufferLock_ReadOnly);
      return false;
    }
    bool copied_ok = true;
    const size_t expected_row_bytes = ComputeBiPlanarRowBytes(width, is_10bit);
    const size_t plane_count = std::min<size_t>(
        2, std::min(CVPixelBufferGetPlaneCount(source),
                    CVPixelBufferGetPlaneCount(destination)));
    for (size_t plane = 0; plane < plane_count; ++plane) {
      const auto* src_base = static_cast<const uint8_t*>(
          CVPixelBufferGetBaseAddressOfPlane(source, plane));
      auto* dst_base = static_cast<uint8_t*>(
          CVPixelBufferGetBaseAddressOfPlane(destination, plane));
      const size_t src_bpr = CVPixelBufferGetBytesPerRowOfPlane(source, plane);
      const size_t dst_bpr =
          CVPixelBufferGetBytesPerRowOfPlane(destination, plane);
      const size_t rows =
          std::min(CVPixelBufferGetHeightOfPlane(source, plane),
                   CVPixelBufferGetHeightOfPlane(destination, plane));
      const size_t row_bytes =
          std::min(expected_row_bytes, std::min(src_bpr, dst_bpr));
      if (!src_base || !dst_base || row_bytes == 0 || rows == 0) {
        copied_ok = false;
        break;
      }
      for (size_t row = 0; row < rows; ++row) {
        std::memcpy(dst_base + row * dst_bpr, src_base + row * src_bpr,
                    row_bytes);
      }
    }
    CVPixelBufferUnlockBaseAddress(destination, 0);
    CVPixelBufferUnlockBaseAddress(source, kCVPixelBufferLock_ReadOnly);
    return copied_ok;
  }

  std::mutex mutex_;
  VTPixelTransferSessionRefCompat transfer_session_ = nullptr;
  bool blit_fallback_logged_ = false;
};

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
- (void)schedulePopupMonitor:(uint64_t)session;
- (void)scheduleDeferredFlush:(uint64_t)generation
                      delayNs:(int64_t)delay_ns
                      onQueue:(dispatch_queue_t)queue;
- (void)scheduleIdlePromote:(uint64_t)generation delayNs:(int64_t)delay_ns;
- (void)configurationFinished:(SCStream*)stream generation:(uint64_t)generation
                     revision:(uint64_t)revision complete:(BOOL)complete
           requiresFreshFrame:(BOOL)requires_fresh_frame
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
  bool SetHdrPassthroughEnabled(bool enabled) override;
  bool IsHdrPassthroughEnabled() const override;
  bool IsCurrentDisplayHdr() const override;
  bool GetCurrentDisplayHdrMetadata(
      MiniRtcHdrMetadata* out_metadata) const override;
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
  Clock::time_point last_reconfigure_time_{};
  Clock::time_point last_real_frame_time_{};
  Clock::time_point suspended_since_{};
  Clock::time_point next_recovery_{};
  Clock::time_point refresh_displays_after_{};
  Clock::time_point privacy_exit_grace_until_{};
  // Independent app-owned CVPixelBuffer snapshot used for idle keepalives
  // (never permanently retains a buffer from SCK's internal IOSurface pool).
  id __strong idle_image_ = nil;
  // Transient reference to the latest SCK buffer during active motion; moved
  // into an independent copy and released once frames pause for 120ms.
  id __strong pending_idle_source_ = nil;
  uint64_t idle_generation_ = 0;
  bool idle_promote_scheduled_ = false;
  Clock::time_point last_delivery_{};
  bool software_pacing_ = false;
  double pacing_tokens_ = 1.0;
  Clock::time_point pacing_last_update_{};
  id __strong deferred_image_ = nil;
  uint64_t deferred_generation_ = 0;
  uint64_t scheduled_flush_generation_ = 0;
  dispatch_queue_t sample_queue_ = nil;
  void SetCaptureDisplays(const std::vector<CGDirectDisplayID>& display_ids);
  void ClearIdleBuffersLocked() {
    idle_image_ = nil;
    pending_idle_source_ = nil;
    pending_idle_frame_bounds_ = {};
    idle_frame_bounds_ = {};
    ++idle_generation_;
    deferred_image_ = nil;
    deferred_frame_bounds_ = {};
    ++deferred_generation_;
    pacing_tokens_ = 1.0;
    pacing_last_update_ = {};
  }
  void ResetAppliedPopupStateLocked() {
    applied_popup_signature_ = {};
    pending_popup_signature_ = {};
    pending_popup_signature_valid_ = false;
    applied_frame_bounds_ = {};
    pending_frame_bounds_ = {};
    pending_frame_bounds_valid_ = false;
  }
  bool invalid_stream_id_logged_ = false;
  bool native_output_logged_ = false;
  // Only the primary capturer owns privacy transitions. Independent streams
  // follow the published covers and must keep their requested physical target.
  PrivacyController* privacy_ = nullptr;
  uint64_t configuration_generation_ = 0;
  bool configuration_in_flight_ = false;
  bool reconfigure_pending_ = false;
  SCStreamConfiguration* __strong applied_configuration_ = nil;
  CGDirectDisplayID applied_display_id_ = kCGNullDirectDisplay;
  uint64_t applied_target_window_id_ = 0;
  uint64_t applied_filter_revision_ = 0;
  bool hdr_passthrough_requested_ = false;
  bool applied_hdr_10bit_ = false;
  bool pending_hdr_10bit_ = false;
  CGDirectDisplayID hdr_failed_display_id_ = kCGNullDirectDisplay;
  SckGpuPixelBufferBlitter gpu_blitter_;

 public:
  // Called by SckHelper when shareable content is returned by ScreenCaptureKit. `content` will be
  // nil if an error occurred. May run on an arbitrary thread.
  void OnShareableContentCreated(SCShareableContent *content, uint64_t generation,
                                uint64_t revision, NSError* error);
  void ConfigurationFinished(SCStream* source, uint64_t generation, uint64_t revision,
                             bool complete, bool requires_fresh_frame,
                             SCStreamConfiguration* configuration, NSError* error);
  void RetryPrivacyFilter();
  void OnPrivacyCoversChanged();
  void PromoteIdleSnapshot(uint64_t generation);
  bool CheckCaptureHealth(uint64_t session);
  bool PollRemoteAppPopups(uint64_t session);
  void CaptureConfigurationChanged() { StartOrReconfigureCapturer(); }
  void ScreenParametersChanged(CGDirectDisplayID retired) {
    {
      std::lock_guard lock(lock_);
      refresh_displays_after_ = Clock::now() + std::chrono::seconds(2);
      ClearIdleBuffersLocked();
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
  // Serializes outbound frame/backend-reset callback invocations across
  // sample_queue_ and _completion_queue without blocking slow AX IPC or
  // main-thread notifications. Lock order: delivery_lock_ before lock_.
  std::mutex delivery_lock_;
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
  MacRemoteAppPopupTracker popup_tracker_{};
  SckAppliedPopupSignature applied_popup_signature_{};
  SckAppliedPopupSignature pending_popup_signature_{};
  bool pending_popup_signature_valid_ = false;
  MacRemoteAppFrameBounds applied_frame_bounds_{};
  MacRemoteAppFrameBounds pending_frame_bounds_{};
  bool pending_frame_bounds_valid_ = false;
  MacRemoteAppFrameBounds pending_idle_frame_bounds_{};
  MacRemoteAppFrameBounds idle_frame_bounds_{};
  MacRemoteAppFrameBounds deferred_frame_bounds_{};
  std::unordered_map<uint32_t, std::string> pid_bundle_cache_;

  void HandleWindowClosedLocked(SCStream *__strong& stream_to_stop,
                                cb_desktop_data& callback_to_notify);
};

static std::string NSStringToUtf8(NSString *value) {
  if (!value || value.length == 0) return "";
  const char *utf8 = value.UTF8String;
  return utf8 ? utf8 : "";
}

struct MacCachedScreenMetadata {
  double max_fps = 0.0;
  double backing_scale = 0.0;
  double edr_headroom = 1.0;
  double potential_edr_headroom = 1.0;
  double reference_edr_headroom = 0.0;
  std::string localized_name;
  CGRect visible_frame_quartz = CGRectZero;
  bool has_visible_frame = false;
};

static std::mutex g_screen_metadata_mutex;
static std::unordered_map<CGDirectDisplayID, MacCachedScreenMetadata> g_screen_metadata;
static bool g_screen_metadata_populated = false;

static void RefreshMacScreenMetadataCacheNow() {
  if (![NSThread isMainThread]) return;
  const CGRect main_bounds = CGDisplayBounds(CGMainDisplayID());
  const double primary_height = main_bounds.size.height;
  std::unordered_map<CGDirectDisplayID, MacCachedScreenMetadata> fresh;
  @autoreleasepool {
    for (NSScreen *screen in NSScreen.screens) {
      NSNumber *screen_number = screen.deviceDescription[@"NSScreenNumber"];
      if (!screen_number) continue;
      const CGDirectDisplayID id = screen_number.unsignedIntValue;
      MacCachedScreenMetadata entry{};
      if (@available(macOS 12.0, *)) {
        const NSInteger max_fps = screen.maximumFramesPerSecond;
        if (max_fps > 1) entry.max_fps = static_cast<double>(max_fps);
      }
      if (screen.backingScaleFactor > 0.0) {
        entry.backing_scale = static_cast<double>(screen.backingScaleFactor);
      }
      if (@available(macOS 10.15, *)) {
        entry.localized_name = NSStringToUtf8(screen.localizedName);
        entry.edr_headroom = static_cast<double>(
            screen.maximumExtendedDynamicRangeColorComponentValue);
        entry.potential_edr_headroom = static_cast<double>(
            screen.maximumPotentialExtendedDynamicRangeColorComponentValue);
        entry.reference_edr_headroom = static_cast<double>(
            screen.maximumReferenceExtendedDynamicRangeColorComponentValue);
      }
      const NSRect vf = screen.visibleFrame;
      if (vf.size.width >= 2.0 && vf.size.height >= 2.0) {
        entry.visible_frame_quartz = CGRectMake(
            vf.origin.x,
            primary_height - (vf.origin.y + vf.size.height),
            vf.size.width, vf.size.height);
        entry.has_visible_frame = true;
      }
      fresh[id] = std::move(entry);
    }
  }
  std::lock_guard<std::mutex> lock(g_screen_metadata_mutex);
  g_screen_metadata = std::move(fresh);
  g_screen_metadata_populated = true;
}

static void RequestMacScreenMetadataCacheRefresh() {
  if ([NSThread isMainThread]) {
    RefreshMacScreenMetadataCacheNow();
  } else {
    dispatch_async(dispatch_get_main_queue(), ^{
      RefreshMacScreenMetadataCacheNow();
    });
  }
}

static bool LookupCachedMacScreenMetadata(CGDirectDisplayID display_id,
                                          MacCachedScreenMetadata *out) {
  if ([NSThread isMainThread]) {
    RefreshMacScreenMetadataCacheNow();
  }
  bool found = false;
  bool populated = false;
  {
    std::lock_guard<std::mutex> lock(g_screen_metadata_mutex);
    populated = g_screen_metadata_populated;
    const auto it = g_screen_metadata.find(display_id);
    if (it != g_screen_metadata.end()) {
      if (out) *out = it->second;
      found = true;
    }
  }
  if ((!found || !populated) && ![NSThread isMainThread]) {
    RequestMacScreenMetadataCacheRefresh();
  }
  return found;
}

static MacDisplayHdrMetrics QueryMacDisplayHdrMetrics(
    CGDirectDisplayID display_id) {
  if (display_id == kCGNullDirectDisplay ||
      MacHeadlessDisplay::IsPrivacyDisplay(display_id)) {
    return {};
  }
  MacCachedScreenMetadata meta{};
  if (!LookupCachedMacScreenMetadata(display_id, &meta)) {
    return {};
  }
  return ComputeMacHdrMetadataFromHeadroom(
      meta.edr_headroom, meta.potential_edr_headroom,
      meta.reference_edr_headroom);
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
    MacCachedScreenMetadata meta{};
    if (LookupCachedMacScreenMetadata(display_id, &meta) &&
        meta.backing_scale > 0.0) {
      scale = meta.backing_scale;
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
  int best_score = 0;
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
    if (score > best_score ||
        (!best && count == 1 && !have_frame && target_title.empty())) {
      best = candidate;
      best_score = score;
    }
  }
  if (!best) return nullptr;
  CFRetain(best);
  return best;
}

static std::mutex g_pre_maximize_frames_mutex;
static std::unordered_map<uint64_t, CGRect> g_pre_maximize_frames;

static void RememberPreMaximizeFrame(uint64_t window_id, const CGRect& frame) {
  if (window_id == 0 || frame.size.width < 2.0 || frame.size.height < 2.0) {
    return;
  }
  std::lock_guard lock(g_pre_maximize_frames_mutex);
  if (g_pre_maximize_frames.size() >= 256 &&
      g_pre_maximize_frames.find(window_id) == g_pre_maximize_frames.end()) {
    g_pre_maximize_frames.erase(g_pre_maximize_frames.begin());
  }
  g_pre_maximize_frames[window_id] = frame;
}

static bool LookupPreMaximizeFrame(uint64_t window_id, CGRect* out_frame) {
  if (window_id == 0 || !out_frame) return false;
  std::lock_guard lock(g_pre_maximize_frames_mutex);
  const auto it = g_pre_maximize_frames.find(window_id);
  if (it == g_pre_maximize_frames.end()) return false;
  *out_frame = it->second;
  return true;
}

static void ForgetPreMaximizeFrame(uint64_t window_id) {
  if (window_id == 0) return;
  std::lock_guard lock(g_pre_maximize_frames_mutex);
  g_pre_maximize_frames.erase(window_id);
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

struct MacAxAppPopupProbe {
  bool has_active_panel_or_sheet = false;
  bool in_menu_tracking = false;
  std::vector<CGRect> modal_or_panel_frames;
};

static MacAxAppPopupProbe ProbeMacAxAppPopupState(pid_t pid,
                                                  bool collect_window_frames) {
  MacAxAppPopupProbe probe{};
  if (pid <= 0 || !AXIsProcessTrusted()) return probe;
  ScopedCFRef app(AXUIElementCreateApplication(pid));
  if (!app) return probe;
  auto ax_app = static_cast<AXUIElementRef>(app.ref);
  AXUIElementSetMessagingTimeout(ax_app, 0.05f);

  CFTypeRef focused_elem_raw = nullptr;
  if (AXUIElementCopyAttributeValue(ax_app, kAXFocusedUIElementAttribute,
                                    &focused_elem_raw) == kAXErrorSuccess &&
      focused_elem_raw) {
    ScopedCFRef owned_elem(focused_elem_raw);
    if (CFGetTypeID(focused_elem_raw) == AXUIElementGetTypeID()) {
      auto elem = static_cast<AXUIElementRef>(focused_elem_raw);
      const std::string role = CopyAxStringAttr(elem, kAXRoleAttribute);
      if (IsMacMenuTrackingAxRole(role)) {
        probe.in_menu_tracking = true;
      }
      if (IsMacPopupAxRoleOrSubrole(role, "")) {
        probe.has_active_panel_or_sheet = true;
      }
    }
  }

  CFTypeRef focused_win_raw = nullptr;
  if (AXUIElementCopyAttributeValue(ax_app, kAXFocusedWindowAttribute,
                                    &focused_win_raw) == kAXErrorSuccess &&
      focused_win_raw) {
    ScopedCFRef owned_win(focused_win_raw);
    if (CFGetTypeID(focused_win_raw) == AXUIElementGetTypeID()) {
      auto win = static_cast<AXUIElementRef>(focused_win_raw);
      const std::string role = CopyAxStringAttr(win, kAXRoleAttribute);
      const std::string subrole = CopyAxStringAttr(win, kAXSubroleAttribute);
      bool is_modal = false;
      CopyAxBoolAttr(win, CFSTR("AXModal"), &is_modal);
      if (is_modal || IsMacPopupAxRoleOrSubrole(role, subrole)) {
        probe.has_active_panel_or_sheet = true;
        if (collect_window_frames) {
          CGRect frame = CGRectZero;
          if (CopyAxWindowFrame(win, &frame)) {
            probe.modal_or_panel_frames.push_back(frame);
          }
        }
      }
    }
  }

  if (collect_window_frames || !probe.has_active_panel_or_sheet) {
    CFTypeRef windows_raw = nullptr;
    if (AXUIElementCopyAttributeValue(ax_app, kAXWindowsAttribute,
                                      &windows_raw) == kAXErrorSuccess &&
        windows_raw) {
      ScopedCFRef owned_windows(windows_raw);
      if (CFGetTypeID(windows_raw) == CFArrayGetTypeID()) {
        auto windows = static_cast<CFArrayRef>(windows_raw);
        const CFIndex count = std::min<CFIndex>(CFArrayGetCount(windows), 32);
        for (CFIndex i = 0; i < count; ++i) {
          auto win = static_cast<AXUIElementRef>(
              CFArrayGetValueAtIndex(windows, i));
          if (!win || CFGetTypeID(win) != AXUIElementGetTypeID()) continue;
          const std::string role = CopyAxStringAttr(win, kAXRoleAttribute);
          const std::string subrole =
              CopyAxStringAttr(win, kAXSubroleAttribute);
          bool is_modal = false;
          CopyAxBoolAttr(win, CFSTR("AXModal"), &is_modal);
          if (is_modal || IsMacPopupAxRoleOrSubrole(role, subrole)) {
            probe.has_active_panel_or_sheet = true;
            if (collect_window_frames) {
              CGRect frame = CGRectZero;
              if (CopyAxWindowFrame(win, &frame)) {
                probe.modal_or_panel_frames.push_back(frame);
              }
            }
          }
          CFTypeRef sheets_raw = nullptr;
          if (AXUIElementCopyAttributeValue(win, CFSTR("AXSheets"),
                                            &sheets_raw) == kAXErrorSuccess &&
              sheets_raw) {
            ScopedCFRef owned_sheets(sheets_raw);
            if (CFGetTypeID(sheets_raw) == CFArrayGetTypeID()) {
              auto sheets = static_cast<CFArrayRef>(sheets_raw);
              const CFIndex sheet_count =
                  std::min<CFIndex>(CFArrayGetCount(sheets), 8);
              if (sheet_count > 0) {
                probe.has_active_panel_or_sheet = true;
                if (collect_window_frames) {
                  for (CFIndex s = 0; s < sheet_count; ++s) {
                    auto sheet = static_cast<AXUIElementRef>(
                        CFArrayGetValueAtIndex(sheets, s));
                    if (!sheet || CFGetTypeID(sheet) != AXUIElementGetTypeID()) {
                      continue;
                    }
                    CGRect sheet_frame = CGRectZero;
                    if (CopyAxWindowFrame(sheet, &sheet_frame)) {
                      probe.modal_or_panel_frames.push_back(sheet_frame);
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }
  return probe;
}

static bool MatchesAnyAxFrame(const CGRect& rect,
                              const std::vector<CGRect>& ax_frames) {
  for (const CGRect& f : ax_frames) {
    const double delta = std::abs(rect.origin.x - f.origin.x) +
                         std::abs(rect.origin.y - f.origin.y) +
                         std::abs(rect.size.width - f.size.width) +
                         std::abs(rect.size.height - f.size.height);
    if (delta <= 16.0) return true;
  }
  return false;
}

static std::unordered_map<uint64_t, double> QueryMacOnScreenWindowAlphaMap() {
  std::unordered_map<uint64_t, double> alpha_map;
  @autoreleasepool {
    NSArray* list = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID));
    for (id raw_entry in list) {
      if (![raw_entry isKindOfClass:[NSDictionary class]]) continue;
      NSDictionary* entry = (NSDictionary*)raw_entry;
      NSNumber* win_num = entry[(__bridge NSString*)kCGWindowNumber];
      if (!win_num) continue;
      const uint64_t win_id = static_cast<uint64_t>(win_num.unsignedIntValue);
      if (win_id == 0) continue;
      NSNumber* alpha_num = entry[(__bridge NSString*)kCGWindowAlpha];
      alpha_map[win_id] = alpha_num ? alpha_num.doubleValue : 1.0;
    }
  }
  return alpha_map;
}

static std::string ResolvePidBundleId(
    uint32_t pid, std::unordered_map<uint32_t, std::string>* cache) {
  if (pid == 0) return {};
  if (cache) {
    const auto it = cache->find(pid);
    if (it != cache->end()) return it->second;
  }
  std::string bundle_id;
  @autoreleasepool {
    NSRunningApplication* app = [NSRunningApplication
        runningApplicationWithProcessIdentifier:static_cast<pid_t>(pid)];
    if (app && app.bundleIdentifier) {
      bundle_id = NSStringToUtf8(app.bundleIdentifier);
    }
  }
  if (cache) {
    if (cache->size() >= 256) cache->clear();
    (*cache)[pid] = bundle_id;
  }
  return bundle_id;
}

static bool QueryCgRemoteAppPopupEval(
    uint64_t target_window_id, uint32_t pid_hint,
    std::unordered_map<uint32_t, std::string>* bundle_cache,
    bool probe_ax_always, MacPointRect* out_target_rect,
    MacPointRect* out_display_rect, CGDirectDisplayID* out_display_id,
    MacRemoteAppPopupEvalResult* out_eval, bool* out_target_frontmost,
    bool* out_in_menu_tracking, bool* out_ax_has_panel) {
  if (out_eval) *out_eval = {};
  if (out_target_frontmost) *out_target_frontmost = false;
  if (out_in_menu_tracking) *out_in_menu_tracking = false;
  if (out_ax_has_panel) *out_ax_has_panel = false;

  @autoreleasepool {
    NSArray* list = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID));
    const auto excluded_ids = CollectMacPrivacyExcludedWindowIds();
    const pid_t front_pid_raw =
        NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
    const uint32_t front_pid =
        front_pid_raw > 0 ? static_cast<uint32_t>(front_pid_raw) : 0;

    uint32_t target_pid = pid_hint;
    CGRect target_bounds = CGRectZero;
    bool found_target_bounds = false;
    for (id raw_entry in list) {
      if (![raw_entry isKindOfClass:[NSDictionary class]]) continue;
      NSDictionary* entry = (NSDictionary*)raw_entry;
      NSNumber* win_num = entry[(__bridge NSString*)kCGWindowNumber];
      if (!win_num ||
          static_cast<uint64_t>(win_num.unsignedIntValue) != target_window_id) {
        continue;
      }
      NSNumber* pid_num = entry[(__bridge NSString*)kCGWindowOwnerPID];
      if (pid_num && pid_num.intValue > 0) {
        target_pid = static_cast<uint32_t>(pid_num.intValue);
      }
      NSDictionary* bounds_dict = entry[(__bridge NSString*)kCGWindowBounds];
      if (bounds_dict &&
          CGRectMakeWithDictionaryRepresentation(
              (__bridge CFDictionaryRef)bounds_dict, &target_bounds) &&
          target_bounds.size.width >= 2.0 && target_bounds.size.height >= 2.0) {
        found_target_bounds = true;
      }
      break;
    }

    if (!found_target_bounds && target_window_id != 0) {
      const auto snap = QueryMacCgWindowSnapshot(target_window_id);
      if (snap.exists) {
        if (snap.pid != 0) target_pid = snap.pid;
        if (snap.bounds.size.width >= 2.0 && snap.bounds.size.height >= 2.0) {
          target_bounds = snap.bounds;
          found_target_bounds = true;
        }
      }
    }
    if (target_pid == 0) return false;

    const bool target_frontmost = (front_pid != 0 && front_pid == target_pid);
    if (out_target_frontmost) *out_target_frontmost = target_frontmost;

    const CGDirectDisplayID display_id =
        found_target_bounds ? FindMacDisplayForRect(target_bounds)
                            : CGMainDisplayID();
    const CGRect display_bounds = CGDisplayBounds(display_id);
    const MacPointRect target_rect =
        found_target_bounds
            ? MacPointRect{target_bounds.origin.x, target_bounds.origin.y,
                           target_bounds.size.width, target_bounds.size.height}
            : MacPointRect{};
    const MacPointRect display_rect{display_bounds.origin.x,
                                    display_bounds.origin.y,
                                    display_bounds.size.width,
                                    display_bounds.size.height};
    if (out_target_rect) *out_target_rect = target_rect;
    if (out_display_rect) *out_display_rect = display_rect;
    if (out_display_id) *out_display_id = display_id;

    MacRemoteAppPopupEvalInput eval_input{};
    eval_input.target_window_id = target_window_id;
    eval_input.target_pid = target_pid;
    eval_input.target_frame = target_rect;
    eval_input.display_frame = display_rect;
    eval_input.target_app_is_frontmost = target_frontmost;
    eval_input.frontmost_pid = front_pid;

    std::unordered_map<uint32_t, std::string> temp_bundle_cache;
    auto* effective_bundle_cache =
        bundle_cache ? bundle_cache : &temp_bundle_cache;

    bool has_titled_same_pid_layer0 = false;
    bool has_xpc_panel_candidate = false;
    for (id raw_entry in list) {
      if (![raw_entry isKindOfClass:[NSDictionary class]]) continue;
      NSDictionary* entry = (NSDictionary*)raw_entry;
      NSNumber* win_num = entry[(__bridge NSString*)kCGWindowNumber];
      const uint32_t win_id = win_num ? win_num.unsignedIntValue : 0;
      if (win_id == 0 || static_cast<uint64_t>(win_id) == target_window_id) {
        continue;
      }
      NSNumber* pid_num = entry[(__bridge NSString*)kCGWindowOwnerPID];
      const uint32_t pid =
          (pid_num && pid_num.intValue > 0)
              ? static_cast<uint32_t>(pid_num.intValue)
              : 0;
      if (pid == 0) continue;

      NSNumber* layer_num = entry[(__bridge NSString*)kCGWindowLayer];
      const int layer = layer_num ? layer_num.intValue : 0;
      if (layer < kMacWindowLayerNormal || layer >= kMacWindowLayerScreenSaver) {
        continue;
      }

      NSString* owner_ns = entry[(__bridge NSString*)kCGWindowOwnerName];
      const std::string owner_name = NSStringToUtf8(owner_ns);
      std::string bundle_id;
      if (pid != target_pid) {
        if (!IsMacOpenAndSavePanelService("", owner_name)) {
          bundle_id = ResolvePidBundleId(pid, effective_bundle_cache);
          if (!IsMacOpenAndSavePanelService(bundle_id, owner_name)) {
            continue;
          }
        } else {
          bundle_id = ResolvePidBundleId(pid, effective_bundle_cache);
        }
        has_xpc_panel_candidate = true;
      } else {
        bundle_id = ResolvePidBundleId(pid, effective_bundle_cache);
      }

      NSDictionary* bounds_dict = entry[(__bridge NSString*)kCGWindowBounds];
      CGRect bounds = CGRectZero;
      if (!bounds_dict ||
          !CGRectMakeWithDictionaryRepresentation(
              (__bridge CFDictionaryRef)bounds_dict, &bounds)) {
        continue;
      }
      NSNumber* onscreen_num = entry[(__bridge NSString*)kCGWindowIsOnscreen];
      const bool on_screen = onscreen_num ? onscreen_num.boolValue : true;
      NSNumber* alpha_num = entry[(__bridge NSString*)kCGWindowAlpha];
      const double alpha = alpha_num ? alpha_num.doubleValue : 1.0;
      NSString* title_ns = entry[(__bridge NSString*)kCGWindowName];
      const std::string title = NSStringToUtf8(title_ns);

      if (pid == target_pid && layer == kMacWindowLayerNormal && !title.empty()) {
        has_titled_same_pid_layer0 = true;
      }

      MacSckWindowCandidate cand{};
      cand.window_id = static_cast<uint64_t>(win_id);
      cand.pid = pid;
      cand.window_layer = layer;
      cand.on_screen = on_screen;
      cand.alpha = alpha;
      cand.frame = {bounds.origin.x, bounds.origin.y, bounds.size.width,
                    bounds.size.height};
      cand.title = title;
      cand.bundle_id = bundle_id;
      cand.app_name = owner_name;
      cand.is_privacy_excluded = (excluded_ids.count(win_id) != 0);
      cand.is_system_overlay =
          IsExcludedMacOverlayBundleOrApp(bundle_id, owner_name);
      eval_input.candidates.push_back(std::move(cand));
    }

    if (probe_ax_always || has_titled_same_pid_layer0 ||
        (has_xpc_panel_candidate && !target_frontmost)) {
      const auto ax_probe = ProbeMacAxAppPopupState(
          static_cast<pid_t>(target_pid), has_titled_same_pid_layer0);
      eval_input.target_has_active_panel_hint =
          ax_probe.has_active_panel_or_sheet;
      if (out_in_menu_tracking) {
        *out_in_menu_tracking = ax_probe.in_menu_tracking;
      }
      if (out_ax_has_panel) {
        *out_ax_has_panel = ax_probe.has_active_panel_or_sheet;
      }
      if (!ax_probe.modal_or_panel_frames.empty()) {
        for (auto& cand : eval_input.candidates) {
          if (cand.pid != target_pid || cand.window_layer != kMacWindowLayerNormal) {
            continue;
          }
          const CGRect r = CGRectMake(cand.frame.left, cand.frame.top,
                                      cand.frame.width, cand.frame.height);
          if (MatchesAnyAxFrame(r, ax_probe.modal_or_panel_frames)) {
            cand.is_modal_or_panel_hint = true;
          }
        }
      }
    }

    if (out_eval) {
      *out_eval = EvaluateMacRemoteAppPopups(eval_input);
    }
    return found_target_bounds || target_window_id == 0;
  }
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
  MacCachedScreenMetadata meta{};
  if (LookupCachedMacScreenMetadata(display_id, &meta) &&
      meta.has_visible_frame) {
    *out_visible = meta.visible_frame_quartz;
    return true;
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
  MacCachedScreenMetadata meta{};
  if (LookupCachedMacScreenMetadata(display_id, &meta) && meta.max_fps > 1.0) {
    return meta.max_fps;
  }
  return 60.0;
}

static std::string GetAppKitDisplayName(CGDirectDisplayID display_id) {
  MacCachedScreenMetadata meta{};
  if (LookupCachedMacScreenMetadata(display_id, &meta) &&
      !meta.localized_name.empty()) {
    return meta.localized_name;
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
  RequestMacScreenMetadataCacheRefresh();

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

bool ScreenCapturerSckImpl::SetHdrPassthroughEnabled(bool enabled) {
  bool should_reconfigure = false;
  bool accepted = !enabled;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!enabled) {
      const bool changed = hdr_passthrough_requested_ || applied_hdr_10bit_;
      hdr_passthrough_requested_ = false;
      hdr_failed_display_id_ = kCGNullDirectDisplay;
      should_reconfigure = changed && capture_requested_;
      accepted = true;
    } else {
      const CGDirectDisplayID display_id =
          current_display_ != kCGNullDirectDisplay ? current_display_
                                                   : CGMainDisplayID();
      const auto hdr_metrics = QueryMacDisplayHdrMetrics(display_id);
      const SckHdrCaptureDecision decision = EvaluateSckHdrCapturePolicy({
          /*os_supports_hdr_dynamic_range=*/SupportsSckHdrDynamicRangeRuntime(),
          /*display_is_hdr=*/hdr_metrics.is_hdr,
          /*client_requested_hdr=*/true,
          /*target_is_window=*/target_window_id_ != 0,
          /*runtime_hdr_failed=*/hdr_failed_display_id_ != kCGNullDirectDisplay &&
              hdr_failed_display_id_ == display_id,
      });
      if (!decision.use_hdr_10bit) {
        hdr_passthrough_requested_ = false;
        accepted = false;
      } else {
        const bool changed = !hdr_passthrough_requested_ || !applied_hdr_10bit_;
        hdr_passthrough_requested_ = true;
        should_reconfigure = changed && capture_requested_;
        accepted = true;
      }
    }
  }
  if (should_reconfigure) {
    StartOrReconfigureCapturer();
  }
  return accepted;
}

bool ScreenCapturerSckImpl::IsHdrPassthroughEnabled() const {
  std::lock_guard<std::mutex> lock(lock_);
  return hdr_passthrough_requested_ && applied_hdr_10bit_;
}

bool ScreenCapturerSckImpl::IsCurrentDisplayHdr() const {
  CGDirectDisplayID display_id = kCGNullDirectDisplay;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (target_window_id_ != 0) return false;
    display_id = current_display_;
    if (display_id == kCGNullDirectDisplay) {
      auto it = display_id_map_.find(current_monitor_index_);
      if (it != display_id_map_.end()) display_id = it->second;
    }
  }
  if (display_id == kCGNullDirectDisplay) {
    display_id = CGMainDisplayID();
  }
  return SupportsSckHdrDynamicRangeRuntime() &&
         QueryMacDisplayHdrMetrics(display_id).is_hdr;
}

bool ScreenCapturerSckImpl::GetCurrentDisplayHdrMetadata(
    MiniRtcHdrMetadata* out_metadata) const {
  if (!out_metadata) return false;
  *out_metadata = {};
  CGDirectDisplayID display_id = kCGNullDirectDisplay;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (target_window_id_ != 0) return false;
    display_id = current_display_;
    if (display_id == kCGNullDirectDisplay) {
      auto it = display_id_map_.find(current_monitor_index_);
      if (it != display_id_map_.end()) display_id = it->second;
    }
  }
  if (display_id == kCGNullDirectDisplay) {
    display_id = CGMainDisplayID();
  }
  const auto metrics = QueryMacDisplayHdrMetrics(display_id);
  if (!metrics.is_hdr) return false;
  out_metadata->max_cll = metrics.max_cll;
  out_metadata->max_fall = metrics.max_fall;
  out_metadata->max_display_mastering_luminance =
      metrics.max_display_mastering_luminance;
  out_metadata->min_display_mastering_luminance =
      metrics.min_display_mastering_luminance;
  out_metadata->valid = true;
  return true;
}

int ScreenCapturerSckImpl::Start(bool show_cursor) {
  SckHelper* helper;
  uint64_t session;
  bool schedule_popup_monitor = false;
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
    const auto now = Clock::now();
    capture_attempt_started_ = now;
    last_reconfigure_time_ = now;
    last_real_frame_time_ = {};
    privacy_exit_grace_until_ = {};
    applied_display_id_ = kCGNullDirectDisplay;
    applied_target_window_id_ = 0;
    applied_hdr_10bit_ = false;
    pending_hdr_10bit_ = false;
    ResetAppliedPopupStateLocked();
    popup_tracker_.Reset();
    ClearIdleBuffersLocked();
    session = ++capture_session_;
    helper = helper_;
    schedule_popup_monitor = (target_window_id_ != 0);
    invalid_stream_id_logged_ = false;
    native_output_logged_ = false;
  }
  [helper scheduleHealthCheck:session];
  if (schedule_popup_monitor) [helper schedulePopupMonitor:session];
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
      ClearIdleBuffersLocked();
      capture_attempt_started_ = Clock::now();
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
    ClearIdleBuffersLocked();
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
    popup_tracker_.Reset();
    pid_bundle_cache_.clear();
    ClearIdleBuffersLocked();
    recovery_pending_ = false;
    recovery_attempt_ = 0;
    suspended_since_ = {};
    last_real_frame_time_ = {};
    last_reconfigure_time_ = Clock::now();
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
    if (helper) {
      [helper scheduleHealthCheck:session];
      if (window_id != 0) [helper schedulePopupMonitor:session];
    }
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
  MacRemoteAppFrameBounds frame_bounds{};
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (target_window_id_ == 0) return false;
    target_id = target_window_id_;
    snapshot = window_state_;
    frame_bounds = applied_frame_bounds_;
  }
  const auto cg = QueryMacCgWindowSnapshot(target_id);
  if (!cg.exists) {
    snapshot.closed = true;
    snapshot.minimized = false;
    snapshot.active = false;
    snapshot.maximized = false;
    snapshot.frame_left = 0;
    snapshot.frame_top = 0;
    snapshot.frame_bounds_width = 0;
    snapshot.frame_bounds_height = 0;
    snapshot.has_popup = false;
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
    if (!snapshot.minimized && frame_bounds.valid && frame_bounds.has_popup &&
        frame_bounds.width > 0 && frame_bounds.height > 0) {
      snapshot.frame_left = frame_bounds.left;
      snapshot.frame_top = frame_bounds.top;
      snapshot.frame_bounds_width = frame_bounds.width;
      snapshot.frame_bounds_height = frame_bounds.height;
      snapshot.has_popup = true;
    } else {
      snapshot.frame_left = snapshot.left;
      snapshot.frame_top = snapshot.top;
      snapshot.frame_bounds_width = snapshot.width;
      snapshot.frame_bounds_height = snapshot.height;
      snapshot.has_popup = false;
    }
  }
  snapshot.window_id = target_id;
  *out_state = std::move(snapshot);
  return true;
}

void ScreenCapturerSckImpl::HandleWindowClosedLocked(
    SCStream *__strong& stream_to_stop, cb_desktop_data& callback_to_notify) {
  const bool first_close = !window_state_.closed;
  ForgetPreMaximizeFrame(target_window_id_);
  window_state_.closed = true;
  window_state_.minimized = false;
  window_state_.active = false;
  window_state_.maximized = false;
  window_state_.frame_left = 0;
  window_state_.frame_top = 0;
  window_state_.frame_bounds_width = 0;
  window_state_.frame_bounds_height = 0;
  window_state_.has_popup = false;
  stream_to_stop = stream_;
  stream_ = nil;
  sample_queue_ = nil;
  stream_running_ = received_frame_ = recovery_pending_ = false;
  ClearIdleBuffersLocked();
  configuration_in_flight_ = reconfigure_pending_ = false;
  applied_configuration_ = nil;
  applied_display_id_ = kCGNullDirectDisplay;
  applied_target_window_id_ = 0;
  applied_hdr_10bit_ = false;
  pending_hdr_10bit_ = false;
  ResetAppliedPopupStateLocked();
  popup_tracker_.Reset();
  pid_bundle_cache_.clear();
  last_real_frame_time_ = {};
  last_reconfigure_time_ = {};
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
  gpu_blitter_.Reset();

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
  ClearIdleBuffersLocked();
  software_pacing_ = false;
  sample_queue_ = nil;
  recovery_attempt_ = 0;
  suspended_since_ = {};
  last_real_frame_time_ = {};
  last_reconfigure_time_ = {};
  privacy_exit_grace_until_ = {};
  ++capture_session_;
  configuration_in_flight_ = reconfigure_pending_ = false;
  applied_configuration_ = nil;
  applied_display_id_ = kCGNullDirectDisplay;
  applied_target_window_id_ = 0;
  applied_hdr_10bit_ = false;
  pending_hdr_10bit_ = false;
  ResetAppliedPopupStateLocked();
  popup_tracker_.Reset();
  pid_bundle_cache_.clear();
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
    const double single_physical_width = window_frame.size.width * scale;
    const double single_physical_height = window_frame.size.height * scale;
    const int single_floored_width =
        static_cast<int>(std::floor(single_physical_width)) & ~1;
    const int single_floored_height =
        static_cast<int>(std::floor(single_physical_height)) & ~1;
    if (single_floored_width < 2 || single_floored_height < 2 ||
        single_floored_width > kMaxRemoteAppDimension ||
        single_floored_height > kMaxRemoteAppDimension) {
      std::lock_guard<std::mutex> lock(lock_);
      if (capture_requested_ && generation == configuration_generation_ &&
          target_window_id_ == target_window_id) {
        window_state_.minimized = true;
        window_state_.maximized = false;
        window_state_.has_popup = false;
        popup_tracker_.Reset();
      }
      return;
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
    uint32_t front_pid = 0;
    bool is_active = false;
    @autoreleasepool {
      const pid_t front_pid_raw =
          NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
      front_pid = front_pid_raw > 0 ? static_cast<uint32_t>(front_pid_raw) : 0;
      is_active = !minimized && on_screen && owner_pid != 0 &&
                  owner_pid == front_pid;
    }

    SCDisplay* target_display = nil;
    for (SCDisplay* display in content.displays) {
      if (display.displayID == display_id) {
        target_display = display;
        break;
      }
    }
    const CGRect display_bounds =
        target_display ? target_display.frame : CGDisplayBounds(display_id);
    const MacPointRect target_pt_rect{window_frame.origin.x,
                                      window_frame.origin.y,
                                      window_frame.size.width,
                                      window_frame.size.height};
    const MacPointRect display_pt_rect{display_bounds.origin.x,
                                       display_bounds.origin.y,
                                       display_bounds.size.width,
                                       display_bounds.size.height};

    MacRemoteAppPopupEvalResult popup_eval{};
    if (!minimized && target_display && owner_pid != 0 &&
        display_pt_rect.valid()) {
      const auto excluded_ids = CollectMacPrivacyExcludedWindowIds();
      const auto cg_alpha_map = QueryMacOnScreenWindowAlphaMap();

      MacRemoteAppPopupEvalInput eval_input{};
      eval_input.target_window_id = target_window_id;
      eval_input.target_pid = owner_pid;
      eval_input.target_frame = target_pt_rect;
      eval_input.display_frame = display_pt_rect;
      eval_input.target_app_is_frontmost =
          (front_pid != 0 && front_pid == owner_pid);
      eval_input.frontmost_pid = front_pid;

      bool has_titled_same_pid_layer0 = false;
      bool has_xpc_panel_candidate = false;
      for (SCWindow* w in content.windows) {
        const uint64_t wid = static_cast<uint64_t>(w.windowID);
        if (wid == 0 || wid == target_window_id) continue;
        SCRunningApplication* w_app = w.owningApplication;
        const uint32_t w_pid =
            (w_app && w_app.processID > 0)
                ? static_cast<uint32_t>(w_app.processID)
                : 0;
        if (w_pid == 0) continue;
        const int w_layer = static_cast<int>(w.windowLayer);
        if (w_layer < kMacWindowLayerNormal ||
            w_layer >= kMacWindowLayerScreenSaver) {
          continue;
        }
        const std::string w_bundle =
            w_app ? NSStringToUtf8(w_app.bundleIdentifier) : std::string{};
        const std::string w_app_name =
            w_app ? NSStringToUtf8(w_app.applicationName) : std::string{};
        if (w_pid != owner_pid) {
          if (!IsMacOpenAndSavePanelService(w_bundle, w_app_name)) continue;
          has_xpc_panel_candidate = true;
        }
        const CGRect wf = w.frame;
        const std::string w_title = NSStringToUtf8(w.title);
        if (w_pid == owner_pid && w_layer == kMacWindowLayerNormal &&
            !w_title.empty()) {
          has_titled_same_pid_layer0 = true;
        }
        double alpha = w.isOnScreen ? 1.0 : 0.0;
        const auto alpha_it = cg_alpha_map.find(wid);
        if (alpha_it != cg_alpha_map.end()) {
          alpha = alpha_it->second;
        }

        MacSckWindowCandidate cand{};
        cand.window_id = wid;
        cand.pid = w_pid;
        cand.window_layer = w_layer;
        cand.on_screen = w.isOnScreen ? true : false;
        cand.alpha = alpha;
        cand.frame = {wf.origin.x, wf.origin.y, wf.size.width, wf.size.height};
        cand.title = w_title;
        cand.bundle_id = w_bundle;
        cand.app_name = w_app_name;
        cand.is_privacy_excluded =
            (excluded_ids.count(static_cast<uint32_t>(wid)) != 0);
        cand.is_system_overlay =
            w_app ? IsExcludedMacOverlayApp(w_app.bundleIdentifier,
                                            w_app.applicationName)
                  : false;
        eval_input.candidates.push_back(std::move(cand));
      }

      if (has_titled_same_pid_layer0 ||
          (has_xpc_panel_candidate && !eval_input.target_app_is_frontmost)) {
        const auto ax_probe = ProbeMacAxAppPopupState(
            static_cast<pid_t>(owner_pid), has_titled_same_pid_layer0);
        eval_input.target_has_active_panel_hint =
            ax_probe.has_active_panel_or_sheet;
        if (!ax_probe.modal_or_panel_frames.empty()) {
          for (auto& cand : eval_input.candidates) {
            if (cand.pid != owner_pid ||
                cand.window_layer != kMacWindowLayerNormal) {
              continue;
            }
            const CGRect r = CGRectMake(cand.frame.left, cand.frame.top,
                                        cand.frame.width, cand.frame.height);
            if (MatchesAnyAxFrame(r, ax_probe.modal_or_panel_frames)) {
              cand.is_modal_or_panel_hint = true;
            }
          }
        }
      }
      popup_eval = EvaluateMacRemoteAppPopups(eval_input);
    }

    MacRemoteAppPopupDecision popup_decision{};
    {
      std::lock_guard<std::mutex> lock(lock_);
      if (!capture_requested_ || generation != configuration_generation_ ||
          target_window_id_ != target_window_id) {
        return;
      }
      if (minimized) {
        popup_tracker_.Reset();
      } else {
        popup_decision = popup_tracker_.Update(
            Clock::now(), target_pt_rect, display_pt_rect, popup_eval.popups);
      }
    }

    bool use_popup_filter = !minimized && target_display != nil &&
                            popup_decision.popup_active &&
                            popup_decision.frame_bounds.valid();
    MacPointRect popup_source_rect{};
    int width = 0;
    int height = 0;
    double physical_width = single_physical_width;
    double physical_height = single_physical_height;
    if (use_popup_filter) {
      popup_source_rect =
          ComputeSckSourceRect(popup_decision.frame_bounds, display_pt_rect);
      const auto popup_px = ComputeMacPopupCapturePixelSize(
          popup_source_rect.width, popup_source_rect.height, scale,
          kMacRemoteAppMaxCaptureDimension, minirtc::kMaxVideoPixels);
      if (popup_source_rect.valid() && popup_px.first >= 2 &&
          popup_px.second >= 2) {
        width = popup_px.first;
        height = popup_px.second;
        physical_width = popup_source_rect.width * scale;
        physical_height = popup_source_rect.height * scale;
      } else {
        use_popup_filter = false;
      }
    }

    SCContentFilter* filter = nil;
    std::vector<uint64_t> included_popup_ids;
    if (use_popup_filter) {
      NSMutableArray<SCWindow*>* family_windows = [NSMutableArray array];
      [family_windows addObject:target_window];
      for (SCWindow* w in content.windows) {
        const uint64_t wid = static_cast<uint64_t>(w.windowID);
        if (wid == target_window_id) continue;
        if (std::binary_search(popup_decision.popup_window_ids.begin(),
                               popup_decision.popup_window_ids.end(), wid)) {
          if (std::find(included_popup_ids.begin(), included_popup_ids.end(),
                        wid) == included_popup_ids.end()) {
            [family_windows addObject:w];
            included_popup_ids.push_back(wid);
          }
        }
      }
      std::sort(included_popup_ids.begin(), included_popup_ids.end());
      filter = [[SCContentFilter alloc] initWithDisplay:target_display
                                       includingWindows:family_windows];
      if (!filter) {
        RecoverCapture(generation,
                       "Failed to create popup-family SCContentFilter");
        return;
      }
    } else {
      const auto [fit_w, fit_h] = minirtc::FitVideoResolution(
          single_floored_width, single_floored_height, 0, 0);
      width = fit_w;
      height = fit_h;
      physical_width = single_physical_width;
      physical_height = single_physical_height;
      filter =
          [[SCContentFilter alloc] initWithDesktopIndependentWindow:target_window];
      if (!filter) {
        RecoverCapture(generation,
                       "Failed to create desktop-independent SCContentFilter");
        return;
      }
    }

    SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
    if (!config) {
      RecoverCapture(generation, "Failed to create SCStreamConfiguration");
      return;
    }

    config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    config.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_601_4;
    config.colorSpaceName = kCGColorSpaceSRGB;
    config.showsCursor = window_show_cursor;
    config.queueDepth = kSckStreamQueueDepth;
    config.width = width;
    config.height = height;
    const bool needs_scale =
        width != static_cast<int>(std::lround(physical_width)) ||
        height != static_cast<int>(std::lround(physical_height));
    config.scalesToFit = needs_scale ? YES : NO;
    if (use_popup_filter) {
      config.sourceRect =
          CGRectMake(popup_source_rect.left, popup_source_rect.top,
                     popup_source_rect.width, popup_source_rect.height);
      CGColorRef bg_color = CGColorCreateSRGB(0.12, 0.12, 0.12, 1.0);
      if (bg_color) {
        config.backgroundColor = bg_color;
        CGColorRelease(bg_color);
      }
    }
    if (@available(macOS 14.0, *)) {
      config.captureResolution = SCCaptureResolutionAutomatic;
    }

    const int main_left = ClampMacCoord(window_frame.origin.x);
    const int main_top = ClampMacCoord(window_frame.origin.y);
    const int main_width = ClampMacDimension(window_frame.size.width);
    const int main_height = ClampMacDimension(window_frame.size.height);

    SckAppliedPopupSignature desired_signature{};
    desired_signature.applied_popup_filter_active = use_popup_filter;
    desired_signature.applied_display_id =
        use_popup_filter ? static_cast<uint32_t>(display_id) : 0;
    desired_signature.applied_window_id = target_window_id;
    desired_signature.applied_popup_window_ids = included_popup_ids;
    desired_signature.source_left =
        use_popup_filter ? popup_decision.frame_bounds.left : main_left;
    desired_signature.source_top =
        use_popup_filter ? popup_decision.frame_bounds.top : main_top;
    desired_signature.source_width =
        use_popup_filter ? popup_decision.frame_bounds.width : main_width;
    desired_signature.source_height =
        use_popup_filter ? popup_decision.frame_bounds.height : main_height;
    desired_signature.pixel_width = width;
    desired_signature.pixel_height = height;

    MacRemoteAppFrameBounds desired_frame_bounds{};
    desired_frame_bounds.valid =
        desired_signature.source_width > 0 && desired_signature.source_height > 0;
    desired_frame_bounds.left = desired_signature.source_left;
    desired_frame_bounds.top = desired_signature.source_top;
    desired_frame_bounds.width = desired_signature.source_width;
    desired_frame_bounds.height = desired_signature.source_height;
    desired_frame_bounds.has_popup = use_popup_filter;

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
      deferred_frame_bounds_ = {};
      ++deferred_generation_;
      pacing_tokens_ = 1.0;
      pacing_last_update_ = {};
    }
    if (configuration_in_flight_) {
      reconfigure_pending_ = true;
      return;
    }
    current_stream_id_ = MakeDisplayStreamId(0);
    window_state_.window_id = target_window_id;
    window_state_.pid = owner_pid;
    window_state_.title = title;
    window_state_.app_name = app_name;
    window_state_.left = main_left;
    window_state_.top = main_top;
    window_state_.width = main_width;
    window_state_.height = main_height;
    window_state_.frame_width = width;
    window_state_.frame_height = height;
    window_state_.scale_factor = scale;
    window_state_.closed = false;
    window_state_.minimized = minimized;
    window_state_.active = is_active;
    window_state_.maximized = IsMacWindowMaximized(window_frame, minimized);

    const SckPopupFilterTransition transition =
        EvaluateSckPopupFilterTransition(stream_ != nil,
                                         applied_popup_signature_,
                                         desired_signature);
    const bool same_cursor_and_fps =
        applied_configuration_ &&
        applied_configuration_.showsCursor == config.showsCursor &&
        CMTimeCompare(applied_configuration_.minimumFrameInterval,
                      config.minimumFrameInterval) == 0;
    if (transition == SckPopupFilterTransition::kNoChange && stream_running_ &&
        same_cursor_and_fps) {
      if (!applied_frame_bounds_.has_popup) {
        applied_frame_bounds_ = desired_frame_bounds;
        if (idle_image_ && !idle_frame_bounds_.has_popup) {
          idle_frame_bounds_ = desired_frame_bounds;
        }
        if (pending_idle_source_ && !pending_idle_frame_bounds_.has_popup) {
          pending_idle_frame_bounds_ = desired_frame_bounds;
        }
        if (deferred_image_ && !deferred_frame_bounds_.has_popup) {
          deferred_frame_bounds_ = desired_frame_bounds;
        }
      }
      window_state_.frame_left = applied_frame_bounds_.left;
      window_state_.frame_top = applied_frame_bounds_.top;
      window_state_.frame_bounds_width = applied_frame_bounds_.width;
      window_state_.frame_bounds_height = applied_frame_bounds_.height;
      window_state_.has_popup = applied_frame_bounds_.has_popup;
      const bool retry_reconfigure = reconfigure_pending_;
      reconfigure_pending_ = false;
      lock.unlock();
      if (retry_reconfigure) StartOrReconfigureCapturer();
      return;
    }

    configuration_in_flight_ = true;
    const bool rebuild_window_stream =
        (transition == SckPopupFilterTransition::kRebuildStream);
    if (rebuild_window_stream && stream_) {
      const bool old_popup_active =
          applied_popup_signature_.applied_popup_filter_active;
      const CGDirectDisplayID old_display_id = applied_display_id_;
      SCStream* old_stream = stream_;
      stream_ = nil;
      sample_queue_ = nil;
      applied_configuration_ = nil;
      applied_display_id_ = kCGNullDirectDisplay;
      applied_target_window_id_ = 0;
      applied_hdr_10bit_ = false;
      pending_hdr_10bit_ = false;
      ResetAppliedPopupStateLocked();
      stream_running_ = false;
      received_frame_ = false;
      const auto now = Clock::now();
      capture_attempt_started_ = now;
      last_real_frame_time_ = {};
      last_reconfigure_time_ = now;
      suspended_since_ = {};
      ClearIdleBuffersLocked();
      LOG_INFO("Rebuilding ScreenCaptureKit RemoteApp SCStream: window={}, "
               "popup_mode={}->{}, display={}->{}, popups={}",
               target_window_id, old_popup_active, use_popup_filter,
               old_display_id,
               use_popup_filter ? display_id : kCGNullDirectDisplay,
               included_popup_ids.size());
      lock.unlock();
      [old_stream stopCaptureWithCompletionHandler:nil];
      lock.lock();
      if (!capture_requested_ || generation != configuration_generation_) {
        return;
      }
      if (target_window_id_ != target_window_id) {
        configuration_in_flight_ = false;
        reconfigure_pending_ = false;
        lock.unlock();
        StartOrReconfigureCapturer();
        return;
      }
    }

    if (stream_) {
      SckHelper* helper = helper_;
      SCStream* source = stream_;
      pending_hdr_10bit_ = false;
      pending_popup_signature_ = desired_signature;
      pending_popup_signature_valid_ = true;
      pending_frame_bounds_ = desired_frame_bounds;
      pending_frame_bounds_valid_ = true;
      const bool same_config =
          applied_configuration_ &&
          applied_configuration_.width == config.width &&
          applied_configuration_.height == config.height &&
          applied_configuration_.showsCursor == config.showsCursor &&
          applied_configuration_.pixelFormat == config.pixelFormat &&
          applied_configuration_.scalesToFit == config.scalesToFit &&
          applied_configuration_.queueDepth == config.queueDepth &&
          CGRectEqualToRect(applied_configuration_.sourceRect,
                            config.sourceRect) &&
          CMTimeCompare(applied_configuration_.minimumFrameInterval,
                        config.minimumFrameInterval) == 0;
      auto finished = ^(NSError* err) {
        [helper configurationFinished:source generation:generation
                             revision:revision complete:YES
                   requiresFreshFrame:YES
                        configuration:config error:err];
      };
      ClearIdleBuffersLocked();
      if (same_config) {
        [source updateContentFilter:filter completionHandler:finished];
      } else {
        [source updateConfiguration:config completionHandler:^(NSError* err) {
          if (err) finished(err);
          else [source updateContentFilter:filter completionHandler:finished];
        }];
      }
    } else {
      stream_ = [[SCStream alloc] initWithFilter:filter
                                   configuration:config
                                        delegate:helper_];
      applied_display_id_ = use_popup_filter ? display_id : kCGNullDirectDisplay;
      applied_target_window_id_ = target_window_id;
      applied_hdr_10bit_ = false;
      pending_hdr_10bit_ = false;
      applied_popup_signature_ = desired_signature;
      pending_popup_signature_ = desired_signature;
      pending_popup_signature_valid_ = true;
      applied_frame_bounds_ = desired_frame_bounds;
      pending_frame_bounds_ = desired_frame_bounds;
      pending_frame_bounds_valid_ = true;
      window_state_.frame_left = desired_frame_bounds.left;
      window_state_.frame_top = desired_frame_bounds.top;
      window_state_.frame_bounds_width = desired_frame_bounds.width;
      window_state_.frame_bounds_height = desired_frame_bounds.height;
      window_state_.has_popup = desired_frame_bounds.has_popup;
      received_frame_ = false;
      last_real_frame_time_ = {};
      const auto now = Clock::now();
      capture_attempt_started_ = now;
      last_reconfigure_time_ = now;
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
                   requiresFreshFrame:YES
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
    if (capturing_privacy_display_ && !privacy_display) {
      current_display_ = display_id_map_[logical_index];
      if (privacy_exit_grace_until_ == Clock::time_point{}) {
        privacy_exit_grace_until_ = Clock::now() + kSckPrivacyExitWakeGrace;
      }
    }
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
      const bool waking_panel = ShouldWaitForWakingDisplay(
          current_online, CGDisplayIsBuiltin(current_display_) == 1,
          Clock::now(), privacy_exit_grace_until_);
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
      if (!privacy_display) {
        privacy_exit_grace_until_ = {};
      }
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
        ClearIdleBuffersLocked();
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

  // Replaces SCContentFilter.contentRect / pointPixelScale (macOS 14+):
  // CGDisplayBounds is the full-display logical size in points, and the ratio
  // between the mode's pixel width and point width is the backing scale.
  const CGDirectDisplayID display_id = captured_display.displayID;
  const auto display_hdr_metrics = QueryMacDisplayHdrMetrics(display_id);
  bool hdr_requested = false;
  bool hdr_previously_failed = false;
  {
    std::lock_guard<std::mutex> hdr_lock(lock_);
    hdr_requested = hdr_passthrough_requested_;
    hdr_previously_failed =
        (hdr_failed_display_id_ != kCGNullDirectDisplay &&
         hdr_failed_display_id_ == display_id);
  }
  const SckHdrCaptureDecision hdr_decision = EvaluateSckHdrCapturePolicy({
      /*os_supports_hdr_dynamic_range=*/SupportsSckHdrDynamicRangeRuntime(),
      /*display_is_hdr=*/display_hdr_metrics.is_hdr,
      /*client_requested_hdr=*/hdr_requested,
      /*target_is_window=*/false,
      /*runtime_hdr_failed=*/hdr_previously_failed,
  });
  bool actual_hdr_10bit = false;
  if (hdr_decision.use_hdr_10bit &&
      ApplySckCaptureDynamicRange(config, hdr_decision.dynamic_range)) {
    config.pixelFormat = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    config.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_2020;
    config.colorSpaceName = kCGColorSpaceITUR_2100_PQ;
    actual_hdr_10bit = true;
  } else {
    config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    config.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_601_4;
    config.colorSpaceName = kCGColorSpaceSRGB;
    if (SupportsSckHdrDynamicRangeRuntime()) {
      ApplySckCaptureDynamicRange(config, kSckDynamicRangeSdr);
    }
  }
  config.showsCursor = show_cursor;
  config.queueDepth = kSckStreamQueueDepth;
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

  const bool rebuild_stream =
      ShouldRebuildSckStream(
          stream_ != nil, static_cast<uint32_t>(applied_display_id_),
          static_cast<uint32_t>(display_id), applied_target_window_id_, 0,
          applied_popup_signature_.applied_popup_filter_active, false) ||
      ShouldRebuildSckStreamForDynamicRange(stream_ != nil, applied_hdr_10bit_,
                                            actual_hdr_10bit);
  if (rebuild_stream && stream_) {
    SCStream* old_stream = stream_;
    const CGDirectDisplayID old_display_id = applied_display_id_;
    const bool old_hdr_10bit = applied_hdr_10bit_;
    stream_ = nil;
    sample_queue_ = nil;
    applied_configuration_ = nil;
    applied_display_id_ = kCGNullDirectDisplay;
    applied_target_window_id_ = 0;
    applied_hdr_10bit_ = false;
    pending_hdr_10bit_ = false;
    ResetAppliedPopupStateLocked();
    stream_running_ = false;
    received_frame_ = false;
    const auto now = Clock::now();
    capture_attempt_started_ = now;
    last_real_frame_time_ = {};
    last_reconfigure_time_ = now;
    suspended_since_ = {};
    ClearIdleBuffersLocked();
    LOG_INFO("Rebuilding ScreenCaptureKit SCStream: display={}->{}, hdr10={}->{}",
             old_display_id, display_id, old_hdr_10bit, actual_hdr_10bit);
    lock.unlock();
    [old_stream stopCaptureWithCompletionHandler:nil];
    lock.lock();
    if (!capture_requested_ || generation != configuration_generation_) {
      return;
    }
  }

  pending_hdr_10bit_ = actual_hdr_10bit;
  if (stream_) {
    SckHelper* helper = helper_;
    SCStream* source = stream_;
    // Apply configuration before its filter and acknowledge the final update.
    // Privacy-only toggles do not need a configuration change.
    const bool same_image_config = applied_configuration_ &&
        applied_configuration_.width == config.width &&
        applied_configuration_.height == config.height &&
        applied_configuration_.showsCursor == config.showsCursor &&
        applied_configuration_.pixelFormat == config.pixelFormat &&
        applied_configuration_.scalesToFit == config.scalesToFit &&
        applied_configuration_.queueDepth == config.queueDepth &&
        applied_hdr_10bit_ == actual_hdr_10bit;
    const bool requires_fresh_frame =
        !same_image_config || applied_filter_revision_ != revision;
    if (requires_fresh_frame) {
      ClearIdleBuffersLocked();
    }
    auto finished = ^(NSError* error) {
      [helper configurationFinished:source generation:generation revision:revision
                            complete:privacy_filter_complete
                  requiresFreshFrame:(requires_fresh_frame ? YES : NO)
                       configuration:config error:error];
    };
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
    applied_display_id_ = display_id;
    applied_target_window_id_ = 0;
    ResetAppliedPopupStateLocked();
    received_frame_ = false;
    last_real_frame_time_ = {};
    const auto now = Clock::now();
    capture_attempt_started_ = now;
    last_reconfigure_time_ = now;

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
                            complete:privacy_filter_complete
                  requiresFreshFrame:YES
                       configuration:config error:error];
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

void ScreenCapturerSckImpl::OnPrivacyCoversChanged() {
  SCStream* retiring_stream = nil;
  bool should_reconfigure = false;
  {
    std::lock_guard lock(lock_);
    const auto state = GetMacPrivacyCaptureState();
    const bool has_covers_or_cursor =
        !state.excluded_windows.empty() || state.cursor_window != 0;
    const bool stream_is_privacy_virtual =
        stream_ != nil && applied_display_id_ != kCGNullDirectDisplay &&
        MacHeadlessDisplay::IsPrivacyDisplay(applied_display_id_);
    const auto effect = EvaluatePrivacyCoversChanged(
        capture_requested_, recovery_pending_, awaiting_recovery_filter_,
        capturing_privacy_display_, has_covers_or_cursor,
        state.display_off_target, stream_is_privacy_virtual);
    if (!capture_requested_) return;

    const auto now = Clock::now();
    if (effect.interrupt_recovery_backoff) {
      recovery_pending_ = false;
      recovery_attempt_ = 0;
      next_recovery_ = {};
      capture_attempt_started_ = now;
      last_reconfigure_time_ = now;
    }
    if (effect.clear_awaiting_recovery_filter) {
      awaiting_recovery_filter_ = false;
    }
    if (effect.enter_privacy_exit_grace) {
      privacy_exit_grace_until_ = now + kSckPrivacyExitWakeGrace;
    }
    if (effect.stop_retiring_virtual_stream && stream_) {
      retiring_stream = stream_;
      stream_ = nil;
      sample_queue_ = nil;
      applied_configuration_ = nil;
      applied_display_id_ = kCGNullDirectDisplay;
      applied_target_window_id_ = 0;
      applied_hdr_10bit_ = false;
      pending_hdr_10bit_ = false;
      ResetAppliedPopupStateLocked();
      stream_running_ = false;
      received_frame_ = false;
      last_real_frame_time_ = {};
      last_reconfigure_time_ = now;
      capture_attempt_started_ = now;
      suspended_since_ = {};
      ClearIdleBuffersLocked();
      ++configuration_generation_;
      configuration_in_flight_ = false;
      reconfigure_pending_ = false;
    }
    should_reconfigure = capture_requested_;
  }
  if (retiring_stream) {
    LOG_INFO("Stopping retiring macOS privacy virtual display SCStream");
    [retiring_stream stopCaptureWithCompletionHandler:nil];
  }
  if (should_reconfigure) {
    StartOrReconfigureCapturer();
  }
}

void ScreenCapturerSckImpl::PromoteIdleSnapshot(uint64_t generation) {
  (void)generation;
  __attribute__((objc_precise_lifetime)) id source = nil;
  MacRemoteAppFrameBounds source_bounds{};
  uint64_t snapshot_gen = 0;
  bool reschedule = false;
  SckHelper* helper = nil;
  {
    std::lock_guard lock(lock_);
    idle_promote_scheduled_ = false;
    if (!capture_requested_ || !stream_ || !pending_idle_source_) return;
    const auto now = Clock::now();
    // Skip idle snapshot blit while real frames are actively flowing at 60/120fps.
    if (last_real_frame_time_ != Clock::time_point{} &&
        now - last_real_frame_time_ < std::chrono::milliseconds(100)) {
      idle_promote_scheduled_ = true;
      reschedule = true;
      snapshot_gen = idle_generation_;
      helper = helper_;
    } else {
      source = pending_idle_source_;
      source_bounds = pending_idle_frame_bounds_;
      pending_idle_source_ = nil;  // Immediately release SCK IOSurface slot.
      pending_idle_frame_bounds_ = {};
      snapshot_gen = idle_generation_;
    }
  }
  if (reschedule) {
    if (helper) {
      const int64_t delay_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              kSckIdlePromoteDelay)
              .count();
      [helper scheduleIdlePromote:snapshot_gen delayNs:delay_ns];
    }
    return;
  }
  if (!source) return;
  id copied = gpu_blitter_.CreateIndependentCopy((__bridge CVPixelBufferRef)source);
  source = nil;
  if (!copied) return;
  std::lock_guard lock(lock_);
  if (capture_requested_ && stream_ && idle_generation_ == snapshot_gen) {
    idle_image_ = copied;
    if (target_window_id_ != 0 && !source_bounds.has_popup &&
        !applied_frame_bounds_.has_popup && window_state_.width > 0 &&
        window_state_.height > 0) {
      source_bounds.valid = true;
      source_bounds.left = window_state_.left;
      source_bounds.top = window_state_.top;
      source_bounds.width = window_state_.width;
      source_bounds.height = window_state_.height;
      source_bounds.has_popup = false;
    }
    idle_frame_bounds_ = source_bounds;
  }
}

void ScreenCapturerSckImpl::ConfigurationFinished(SCStream* source, uint64_t generation,
                                                  uint64_t revision, bool complete,
                                                  bool requires_fresh_frame,
                                                  SCStreamConfiguration* configuration,
                                                  NSError* error) {
  bool refresh = false;
  bool is_window_capture = false;
  bool fallback_from_hdr = false;
  bool hdr_transition_logged = false;
  bool hdr_now_active = false;
  {
    std::lock_guard lock(lock_);
    if (!capture_requested_ || source != stream_ ||
        generation != configuration_generation_) return;
    configuration_in_flight_ = false;
    is_window_capture = (target_window_id_ != 0);
    const auto current = GetMacPrivacyCaptureState();
    refresh = reconfigure_pending_ || current.revision != revision;
    reconfigure_pending_ = false;
    if (!error) {
      stream_running_ = true;
      applied_configuration_ = configuration;
      applied_filter_revision_ = revision;
      const bool prev_hdr = applied_hdr_10bit_;
      applied_hdr_10bit_ = !is_window_capture && pending_hdr_10bit_;
      if (applied_hdr_10bit_ != prev_hdr) {
        hdr_transition_logged = true;
        hdr_now_active = applied_hdr_10bit_;
      }
      if (pending_popup_signature_valid_) {
        applied_popup_signature_ = pending_popup_signature_;
        pending_popup_signature_valid_ = false;
      }
      if (pending_frame_bounds_valid_) {
        applied_frame_bounds_ = pending_frame_bounds_;
        pending_frame_bounds_valid_ = false;
        if (target_window_id_ != 0 && applied_frame_bounds_.valid) {
          window_state_.frame_left = applied_frame_bounds_.left;
          window_state_.frame_top = applied_frame_bounds_.top;
          window_state_.frame_bounds_width = applied_frame_bounds_.width;
          window_state_.frame_bounds_height = applied_frame_bounds_.height;
          window_state_.has_popup = applied_frame_bounds_.has_popup;
        }
      }
      if (requires_fresh_frame) {
        last_reconfigure_time_ = Clock::now();
      }
      if (privacy_) privacy_->CaptureChanged(true);
      if (complete && !refresh) {
        if (!privacy_ || AcknowledgeMacPrivacyCapture(revision))
          awaiting_recovery_filter_ = false;
        else
          refresh = true;
      }
      refresh = refresh || !complete;
      if (refresh) {
        ClearIdleBuffersLocked();
      }
    } else {
      pending_popup_signature_valid_ = false;
      pending_frame_bounds_valid_ = false;
      if (pending_hdr_10bit_) {
        hdr_failed_display_id_ =
            applied_display_id_ != kCGNullDirectDisplay ? applied_display_id_
                                                        : current_display_;
        hdr_passthrough_requested_ = false;
        applied_hdr_10bit_ = false;
        pending_hdr_10bit_ = false;
        fallback_from_hdr = true;
      }
    }
    LOG_INFO("macOS privacy filter completed: generation={}, revision={}, complete={}, refresh={}, hdr10={}, error={}",
             generation, revision, complete, refresh, applied_hdr_10bit_,
             NSErrorToString(error));
  }
  if (hdr_transition_logged) {
    LOG_INFO("macOS ScreenCaptureKit dynamic range active: {}",
             hdr_now_active ? "HDR10 (10-bit 420YpCbCr10 BT.2020 PQ)"
                            : "SDR (8-bit NV12 sRGB)");
  }
  if (error) {
    if (fallback_from_hdr) {
      LOG_WARN("macOS ScreenCaptureKit 10-bit HDR configuration rejected ({}); "
               "falling back cleanly to 8-bit SDR",
               NSErrorToString(error));
    }
    RecoverCapture(generation, "ScreenCaptureKit configuration failed: " +
                                  NSErrorToString(error),
                   fallback_from_hdr ? CaptureInterruption::stream_stall
                                     : ClassifyCaptureError(error));
    return;
  }
  if (refresh) {
    if (is_window_capture) {
      StartOrReconfigureCapturer();
    } else {
      RetryPrivacyFilter();
    }
  }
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
    ClearIdleBuffersLocked();
    software_pacing_ = false;
    configuration_in_flight_ = reconfigure_pending_ = false;
    applied_configuration_ = nil;
    applied_display_id_ = kCGNullDirectDisplay;
    applied_target_window_id_ = 0;
    applied_hdr_10bit_ = false;
    pending_hdr_10bit_ = false;
    ResetAppliedPopupStateLocked();
    popup_tracker_.Reset();
    last_real_frame_time_ = {};
    last_reconfigure_time_ = {};
    suspended_since_ = {};
    ++configuration_generation_; // Revoke pending completions and frames.
    recovery_pending_ = cause != CaptureInterruption::user_stop;
    if (recovery_pending_) {
      const auto delay =
          (cause == CaptureInterruption::stream_stall && recovery_attempt_ == 0)
              ? std::chrono::milliseconds(250)
              : std::chrono::milliseconds(
                    1000u * std::min(1u << std::min(recovery_attempt_, 3u), 5u));
      recovery_attempt_ = std::min(recovery_attempt_ + 1, 4u);
      next_recovery_ = Clock::now() + delay;
      LOG_WARN("ScreenCaptureKit recovery: {}; retry in {} ms", reason, delay.count());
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
      const bool keep_privacy_covers =
          cause == CaptureInterruption::display_loss || lost_target ||
          (cause == CaptureInterruption::stream_stall && recovery_attempt_ <= 2);
      if (privacy_->Engaged() && keep_privacy_covers) {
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

static MiniRtcVideoColorSpace ResolveCapturedPixelBufferColorSpace(
    CVPixelBufferRef image, const MiniRtcHdrMetadata* display_hdr_metadata) {
  MiniRtcVideoColorSpace cs{};
  cs.matrix = MiniRtcColorMatrixBt601;
  cs.range = MiniRtcColorRangeLimited;
  cs.transfer = MiniRtcColorTransferSdr;
  cs.bit_depth = MiniRtcVideoBitDepth8;
  if (!image) return cs;

  const OSType pixel_format = CVPixelBufferGetPixelFormatType(image);
  const bool is_10bit = IsSck10BitBiPlanarFormat(pixel_format);
  if (is_10bit) {
    cs.bit_depth = MiniRtcVideoBitDepth10;
  }
  if (pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
      pixel_format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) {
    cs.range = MiniRtcColorRangeFull;
  }

  CFTypeRef matrix =
      CVBufferCopyAttachment(image, kCVImageBufferYCbCrMatrixKey, nullptr);
  if (matrix) {
    if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_2020)) {
      cs.matrix = MiniRtcColorMatrixBt2020;
    } else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) {
      cs.matrix = MiniRtcColorMatrixBt709;
    } else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) {
      cs.matrix = MiniRtcColorMatrixBt601;
    }
    CFRelease(matrix);
  } else if (is_10bit) {
    cs.matrix = MiniRtcColorMatrixBt2020;
  }

  CFTypeRef transfer =
      CVBufferCopyAttachment(image, kCVImageBufferTransferFunctionKey, nullptr);
  if (transfer) {
    if (CFEqual(transfer, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ)) {
      cs.transfer = MiniRtcColorTransferPqSt2084;
    } else if (CFEqual(transfer, kCVImageBufferTransferFunction_ITU_R_2100_HLG)) {
      cs.transfer = MiniRtcColorTransferHlg;
    }
    CFRelease(transfer);
  } else if (is_10bit) {
    cs.transfer = MiniRtcColorTransferPqSt2084;
  }

  if (is_10bit && cs.transfer != MiniRtcColorTransferSdr &&
      display_hdr_metadata && display_hdr_metadata->valid) {
    cs.hdr_metadata = *display_hdr_metadata;
  }
  return cs;
}

static void DeliverPixelBuffer(
    const ScreenCapturer::cb_desktop_data& callback,
    const std::string& stream_id, CVPixelBufferRef image,
    const MacRemoteAppFrameBounds* remote_app_bounds = nullptr,
    const MiniRtcHdrMetadata* display_hdr_metadata = nullptr) {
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
  MiniRtcNativeVideoFrameSetColorSpace(
      &frame, ResolveCapturedPixelBufferColorSpace(image, display_hdr_metadata));
  const size_t size = static_cast<size_t>(frame.width) * frame.height * 3U / 2U;
  const MacRemoteAppFrameBounds scoped_bounds =
      remote_app_bounds ? *remote_app_bounds : MacRemoteAppFrameBounds{};
  ScopedMacRemoteAppFrameBounds scope(scoped_bounds);
  callback(nullptr, static_cast<int>(size), frame.width, frame.height,
           stream_id.c_str(), &frame);
}

bool ScreenCapturerSckImpl::PollRemoteAppPopups(uint64_t session) {
  uint64_t target_id = 0;
  uint32_t pid_hint = 0;
  std::unordered_map<uint32_t, std::string> local_bundle_cache;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!capture_requested_ || session != capture_session_ ||
        target_window_id_ == 0 || window_state_.closed) {
      return false;
    }
    if (window_state_.minimized || recovery_pending_ ||
        configuration_in_flight_) {
      return true;
    }
    target_id = target_window_id_;
    pid_hint = window_state_.pid;
    local_bundle_cache.swap(pid_bundle_cache_);
  }

  MacPointRect target_rect{};
  MacPointRect display_rect{};
  CGDirectDisplayID display_id = kCGNullDirectDisplay;
  MacRemoteAppPopupEvalResult eval_result{};
  const bool queried = QueryCgRemoteAppPopupEval(
      target_id, pid_hint, &local_bundle_cache, /*probe_ax_always=*/false,
      &target_rect, &display_rect, &display_id, &eval_result, nullptr, nullptr,
      nullptr);
  const double scale =
      display_id != kCGNullDirectDisplay
          ? GetMacBackingScaleForDisplay(display_id)
          : 1.0;

  bool needs_reconfigure = false;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!capture_requested_ || session != capture_session_ ||
        target_window_id_ != target_id || window_state_.closed) {
      return false;
    }
    pid_bundle_cache_.swap(local_bundle_cache);
    if (window_state_.minimized || recovery_pending_ ||
        configuration_in_flight_) {
      return true;
    }

    if (!queried && !popup_tracker_.IsPopupActive()) {
      return true;
    }
    const auto decision = popup_tracker_.Update(
        Clock::now(), target_rect, display_rect,
        queried ? eval_result.popups : std::vector<MacSckWindowCandidate>{});

    if (decision.in_exit_cooldown) {
      return true;
    }

    const SckAppliedPopupSignature& current_applied = applied_popup_signature_;
    if (decision.popup_active != current_applied.applied_popup_filter_active) {
      needs_reconfigure = true;
    } else if (decision.popup_active && decision.frame_bounds.valid() &&
               display_id != kCGNullDirectDisplay) {
      const auto source_rect =
          ComputeSckSourceRect(decision.frame_bounds, display_rect);
      const auto popup_px = ComputeMacPopupCapturePixelSize(
          source_rect.width, source_rect.height, scale,
          kMacRemoteAppMaxCaptureDimension, minirtc::kMaxVideoPixels);
      if (source_rect.valid() && popup_px.first >= 2 && popup_px.second >= 2) {
        SckAppliedPopupSignature desired_sig{};
        desired_sig.applied_popup_filter_active = true;
        desired_sig.applied_display_id = static_cast<uint32_t>(display_id);
        desired_sig.applied_window_id = target_id;
        desired_sig.applied_popup_window_ids = decision.popup_window_ids;
        desired_sig.source_left = decision.frame_bounds.left;
        desired_sig.source_top = decision.frame_bounds.top;
        desired_sig.source_width = decision.frame_bounds.width;
        desired_sig.source_height = decision.frame_bounds.height;
        desired_sig.pixel_width = popup_px.first;
        desired_sig.pixel_height = popup_px.second;
        if (EvaluateSckPopupFilterTransition(stream_ != nil, current_applied,
                                             desired_sig) !=
            SckPopupFilterTransition::kNoChange) {
          needs_reconfigure = true;
        }
      }
    }
  }
  if (needs_reconfigure) {
    StartOrReconfigureCapturer();
  }
  return true;
}

bool ScreenCapturerSckImpl::CheckCaptureHealth(uint64_t session) {
  uint64_t generation = 0;
  uint64_t window_id = 0;
  int applied_w = 0;
  int applied_h = 0;
  bool window_already_closed = false;
  bool applied_popup_active = false;
  {
    std::lock_guard lock(lock_);
    if (!capture_requested_ || session != capture_session_) return false;
    window_id = target_window_id_;
    window_already_closed = window_state_.closed;
    applied_popup_active = applied_popup_signature_.applied_popup_filter_active;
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
      if (notify_cb) {
        std::lock_guard<std::mutex> delivery_guard(delivery_lock_);
        notify_cb(nullptr, kBackendReset, 0, 0, "", nullptr);
      }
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
      if (!applied_popup_active && floored_w >= 2 && floored_h >= 2) {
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
        if (!applied_frame_bounds_.has_popup) {
          MacRemoteAppFrameBounds refreshed{};
          refreshed.valid = window_state_.width > 0 && window_state_.height > 0;
          refreshed.left = window_state_.left;
          refreshed.top = window_state_.top;
          refreshed.width = window_state_.width;
          refreshed.height = window_state_.height;
          refreshed.has_popup = false;
          applied_frame_bounds_ = refreshed;
          window_state_.frame_left = refreshed.left;
          window_state_.frame_top = refreshed.top;
          window_state_.frame_bounds_width = refreshed.width;
          window_state_.frame_bounds_height = refreshed.height;
          window_state_.has_popup = false;
          if (idle_image_ && !idle_frame_bounds_.has_popup) {
            idle_frame_bounds_ = refreshed;
          }
          if (pending_idle_source_ && !pending_idle_frame_bounds_.has_popup) {
            pending_idle_frame_bounds_ = refreshed;
          }
          if (deferred_image_ && !deferred_frame_bounds_.has_popup) {
            deferred_frame_bounds_ = refreshed;
          }
        }
      }
    } else if (minimized) {
      std::lock_guard lock(lock_);
      if (target_window_id_ == window_id) {
        window_state_.minimized = true;
        window_state_.maximized = false;
        window_state_.has_popup = false;
        popup_tracker_.Reset();
        suspended_since_ = {};
      }
    }
    if (needs_resize_reconfigure) StartOrReconfigureCapturer();
  }

  bool retry = false;
  const char* failure = nullptr;
  CaptureInterruption failure_cause = CaptureInterruption::failure;
  __attribute__((objc_precise_lifetime)) id image = nil;
  __attribute__((objc_precise_lifetime)) id unpromoted_source = nil;
  MacRemoteAppFrameBounds idle_bounds{};
  uint64_t unpromoted_gen = 0;
  cb_desktop_data callback;
  std::string stream_id;
  bool note_hw_display_off_frame = false;
  Clock::time_point idle_delivery_stamp{};
  {
    std::lock_guard lock(lock_);
    if (!capture_requested_ || session != capture_session_) return false;
    generation = configuration_generation_;
    const auto now = Clock::now();
    const auto privacy_state = GetMacPrivacyCaptureState();
    const bool window_minimized =
        target_window_id_ != 0 && window_state_.minimized;

    SckCaptureHealthInput health_in{};
    health_in.recovery_pending = recovery_pending_;
    health_in.configuration_in_flight = configuration_in_flight_;
    health_in.stream_running = stream_running_;
    health_in.received_real_frame = received_frame_;
    health_in.awaiting_recovery_filter = awaiting_recovery_filter_;
    health_in.window_minimized = window_minimized;
    health_in.has_idle_image = (idle_image_ != nil || pending_idle_source_ != nil);
    health_in.filter_revision_matches =
        (target_window_id_ != 0 ||
         applied_filter_revision_ == privacy_state.revision);
    health_in.now = now;
    health_in.next_recovery = next_recovery_;
    health_in.configuration_started = configuration_started_;
    health_in.capture_attempt_started = capture_attempt_started_;
    health_in.last_reconfigure_time = last_reconfigure_time_;
    health_in.last_real_frame_time = last_real_frame_time_;
    health_in.last_delivery = last_delivery_;
    health_in.suspended_since = suspended_since_;

    switch (EvaluateSckCaptureHealth(health_in)) {
      case SckCaptureHealthAction::kRetryRecovery:
        recovery_pending_ = false;
        capture_attempt_started_ = now;
        last_reconfigure_time_ = now;
        retry = true;
        break;
      case SckCaptureHealthAction::kRecoverConfigTimeout:
        failure = "ScreenCaptureKit configuration timed out";
        failure_cause = CaptureInterruption::stream_stall;
        break;
      case SckCaptureHealthAction::kRecoverNoRealFrame:
        failure = "ScreenCaptureKit did not deliver a real frame within timeout";
        failure_cause = CaptureInterruption::stream_stall;
        break;
      case SckCaptureHealthAction::kRecoverSuspended:
        failure = "ScreenCaptureKit frame updates remained suspended";
        failure_cause = CaptureInterruption::stream_stall;
        break;
      case SckCaptureHealthAction::kDeliverIdleImage:
        if (idle_image_) {
          image = idle_image_;
          if (target_window_id_ != 0 && !idle_frame_bounds_.has_popup &&
              !applied_frame_bounds_.has_popup && window_state_.width > 0 &&
              window_state_.height > 0) {
            idle_frame_bounds_.valid = true;
            idle_frame_bounds_.left = window_state_.left;
            idle_frame_bounds_.top = window_state_.top;
            idle_frame_bounds_.width = window_state_.width;
            idle_frame_bounds_.height = window_state_.height;
            idle_frame_bounds_.has_popup = false;
          }
          idle_bounds = idle_frame_bounds_;
        } else if (pending_idle_source_) {
          unpromoted_source = pending_idle_source_;
          if (target_window_id_ != 0 && !pending_idle_frame_bounds_.has_popup &&
              !applied_frame_bounds_.has_popup && window_state_.width > 0 &&
              window_state_.height > 0) {
            pending_idle_frame_bounds_.valid = true;
            pending_idle_frame_bounds_.left = window_state_.left;
            pending_idle_frame_bounds_.top = window_state_.top;
            pending_idle_frame_bounds_.width = window_state_.width;
            pending_idle_frame_bounds_.height = window_state_.height;
            pending_idle_frame_bounds_.has_popup = false;
          }
          idle_bounds = pending_idle_frame_bounds_;
          pending_idle_source_ = nil;
          pending_idle_frame_bounds_ = {};
          unpromoted_gen = idle_generation_;
        }
        callback = _on_data;
        stream_id = current_stream_id_;
        // Synthetic keepalive updates last_delivery_ ONLY (never last_real_frame_time_).
        last_delivery_ = now;
        idle_delivery_stamp = now;
        note_hw_display_off_frame =
            privacy_ != nullptr && privacy_state.hardware_display_off &&
            applied_filter_revision_ == privacy_state.revision;
        break;
      case SckCaptureHealthAction::kNone:
        break;
    }
  }
  if (unpromoted_source) {
    image = gpu_blitter_.CreateIndependentCopy(
        (__bridge CVPixelBufferRef)unpromoted_source);
    unpromoted_source = nil;
    if (image) {
      std::lock_guard lock(lock_);
      if (capture_requested_ && stream_ && idle_generation_ == unpromoted_gen) {
        idle_image_ = image;
        idle_frame_bounds_ = idle_bounds;
      }
    }
  }
  if (failure) RecoverCapture(generation, failure, failure_cause);
  if (retry) StartOrReconfigureCapturer();
  if (image && callback) {
    MiniRtcHdrMetadata hdr_meta{};
    const bool has_hdr_meta =
        IsSck10BitBiPlanarFormat(
            CVPixelBufferGetPixelFormatType((__bridge CVPixelBufferRef)image)) &&
        GetCurrentDisplayHdrMetadata(&hdr_meta);
    std::lock_guard<std::mutex> delivery_guard(delivery_lock_);
    bool still_current = false;
    {
      std::lock_guard lock(lock_);
      still_current = capture_requested_ && session == capture_session_ &&
                      last_delivery_ == idle_delivery_stamp;
    }
    if (still_current) {
      if (note_hw_display_off_frame && privacy_) privacy_->NoteDisplayOffFrame();
      DeliverPixelBuffer(callback, stream_id, (__bridge CVPixelBufferRef)image,
                         &idle_bounds, has_hdr_meta ? &hdr_meta : nullptr);
    }
  }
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
      if (notify_cb) {
        std::lock_guard<std::mutex> delivery_guard(delivery_lock_);
        notify_cb(nullptr, kBackendReset, 0, 0, "", nullptr);
      }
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
        ClearIdleBuffersLocked();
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
    if (notify_cb) {
      std::lock_guard<std::mutex> delivery_guard(delivery_lock_);
      notify_cb(nullptr, kBackendReset, 0, 0, "", nullptr);
    }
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
      !IsSupportedSckPixelFormat(pixel_format)) {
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
  bool is_window_capture = false;
  bool deliver_now = true;
  int64_t defer_delay_ns = 0;
  uint64_t flush_generation = 0;
  dispatch_queue_t flush_queue = nil;
  SckHelper* flush_helper = nil;
  bool schedule_idle_promote = false;
  uint64_t idle_promote_gen = 0;
  SckHelper* idle_promote_helper = nil;
  uint64_t poll_window_id = 0;
  bool note_display_off_frame = false;
  MacRemoteAppFrameBounds frame_bounds{};
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (!_on_data || !capture_requested_ || source != stream_ || awaiting_recovery_filter_) {
      return;
    }
    if (target_window_id_ != 0) {
      is_window_capture = true;
      stream_id = MakeDisplayStreamId(0);
      window_state_.frame_width = static_cast<int>(width);
      window_state_.frame_height = static_cast<int>(height);
      window_state_.minimized = false;
      if (pending_frame_bounds_valid_ && pending_popup_signature_valid_ &&
          static_cast<int>(width) == pending_popup_signature_.pixel_width &&
          static_cast<int>(height) == pending_popup_signature_.pixel_height &&
          (static_cast<int>(width) != applied_popup_signature_.pixel_width ||
           static_cast<int>(height) != applied_popup_signature_.pixel_height)) {
        applied_frame_bounds_ = pending_frame_bounds_;
      }
      if (applied_frame_bounds_.valid && applied_frame_bounds_.has_popup) {
        frame_bounds = applied_frame_bounds_;
      } else {
        frame_bounds.valid =
            window_state_.width > 0 && window_state_.height > 0;
        frame_bounds.left = window_state_.left;
        frame_bounds.top = window_state_.top;
        frame_bounds.width = window_state_.width;
        frame_bounds.height = window_state_.height;
        frame_bounds.has_popup = false;
      }
      if (frame_bounds.valid) {
        window_state_.frame_left = frame_bounds.left;
        window_state_.frame_top = frame_bounds.top;
        window_state_.frame_bounds_width = frame_bounds.width;
        window_state_.frame_bounds_height = frame_bounds.height;
        window_state_.has_popup = frame_bounds.has_popup;
      }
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
    const auto now = Clock::now();
    restarted = !received_frame_ || suspended_since_ != Clock::time_point{};
    received_frame_ = true;
    last_real_frame_time_ = now;
    if (privacy_) {
      const auto state = GetMacPrivacyCaptureState();
      const bool virtual_display_off_ready =
          capturing_privacy_display_ &&
          state.display_off_target == current_display_ && current_display_ &&
          applied_filter_revision_ == state.revision;
      const bool hardware_display_off_ready =
          state.hardware_display_off &&
          applied_filter_revision_ == state.revision;
      if (virtual_display_off_ready || hardware_display_off_ready) {
        note_display_off_frame = true;
      }
    }
    suspended_since_ = {};
    recovery_attempt_ = 0;
    callback = _on_data;
    // Keep only a short-lived transient reference during active motion and
    // promote it to an independent copy once frames pause so SCK's IOSurface
    // pool is never pinned during idle.
    if (!configuration_in_flight_ || !applied_configuration_ ||
        pending_idle_source_ || idle_image_) {
      pending_idle_source_ = (__bridge id)pixelBuffer;
      pending_idle_frame_bounds_ = frame_bounds;
      idle_image_ = nil;
      idle_frame_bounds_ = {};
      ++idle_generation_;
      if (!idle_promote_scheduled_ && helper_) {
        idle_promote_scheduled_ = true;
        schedule_idle_promote = true;
        idle_promote_gen = idle_generation_;
        idle_promote_helper = helper_;
      }
    }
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
        deferred_frame_bounds_ = {};
        ++deferred_generation_;
      } else {
        deliver_now = false;
        deferred_image_ = (__bridge id)pixelBuffer;
        deferred_frame_bounds_ = frame_bounds;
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

  if (note_display_off_frame && privacy_) {
    privacy_->NoteDisplayOffFrame();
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
      const int fresh_left = ClampMacCoord(cg.bounds.origin.x);
      const int fresh_top = ClampMacCoord(cg.bounds.origin.y);
      const int fresh_width = ClampMacDimension(cg.bounds.size.width);
      const int fresh_height = ClampMacDimension(cg.bounds.size.height);
      std::lock_guard<std::mutex> lock(lock_);
      if (target_window_id_ == poll_window_id) {
        window_state_.left = fresh_left;
        window_state_.top = fresh_top;
        window_state_.width = fresh_width;
        window_state_.height = fresh_height;
        window_state_.scale_factor = scale;
        if (!cg.title.empty()) window_state_.title = cg.title;
        if (!frame_bounds.has_popup && !applied_frame_bounds_.has_popup) {
          frame_bounds.valid = fresh_width > 0 && fresh_height > 0;
          frame_bounds.left = fresh_left;
          frame_bounds.top = fresh_top;
          frame_bounds.width = fresh_width;
          frame_bounds.height = fresh_height;
          frame_bounds.has_popup = false;
          window_state_.frame_left = fresh_left;
          window_state_.frame_top = fresh_top;
          window_state_.frame_bounds_width = fresh_width;
          window_state_.frame_bounds_height = fresh_height;
          window_state_.has_popup = false;
          applied_frame_bounds_ = frame_bounds;
          if (!deliver_now) {
            deferred_frame_bounds_ = frame_bounds;
          }
          if (pending_idle_source_) {
            pending_idle_frame_bounds_ = frame_bounds;
          }
          if (idle_image_ && !idle_frame_bounds_.has_popup) {
            idle_frame_bounds_ = frame_bounds;
          }
        }
      }
    }
  }
  if (schedule_idle_promote && idle_promote_helper) {
    const int64_t delay_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            kSckIdlePromoteDelay)
            .count();
    [idle_promote_helper scheduleIdlePromote:idle_promote_gen delayNs:delay_ns];
  }
  if (!deliver_now) {
    if (flush_helper && flush_queue && defer_delay_ns > 0) {
      [flush_helper scheduleDeferredFlush:flush_generation
                                  delayNs:defer_delay_ns
                                  onQueue:flush_queue];
    }
    return;
  }
  // In window-capture mode (RemoteApp), normal first-frame delivery and stream
  // restarts must NOT emit kBackendReset, which RemoteAppRuntime treats as a
  // fatal backend error and tears down the session.
  MiniRtcHdrMetadata hdr_meta{};
  const bool has_hdr_meta =
      !is_window_capture && IsSck10BitBiPlanarFormat(pixel_format) &&
      GetCurrentDisplayHdrMetadata(&hdr_meta);
  std::lock_guard<std::mutex> delivery_guard(delivery_lock_);
  if (restarted && !is_window_capture) {
    callback(nullptr, kBackendReset, 0, 0, "", nullptr);
  }
  DeliverPixelBuffer(callback, stream_id, pixelBuffer, &frame_bounds,
                     has_hdr_meta ? &hdr_meta : nullptr);
}

void ScreenCapturerSckImpl::FlushDeferredFrame(uint64_t generation) {
  __attribute__((objc_precise_lifetime)) id image = nil;
  MacRemoteAppFrameBounds frame_bounds{};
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
    frame_bounds = deferred_frame_bounds_;
    deferred_image_ = nil;
    deferred_frame_bounds_ = {};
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
  if (image && callback) {
    MiniRtcHdrMetadata hdr_meta{};
    const bool has_hdr_meta =
        IsSck10BitBiPlanarFormat(
            CVPixelBufferGetPixelFormatType((__bridge CVPixelBufferRef)image)) &&
        GetCurrentDisplayHdrMetadata(&hdr_meta);
    std::lock_guard<std::mutex> delivery_guard(delivery_lock_);
    DeliverPixelBuffer(callback, stream_id, (__bridge CVPixelBufferRef)image,
                       &frame_bounds, has_hdr_meta ? &hdr_meta : nullptr);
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

struct SckCapturerGate {
  std::mutex lock;
  std::condition_variable cv;
  ScreenCapturerSckImpl* capturer = nullptr;
  size_t active_calls = 0;

  explicit SckCapturerGate(ScreenCapturerSckImpl* target) : capturer(target) {}

  class Scope {
   public:
    explicit Scope(const std::shared_ptr<SckCapturerGate>& gate) : gate_(gate) {
      if (!gate_) return;
      std::lock_guard<std::mutex> guard(gate_->lock);
      if (gate_->capturer) {
        capturer_ = gate_->capturer;
        ++gate_->active_calls;
      }
    }
    ~Scope() {
      if (!capturer_ || !gate_) return;
      std::lock_guard<std::mutex> guard(gate_->lock);
      --gate_->active_calls;
      if (!gate_->capturer && gate_->active_calls == 0) {
        gate_->cv.notify_all();
      }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    ScreenCapturerSckImpl* get() const noexcept { return capturer_; }

   private:
    std::shared_ptr<SckCapturerGate> gate_;
    ScreenCapturerSckImpl* capturer_ = nullptr;
  };

  void Release() {
    std::unique_lock<std::mutex> guard(lock);
    capturer = nullptr;
    while (active_calls != 0) {
      cv.wait(guard);
    }
  }
};

@implementation SckHelper {
  // Lightweight lifecycle gate protecting only the _capturer pointer and
  // in-flight reference count. Callbacks hold the mutex only long enough to
  // snapshot the pointer and increment active_calls, then execute frame
  // delivery, AX IPC, pixel copies, and notifications completely unlocked so
  // main-thread notifications and sample_queue_ never head-of-line block each
  // other. releaseCapturer clears the pointer and drains active_calls to 0.
  std::shared_ptr<SckCapturerGate> _capturer_gate;
  dispatch_queue_t _completion_queue;
}

- (instancetype)initWithCapturer:(ScreenCapturerSckImpl *)capturer {
  self = [super init];
  if (self) {
    _capturer_gate = std::make_shared<SckCapturerGate>(capturer);
    _completion_queue = dispatch_queue_create("CrossDeck.ScreenCaptureKit.Completions",
                                              DISPATCH_QUEUE_SERIAL);
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(privacyCoversChanged:)
        name:@"CrossDeskPrivacyCoversChanged" object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(screenParametersChanged:)
        name:NSApplicationDidChangeScreenParametersNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(screenParametersChanged:)
        name:@"CrossDeskHeadlessDisplayLost" object:nil];
    RequestMacScreenMetadataCacheRefresh();
  }
  return self;
}

- (void)privacyCoversChanged:(NSNotification*)notification {
  (void)notification;
  RefreshMacScreenMetadataCacheNow();
  auto gate = _capturer_gate;
  dispatch_async(_completion_queue, ^{
    SckCapturerGate::Scope scope(gate);
    if (auto* capturer = scope.get()) capturer->OnPrivacyCoversChanged();
  });
}
- (void)scheduleDeferredFlush:(uint64_t)generation
                      delayNs:(int64_t)delay_ns
                      onQueue:(dispatch_queue_t)queue {
  auto gate = _capturer_gate;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns), queue, ^{
    SckCapturerGate::Scope scope(gate);
    if (auto* capturer = scope.get()) capturer->FlushDeferredFrame(generation);
  });
}
- (void)scheduleIdlePromote:(uint64_t)generation delayNs:(int64_t)delay_ns {
  auto gate = _capturer_gate;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns), _completion_queue, ^{
    SckCapturerGate::Scope scope(gate);
    if (auto* capturer = scope.get()) capturer->PromoteIdleSnapshot(generation);
  });
}
- (void)scheduleHealthCheck:(uint64_t)session {
  // Use the completion queue rather than the UI queue: capture recovery must
  // also progress while the app is in the background or the screen is locked.
  auto gate = _capturer_gate;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                 _completion_queue, ^{
    bool keep_running = false;
    {
      SckCapturerGate::Scope scope(gate);
      if (auto* capturer = scope.get()) {
        keep_running = capturer->CheckCaptureHealth(session);
      }
    }
    if (keep_running) [self scheduleHealthCheck:session];
  });
}
- (void)schedulePopupMonitor:(uint64_t)session {
  auto gate = _capturer_gate;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC),
                 _completion_queue, ^{
    bool keep_running = false;
    {
      SckCapturerGate::Scope scope(gate);
      if (auto* capturer = scope.get()) {
        keep_running = capturer->PollRemoteAppPopups(session);
      }
    }
    if (keep_running) [self schedulePopupMonitor:session];
  });
}
- (void)screenParametersChanged:(NSNotification*)notification {
  // Capture fresh AppKit NSScreen metadata on the main thread before hopping
  // to _completion_queue so background threads never touch NSScreen.screens.
  RefreshMacScreenMetadataCacheNow();
  // Defer until the mode switch has completed, then fetch fresh SCDisplay
  // geometry and update the stream's pixel dimensions and input bounds.
  const CGDirectDisplayID retired = [notification.userInfo[@"retiredDisplayID"] unsignedIntValue];
  auto gate = _capturer_gate;
  dispatch_async(_completion_queue, ^{
    SckCapturerGate::Scope scope(gate);
    if (auto* capturer = scope.get()) capturer->ScreenParametersChanged(retired);
  });
}
- (void)configurationFinished:(SCStream*)stream generation:(uint64_t)generation
                     revision:(uint64_t)revision complete:(BOOL)complete
           requiresFreshFrame:(BOOL)requires_fresh_frame
                configuration:(SCStreamConfiguration*)configuration error:(NSError*)error {
  // SCK may call a completion inline (notably updateContentFilter when nothing
  // changed). Always defer onto _completion_queue before acquiring the
  // capturer's state lock, including on errors.
  auto gate = _capturer_gate;
  dispatch_async(_completion_queue, ^{
    SckCapturerGate::Scope scope(gate);
    if (auto* capturer = scope.get())
      capturer->ConfigurationFinished(stream, generation, revision, complete != NO,
                                      requires_fresh_frame != NO, configuration, error);
  });
}
- (void)onShareableContentCreated:(SCShareableContent *)content generation:(uint64_t)generation
                       revision:(uint64_t)revision error:(NSError*)error {
  auto gate = _capturer_gate;
  dispatch_async(_completion_queue, ^{
    SckCapturerGate::Scope scope(gate);
    if (auto* capturer = scope.get())
      capturer->OnShareableContentCreated(content, generation, revision, error);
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

  SckCapturerGate::Scope scope(_capturer_gate);
  auto* capturer = scope.get();
  if (!capturer) return;
  // Status-only buffers may have no image. Observe suspension before asking
  // for a pixel buffer; ordinary idle frames must not trigger recovery.
  switch (status.integerValue) {
    case SCFrameStatusBlank:
    case SCFrameStatusSuspended:
    case SCFrameStatusStopped:
      capturer->CaptureSuspended(stream);
      return;
    case SCFrameStatusComplete:
      break;
    default:
      return;
  }
  // The sample buffer owns its image for the duration of this callback.
  capturer->OnNewCVPixelBuffer(stream, CMSampleBufferGetImageBuffer(sampleBuffer));
}

- (void)releaseCapturer {
  [NSNotificationCenter.defaultCenter removeObserver:self];
  if (_capturer_gate) {
    _capturer_gate->Release();
  }
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
  auto gate = _capturer_gate;
  dispatch_async(_completion_queue, ^{
    SckCapturerGate::Scope scope(gate);
    if (auto* capturer = scope.get()) capturer->CaptureStopped(stream, error);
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

    const bool window_minimized =
        cg.exists &&
        IsMacWindowMinimized(pid, cg.title, cg.bounds, cg.on_screen);
    bool target_frontmost = false;
    bool in_menu_tracking = false;
    bool ax_has_panel = false;
    MacRemoteAppPopupEvalResult popup_eval{};
    QueryCgRemoteAppPopupEval(
        window_id, static_cast<uint32_t>(pid), nullptr,
        /*probe_ax_always=*/true, nullptr, nullptr, nullptr, &popup_eval,
        &target_frontmost, &in_menu_tracking, &ax_has_panel);

    MacActivatePolicyInput policy_in{};
    policy_in.target_app_is_frontmost = target_frontmost;
    policy_in.has_associated_popup =
        !popup_eval.popups.empty() || ax_has_panel;
    policy_in.in_menu_tracking = in_menu_tracking;
    policy_in.target_window_minimized = window_minimized;
    const auto decision = EvaluateMacActivateWindowPolicy(policy_in);

    // When the target app is already frontmost and has an active menu, Sheet,
    // Popover, Alert, or XPC Open/Save panel, never issue kAXRaiseAction on
    // the main window (which would dismiss the menu or cover the panel).
    if (!decision.call_activate_app && !decision.perform_ax_raise) {
      return true;
    }

    NSRunningApplication* app =
        [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    bool activated = false;
    if (app && decision.call_activate_app) {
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
        if (decision.perform_ax_raise) {
          AXUIElementSetAttributeValue(ax_win, kAXMainAttribute,
                                       kCFBooleanTrue);
          if (AXUIElementPerformAction(ax_win, kAXRaiseAction) ==
              kAXErrorSuccess) {
            activated = true;
          }
        }
      }
    }
    return activated;
  }
}

bool GetCurrentMacRemoteAppFrameBounds(int* left, int* top, int* width,
                                       int* height, bool* has_popup) {
  const auto& b = g_current_mac_remote_app_frame_bounds;
  if (!b.valid || b.width <= 0 || b.height <= 0) return false;
  if (left) *left = b.left;
  if (top) *top = b.top;
  if (width) *width = b.width;
  if (height) *height = b.height;
  if (has_popup) *has_popup = b.has_popup;
  return true;
}

bool RestoreMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint) {
  @autoreleasepool {
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    if (!cg.exists || cg.pid == 0) {
      ForgetPreMaximizeFrame(window_id);
      return false;
    }

    bool restored_geometry = false;
    if (AXIsProcessTrusted()) {
      ScopedCFRef win(CopyMatchingAxWindow(static_cast<pid_t>(cg.pid), cg.title,
                                           cg.bounds, true));
      if (win) {
        auto ax_win = static_cast<AXUIElementRef>(win.ref);
        bool minimized = false;
        if (CopyAxBoolAttr(ax_win, kAXMinimizedAttribute, &minimized) &&
            minimized) {
          AXUIElementSetAttributeValue(ax_win, kAXMinimizedAttribute,
                                       kCFBooleanFalse);
        }

        CGRect restore_frame = CGRectZero;
        const bool had_cached = LookupPreMaximizeFrame(window_id, &restore_frame);
        if (!had_cached) {
          CGRect current_frame = cg.bounds;
          (void)CopyAxWindowFrame(ax_win, &current_frame);
          if (IsMacWindowMaximized(current_frame, false)) {
            const CGDirectDisplayID display_id =
                FindMacDisplayForRect(current_frame);
            CGRect visible = CGRectZero;
            if (!GetMacDisplayVisibleFrameQuartz(display_id, &visible)) {
              visible = CGDisplayBounds(display_id);
            }
            if (visible.size.width >= 400.0 && visible.size.height >= 300.0) {
              const double w = std::floor(visible.size.width * 0.75);
              const double h = std::floor(visible.size.height * 0.75);
              restore_frame = CGRectMake(
                  std::floor(visible.origin.x + (visible.size.width - w) * 0.5),
                  std::floor(visible.origin.y + (visible.size.height - h) * 0.5),
                  w, h);
            }
          }
        }

        if (restore_frame.size.width >= 2.0 &&
            restore_frame.size.height >= 2.0) {
          CGPoint origin = restore_frame.origin;
          CGSize size = restore_frame.size;
          ScopedCFRef pos_val(AXValueCreate(kAXValueTypeCGPoint, &origin));
          ScopedCFRef size_val(AXValueCreate(kAXValueTypeCGSize, &size));
          if (pos_val && size_val) {
            const AXError pos_err1 = AXUIElementSetAttributeValue(
                ax_win, kAXPositionAttribute, pos_val.ref);
            const AXError size_err = AXUIElementSetAttributeValue(
                ax_win, kAXSizeAttribute, size_val.ref);
            // Re-apply origin after size in case macOS clamped the initial move
            // while the window was still maximized.
            const AXError pos_err2 = AXUIElementSetAttributeValue(
                ax_win, kAXPositionAttribute, pos_val.ref);
            restored_geometry = (size_err == kAXErrorSuccess ||
                                 pos_err1 == kAXErrorSuccess ||
                                 pos_err2 == kAXErrorSuccess);
            if (restored_geometry && had_cached) {
              ForgetPreMaximizeFrame(window_id);
            }
          }
        }
      }
    }

    const bool activated =
        ActivateMacRemoteAppWindow(window_id, cg.pid != 0 ? cg.pid : pid_hint);
    return restored_geometry || activated;
  }
}

bool MaximizeMacRemoteAppWindow(uint64_t window_id, uint32_t pid_hint) {
  @autoreleasepool {
    (void)pid_hint;
    if (!AXIsProcessTrusted()) return false;
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    if (!cg.exists || cg.pid == 0) return false;
    const pid_t pid = static_cast<pid_t>(cg.pid);

    const CGDirectDisplayID display_id = FindMacDisplayForRect(cg.bounds);
    CGRect target_frame = CGRectZero;
    if (!GetMacDisplayVisibleFrameQuartz(display_id, &target_frame)) {
      target_frame = CGDisplayBounds(display_id);
    }
    if (target_frame.size.width < 2.0 || target_frame.size.height < 2.0) {
      return false;
    }

    ScopedCFRef win(CopyMatchingAxWindow(pid, cg.title, cg.bounds, true));
    if (!win) return false;
    auto ax_win = static_cast<AXUIElementRef>(win.ref);
    bool minimized = false;
    if (CopyAxBoolAttr(ax_win, kAXMinimizedAttribute, &minimized) && minimized) {
      AXUIElementSetAttributeValue(ax_win, kAXMinimizedAttribute,
                                   kCFBooleanFalse);
    }

    CGRect current_frame = cg.bounds;
    (void)CopyAxWindowFrame(ax_win, &current_frame);
    if (!IsMacWindowMaximized(current_frame, false) &&
        current_frame.size.width >= 2.0 && current_frame.size.height >= 2.0) {
      RememberPreMaximizeFrame(window_id, current_frame);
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
    (void)pid_hint;
    if (!AXIsProcessTrusted()) return false;
    const auto cg = QueryMacCgWindowSnapshot(window_id);
    if (!cg.exists || cg.pid == 0) return false;
    const pid_t pid = static_cast<pid_t>(cg.pid);

    ScopedCFRef win(CopyMatchingAxWindow(pid, cg.title, cg.bounds, true));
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
    const bool closed =
        AXUIElementPerformAction(static_cast<AXUIElementRef>(close_raw),
                                 kAXPressAction) == kAXErrorSuccess;
    if (closed) ForgetPreMaximizeFrame(window_id);
    return closed;
  }
}

}  // namespace crossdesk
