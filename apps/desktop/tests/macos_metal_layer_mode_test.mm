/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#import <AppKit/AppKit.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>

#include <cmath>
#include <iostream>
#include <limits>

#include "platform/macos/gui/metal_layer_policy.h"

@interface CrossDeskStrictMetalLayer : CAMetalLayer
@property(nonatomic, assign) BOOL drawablesVended;
@property(nonatomic, assign) NSUInteger setMaxDrawableCountCalls;
@end

@implementation CrossDeskStrictMetalLayer

- (id<CAMetalDrawable>)nextDrawable {
  id<CAMetalDrawable> drawable = [super nextDrawable];
  if (drawable != nil) {
    self.drawablesVended = YES;
  }
  return drawable;
}

- (void)setMaximumDrawableCount:(NSUInteger)count {
  self.setMaxDrawableCountCalls += 1;
  if (self.drawablesVended) {
    [NSException raise:NSInvalidArgumentException
                format:@"maximumDrawableCount (%lu) cannot be modified after "
                       @"drawables have been vended",
                       static_cast<unsigned long>(count)];
  }
  [super setMaximumDrawableCount:count];
}

@end

namespace {

int g_failures = 0;

void Expect(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++g_failures;
  }
}

#define EXPECT_TRUE(x) Expect(static_cast<bool>(x), #x, __LINE__)
#define EXPECT_FALSE(x) Expect(!static_cast<bool>(x), "!(" #x ")", __LINE__)
#define EXPECT_EQ(a, b) Expect((a) == (b), #a " == " #b, __LINE__)
#define EXPECT_NEAR(a, b, eps) \
  Expect(std::abs(static_cast<double>(a) - static_cast<double>(b)) <= (eps), \
         #a " ~= " #b, __LINE__)

using namespace crossdesk;

void TestPolicyHelpers() {
  EXPECT_EQ(kMetalLayerMaximumDrawableCount, 3u);
  EXPECT_NEAR(SanitizeMetalContentsScale(1.0), 1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(2.0), 2.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(3.0), 3.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(0.0), 1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(-2.0), 1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(std::numeric_limits<double>::quiet_NaN()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(-std::numeric_limits<double>::infinity()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(std::numeric_limits<double>::infinity()),
              1.0, 1e-9);
  EXPECT_NEAR(SanitizeMetalContentsScale(99.0), kMetalLayerMaxContentsScale, 1e-9);

  const CGSize valid_sz = SanitizeMetalDrawableSize(1920.4, 1080.6);
  EXPECT_NEAR(valid_sz.width, 1920.0, 1e-9);
  EXPECT_NEAR(valid_sz.height, 1081.0, 1e-9);
  const CGSize bad_sz = SanitizeMetalDrawableSize(
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity());
  EXPECT_NEAR(bad_sz.width, 1.0, 1e-9);
  EXPECT_NEAR(bad_sz.height, 1.0, 1e-9);
  const CGSize clamped_sz = SanitizeMetalDrawableSize(99999.0, -5.0);
  EXPECT_NEAR(clamped_sz.width, kMetalLayerMaxDrawableDimension, 1e-9);
  EXPECT_NEAR(clamped_sz.height, 1.0, 1e-9);
}

void TestRealQuartzCoreMetalLayerAfterNextDrawable() {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGColorSpaceRef edr =
        CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearITUR_2020);
    EXPECT_TRUE(srgb != nullptr);

    CAMetalLayer* layer = [CAMetalLayer layer];
    EXPECT_TRUE(layer != nil);

    bool threw_exception = false;
    bool real_drawable_vended = false;
    bool second_drawable_vended = false;
    bool hdr_drawable_vended = false;

    @try {
      ConfigureInitialMetalLayer(layer, device, 2.0, srgb);
      layer.bounds = CGRectMake(0.0, 0.0, 160.0, 90.0);
      layer.drawableSize = SanitizeMetalDrawableSize(320.0, 180.0);

      EXPECT_EQ(layer.maximumDrawableCount,
                static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_TRUE(layer.opaque == YES);
      EXPECT_TRUE(layer.framebufferOnly == YES);
      EXPECT_EQ(layer.pixelFormat, MTLPixelFormatBGRA8Unorm);
      EXPECT_NEAR(layer.contentsScale, 2.0, 1e-4);

      if (device != nil) {
        @autoreleasepool {
          id<CAMetalDrawable> drawable = [layer nextDrawable];
          if (drawable != nil) {
            real_drawable_vended = true;
            EXPECT_TRUE(drawable.texture != nil);
            EXPECT_EQ(drawable.texture.width, static_cast<NSUInteger>(320));
            EXPECT_EQ(drawable.texture.height, static_cast<NSUInteger>(180));
          }
        }
      }

      // 1. Toggle fullscreen DirectScanout true <-> false across standard
      //    Retina/non-Retina scales after -nextDrawable. Both windowed and
      //    DirectScanout keep displaySyncEnabled == NO and never mutate
      //    maximumDrawableCount.
      // Same scale + already displaySyncEnabled == NO -> idempotent no-op.
      EXPECT_FALSE(ApplyMetalLayerModeOnRenderQueue(layer, true, 2.0));
      EXPECT_EQ(layer.maximumDrawableCount,
                static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_TRUE(layer.opaque == YES);
      EXPECT_TRUE(layer.framebufferOnly == YES);
      EXPECT_NEAR(layer.contentsScale, 2.0, 1e-4);

      // Idempotent call must skip redundant CATransaction.
      EXPECT_FALSE(ApplyMetalLayerModeOnRenderQueue(layer, true, 2.0));

      EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(layer, false, 1.0));
      EXPECT_EQ(layer.maximumDrawableCount,
                static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_NEAR(layer.contentsScale, 1.0, 1e-4);

      EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(layer, true, 3.0));
      EXPECT_EQ(layer.maximumDrawableCount,
                static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_NEAR(layer.contentsScale, 3.0, 1e-4);

      EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(layer, false, 2.0));
      EXPECT_EQ(layer.maximumDrawableCount,
                static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_NEAR(layer.contentsScale, 2.0, 1e-4);

      // 10+ rapid windowed <-> DirectScanout mode toggles with zero crash.
      for (int toggle = 0; toggle < 12; ++toggle) {
        const bool direct = (toggle % 2) == 0;
        const double scale = (toggle % 3 == 0) ? 1.0 : ((toggle % 3 == 1) ? 2.0 : 3.0);
        EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(layer, direct, scale));
        EXPECT_EQ(layer.maximumDrawableCount,
                  static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));
        EXPECT_TRUE(layer.displaySyncEnabled == NO);
        EXPECT_NEAR(layer.contentsScale, scale, 1e-4);
      }

      // 2. Guard against invalid contents_scale inputs (0, negative, NaN, Inf).
      EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(layer, true, 0.0));
      EXPECT_EQ(layer.maximumDrawableCount,
                static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_NEAR(layer.contentsScale, 1.0, 1e-4);

      EXPECT_FALSE(ApplyMetalLayerModeOnRenderQueue(
          layer, false, std::numeric_limits<double>::quiet_NaN()));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_NEAR(layer.contentsScale, 1.0, 1e-4);

      EXPECT_FALSE(ApplyMetalLayerModeOnRenderQueue(
          layer, true, std::numeric_limits<double>::infinity()));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_NEAR(layer.contentsScale, 1.0, 1e-4);

      EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(layer, true, 99.0));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_NEAR(layer.contentsScale, kMetalLayerMaxContentsScale, 1e-4);

      EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(layer, true, -3.5));
      EXPECT_TRUE(layer.displaySyncEnabled == NO);
      EXPECT_NEAR(layer.contentsScale, 1.0, 1e-4);

      // 3a. Resize drawableSize while still in SDR (BGRA8Unorm,
      //     presentsWithTransaction=NO) and verify the layer still vends a
      //     healthy resized drawable after all DirectScanout/scale toggles.
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.drawableSize = SanitizeMetalDrawableSize(640.0, 360.0);
      [CATransaction commit];

      if (real_drawable_vended) {
        @autoreleasepool {
          id<CAMetalDrawable> drawable2 = [layer nextDrawable];
          if (drawable2 != nil) {
            second_drawable_vended = true;
            EXPECT_TRUE(drawable2.texture != nil);
            EXPECT_EQ(drawable2.texture.pixelFormat, MTLPixelFormatBGRA8Unorm);
            EXPECT_EQ(drawable2.texture.width, static_cast<NSUInteger>(640));
            EXPECT_EQ(drawable2.texture.height, static_cast<NSUInteger>(360));
          }
        }
        EXPECT_TRUE(second_drawable_vended);
      }

      // 3b. Exercise HDR/EDR + presentsWithTransaction=YES transitions on the
      //     same layer without raising NSException or mutating
      //     maximumDrawableCount. Paravirtual CI VMs lack physical EDR displays
      //     and may return nil for offscreen RGBA16Float/transaction drawables,
      //     so only verify texture properties when a drawable is returned.
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.pixelFormat = MTLPixelFormatRGBA16Float;
      if (@available(macOS 10.11, *)) {
        layer.wantsExtendedDynamicRangeContent = YES;
      }
      if (edr != nullptr) {
        layer.colorspace = edr;
      }
      layer.presentsWithTransaction = YES;
      [CATransaction commit];
      EXPECT_EQ(layer.maximumDrawableCount,
                static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));

      if (real_drawable_vended) {
        @autoreleasepool {
          id<CAMetalDrawable> hdr_drawable = [layer nextDrawable];
          if (hdr_drawable != nil) {
            hdr_drawable_vended = true;
            EXPECT_TRUE(hdr_drawable.texture != nil);
            EXPECT_EQ(hdr_drawable.texture.pixelFormat,
                      MTLPixelFormatRGBA16Float);
            EXPECT_EQ(hdr_drawable.texture.width, static_cast<NSUInteger>(640));
            EXPECT_EQ(hdr_drawable.texture.height, static_cast<NSUInteger>(360));
          }
        }
      }

      // 4. Simulate Detach reset after drawables were vended: must restore SDR,
      //    VSync, presentsWithTransaction=NO, sRGB colorspace, and never mutate
      //    maximumDrawableCount.
      EXPECT_TRUE(ResetMetalLayerForDetach(layer, srgb));
      EXPECT_EQ(layer.maximumDrawableCount,
                static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));
      EXPECT_EQ(layer.pixelFormat, MTLPixelFormatBGRA8Unorm);
      EXPECT_TRUE(layer.displaySyncEnabled == YES);
      EXPECT_TRUE(layer.presentsWithTransaction == NO);
      if (@available(macOS 10.11, *)) {
        EXPECT_TRUE(layer.wantsExtendedDynamicRangeContent == NO);
      }
      EXPECT_TRUE(layer.colorspace != nullptr &&
                  CFEqual(layer.colorspace, srgb));

      // Second detach reset must be a no-op.
      EXPECT_FALSE(ResetMetalLayerForDetach(layer, srgb));

      // Nil-safety checks.
      ConfigureInitialMetalLayer(nil, device, 2.0, srgb);
      EXPECT_FALSE(ApplyMetalLayerModeOnRenderQueue(nil, true, 2.0));
      EXPECT_FALSE(ResetMetalLayerForDetach(nil, srgb));
    } @catch (NSException* exception) {
      threw_exception = true;
      std::cerr << "FAIL: unexpected NSException on real CAMetalLayer: "
                << (exception.name ? exception.name.UTF8String : "unknown")
                << " - "
                << (exception.reason ? exception.reason.UTF8String : "no reason")
                << '\n';
    }

    EXPECT_FALSE(threw_exception);
    std::cout << "INFO: metal_device="
              << (device != nil && device.name != nil ? device.name.UTF8String
                                                      : "none")
              << " real_drawable_vended=" << (real_drawable_vended ? 1 : 0)
              << " second_drawable_vended=" << (second_drawable_vended ? 1 : 0)
              << " hdr_drawable_vended=" << (hdr_drawable_vended ? 1 : 0)
              << '\n';

    if (edr != nullptr) CFRelease(edr);
    if (srgb != nullptr) CFRelease(srgb);
  }
}

