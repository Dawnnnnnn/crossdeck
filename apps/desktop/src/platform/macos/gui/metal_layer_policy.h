/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef CROSSDESK_MACOS_METAL_LAYER_POLICY_H_
#define CROSSDESK_MACOS_METAL_LAYER_POLICY_H_

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace crossdesk {

// Apple QuartzCore forbids modifying CAMetalLayer.maximumDrawableCount after
// the layer has vended a drawable via -nextDrawable or CAMetalDisplayLink
// (raising NSInvalidArgumentException -> SIGABRT). Fix the pool size once at
// layer creation before any drawable is ever requested, and never mutate it
// during DirectScanout transitions or detach.
//
// Using 3 drawables keeps windowed presentation free of WindowServer compositor
// stalls and aligns with CAMetalDisplayLink (preferredFrameLatency = 1.0),
// while application-level single-in-flight pacing (kInFlight + kMaxPendingFrames
// = 1) bounds presentation queuing latency to at most one in-flight GPU frame
// in both windowed and fullscreen DirectScanout modes.
inline constexpr uint32_t kMetalLayerMaximumDrawableCount = 3u;
inline constexpr double kMetalLayerMinContentsScale = 1.0;
inline constexpr double kMetalLayerMaxContentsScale = 8.0;
inline constexpr double kMetalLayerMinDrawableDimension = 1.0;
inline constexpr double kMetalLayerMaxDrawableDimension = 16384.0;

inline double SanitizeMetalContentsScale(double contents_scale) {
  if (!std::isfinite(contents_scale) ||
      contents_scale < kMetalLayerMinContentsScale) {
    return kMetalLayerMinContentsScale;
  }
  return (std::min)(contents_scale, kMetalLayerMaxContentsScale);
}

inline double SanitizeMetalDrawableDimension(double pixels) {
  if (!std::isfinite(pixels) || pixels < kMetalLayerMinDrawableDimension) {
    return kMetalLayerMinDrawableDimension;
  }
  return std::clamp(std::round(pixels), kMetalLayerMinDrawableDimension,
                    kMetalLayerMaxDrawableDimension);
}

inline bool MetalContentsScaleNeedsUpdate(double current_scale,
                                          double desired_scale) {
  if (!std::isfinite(current_scale) || !std::isfinite(desired_scale)) {
    return true;
  }
  return std::abs(current_scale - desired_scale) > 1e-4;
}

struct MetalLayerRuntimeMode {
  bool opaque = true;
  bool framebuffer_only = true;
  // WindowServer always composites windowed CAMetalLayer tear-free on VSync;
  // keeping displaySyncEnabled=NO in both windowed and DirectScanout modes
  // removes only the client-side multi-frame VSync presentation queue.
  bool display_sync_enabled = false;
  double contents_scale = kMetalLayerMinContentsScale;
  // Runtime mode transitions must never touch maximumDrawableCount.
  bool mutate_maximum_drawable_count = false;
};

inline MetalLayerRuntimeMode ComputeMetalLayerRuntimeMode(
    bool direct_scanout, double contents_scale) {
  (void)direct_scanout;
  MetalLayerRuntimeMode mode{};
  mode.opaque = true;
  mode.framebuffer_only = true;
  mode.display_sync_enabled = false;
  mode.contents_scale = SanitizeMetalContentsScale(contents_scale);
  mode.mutate_maximum_drawable_count = false;
  return mode;
}

struct MetalLayerDetachResetPlan {
  bool reset_to_bgra8_sdr = true;
  bool display_sync_enabled = true;
  bool presents_with_transaction = false;
  bool wants_extended_dynamic_range = false;
  bool restore_srgb_colorspace = true;
  // Detach must never touch maximumDrawableCount after drawables may have been
  // vended.
  bool mutate_maximum_drawable_count = false;
};

inline MetalLayerDetachResetPlan ComputeMetalLayerDetachResetPlan() {
  return MetalLayerDetachResetPlan{};
}

}  // namespace crossdesk

#if defined(__OBJC__) && defined(__APPLE__)
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CALayer.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>

namespace crossdesk {

// Initializes a freshly created CAMetalLayer BEFORE it is bound to
// CAMetalDisplayLink or has ever vended a drawable via -nextDrawable.
// This is the single site permitted to write layer.maximumDrawableCount.
inline void ConfigureInitialMetalLayer(
    CAMetalLayer* layer, id<MTLDevice> device, double initial_contents_scale,
    CGColorSpaceRef srgb_colorspace = nullptr) {
  if (layer == nil) return;
  const CGFloat scale = static_cast<CGFloat>(
      SanitizeMetalContentsScale(initial_contents_scale));
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (device != nil) {
    layer.device = device;
  }
  layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
  layer.framebufferOnly = YES;
  layer.opaque = YES;
  layer.maximumDrawableCount =
      static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount);
  layer.displaySyncEnabled = NO;
  layer.allowsNextDrawableTimeout = YES;
  layer.presentsWithTransaction = NO;
  layer.contentsGravity = kCAGravityResize;
  layer.contentsScale = scale;
  if (srgb_colorspace != nullptr) {
    layer.colorspace = srgb_colorspace;
  }
  [CATransaction commit];
}

