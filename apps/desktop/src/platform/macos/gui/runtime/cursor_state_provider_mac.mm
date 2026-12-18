#include "runtime/cursor_state_provider.h"

#include <remote_action.h>

#if defined(__APPLE__)

#import <AppKit/AppKit.h>
#import <CoreGraphics/CGRemoteOperation.h>

#include <cmath>
#include <cstdint>
#include <vector>

#include "runtime/cursor_position.h"
#include "../../privacy/privacy_cursor_mac.h"

namespace crossdesk {
namespace {

// Quartz reports the arrow cursor's event hotspot. The visible apex in the
// current macOS system artwork is about 1.6 logical points above that hotspot
// (NSCursor.arrowCursor has a (5, 5) hotspot). Send this as presentation-only
// metadata so controllers can align their glyph without changing input.
constexpr double kDefaultArrowVisualTipYOffset = -1.6;

struct CursorFingerprint {
  uint64_t pixel_hash = 0;
  size_t width = 0;
  size_t height = 0;
  size_t bytes_per_row = 0;
  CFIndex pixel_bytes = 0;
  NSPoint hot_spot = NSZeroPoint;
};

struct KnownCursor {
  CursorFingerprint fingerprint;
  RemoteCursorShape shape = RemoteCursorShape::default_cursor;
};

uint64_t HashCursorBytes(const uint8_t* bytes, size_t length) {
  constexpr uint64_t kFnvOffsetBasis = 1469598103934665603ULL;
  constexpr uint64_t kFnvPrime = 1099511628211ULL;
  uint64_t hash = kFnvOffsetBasis;
  for (size_t index = 0; index < length; ++index) {
    hash ^= bytes[index];
    hash *= kFnvPrime;
  }
  return hash;
}

bool FingerprintImage(NSCursor* cursor, CGImageRef image,
                      CGDataProviderRef provider,
                      CursorFingerprint* fingerprint) {
  if (!cursor || !image || !provider || !fingerprint) return false;

  const size_t width = CGImageGetWidth(image);
  const size_t height = CGImageGetHeight(image);
  const size_t bytes_per_row = CGImageGetBytesPerRow(image);
  const size_t expected_bytes = bytes_per_row * height;

  // Prefer zero-copy direct hashing when an NSBitmapImageRep directly backs
  // |image|, avoiding a per-sample CFData allocation and pixel memcpy.
  if (expected_bytes > 0) {
    for (NSImageRep* rep in cursor.image.representations) {
      if (![rep isKindOfClass:[NSBitmapImageRep class]]) continue;
      auto* bitmap_rep = static_cast<NSBitmapImageRep*>(rep);
      if (!bitmap_rep.isPlanar && bitmap_rep.CGImage == image &&
          bitmap_rep.bitmapData != nullptr &&
          static_cast<size_t>(bitmap_rep.pixelsWide) == width &&
          static_cast<size_t>(bitmap_rep.pixelsHigh) == height &&
          static_cast<size_t>(bitmap_rep.bytesPerRow) == bytes_per_row) {
        fingerprint->pixel_hash =
            HashCursorBytes(bitmap_rep.bitmapData, expected_bytes);
        fingerprint->width = width;
        fingerprint->height = height;
        fingerprint->bytes_per_row = bytes_per_row;
        fingerprint->pixel_bytes = static_cast<CFIndex>(expected_bytes);
        fingerprint->hot_spot = cursor.hotSpot;
        return true;
      }
    }
  }

  CFDataRef data = CGDataProviderCopyData(provider);
  if (!data) return false;

  // NSCursor.currentSystemCursor can return a fresh NSCursor/NSImage wrapper on
  // each query. Hash the decoded CGImage pixels so it can still be matched to
  // AppKit's semantic cursor instances without encoding a large TIFF every
  // frame.
  const UInt8* bytes = CFDataGetBytePtr(data);
  const CFIndex length = CFDataGetLength(data);
  fingerprint->pixel_hash =
      HashCursorBytes(bytes, length > 0 ? static_cast<size_t>(length) : 0U);
  fingerprint->width = width;
  fingerprint->height = height;
  fingerprint->bytes_per_row = bytes_per_row;
  fingerprint->pixel_bytes = length;
  fingerprint->hot_spot = cursor.hotSpot;
  CFRelease(data);
  return true;
}

bool FingerprintCursor(NSCursor* cursor, CursorFingerprint* fingerprint) {
  if (!cursor || !fingerprint || !cursor.image) return false;

  NSRect proposed_rect = {NSZeroPoint, cursor.image.size};
  CGImageRef image =
      [cursor.image CGImageForProposedRect:&proposed_rect
                                   context:nil
                                     hints:nil];
  if (!image) return false;

  CGDataProviderRef provider = CGImageGetDataProvider(image);
  if (!provider) return false;

  return FingerprintImage(cursor, image, provider, fingerprint);
}

double MacCursorBackingScale(const std::vector<DisplayInfo>& displays, int index) {
  if (index < 0 || index >= int(displays.size())) return 0;
  const auto id = reinterpret_cast<uintptr_t>(displays[index].handle);
  if (id == 0) return 0;
  for (NSScreen* screen in NSScreen.screens) {
    NSNumber* number = screen.deviceDescription[@"NSScreenNumber"];
    if (number.unsignedIntValue == id) return screen.backingScaleFactor;
  }
  return 0;
}

std::shared_ptr<const CapturedCursorImage> ReadMacCursorImage(NSCursor* cursor, double scale) {
  NSImage* source = cursor.image;
  const NSSize size = source.size;
  if (size.width <= 0 || size.height <= 0) return {};
  NSRect rect = {NSZeroPoint, size};
  CGImageRef image = [source CGImageForProposedRect:&rect context:nil hints:nil];
  if (!image) return {};
  if (scale <= 0) scale = CGImageGetWidth(image) / size.width;
  const double pixel_width = size.width * scale;
  const double pixel_height = size.height * scale;
  if (!(pixel_width >= 1 && pixel_height >= 1 && pixel_width <= kMaxCursorImageEdge &&
        pixel_height <= kMaxCursorImageEdge))
    return {};
  const size_t width = std::lround(pixel_width);
  const size_t height = std::lround(pixel_height);
  auto distance = [&](CGImageRef candidate) {
    return std::abs(double(CGImageGetWidth(candidate)) - pixel_width) +
           std::abs(double(CGImageGetHeight(candidate)) - pixel_height);
  };
  for (NSImageRep* rep in source.representations) {
    if (![rep isKindOfClass:[NSBitmapImageRep class]]) continue;
    CGImageRef candidate = ((NSBitmapImageRep*)rep).CGImage;
    if (candidate && distance(candidate) < distance(image)) image = candidate;
  }

  auto bitmap = std::make_shared<CapturedCursorImage>();
  bitmap->width = width;
  bitmap->height = height;
  bitmap->scale_factor = width / size.width;
  // AppKit cursor hotspots use the top-left of the image, in points.
  bitmap->hotspot_x = std::clamp<int>(std::lround(cursor.hotSpot.x * width / size.width), 0, width);
  bitmap->hotspot_y = std::clamp<int>(std::lround(cursor.hotSpot.y * height / size.height), 0, height);
  bitmap->rgba.resize(width * height * 4);
  CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  if (!color) return {};
  CGContextRef context = CGBitmapContextCreate(bitmap->rgba.data(), width, height, 8, width * 4,
      color, CGBitmapInfo(kCGImageAlphaPremultipliedLast) | kCGBitmapByteOrder32Big);
  CGColorSpaceRelease(color);
  if (!context) return {};
  CGContextSetBlendMode(context, kCGBlendModeCopy);
  CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
  CGContextRelease(context);
  for (size_t i = 0; i < bitmap->rgba.size(); i += 4) {
    const auto alpha = bitmap->rgba[i + 3];
    for (size_t channel = 0; channel < 3; ++channel)
      bitmap->rgba[i + channel] = StraightCursorChannel(bitmap->rgba[i + channel], alpha);
  }
  return bitmap;
}

bool SameCursor(const CursorFingerprint& left,
                const CursorFingerprint& right) {
  return left.pixel_hash == right.pixel_hash && left.width == right.width &&
         left.height == right.height &&
         left.bytes_per_row == right.bytes_per_row &&
         left.pixel_bytes == right.pixel_bytes &&
         NSEqualPoints(left.hot_spot, right.hot_spot);
}

void AddKnownCursor(std::vector<KnownCursor>* cursors, NSCursor* cursor,
                    RemoteCursorShape shape) {
  CursorFingerprint fingerprint;
  if (FingerprintCursor(cursor, &fingerprint)) {
    cursors->push_back({fingerprint, shape});
  }
}

std::vector<KnownCursor> BuildKnownCursors() {
  std::vector<KnownCursor> cursors;
  cursors.reserve(40);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  AddKnownCursor(&cursors, NSCursor.arrowCursor,
                 RemoteCursorShape::default_cursor);
  AddKnownCursor(&cursors, NSCursor.pointingHandCursor,
                 RemoteCursorShape::pointer);
  AddKnownCursor(&cursors, NSCursor.crosshairCursor,
                 RemoteCursorShape::crosshair);
  AddKnownCursor(&cursors, NSCursor.IBeamCursor, RemoteCursorShape::text);
  AddKnownCursor(&cursors, NSCursor.IBeamCursorForVerticalLayout,
                 RemoteCursorShape::text);
  AddKnownCursor(&cursors, NSCursor.operationNotAllowedCursor,
                 RemoteCursorShape::not_allowed);
  AddKnownCursor(&cursors, NSCursor.dragLinkCursor, RemoteCursorShape::alias);
  AddKnownCursor(&cursors, NSCursor.dragCopyCursor, RemoteCursorShape::copy);
  AddKnownCursor(&cursors, NSCursor.openHandCursor, RemoteCursorShape::grab);
  AddKnownCursor(&cursors, NSCursor.closedHandCursor,
                 RemoteCursorShape::grabbing);
  AddKnownCursor(&cursors, NSCursor.resizeLeftRightCursor,
                 RemoteCursorShape::ew_resize);
  AddKnownCursor(&cursors, NSCursor.resizeUpDownCursor,
                 RemoteCursorShape::ns_resize);
  AddKnownCursor(&cursors, NSCursor.resizeUpCursor,
                 RemoteCursorShape::n_resize);
  AddKnownCursor(&cursors, NSCursor.resizeRightCursor,
                 RemoteCursorShape::e_resize);
  AddKnownCursor(&cursors, NSCursor.resizeDownCursor,
                 RemoteCursorShape::s_resize);
  AddKnownCursor(&cursors, NSCursor.resizeLeftCursor,
                 RemoteCursorShape::w_resize);
#pragma clang diagnostic pop

#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15.0, *)) {
    // Window-frame resize artwork differs from the legacy divider cursors
    // above. Include every edge/corner and both one-way variants. Inward
    // arrows point toward the frame's center; outward arrows point away.
    struct FrameResizeCursorMapping {
      NSCursorFrameResizePosition position;
      RemoteCursorShape bidirectional;
      RemoteCursorShape inward;
      RemoteCursorShape outward;
    };
    constexpr FrameResizeCursorMapping mappings[] = {
        {NSCursorFrameResizePositionTop, RemoteCursorShape::ns_resize,
         RemoteCursorShape::s_resize, RemoteCursorShape::n_resize},
        {NSCursorFrameResizePositionLeft, RemoteCursorShape::ew_resize,
         RemoteCursorShape::e_resize, RemoteCursorShape::w_resize},
        {NSCursorFrameResizePositionBottom, RemoteCursorShape::ns_resize,
         RemoteCursorShape::n_resize, RemoteCursorShape::s_resize},
        {NSCursorFrameResizePositionRight, RemoteCursorShape::ew_resize,
         RemoteCursorShape::w_resize, RemoteCursorShape::e_resize},
        {NSCursorFrameResizePositionTopLeft, RemoteCursorShape::nwse_resize,
         RemoteCursorShape::se_resize, RemoteCursorShape::nw_resize},
        {NSCursorFrameResizePositionTopRight, RemoteCursorShape::nesw_resize,
         RemoteCursorShape::sw_resize, RemoteCursorShape::ne_resize},
        {NSCursorFrameResizePositionBottomLeft, RemoteCursorShape::nesw_resize,
         RemoteCursorShape::ne_resize, RemoteCursorShape::sw_resize},
        {NSCursorFrameResizePositionBottomRight, RemoteCursorShape::nwse_resize,
         RemoteCursorShape::nw_resize, RemoteCursorShape::se_resize},
    };
    for (const FrameResizeCursorMapping& mapping : mappings) {
      AddKnownCursor(
          &cursors,
          [NSCursor frameResizeCursorFromPosition:mapping.position
                                    inDirections:NSCursorFrameResizeDirectionsAll],
          mapping.bidirectional);
      AddKnownCursor(
          &cursors,
          [NSCursor frameResizeCursorFromPosition:mapping.position
                                    inDirections:NSCursorFrameResizeDirectionsInward],
          mapping.inward);
      AddKnownCursor(
          &cursors,
          [NSCursor frameResizeCursorFromPosition:mapping.position
                                    inDirections:NSCursorFrameResizeDirectionsOutward],
          mapping.outward);
    }
  }
#endif