void TestStrictPostDrawableImmutabilityContract() {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CrossDeskStrictMetalLayer* strict_layer = [CrossDeskStrictMetalLayer layer];
    EXPECT_TRUE(strict_layer != nil);

    ConfigureInitialMetalLayer(strict_layer, device, 2.0, srgb);
    strict_layer.bounds = CGRectMake(0.0, 0.0, 160.0, 90.0);
    strict_layer.drawableSize = SanitizeMetalDrawableSize(320.0, 180.0);

    const NSUInteger calls_after_init = strict_layer.setMaxDrawableCountCalls;
    EXPECT_TRUE(calls_after_init >= static_cast<NSUInteger>(1));
    EXPECT_EQ(strict_layer.maximumDrawableCount,
              static_cast<NSUInteger>(kMetalLayerMaximumDrawableCount));

    if (device != nil) {
      @autoreleasepool {
        (void)[strict_layer nextDrawable];
      }
    }
    // Enforce post-drawable immutability unconditionally even in headless VMs
    // without a GPU so any runtime call to -setMaximumDrawableCount: (even with
    // the same value 3) immediately fails the test.
    strict_layer.drawablesVended = YES;

    bool production_threw = false;
    @try {
      EXPECT_TRUE(strict_layer.displaySyncEnabled == NO);
      EXPECT_FALSE(ApplyMetalLayerModeOnRenderQueue(strict_layer, true, 2.0));
      for (int toggle = 0; toggle < 12; ++toggle) {
        const bool direct = (toggle % 2) == 0;
        const double scale = (toggle % 2 == 0) ? 1.0 : 3.0;
        EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(strict_layer, direct, scale));
        EXPECT_TRUE(strict_layer.displaySyncEnabled == NO);
      }
      EXPECT_TRUE(ApplyMetalLayerModeOnRenderQueue(
          strict_layer, false, std::numeric_limits<double>::quiet_NaN()));
      EXPECT_FALSE(ApplyMetalLayerModeOnRenderQueue(strict_layer, true, 0.0));
      EXPECT_TRUE(ResetMetalLayerForDetach(strict_layer, srgb));
    } @catch (NSException* exception) {
      production_threw = true;
      std::cerr << "FAIL: production helper mutated maximumDrawableCount after "
                   "drawables were vended: "
                << (exception.reason ? exception.reason.UTF8String : "unknown")
                << '\n';
    }
    EXPECT_FALSE(production_threw);
    EXPECT_EQ(strict_layer.setMaxDrawableCountCalls, calls_after_init);

    // Confirm the strict harness itself rejects both 3->2 and 3->3 writes after
    // drawables have been vended.
    bool caught_change_to_2 = false;
    @try {
      strict_layer.maximumDrawableCount = 2;
    } @catch (NSException*) {
      caught_change_to_2 = true;
    }
    EXPECT_TRUE(caught_change_to_2);

    bool caught_same_value_3 = false;
    @try {
      strict_layer.maximumDrawableCount = 3;
    } @catch (NSException*) {
      caught_same_value_3 = true;
    }
    EXPECT_TRUE(caught_same_value_3);

    if (srgb != nullptr) CFRelease(srgb);
  }
}

}  // namespace

int main() {
  TestPolicyHelpers();
  TestRealQuartzCoreMetalLayerAfterNextDrawable();
  TestStrictPostDrawableImmutabilityContract();
  if (g_failures != 0) {
    std::cerr << "macos_metal_layer_mode_test FAILED (" << g_failures
              << " failures)\n";
    return 1;
  }
  std::cout << "PASS: macos_metal_layer_mode_test\n";
  return 0;
}