// Applies runtime-mutable CAMetalLayer presentation properties strictly on
// render_queue. Returns true when a CATransaction updated at least one property.
// Never mutates layer.maximumDrawableCount.
inline bool ApplyMetalLayerModeOnRenderQueue(CAMetalLayer* layer,
                                             bool direct_scanout,
                                             double contents_scale) {
  if (layer == nil) return false;
  const MetalLayerRuntimeMode desired =
      ComputeMetalLayerRuntimeMode(direct_scanout, contents_scale);
  const bool update_opaque = ((layer.opaque != NO) != desired.opaque);
  const bool update_fb_only =
      ((layer.framebufferOnly != NO) != desired.framebuffer_only);
  const bool update_sync =
      ((layer.displaySyncEnabled != NO) != desired.display_sync_enabled);
  const bool update_scale = MetalContentsScaleNeedsUpdate(
      static_cast<double>(layer.contentsScale), desired.contents_scale);
  if (!update_opaque && !update_fb_only && !update_sync && !update_scale) {
    return false;
  }

  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (update_opaque) {
    layer.opaque = desired.opaque ? YES : NO;
  }
  if (update_fb_only) {
    layer.framebufferOnly = desired.framebuffer_only ? YES : NO;
  }
  if (update_sync) {
    layer.displaySyncEnabled = desired.display_sync_enabled ? YES : NO;
  }
  if (update_scale) {
    layer.contentsScale = static_cast<CGFloat>(desired.contents_scale);
  }
  [CATransaction commit];
  return true;
}

// Restores safe runtime-mutable CAMetalLayer defaults on detach (strictly
// after CAMetalDisplayLink is stopped and render_queue is drained).
// Returns true when a CATransaction updated at least one property.
// Never mutates layer.maximumDrawableCount.
inline bool ResetMetalLayerForDetach(CAMetalLayer* layer,
                                     CGColorSpaceRef srgb_colorspace) {
  if (layer == nil) return false;
  const MetalLayerDetachResetPlan plan = ComputeMetalLayerDetachResetPlan();
  const MTLPixelFormat desired_fmt = MTLPixelFormatBGRA8Unorm;
  const bool update_fmt =
      plan.reset_to_bgra8_sdr && (layer.pixelFormat != desired_fmt);
  const bool update_sync =
      ((layer.displaySyncEnabled != NO) != plan.display_sync_enabled);
  const bool update_tx = ((layer.presentsWithTransaction != NO) !=
                          plan.presents_with_transaction);
  bool update_edr = false;
  if (@available(macOS 10.11, *)) {
    update_edr = ((layer.wantsExtendedDynamicRangeContent != NO) !=
                  plan.wants_extended_dynamic_range);
  }
  const bool update_cs =
      plan.restore_srgb_colorspace && (srgb_colorspace != nullptr) &&
      (layer.colorspace == nullptr ||
       !CFEqual(layer.colorspace, srgb_colorspace));
  if (!update_fmt && !update_sync && !update_tx && !update_edr && !update_cs) {
    return false;
  }

  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (update_fmt) {
    layer.pixelFormat = desired_fmt;
  }
  if (update_sync) {
    layer.displaySyncEnabled = plan.display_sync_enabled ? YES : NO;
  }
  if (update_tx) {
    layer.presentsWithTransaction = plan.presents_with_transaction ? YES : NO;
  }
  if (update_edr) {
    if (@available(macOS 10.11, *)) {
      layer.wantsExtendedDynamicRangeContent =
          plan.wants_extended_dynamic_range ? YES : NO;
    }
  }
  if (update_cs) {
    layer.colorspace = srgb_colorspace;
  }
  [CATransaction commit];
  return true;
}

inline CGSize SanitizeMetalDrawableSize(double raster_width,
                                        double raster_height) {
  return CGSizeMake(
      static_cast<CGFloat>(SanitizeMetalDrawableDimension(raster_width)),
      static_cast<CGFloat>(SanitizeMetalDrawableDimension(raster_height)));
}

}  // namespace crossdesk
#endif  // defined(__OBJC__) && defined(__APPLE__)

#endif  // CROSSDESK_MACOS_METAL_LAYER_POLICY_H_