  return cursors;
}

RemoteCursorShape ShapeFromMacCursor(const CursorFingerprint& fingerprint) {

  // Sampling begins from the UI tick, after AppKit has initialized its cursor
  // catalog. Cache those fingerprints because only the current cursor needs
  // to be decoded on subsequent frames.
  static const std::vector<KnownCursor> known_cursors = BuildKnownCursors();
  for (const KnownCursor& known : known_cursors) {
    if (SameCursor(fingerprint, known.fingerprint)) return known.shape;
  }
  return RemoteCursorShape::default_cursor;
}

}  // namespace

struct CursorStateProvider::Impl {
  CursorFingerprint shape_fingerprint;
  RemoteCursorShape shape = RemoteCursorShape::default_cursor;
  bool has_shape_fingerprint = false;

  CursorFingerprint bitmap_fingerprint;
  std::shared_ptr<const CapturedCursorImage> bitmap;
  bool has_bitmap_fingerprint = false;
  double scale = 0;

  // Retain the last seen cursor/image/provider so address identity checks stay
  // valid (addresses cannot be recycled while retained) and unchanged cursors
  // short-circuit without copying or hashing pixels on the main thread.
  NSCursor* cached_cursor = nil;
  CGImageRef cached_cg_image = nullptr;
  CGDataProviderRef cached_provider = nullptr;
  NSPoint cached_hot_spot = NSZeroPoint;
  size_t cached_width = 0;
  size_t cached_height = 0;
  size_t cached_bytes_per_row = 0;

  ~Impl() {
    if (cached_cg_image) CGImageRelease(cached_cg_image);
    if (cached_provider) CGDataProviderRelease(cached_provider);
  }

  void RememberIdentity(NSCursor* cursor, CGImageRef image,
                        CGDataProviderRef provider,
                        const CursorFingerprint& fp) {
    cached_cursor = cursor;
    if (cached_cg_image != image) {
      if (cached_cg_image) CGImageRelease(cached_cg_image);
      cached_cg_image = image ? CGImageRetain(image) : nullptr;
    }
    if (cached_provider != provider) {
      if (cached_provider) CGDataProviderRelease(cached_provider);
      cached_provider = provider ? CGDataProviderRetain(provider) : nullptr;
    }
    cached_hot_spot = fp.hot_spot;
    cached_width = fp.width;
    cached_height = fp.height;
    cached_bytes_per_row = fp.bytes_per_row;
  }
};

CursorStateProvider::CursorStateProvider() : impl_(std::make_unique<Impl>()) {}
CursorStateProvider::~CursorStateProvider() = default;

bool CursorStateProvider::Sample(const std::vector<DisplayInfo>& displays,
                                 int preferred_display, CursorState* state,
                                 std::shared_ptr<const CapturedCursorImage>* bitmap) {
  if (bitmap) bitmap->reset();
  if (!state) return false;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSCursor* cursor = NSCursor.currentSystemCursor;
  const bool privacy_hidden = IsMacPrivacyCursorHidden();
  const bool visible = CGCursorIsVisible() || privacy_hidden;
  if (!cursor && privacy_hidden) cursor = NSCursor.arrowCursor;
#pragma clang diagnostic pop

  state->seq = 0;
  state->visible = visible && cursor != nil;
  CursorFingerprint fingerprint;
  bool has_fingerprint = false;
  RemoteCursorShape resolved_shape = RemoteCursorShape::default_cursor;
  if (state->visible && cursor.image != nil) {
    const NSPoint hot_spot = cursor.hotSpot;
    if (impl_->has_shape_fingerprint && cursor == impl_->cached_cursor &&
        NSEqualPoints(hot_spot, impl_->cached_hot_spot)) {
      fingerprint = impl_->shape_fingerprint;
      resolved_shape = impl_->shape;
      has_fingerprint = true;
    } else {
      NSRect proposed_rect = {NSZeroPoint, cursor.image.size};
      CGImageRef image = [cursor.image CGImageForProposedRect:&proposed_rect
                                                      context:nil
                                                        hints:nil];
      CGDataProviderRef provider = image ? CGImageGetDataProvider(image) : nullptr;
      if (image && provider) {
        const size_t width = CGImageGetWidth(image);
        const size_t height = CGImageGetHeight(image);
        const size_t bytes_per_row = CGImageGetBytesPerRow(image);
        const bool same_backing =
            impl_->has_shape_fingerprint &&
            NSEqualPoints(hot_spot, impl_->cached_hot_spot) &&
            (image == impl_->cached_cg_image ||
             (provider == impl_->cached_provider &&
              width == impl_->cached_width && height == impl_->cached_height &&
              bytes_per_row == impl_->cached_bytes_per_row));
        if (same_backing) {
          fingerprint = impl_->shape_fingerprint;
          resolved_shape = impl_->shape;
          has_fingerprint = true;
          impl_->RememberIdentity(cursor, image, provider, fingerprint);
        } else if (FingerprintImage(cursor, image, provider, &fingerprint)) {
          has_fingerprint = true;
          if (!impl_->has_shape_fingerprint ||
              !SameCursor(fingerprint, impl_->shape_fingerprint)) {
            impl_->shape_fingerprint = fingerprint;
            impl_->shape = ShapeFromMacCursor(fingerprint);
            impl_->has_shape_fingerprint = true;
          }
          resolved_shape = impl_->shape;
          impl_->RememberIdentity(cursor, image, provider, fingerprint);
        }
      }
    }
  }
  state->shape = !state->visible ? RemoteCursorShape::none
                 : has_fingerprint ? resolved_shape
                                   : RemoteCursorShape::default_cursor;
  ResetCursorPosition(state);
  CGEventRef event = CGEventCreate(nullptr);
  if (event) {
    const CGPoint location = CGEventGetLocation(event);
    NormalizeCursorPosition(location.x, location.y, displays,
                            preferred_display, state);
    if (state->position_valid && state->visible &&
        state->shape == RemoteCursorShape::default_cursor &&
        state->display_id >= 0 &&
        state->display_id < static_cast<int>(displays.size())) {
      const double display_height =
          std::max(displays[state->display_id].height, 1);
      state->visual_offset_y = static_cast<float>(
          kDefaultArrowVisualTipYOffset / display_height);
    }
    CFRelease(event);
  }
  if (bitmap && has_fingerprint) {
    const double scale = MacCursorBackingScale(displays, state->display_id);
    if (!impl_->has_bitmap_fingerprint || !impl_->bitmap ||
        !SameCursor(fingerprint, impl_->bitmap_fingerprint) ||
        scale != impl_->scale) {
      impl_->bitmap_fingerprint = fingerprint;
      impl_->has_bitmap_fingerprint = true;
      impl_->scale = scale;
      impl_->bitmap = ReadMacCursorImage(cursor, scale);
    }
    *bitmap = impl_->bitmap;
  }
  return true;
}

}  // namespace crossdesk

#endif
