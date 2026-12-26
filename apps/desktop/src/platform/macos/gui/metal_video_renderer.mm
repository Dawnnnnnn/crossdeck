#include "platform/macos/gui/metal_video_renderer.h"
#include "platform/macos/gui/metal_display_link_policy.h"
#include "platform/macos/gui/video_frame_scheduler.h"
#include "platform/macos/gui/window_colors.h"

#import <AppKit/AppKit.h>
#import <CoreVideo/CVMetalTextureCache.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAAnimation.h>
#import <QuartzCore/CABase.h>
#import <QuartzCore/CAMediaTimingFunction.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "platform/window_drag.h"
#include "rd_log.h"
#include "rendering/video_geometry.h"

// Input belongs to the Slint surface and the native window frame.
@interface CrossDeskDecorationView : NSView
@end

@implementation CrossDeskDecorationView
- (NSView*)hitTest:(NSPoint)point {
  return nil;
}
@end

@interface CrossDeskStatsOverlayPanel : NSPanel
@end

@implementation CrossDeskStatsOverlayPanel
- (BOOL)canBecomeKeyWindow {
  return NO;
}
- (BOOL)canBecomeMainWindow {
  return NO;
}
@end

@interface CrossDeskStatsOverlayView : NSView
- (NSSize)updateOverlay:
    (const crossdesk::VideoRenderer::DirectScanoutStatsOverlay&)overlay;
@end

namespace {

NSString* CrossDeskSingleLineNSString(const std::string& text) {
  if (text.empty()) return @"";
  std::string cleaned;
  cleaned.reserve(text.size());
  for (char ch : text) {
    cleaned.push_back((ch == '\n' || ch == '\r') ? ' ' : ch);
  }
  NSString* result = [[NSString alloc] initWithBytes:cleaned.data()
                                              length:cleaned.size()
                                            encoding:NSUTF8StringEncoding];
  return result ?: @"";
}

struct CrossDeskOverlayMetrics {
  CGFloat pad_x;
  CGFloat pad_y;
  CGFloat header_height;
  CGFloat header_gap;
  CGFloat row_height;
  CGFloat row_spacing;
  CGFloat column_gap;
  CGFloat min_width;
  CGFloat max_width;
  CGFloat max_height;
  CGFloat corner_radius;
  CGFloat dot_size;
  CGFloat dot_gap;
  CGFloat badge_pad_x;
  CGFloat badge_gap;
  CGFloat label_font_size;
  CGFloat value_font_size;
  CGFloat header_font_size;
  CGFloat badge_font_size;
};

CrossDeskOverlayMetrics CrossDeskMetricsForOverlay(bool compact) {
  if (compact) {
    return {
        /*pad_x=*/10.0,
        /*pad_y=*/8.0,
        /*header_height=*/17.0,
        /*header_gap=*/6.0,
        /*row_height=*/16.0,
        /*row_spacing=*/2.5,
        /*column_gap=*/10.0,
        /*min_width=*/156.0,
        /*max_width=*/236.0,
        /*max_height=*/190.0,
        /*corner_radius=*/10.0,
        /*dot_size=*/6.5,
        /*dot_gap=*/6.0,
        /*badge_pad_x=*/5.0,
        /*badge_gap=*/8.0,
        /*label_font_size=*/11.0,
        /*value_font_size=*/11.0,
        /*header_font_size=*/11.5,
        /*badge_font_size=*/9.5,
    };
  }
  return {
      /*pad_x=*/12.0,
      /*pad_y=*/9.0,
      /*header_height=*/18.0,
      /*header_gap=*/7.0,
      /*row_height=*/18.0,
      /*row_spacing=*/2.0,
      /*column_gap=*/14.0,
      /*min_width=*/176.0,
      /*max_width=*/280.0,
      /*max_height=*/240.0,
      /*corner_radius=*/10.0,
      /*dot_size=*/7.0,
      /*dot_gap=*/6.0,
      /*badge_pad_x=*/5.0,
      /*badge_gap=*/8.0,
      /*label_font_size=*/11.5,
      /*value_font_size=*/11.5,
      /*header_font_size=*/12.0,
      /*badge_font_size=*/10.0,
  };
}

NSColor* CrossDeskOverlayToneColor(
    crossdesk::VideoRenderer::DirectScanoutStatsOverlay::Tone tone,
    bool transparent) {
  using Tone = crossdesk::VideoRenderer::DirectScanoutStatsOverlay::Tone;
  switch (tone) {
    case Tone::Good:
      return [NSColor colorWithSRGBRed:0.35 green:0.90 blue:0.55 alpha:1.0];
    case Tone::Warning:
      return [NSColor colorWithSRGBRed:0.99 green:0.77 blue:0.25 alpha:1.0];
    case Tone::Danger:
      return [NSColor colorWithSRGBRed:0.98 green:0.45 blue:0.45 alpha:1.0];
    case Tone::Accent:
      return [NSColor colorWithSRGBRed:0.44 green:0.78 blue:1.00 alpha:1.0];
    case Tone::Neutral:
    default:
      return [NSColor colorWithWhite:(transparent ? 0.99 : 0.97) alpha:1.0];
  }
}

NSDictionary<NSAttributedStringKey, id>* CrossDeskOverlayTextAttrs(
    NSFont* font, NSColor* color, NSParagraphStyle* paragraph, bool transparent) {
  if (!transparent) {
    return @{
      NSFontAttributeName: font,
      NSForegroundColorAttributeName: color,
      NSParagraphStyleAttributeName: paragraph,
    };
  }
  NSShadow* shadow = [[NSShadow alloc] init];
  shadow.shadowColor = [NSColor colorWithWhite:0.0 alpha:0.92];
  shadow.shadowOffset = NSMakeSize(0.0, 0.0);
  shadow.shadowBlurRadius = 3.0;
  return @{
    NSFontAttributeName: font,
    NSForegroundColorAttributeName: color,
    NSStrokeColorAttributeName: [NSColor colorWithWhite:0.0 alpha:0.85],
    NSStrokeWidthAttributeName: @(-2.2),
    NSShadowAttributeName: shadow,
    NSParagraphStyleAttributeName: paragraph,
  };
}

}  // namespace

@implementation CrossDeskStatsOverlayView {
  crossdesk::VideoRenderer::DirectScanoutStatsOverlay _overlay;
  NSMutableParagraphStyle* _leftStyle;
  NSMutableParagraphStyle* _rightStyle;
  NSMutableParagraphStyle* _centerStyle;
}

- (instancetype)initWithFrame:(NSRect)frame {
  self = [super initWithFrame:frame];
  if (self != nil) {
    _leftStyle = [[NSMutableParagraphStyle alloc] init];
    _leftStyle.alignment = NSTextAlignmentLeft;
    _leftStyle.lineBreakMode = NSLineBreakByTruncatingTail;

    _rightStyle = [[NSMutableParagraphStyle alloc] init];
    _rightStyle.alignment = NSTextAlignmentRight;
    _rightStyle.lineBreakMode = NSLineBreakByTruncatingTail;

    _centerStyle = [[NSMutableParagraphStyle alloc] init];
    _centerStyle.alignment = NSTextAlignmentCenter;
    _centerStyle.lineBreakMode = NSLineBreakByTruncatingTail;
  }
  return self;
}

- (BOOL)isFlipped {
  return YES;
}

- (BOOL)isOpaque {
  return NO;
}

- (NSView*)hitTest:(NSPoint)point {
  (void)point;
  return nil;
}

- (NSSize)updateOverlay:
    (const crossdesk::VideoRenderer::DirectScanoutStatsOverlay&)overlay {
  using Style = crossdesk::VideoRenderer::DirectScanoutStatsOverlay::Style;
  using Tone = crossdesk::VideoRenderer::DirectScanoutStatsOverlay::Tone;

  _overlay = overlay;
  self.needsDisplay = YES;

  const bool has_header = !_overlay.header_text.empty();
  if (!has_header && _overlay.rows.empty()) {
    return NSZeroSize;
  }

  const bool transparent = (_overlay.style == Style::Transparent);
  const CrossDeskOverlayMetrics m = CrossDeskMetricsForOverlay(_overlay.compact);
  const CGFloat strokePad = transparent ? 3.0 : 0.0;

  NSFont* labelFont =
      [NSFont systemFontOfSize:m.label_font_size weight:NSFontWeightRegular];
  NSFont* valueFont =
      [NSFont monospacedDigitSystemFontOfSize:m.value_font_size
                                       weight:NSFontWeightMedium];
  NSFont* headerFont =
      [NSFont systemFontOfSize:m.header_font_size weight:NSFontWeightSemibold];
  NSFont* badgeFont =
      [NSFont monospacedDigitSystemFontOfSize:m.badge_font_size
                                       weight:NSFontWeightSemibold];

  NSDictionary<NSAttributedStringKey, id>* labelAttrs =
      CrossDeskOverlayTextAttrs(
          labelFont,
          [NSColor colorWithWhite:(transparent ? 0.92 : 0.76)
                            alpha:(transparent ? 0.96 : 1.0)],
          _leftStyle, transparent);
  NSDictionary<NSAttributedStringKey, id>* valueAttrs =
      CrossDeskOverlayTextAttrs(
          valueFont, CrossDeskOverlayToneColor(Tone::Neutral, transparent),
          _rightStyle, transparent);

  CGFloat maxRowWidth = 0.0;
  if (has_header) {
    NSDictionary<NSAttributedStringKey, id>* headerAttrs =
        CrossDeskOverlayTextAttrs(
            headerFont, CrossDeskOverlayToneColor(Tone::Neutral, transparent),
            _leftStyle, transparent);
    const CGFloat titleW =
        [[[NSAttributedString alloc]
            initWithString:CrossDeskSingleLineNSString(_overlay.header_text)
                attributes:headerAttrs] size].width;
    CGFloat headerW = m.dot_size + m.dot_gap + titleW + strokePad;
    if (!_overlay.header_badge.empty()) {
      NSDictionary<NSAttributedStringKey, id>* badgeAttrs =
          CrossDeskOverlayTextAttrs(
              badgeFont, CrossDeskOverlayToneColor(Tone::Accent, transparent),
              _centerStyle, transparent);
      const CGFloat badgeTextW =
          [[[NSAttributedString alloc]
              initWithString:CrossDeskSingleLineNSString(_overlay.header_badge)
                  attributes:badgeAttrs] size].width;
      const CGFloat badgeBoxW =
          badgeTextW + (transparent ? strokePad : m.badge_pad_x * 2.0);
      headerW += m.badge_gap + badgeBoxW;
    }
    maxRowWidth = std::max(maxRowWidth, headerW);
  }

  for (const auto& [label, value] : _overlay.rows) {
    NSString* valueStr = CrossDeskSingleLineNSString(value);
    const CGFloat valueW =
        [[[NSAttributedString alloc] initWithString:valueStr
                                         attributes:valueAttrs] size].width;
    if (label.empty()) {
      maxRowWidth = std::max(maxRowWidth, valueW + strokePad);
    } else {
      NSString* labelStr = CrossDeskSingleLineNSString(label);
      const CGFloat labelW =
          [[[NSAttributedString alloc] initWithString:labelStr
                                           attributes:labelAttrs] size].width;
      maxRowWidth =
          std::max(maxRowWidth,
                   labelW + m.column_gap + valueW + strokePad);
    }
  }

  const CGFloat width = std::clamp<CGFloat>(
      std::ceil(maxRowWidth + m.pad_x * 2.0 + 2.0),
      m.min_width, m.max_width);

  CGFloat contentHeight = 0.0;
  if (has_header) {
    contentHeight += m.header_height;
    if (!_overlay.rows.empty()) {
      contentHeight += m.header_gap;
    }
  }
  if (!_overlay.rows.empty()) {
    const CGFloat rowCount = static_cast<CGFloat>(_overlay.rows.size());
    contentHeight += rowCount * m.row_height +
                     std::max<CGFloat>(0.0, rowCount - 1.0) * m.row_spacing;
  }
  const CGFloat minHeight =
      (has_header ? m.header_height : m.row_height) + m.pad_y * 2.0;
  const CGFloat height = std::clamp<CGFloat>(
      std::ceil(contentHeight + m.pad_y * 2.0 + (transparent ? 2.0 : 0.0)),
      minHeight, m.max_height);
  return NSMakeSize(width, height);
}

- (void)drawRect:(NSRect)dirtyRect {
  using Style = crossdesk::VideoRenderer::DirectScanoutStatsOverlay::Style;
  using Tone = crossdesk::VideoRenderer::DirectScanoutStatsOverlay::Tone;

  [[NSColor clearColor] setFill];
  NSRectFillUsingOperation(dirtyRect, NSCompositingOperationCopy);

  const bool has_header = !_overlay.header_text.empty();
  if (!has_header && _overlay.rows.empty()) return;

  const bool transparent = (_overlay.style == Style::Transparent);
  const CrossDeskOverlayMetrics m = CrossDeskMetricsForOverlay(_overlay.compact);

  if (!transparent) {
    const NSRect cardRect = NSInsetRect(self.bounds, 0.5, 0.5);
    NSBezierPath* cardPath =
        [NSBezierPath bezierPathWithRoundedRect:cardRect
                                        xRadius:m.corner_radius
                                        yRadius:m.corner_radius];
    [[NSColor colorWithSRGBRed:0.055 green:0.071 blue:0.094 alpha:0.72] setFill];
    [cardPath fill];
    [[NSColor colorWithWhite:1.0 alpha:0.14] setStroke];
    cardPath.lineWidth = 1.0;
    [cardPath stroke];
  }

  NSFont* labelFont =
      [NSFont systemFontOfSize:m.label_font_size weight:NSFontWeightRegular];
  NSFont* valueFont =
      [NSFont monospacedDigitSystemFontOfSize:m.value_font_size
                                       weight:NSFontWeightMedium];
  NSFont* headerFont =
      [NSFont systemFontOfSize:m.header_font_size weight:NSFontWeightSemibold];
  NSFont* badgeFont =
      [NSFont monospacedDigitSystemFontOfSize:m.badge_font_size
                                       weight:NSFontWeightSemibold];

  NSDictionary<NSAttributedStringKey, id>* labelAttrs =
      CrossDeskOverlayTextAttrs(
          labelFont,
          [NSColor colorWithWhite:(transparent ? 0.92 : 0.76)
                            alpha:(transparent ? 0.96 : 1.0)],
          _leftStyle, transparent);

  constexpr NSStringDrawingOptions drawOptions =
      NSStringDrawingUsesLineFragmentOrigin |
      NSStringDrawingTruncatesLastVisibleLine;

  const CGFloat contentWidth =
      std::max<CGFloat>(1.0, NSWidth(self.bounds) - m.pad_x * 2.0);
  const CGFloat maxBottom = NSHeight(self.bounds) - m.pad_y;
  CGFloat y = m.pad_y;

  if (has_header && y + m.header_height <= maxBottom + 2.0) {
    // Status dot on the left of the compact header line.
    NSColor* dotColor = _overlay.header_tone == Tone::Neutral
        ? [NSColor colorWithWhite:(transparent ? 0.85 : 0.68) alpha:1.0]
        : CrossDeskOverlayToneColor(_overlay.header_tone, transparent);
    const NSRect dotRect = NSMakeRect(
        m.pad_x,
        y + std::floor((m.header_height - m.dot_size) * 0.5),
        m.dot_size, m.dot_size);
    NSBezierPath* dotPath = [NSBezierPath bezierPathWithOvalInRect:dotRect];
    if (transparent) {
      [[NSColor colorWithWhite:0.0 alpha:0.85] setStroke];
      dotPath.lineWidth = 1.4;
      [dotPath stroke];
    }
    [dotColor setFill];
    [dotPath fill];

    CGFloat reservedRight = 0.0;
    if (!_overlay.header_badge.empty()) {
      NSColor* badgeColor =
          CrossDeskOverlayToneColor(Tone::Accent, transparent);
      NSDictionary<NSAttributedStringKey, id>* badgeAttrs =
          CrossDeskOverlayTextAttrs(
              badgeFont, badgeColor,
              transparent ? _rightStyle : _centerStyle, transparent);
      NSAttributedString* badgeAttr = [[NSAttributedString alloc]
          initWithString:CrossDeskSingleLineNSString(_overlay.header_badge)
              attributes:badgeAttrs];
      const NSSize badgeSize = [badgeAttr size];
      const CGFloat badgeTextW = std::ceil(badgeSize.width) + 2.0;
      const CGFloat badgeBoxW = std::min<CGFloat>(
          contentWidth * 0.45,
          badgeTextW + (transparent ? 2.0 : m.badge_pad_x * 2.0));
      const CGFloat badgeBoxH = std::min<CGFloat>(
          m.header_height, std::ceil(badgeSize.height) + (transparent ? 0.0 : 3.0));
      const CGFloat badgeX = m.pad_x + contentWidth - badgeBoxW;
      const CGFloat badgeY =
          y + std::floor((m.header_height - badgeBoxH) * 0.5);
      if (!transparent) {
        NSBezierPath* pillPath = [NSBezierPath
            bezierPathWithRoundedRect:NSMakeRect(badgeX, badgeY, badgeBoxW, badgeBoxH)
                              xRadius:4.0
                              yRadius:4.0];
        [[badgeColor colorWithAlphaComponent:0.18] setFill];
        [pillPath fill];
        [[badgeColor colorWithAlphaComponent:0.35] setStroke];
        pillPath.lineWidth = 0.75;
        [pillPath stroke];
      }
      const CGFloat badgeTextH = std::min(badgeBoxH, std::ceil(badgeSize.height));
      const CGFloat badgeTextY =
          badgeY + std::floor((badgeBoxH - badgeTextH) * 0.5);
      [badgeAttr drawWithRect:NSMakeRect(badgeX, badgeTextY, badgeBoxW, badgeTextH)
                      options:drawOptions
                      context:nil];
      reservedRight = badgeBoxW + m.badge_gap;
    }

    const CGFloat titleX = m.pad_x + m.dot_size + m.dot_gap;
    const CGFloat titleW =
        std::max<CGFloat>(0.0, contentWidth - (m.dot_size + m.dot_gap) - reservedRight);
    if (titleW >= 4.0) {
      NSDictionary<NSAttributedStringKey, id>* headerAttrs =
          CrossDeskOverlayTextAttrs(
              headerFont, CrossDeskOverlayToneColor(Tone::Neutral, transparent),
              _leftStyle, transparent);
      NSAttributedString* headerAttr = [[NSAttributedString alloc]
          initWithString:CrossDeskSingleLineNSString(_overlay.header_text)
              attributes:headerAttrs];
      const NSSize headerSize = [headerAttr size];
      const CGFloat headerH = std::min(m.header_height, std::ceil(headerSize.height));
      const CGFloat headerY =
          y + std::floor((m.header_height - headerH) * 0.5);
      [headerAttr drawWithRect:NSMakeRect(titleX, headerY, titleW, headerH)
                       options:drawOptions
                       context:nil];
    }

    y += m.header_height;
    if (!_overlay.rows.empty()) {
      if (!transparent) {
        const CGFloat dividerY = y + std::floor(m.header_gap * 0.5) + 0.5;
        NSBezierPath* divider = [NSBezierPath bezierPath];
        [divider moveToPoint:NSMakePoint(m.pad_x, dividerY)];
        [divider lineToPoint:NSMakePoint(m.pad_x + contentWidth, dividerY)];
        [[NSColor colorWithWhite:1.0 alpha:0.10] setStroke];
        divider.lineWidth = 1.0;
        [divider stroke];
      }
      y += m.header_gap;
    }
  }

  for (size_t i = 0; i < _overlay.rows.size(); ++i) {
    if (y + m.row_height > maxBottom + 2.0) break;
    const auto& [label, value] = _overlay.rows[i];
    const Tone tone =
        i < _overlay.row_tones.size() ? _overlay.row_tones[i] : Tone::Neutral;
    NSColor* valueColor = CrossDeskOverlayToneColor(tone, transparent);

    if (label.empty()) {
      NSDictionary<NSAttributedStringKey, id>* soloAttrs =
          CrossDeskOverlayTextAttrs(valueFont, valueColor, _leftStyle, transparent);
      NSAttributedString* soloAttr = [[NSAttributedString alloc]
          initWithString:CrossDeskSingleLineNSString(value)
              attributes:soloAttrs];
      const NSSize soloSize = [soloAttr size];
      const CGFloat soloH = std::min(m.row_height, std::ceil(soloSize.height));
      const CGFloat soloY = y + std::floor((m.row_height - soloH) * 0.5);
      [soloAttr drawWithRect:NSMakeRect(m.pad_x, soloY, contentWidth, soloH)
                     options:drawOptions
                     context:nil];
      y += m.row_height + m.row_spacing;
      continue;
    }

    NSDictionary<NSAttributedStringKey, id>* valueAttrs =
        CrossDeskOverlayTextAttrs(valueFont, valueColor, _rightStyle, transparent);
    NSAttributedString* labelAttr = [[NSAttributedString alloc]
        initWithString:CrossDeskSingleLineNSString(label)
            attributes:labelAttrs];
    NSAttributedString* valueAttr = [[NSAttributedString alloc]
        initWithString:CrossDeskSingleLineNSString(value)
            attributes:valueAttrs];
    const NSSize labelSize = [labelAttr size];
    const NSSize valueSize = [valueAttr size];
    const CGFloat desiredValueW = std::ceil(valueSize.width) + (transparent ? 4.0 : 2.0);
    const CGFloat minLabelReserve = _overlay.compact ? 36.0 : 44.0;
    const CGFloat maxValueW = std::min<CGFloat>(
        contentWidth,
        std::max<CGFloat>(56.0, contentWidth - m.column_gap - minLabelReserve));
    const CGFloat valueW = std::clamp<CGFloat>(desiredValueW, 0.0, maxValueW);
    const CGFloat labelW =
        std::max<CGFloat>(0.0, contentWidth - valueW - m.column_gap);

    const CGFloat labelH = std::min(m.row_height, std::ceil(labelSize.height));
    const CGFloat valueH = std::min(m.row_height, std::ceil(valueSize.height));
    const CGFloat labelY = y + std::floor((m.row_height - labelH) * 0.5);
    const CGFloat valueY = y + std::floor((m.row_height - valueH) * 0.5);
    if (labelW >= 4.0) {
      [labelAttr drawWithRect:NSMakeRect(m.pad_x, labelY, labelW, labelH)
                      options:drawOptions
                      context:nil];
    }
    if (valueW >= 4.0) {
      [valueAttr drawWithRect:NSMakeRect(m.pad_x + contentWidth - valueW,
                                         valueY, valueW, valueH)
                      options:drawOptions
                      context:nil];
    }
    y += m.row_height + m.row_spacing;
  }
}

@end

// Click-through overlay mirroring the collapsed StreamWindow floating control
// handle above macOS fullscreen DirectScanout so the button stays visible and
// passes 100% of hover/click events through to Slint for instant expansion.
@interface CrossDeskControlHandlePanel : NSPanel
@end

@implementation CrossDeskControlHandlePanel
- (BOOL)canBecomeKeyWindow {
  return NO;
}
- (BOOL)canBecomeMainWindow {
  return NO;
}
@end

@interface CrossDeskControlHandleView : NSView
- (BOOL)updateCircleOffsetX:(CGFloat)offsetX
                    offsetY:(CGFloat)offsetY
                 circleSize:(CGFloat)circleSize;
@end

namespace {

struct CrossDeskControlHandlePlacement {
  NSRect panel_screen_frame = NSZeroRect;
  CGFloat circle_offset_x = 0.0;
  CGFloat circle_offset_y = 0.0;
  CGFloat circle_size = 0.0;
  CGFloat opacity = 1.0;
  bool valid = false;
};

CrossDeskControlHandlePlacement ComputeMacControlHandlePlacement(
    NSRect anchor_screen,
    const crossdesk::VideoRenderer::ControlHandleOverlay& overlay,
    CGFloat backing_scale) {
  CrossDeskControlHandlePlacement out{};
  if (!overlay.IsValid()) {
    return out;
  }
  const CGFloat content_w = NSWidth(anchor_screen);
  const CGFloat content_h = NSHeight(anchor_screen);
  if (content_w <= 0.0 || content_h <= 0.0) {
    return out;
  }

  const CGFloat raw_scale =
      overlay.scale_factor > 0.01f
          ? static_cast<CGFloat>(overlay.scale_factor)
          : backing_scale;
  const CGFloat scale =
      (std::max)(static_cast<CGFloat>(1.0), raw_scale);

  const CGFloat h_left = static_cast<CGFloat>(overlay.x) / scale;
  const CGFloat h_top = static_cast<CGFloat>(overlay.y) / scale;
  const CGFloat h_size = static_cast<CGFloat>(overlay.size) / scale;
  if (h_size < 4.0) {
    return out;
  }
  const CGFloat h_right = h_left + h_size;
  const CGFloat h_bottom = h_top + h_size;

  const CGFloat clip_left = (std::max)(h_left, static_cast<CGFloat>(0.0));
  const CGFloat clip_top = (std::max)(h_top, static_cast<CGFloat>(0.0));
  const CGFloat clip_right = (std::min)(h_right, content_w);
  const CGFloat clip_bottom = (std::min)(h_bottom, content_h);
  const CGFloat clip_w = clip_right - clip_left;
  const CGFloat clip_h = clip_bottom - clip_top;
  if (clip_w <= 0.5 || clip_h <= 0.5) {
    return out;
  }

  const CGFloat opacity = std::clamp(
      static_cast<CGFloat>(overlay.opacity),
      static_cast<CGFloat>(0.0),
      static_cast<CGFloat>(1.0));
  if (opacity <= 0.004) {
    return out;
  }

  // Snap to physical pixel boundaries (1 / scale) to avoid Retina subpixel blur.
  const CGFloat snapped_left = std::floor(clip_left * scale) / scale;
  const CGFloat snapped_top = std::floor(clip_top * scale) / scale;
  const CGFloat snapped_right = std::ceil(clip_right * scale) / scale;
  const CGFloat snapped_bottom = std::ceil(clip_bottom * scale) / scale;
  const CGFloat clamped_left =
      (std::max)(static_cast<CGFloat>(0.0), snapped_left);
  const CGFloat clamped_top =
      (std::max)(static_cast<CGFloat>(0.0), snapped_top);
  const CGFloat clamped_right = (std::min)(content_w, snapped_right);
  const CGFloat clamped_bottom = (std::min)(content_h, snapped_bottom);
  const CGFloat panel_w = clamped_right - clamped_left;
  const CGFloat panel_h = clamped_bottom - clamped_top;
  if (panel_w <= 0.0 || panel_h <= 0.0) {
    return out;
  }

  // Convert top-down content coordinates to AppKit bottom-up screen space.
  const CGFloat screen_x = NSMinX(anchor_screen) + clamped_left;
  const CGFloat screen_y = NSMaxY(anchor_screen) - clamped_bottom;

  out.panel_screen_frame = NSMakeRect(screen_x, screen_y, panel_w, panel_h);
  out.circle_offset_x = h_left - clamped_left;
  out.circle_offset_y = h_top - clamped_top;
  out.circle_size = h_size;
  out.opacity = opacity;
  out.valid = true;
  return out;
}

}  // namespace

@implementation CrossDeskControlHandleView {
  CGFloat _circleOffsetX;
  CGFloat _circleOffsetY;
  CGFloat _circleSize;
  BOOL _hasState;
}

- (BOOL)isFlipped {
  return YES;
}

- (BOOL)isOpaque {
  return NO;
}

- (NSView*)hitTest:(NSPoint)point {
  (void)point;
  return nil;
}

- (BOOL)updateCircleOffsetX:(CGFloat)offsetX
                    offsetY:(CGFloat)offsetY
                 circleSize:(CGFloat)circleSize {
  if (_hasState &&
      std::abs(_circleOffsetX - offsetX) < 0.001 &&
      std::abs(_circleOffsetY - offsetY) < 0.001 &&
      std::abs(_circleSize - circleSize) < 0.001) {
    return NO;
  }
  _circleOffsetX = offsetX;
  _circleOffsetY = offsetY;
  _circleSize = circleSize;
  _hasState = YES;
  self.needsDisplay = YES;
  return YES;
}

- (void)drawRect:(NSRect)dirtyRect {
  [[NSColor clearColor] setFill];
  NSRectFillUsingOperation(dirtyRect, NSCompositingOperationCopy);

  if (!_hasState || _circleSize < 4.0) {
    return;
  }

  const CGFloat inset = 1.0;
  const CGFloat diameter =
      (std::max)(static_cast<CGFloat>(4.0), _circleSize - inset * 2.0);
  const NSRect plateRect = NSMakeRect(
      _circleOffsetX + inset, _circleOffsetY + inset, diameter, diameter);
  NSBezierPath* platePath = [NSBezierPath bezierPathWithOvalInRect:plateRect];

  [[NSColor whiteColor] setFill];
  [platePath fill];

  [NSGraphicsContext saveGraphicsState];
  [platePath addClip];
  NSGraphicsContext.currentContext.imageInterpolation =
      NSImageInterpolationHigh;
  NSApplication* app = NSApplication.sharedApplication;
  NSImage* appIcon = app != nil ? app.applicationIconImage : nil;
  if (appIcon != nil) {
    const CGFloat maxIconSize =
        (std::max)(static_cast<CGFloat>(12.0), diameter - 2.0);
    const CGFloat iconSize = std::clamp(
        _circleSize * static_cast<CGFloat>(28.0 / 38.0),
        static_cast<CGFloat>(12.0), maxIconSize);
    const NSRect iconRect = NSMakeRect(
        _circleOffsetX + (_circleSize - iconSize) * 0.5,
        _circleOffsetY + (_circleSize - iconSize) * 0.5,
        iconSize, iconSize);
    [appIcon drawInRect:iconRect
               fromRect:NSZeroRect
              operation:NSCompositingOperationSourceOver
               fraction:1.0
         respectFlipped:YES
                  hints:nil];
  } else {
    const CGFloat markDiameter =
        (std::max)(static_cast<CGFloat>(6.0), diameter * 0.48);
    const NSRect markRect = NSMakeRect(
        _circleOffsetX + (_circleSize - markDiameter) * 0.5,
        _circleOffsetY + (_circleSize - markDiameter) * 0.5,
        markDiameter, markDiameter);
    NSBezierPath* ring = [NSBezierPath bezierPathWithOvalInRect:markRect];
    ring.lineWidth =
        (std::max)(static_cast<CGFloat>(1.6), diameter * 0.08);
    [[NSColor colorWithSRGBRed:0.145 green:0.388 blue:0.922 alpha:1.0]
        setStroke];
    [ring stroke];
  }
  [NSGraphicsContext restoreGraphicsState];

  // Subtle rim keeps the white circular plate legible over light remote desktops.
  const NSRect borderRect = NSInsetRect(plateRect, 0.5, 0.5);
  if (NSWidth(borderRect) > 1.0 && NSHeight(borderRect) > 1.0) {
    NSBezierPath* borderPath =
        [NSBezierPath bezierPathWithOvalInRect:borderRect];
    borderPath.lineWidth = 1.0;
    [[NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:0.14] setStroke];
    [borderPath stroke];
  }
}

@end

@interface CrossDeskMetalVideoView : CrossDeskDecorationView
@property(nonatomic, readonly) CAMetalLayer* surface;
- (NSSize)updateViewport;
@end

@interface CrossDeskDisplayTab : NSView
@property(nonatomic, strong) NSButton* selectorButton;
@property(nonatomic, strong) NSButton* openButton;
@property(nonatomic, strong) NSView* separator;
+ (NSFont*)labelFontForSelection:(BOOL)selected;
+ (NSImage*)openIcon;
- (void)layoutInStripOfHeight:(CGFloat)height;
@end

@implementation CrossDeskDisplayTab

+ (NSFont*)labelFontForSelection:(BOOL)selected {
  return [NSFont systemFontOfSize:12.5 weight:selected ? NSFontWeightMedium : NSFontWeightRegular];
}

+ (NSImage*)openIcon {
  // Use the same 16-unit path and 14-point image as Slint's DisplayTabs.
  NSImage* image = [NSImage imageWithSize:NSMakeSize(14, 14) flipped:YES drawingHandler:^BOOL(NSRect rect) {
    CGContextRef context = NSGraphicsContext.currentContext.CGContext;
    CGContextScaleCTM(context, NSWidth(rect) / 16, NSHeight(rect) / 16);
    const CGPoint arrow[] = {{9, 2}, {14, 2}, {14, 7}};
    const CGPoint shaft[] = {{14, 2}, {7, 9}};
    const CGPoint box[] = {{7, 4}, {3, 4}, {3, 13}, {12, 13}, {12, 9}};
    CGContextAddLines(context, arrow, std::size(arrow));
    CGContextAddLines(context, shaft, std::size(shaft));
    CGContextAddLines(context, box, std::size(box));
    CGContextSetLineWidth(context, 1.2 * 16 / 14);
    CGContextStrokePath(context);
    return YES;
  }];
  [image setTemplate:YES];
  return image;
}

- (void)layoutInStripOfHeight:(CGFloat)height {
  // Allow for compact titlebars while keeping the text and hit areas centered.
  const CGFloat tabHeight = std::min(height, std::clamp<CGFloat>(height - 6, 20, 29));
  NSRect frame = self.frame;
  frame.origin.y = (height - tabHeight) / 2;
  frame.size.height = tabHeight;
  self.frame = frame;
  _selectorButton.frame = self.bounds;
  _openButton.frame = NSMakeRect(NSWidth(frame) - 26, 0, 24, tabHeight);
  _separator.frame = NSMakeRect(NSMinX(frame) - 2, (height - 14) / 2, 1, 14);
}

@end

@interface CrossDeskStreamTitleView : NSView
@property(nonatomic, copy) BOOL (^windowLayoutHandler)(NSWindow* window);
@property(nonatomic, copy) void (^surfaceInvalidationHandler)(void);
@property(nonatomic, copy) void (^resizeVideoHandler)(NSWindow*);
@property(nonatomic, copy) void (^willExitFullscreenHandler)(void);
@property(nonatomic) BOOL windowLayoutPending;
- (instancetype)initWithWindow:(NSWindow*)window;
- (crossdesk::MacMetalVideoRenderer::DisplayTabHover)hoveredDisplayTab;
- (void)setSelectedDisplay:(int)selected animated:(BOOL)animated;
- (void)addDetachedFullscreenButton:(NSString*)label;
- (void)setDisplays:(const std::vector<std::string>&)labels fullNames:(const std::vector<std::string>&)fullNames selected:(int)selected
          canOpen:(BOOL)canOpen openLabel:(const std::string&)openLabel openHelp:(const std::string&)openHelp
          activate:(std::function<void(int, bool)>)activate;
@end

@implementation CrossDeskMetalVideoView

- (instancetype)initWithFrame:(NSRect)frame {
  self = [super initWithFrame:frame];
  if (self) {
    self.wantsLayer = YES;
    self.layer.backgroundColor = NSColor.blackColor.CGColor;
    self.layer.masksToBounds = YES;
    _surface = [CAMetalLayer layer];
    _surface.backgroundColor = NSColor.blackColor.CGColor;
    _surface.contentsGravity = kCAGravityResize;
    // Desktop capture pixels are in sRGB primaries. Tagging CAMetalLayer
    // explicitly lets macOS map sRGB accurately on Display P3 panels
    // (including Direct-to-Display scanout) instead of oversaturating.
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (srgb) {
      _surface.colorspace = srgb;
      CGColorSpaceRelease(srgb);
    }
    [self.layer addSublayer:_surface];
  }
  return self;
}

- (void)layout {
  [super layout];
  [self updateViewport];
}

- (NSSize)updateViewport {
  const NSSize content = self.window.contentView.bounds.size;
  bool transitioning = false;
  const CGFloat inset = crossdesk::StreamWindowVideoTransitionInset(
      (__bridge void*)self, content.width, content.height, &transitioning);
  NSRect viewport = self.bounds;
  viewport.size.height = std::max<CGFloat>(1, NSHeight(viewport) - inset);
  if (!NSEqualRects(_surface.frame, viewport)) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _surface.frame = viewport;
    [CATransaction commit];
  }
  // Use one raster size throughout the zoom, including when no new video arrives.
  return transitioning && self.window.screen ? self.window.screen.frame.size : viewport.size;
}

- (BOOL)isOpaque {
  return YES;
}

@end

@implementation CrossDeskStreamTitleView {
  NSScrollView* _displayTabs;
  NSMutableArray<CrossDeskDisplayTab*>* _displayGroups;
  int _selectedDisplay;
  NSInteger _hoveredDisplay;
  std::function<void(int, bool)> _activateDisplay;
  NSView* _titlebarBackground;
  NSButton* _detachedFullscreenButton;
  __weak NSWindow* _streamWindow;
}

- (instancetype)initWithWindow:(NSWindow*)window {
  self = [super initWithFrame:NSMakeRect(0, 0, 1, 28)];
  if (self != nil) {
    // Keep the fill inside the titlebar. AppKit can expose the window
    // backing behind the floating controls while it composites two Space sizes.
    NSView* content = window.contentView;
    NSView* frame = content.superview;
    _titlebarBackground = [[CrossDeskDecorationView alloc] initWithFrame:NSZeroRect];
    _titlebarBackground.wantsLayer = YES;
    _titlebarBackground.layer.backgroundColor = crossdesk::TitlebarColor(window.effectiveAppearance).CGColor;
    _titlebarBackground.translatesAutoresizingMaskIntoConstraints = NO;
    _titlebarBackground.alphaValue =
        (window.styleMask & NSWindowStyleMaskFullScreen) ? 0 : 1;
    [frame addSubview:_titlebarBackground positioned:NSWindowBelow relativeTo:nil];
    [NSLayoutConstraint activateConstraints:@[
        [_titlebarBackground.leadingAnchor constraintEqualToAnchor:frame.leadingAnchor],
        [_titlebarBackground.trailingAnchor constraintEqualToAnchor:frame.trailingAnchor],
        [_titlebarBackground.topAnchor constraintEqualToAnchor:frame.topAnchor],
        [_titlebarBackground.bottomAnchor constraintEqualToAnchor:content.topAnchor],
    ]];

    // AppKit can move the title accessory to a toolbar window in fullscreen.
    // Keep observing the window that owns the video surface.
    _streamWindow = window;
    self.windowLayoutPending = YES;
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(windowDidResize:)
                   name:NSWindowDidResizeNotification object:window];
    [center addObserver:self selector:@selector(windowDidUpdate:)
                   name:NSWindowDidUpdateNotification object:window];
    [center addObserver:self selector:@selector(windowBackingPropertiesChanged:)
                   name:NSWindowDidChangeBackingPropertiesNotification object:window];
    [center addObserver:self selector:@selector(windowBackingPropertiesChanged:)
                   name:NSWindowDidChangeScreenNotification object:window];
    [center addObserver:self selector:@selector(windowBackingPropertiesChanged:)
                   name:NSApplicationDidChangeScreenParametersNotification object:nil];
    [center addObserver:self selector:@selector(windowDidToggleFullscreen:)
                   name:NSWindowDidEnterFullScreenNotification object:window];
    [center addObserver:self selector:@selector(windowWillExitFullscreen:)
                   name:NSWindowWillExitFullScreenNotification object:window];
    [center addObserver:self selector:@selector(windowDidToggleFullscreen:)
                   name:NSWindowDidExitFullScreenNotification object:window];
    [center addObserver:self selector:@selector(windowVisibilityChanged:)
                   name:NSWindowDidChangeOcclusionStateNotification object:window];
    [center addObserver:self selector:@selector(windowVisibilityChanged:)
                   name:NSWindowDidMiniaturizeNotification object:window];
    [center addObserver:self selector:@selector(windowVisibilityChanged:)
                   name:NSWindowDidDeminiaturizeNotification object:window];
  }
  return self;
}

- (void)layoutDisplayTabs {
  _displayTabs.frame = self.bounds;
  if (_displayGroups.count < 2) return;
  // AppKit can resize the accessory independently of the stream window.
  // A shorter document in this unflipped scroll view sits at the bottom.
  NSView* strip = _displayTabs.documentView;
  const CGFloat height = NSHeight(self.bounds);
  if (NSHeight(strip.frame) == height) return;
  [strip setFrameSize:NSMakeSize(NSWidth(strip.frame), height)];
  for (CrossDeskDisplayTab* group in _displayGroups) [group layoutInStripOfHeight:height];
}

- (void)resizeSubviewsWithOldSize:(NSSize)oldSize {
  [super resizeSubviewsWithOldSize:oldSize];
  [self layoutDisplayTabs];
}

- (void)sizeTitleContent {
  const CGFloat width = _displayTabs
      ? std::min(NSWidth(_displayTabs.documentView.frame), std::max<CGFloat>(140, NSWidth(_streamWindow.frame) - 140))
      : 1;
  if (NSWidth(self.frame) != width) [self setFrameSize:NSMakeSize(width, NSHeight(self.frame))];
  [self layoutDisplayTabs];
}

- (NSView*)hitTest:(NSPoint)point {
  NSView* hit = [super hitTest:point];
  NSClipView* clip = _displayTabs.contentView;
  // The titlebar's scroll view can claim clicks on its document after the
  // remote display list arrives. Let the visible button track the click.
  if (clip && (hit == _displayTabs || hit == clip)) {
    NSPoint inClip = [clip convertPoint:point fromView:self.superview];
    if (NSPointInRect(inClip, clip.bounds)) {
      NSView* tab = [_displayTabs.documentView hitTest:inClip];
      if ([tab isKindOfClass:NSButton.class]) return tab;
    }
  }
  return hit;
}

- (void)selectDisplay:(NSButton*)button {
  if (_activateDisplay) _activateDisplay(static_cast<int>(button.tag), false);
}

- (void)openDisplay:(NSButton*)button {
  if (button.enabled && _activateDisplay) _activateDisplay(static_cast<int>(button.tag), true);
}

- (void)addDetachedFullscreenButton:(NSString*)label {
  NSView* strip = _displayTabs.documentView;
  CGFloat x = NSWidth(strip.frame);
  NSButton* button = [NSButton buttonWithTitle:@"⛶" target:_streamWindow action:@selector(toggleFullScreen:)];
  button.bordered = NO;
  button.toolTip = label;
  button.accessibilityLabel = label;
  if (@available(macOS 11.0, *)) {
    button.image = [NSImage imageWithSystemSymbolName:@"arrow.up.left.and.arrow.down.right"
                             accessibilityDescription:label];
    button.imagePosition = NSImageOnly;
  }
  button.frame = NSMakeRect(x, 1, 24, 25);
  button.hidden = (_streamWindow.styleMask & NSWindowStyleMaskFullScreen) != 0;
  [strip addSubview:button];
  _detachedFullscreenButton = button;
  [strip setFrameSize:NSMakeSize(NSMaxX(button.frame) + 4, NSHeight(strip.frame))];
  [self sizeTitleContent];
}

- (NSButton*)displayButtonUnderPointer:(NSPoint*)screen {
  NSWindow* window = self.window;
  if (!_displayTabs || !window.isVisible || self.isHiddenOrHasHiddenAncestor) return nil;
  NSPoint point = window.mouseLocationOutsideOfEventStream;
  if (!NSPointInRect([self convertPoint:point fromView:nil], self.visibleRect)) return nil;
  NSView* hit = [self hitTest:[self.superview convertPoint:point fromView:nil]];
  if (![hit isKindOfClass:NSButton.class]) return nil;
  NSButton* button = (NSButton*)hit;
  if (button.target != self) return nil;
  *screen = [window convertPointToScreen:point];
  return [NSWindow windowNumberAtPoint:*screen belowWindowWithWindowNumber:0] == window.windowNumber ? button : nil;
}

- (crossdesk::MacMetalVideoRenderer::DisplayTabHover)hoveredDisplayTab {
  NSPoint screen = NSZeroPoint;
  NSButton* button = [self displayButtonUnderPointer:&screen];
  const NSInteger hovered = button ? button.tag : -1;
  if (hovered != _hoveredDisplay && _displayGroups.count > 1) {
    _hoveredDisplay = hovered;
    [self setSelectedDisplay:_selectedDisplay animated:YES];
  }
  if (!button) return {};

  // The fullscreen titlebar can belong to a different AppKit window.
  NSWindow* window = self.window;
  NSRect title = [window convertRectToScreen:[self convertRect:self.bounds toView:nil]];
  NSView* content = _streamWindow.contentView;
  NSRect surface = [_streamWindow convertRectToScreen:[content convertRect:content.bounds toView:nil]];
  return {static_cast<float>(screen.x - NSMinX(surface)),
          static_cast<float>(std::max<CGFloat>(0, NSMaxY(surface) - NSMinY(title))),
          button.action == @selector(selectDisplay:) ? static_cast<int>(button.tag) : -1};
}

- (void)setSelectedDisplay:(int)selected animated:(BOOL)animated {
  _selectedDisplay = selected;
  NSAppearance* appearance = _streamWindow.effectiveAppearance;
  const bool multiple = _displayGroups.count > 1;
  const bool dark = crossdesk::IsDarkTitlebar(appearance);
  NSColor* background = multiple ? crossdesk::TitlebarRGB(dark ? 0x1d1f24 : 0xedf0f5)
                                 : crossdesk::TitlebarColor(appearance);
  NSColor* active = multiple ? crossdesk::TitlebarRGB(dark ? 0x363b46 : 0xffffff)
                             : crossdesk::TitlebarColor(appearance, true);
  NSColor* hover = crossdesk::TitlebarRGB(dark ? 0x2b2e36 : 0xe0e5ed);
  const BOOL fade = animated && !NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  _titlebarBackground.layer.backgroundColor = background.CGColor;
  for (CrossDeskDisplayTab* group in _displayGroups) {
    NSButton* tab = group.selectorButton;
    const bool current = tab.tag == selected;
    const bool hovered = multiple && tab.tag == _hoveredDisplay;
    group.separator.hidden = current || hovered || tab.tag - 1 == selected || tab.tag - 1 == _hoveredDisplay;
    CALayer* layer = group.layer;
    NSColor* fill = current ? active : hovered ? hover : background;
    if (animated && layer.backgroundColor && CGColorEqualToColor(layer.backgroundColor, fill.CGColor)) continue;
    if (multiple) {
      NSColor* text = current ? crossdesk::TitlebarRGB(dark ? 0xf0f4ff : 0x172236)
                              : crossdesk::TitlebarRGB(dark ? 0xc1c6d0 : 0x48515f);
      group.separator.layer.backgroundColor = [text colorWithAlphaComponent:0.18].CGColor;
      tab.font = [CrossDeskDisplayTab labelFontForSelection:current];
      tab.attributedTitle = [[NSAttributedString alloc] initWithString:tab.title attributes:@{
        NSFontAttributeName: tab.font, NSForegroundColorAttributeName: text
      }];
      NSButton* open = group.openButton;
      // Transparent buttons still track clicks and can reveal their own tooltip.
      open.transparent = !current && !hovered && !NSApp.fullKeyboardAccessEnabled;
      NSColor* icon = current ? crossdesk::TitlebarRGB(dark ? 0xaec6ee : 0x537be0) : text;
      open.contentTintColor = open.enabled ? icon : [icon colorWithAlphaComponent:0.55];
      layer.borderWidth = current ? 1 : 0;
      layer.borderColor = [NSColor colorWithWhite:dark ? 1 : 0 alpha:0.065].CGColor;
    }
    if (fade && layer.backgroundColor) {
      CABasicAnimation* animation = [CABasicAnimation animationWithKeyPath:@"backgroundColor"];
      animation.fromValue = (__bridge id)(layer.presentationLayer.backgroundColor ?: layer.backgroundColor);
      animation.toValue = (__bridge id)fill.CGColor;
      animation.duration = 0.14;
      animation.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut];
      [layer addAnimation:animation forKey:@"backgroundColor"];
    }
    layer.backgroundColor = fill.CGColor;
  }
  [CATransaction commit];
}

- (void)setDisplays:(const std::vector<std::string>&)labels fullNames:(const std::vector<std::string>&)fullNames selected:(int)selected
          canOpen:(BOOL)canOpen openLabel:(const std::string&)openLabel openHelp:(const std::string&)openHelp
          activate:(std::function<void(int, bool)>)activate {
  const CGFloat oldOffset = _displayTabs.contentView.bounds.origin.x;
  [_displayTabs removeFromSuperview];
  _displayTabs = nil;
  _displayGroups = [NSMutableArray arrayWithCapacity:labels.size()];
  _hoveredDisplay = -1;
  _activateDisplay = std::move(activate);
  if (!labels.empty()) {
    _displayTabs = [[NSScrollView alloc] initWithFrame:self.bounds];
    _displayTabs.drawsBackground = NO;
    _displayTabs.autohidesScrollers = YES;
    _displayTabs.hasHorizontalScroller = YES;
    _displayTabs.scrollerStyle = NSScrollerStyleOverlay;
    NSView* strip = [[NSView alloc] initWithFrame:NSZeroRect];
    NSColor* textColor = NSColor.labelColor;
    const bool multiple = labels.size() > 1;
    NSImage* openIcon = multiple ? [CrossDeskDisplayTab openIcon] : nil;
    CGFloat x = multiple ? 3 : 0;
    for (size_t i = 0; i < labels.size(); ++i) {
      NSString* label = [NSString stringWithUTF8String:labels[i].c_str()];
      NSString* fullName = [NSString stringWithUTF8String:fullNames[i].c_str()];
      NSButton* tab = [NSButton buttonWithTitle:label target:self action:@selector(selectDisplay:)];
      tab.tag = i;
      tab.accessibilityLabel = fullName;
      if (!_activateDisplay) tab.toolTip = fullName;
      tab.font = multiple ? [CrossDeskDisplayTab labelFontForSelection:YES] : [NSFont systemFontOfSize:12];
      tab.contentTintColor = textColor;
      tab.attributedTitle = [[NSAttributedString alloc] initWithString:label attributes:@{
        NSFontAttributeName: tab.font, NSForegroundColorAttributeName: textColor
      }];
      tab.bordered = NO;
      tab.cell.lineBreakMode = NSLineBreakByTruncatingTail;
      // Reserve equal space on both sides, independent of the open button's visibility.
      const CGFloat width = multiple ? std::max<CGFloat>(112, std::ceil(tab.fittingSize.width) + 52)
                                     : std::clamp<CGFloat>(tab.fittingSize.width + 18, 56, 210);
      CrossDeskDisplayTab* group = [[CrossDeskDisplayTab alloc] initWithFrame:NSMakeRect(x, 1, width, 25)];
      group.wantsLayer = YES;
      group.layer.cornerRadius = multiple ? 7 : 6;
      if (!multiple) {
        group.layer.maskedCorners = kCALayerMinXMaxYCorner | kCALayerMaxXMaxYCorner;
      } else if (i > 0) {
        group.separator = [[CrossDeskDecorationView alloc] initWithFrame:NSZeroRect];
        group.separator.wantsLayer = YES;
        [strip addSubview:group.separator];
      }
      tab.frame = group.bounds;
      group.selectorButton = tab;
      [group addSubview:tab];
      [_displayGroups addObject:group];
      if (multiple) {
        NSString* actionLabel = [NSString stringWithUTF8String:openLabel.c_str()];
        NSButton* open = [NSButton buttonWithImage:openIcon target:self action:@selector(openDisplay:)];
        open.enabled = canOpen;
        open.bordered = NO;
        open.tag = i;
        open.accessibilityHelp = [NSString stringWithUTF8String:openHelp.c_str()];
        open.accessibilityLabel = [NSString stringWithFormat:@"%@ · %@", actionLabel, fullName];
        group.openButton = open;
        [group addSubview:open];
      }
      [strip addSubview:group];
      x += NSWidth(group.frame) + 4;
    }
    [strip setFrameSize:NSMakeSize(x, multiple ? 0 : 27)];
    _displayTabs.documentView = strip;
    [self addSubview:_displayTabs];
    [self setSelectedDisplay:selected animated:NO];
  }
  [self sizeTitleContent];
  [_displayTabs.contentView scrollToPoint:NSMakePoint(oldOffset, 0)];
}

- (BOOL)applyWindowLayout {
  NSWindow* window = _streamWindow;
  return window && self.windowLayoutHandler && self.windowLayoutHandler(window);
}

- (void)viewDidMoveToWindow {
  [super viewDidMoveToWindow];
  self.windowLayoutPending = YES;
  [self invalidateVideoSurface];
}

- (void)viewDidChangeEffectiveAppearance {
  [super viewDidChangeEffectiveAppearance];
  // CALayer stores resolved CGColors, so refresh them when AppKit switches.
  [self setSelectedDisplay:_selectedDisplay animated:NO];
  [self invalidateVideoSurface];
  self.windowLayoutPending = ![self applyWindowLayout];
}

- (void)windowDidResize:(NSNotification*)notification {
  if (_displayTabs) [self sizeTitleContent];
  if (self.resizeVideoHandler) self.resizeVideoHandler(notification.object);
  // The compositor scales the existing image during the Space animation.
  // The titlebar and cached frame only need refreshing at its final size.
  if (crossdesk::IsStreamWindowFullscreenTransitioning(
          (__bridge void*)_streamWindow.contentView)) return;
  [self invalidateVideoSurface];
  self.windowLayoutPending = YES;
  [self applyWindowLayout];
}

- (void)windowWillExitFullscreen:(NSNotification*)notification {
  (void)notification;
  if (self.willExitFullscreenHandler != nil) {
    self.willExitFullscreenHandler();
  }
  // Restore the titlebar fill as the control window shrinks into place.
  _titlebarBackground.alphaValue = 0;
  [NSAnimationContext runAnimationGroup:^(NSAnimationContext* context) {
    context.duration = 0.16;
    _titlebarBackground.animator.alphaValue = 1;
  } completionHandler:nil];
}

- (void)windowDidToggleFullscreen:(NSNotification*)notification {
  const BOOL fullscreen = (_streamWindow.styleMask & NSWindowStyleMaskFullScreen) != 0;
  _detachedFullscreenButton.hidden = fullscreen;
  _titlebarBackground.alphaValue = fullscreen ? 0 : 1;
  [self invalidateVideoSurface];
  self.windowLayoutPending = ![self applyWindowLayout];
}

- (void)windowBackingPropertiesChanged:(NSNotification*)notification {
  (void)notification;
  [self invalidateVideoSurface];
}

- (void)windowVisibilityChanged:(NSNotification*)notification {
  (void)notification;
  [self invalidateVideoSurface];
}

- (void)windowDidUpdate:(NSNotification*)notification {
  if (!self.windowLayoutPending) return;
  self.windowLayoutPending = ![self applyWindowLayout];
  [self invalidateVideoSurface];
}

- (void)invalidateVideoSurface {
  if (self.surfaceInvalidationHandler != nil) {
    self.surfaceInvalidationHandler();
  }
}

- (BOOL)mouseDownCanMoveWindow {
  return YES;
}

- (void)dealloc {
  [[NSNotificationCenter defaultCenter] removeObserver:self];
  [_titlebarBackground removeFromSuperview];
}

@end

namespace crossdesk {
namespace {

// Keep at most one pending frame so bursts jump directly to the newest decoded
// image. Two slots cover in-flight Metal command buffers and one retains the
// latest completed frame for cached redraws and snapshots.
constexpr size_t kMaxPendingFrames = 1;
constexpr size_t kFrameSlotCount = 4;

constexpr uint32_t kMinNativeFrameStructSize =
    static_cast<uint32_t>(offsetof(MiniRtcNativeVideoFrame, copy_to_nv12) +
                          sizeof(MiniRtcNativeVideoFrame::copy_to_nv12));
constexpr uint32_t kColorMetadataNativeFrameStructSize =
    static_cast<uint32_t>(offsetof(MiniRtcNativeVideoFrame, color_range) +
                          sizeof(MiniRtcNativeVideoFrame::color_range));

constexpr OSType kMacCvFmt420BiPlanarVideoRange =
    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;  // '420v'
constexpr OSType kMacCvFmt420BiPlanarFullRange =
    kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;   // '420f'
// CoreVideo 10-bit 4:2:0 bi-planar (MSB-aligned P010 equivalent):
// kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ('x420')
// kCVPixelFormatType_420YpCbCr10BiPlanarFullRange  ('xf20')
constexpr OSType kMacCvFmt420BiPlanar10VideoRange = 0x78343230U;  // 'x420'
constexpr OSType kMacCvFmt420BiPlanar10FullRange = 0x78663230U;   // 'xf20'
// CoreVideo 8-bit 4:4:4 bi-planar FourCCs (macOS 12+ SDK); explicit literals
// remain portable across SDK versions without macro collisions.
constexpr OSType kMacCvFmt444BiPlanarVideoRange = 0x34343476U;  // '444v'
constexpr OSType kMacCvFmt444BiPlanarFullRange = 0x34343466U;   // '444f'
constexpr OSType kMacCvFmt444Packed = kCVPixelFormatType_444YpCbCr8;  // 'v308'
constexpr OSType kMacCvFmt32Bgra = kCVPixelFormatType_32BGRA;         // 'BGRA'

const char* NativePixelFormatLabel(OSType format) {
  switch (format) {
    case kMacCvFmt420BiPlanarVideoRange:
      return "420v (4:2:0 8-bit video range)";
    case kMacCvFmt420BiPlanarFullRange:
      return "420f (4:2:0 8-bit full range)";
    case kMacCvFmt420BiPlanar10VideoRange:
      return "x420 (4:2:0 10-bit P010 video range)";
    case kMacCvFmt420BiPlanar10FullRange:
      return "xf20 (4:2:0 10-bit P010 full range)";
    case kMacCvFmt444BiPlanarVideoRange:
      return "444v (4:4:4 video range)";
    case kMacCvFmt444BiPlanarFullRange:
      return "444f (4:4:4 full range)";
    case kMacCvFmt444Packed:
      return "v308 (4:4:4 packed)";
    case kMacCvFmt32Bgra:
      return "BGRA (zero-copy RGB)";
    default:
      return "unknown";
  }
}

template <typename T>
class ScopedCfRef {
 public:
  ScopedCfRef() = default;
  explicit ScopedCfRef(T ref) : ref_(ref) {}
  ScopedCfRef(const ScopedCfRef&) = delete;
  ScopedCfRef& operator=(const ScopedCfRef&) = delete;
  ScopedCfRef(ScopedCfRef&& other) noexcept
      : ref_(std::exchange(other.ref_, nullptr)) {}
  ScopedCfRef& operator=(ScopedCfRef&& other) noexcept {
    if (this != &other) {
      Reset();
      ref_ = std::exchange(other.ref_, nullptr);
    }
    return *this;
  }
  ~ScopedCfRef() { Reset(); }

  void Reset(T next = nullptr) {
    if (ref_ != nullptr) {
      CFRelease(ref_);
    }
    ref_ = next;
  }

  T Release() { return std::exchange(ref_, nullptr); }
  T Get() const { return ref_; }
  T* Receive() {
    Reset();
    return &ref_;
  }
  explicit operator bool() const { return ref_ != nullptr; }

 private:
  T ref_ = nullptr;
};

class ScopedPixelBufferReadLock {
 public:
  explicit ScopedPixelBufferReadLock(CVPixelBufferRef buffer) {
    if (buffer != nullptr &&
        CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) ==
            kCVReturnSuccess) {
      buffer_ = buffer;
    }
  }
  ScopedPixelBufferReadLock(const ScopedPixelBufferReadLock&) = delete;
  ScopedPixelBufferReadLock& operator=(const ScopedPixelBufferReadLock&) = delete;
  ~ScopedPixelBufferReadLock() { Unlock(); }

  void Unlock() {
    if (buffer_ != nullptr) {
      CVPixelBufferUnlockBaseAddress(buffer_, kCVPixelBufferLock_ReadOnly);
      buffer_ = nullptr;
    }
  }

  explicit operator bool() const { return buffer_ != nullptr; }

 private:
  CVPixelBufferRef buffer_ = nullptr;
};

class NativeVideoFrameRef {
 public:
  NativeVideoFrameRef() = default;

  explicit NativeVideoFrameRef(const MiniRtcNativeVideoFrame* frame) {
    if (frame && frame->struct_size >= kMinNativeFrameStructSize &&
        frame->owner && frame->retain && frame->release) {
      frame_ = {};
      const size_t copy_size =
          (std::min)(static_cast<size_t>(frame->struct_size), sizeof(frame_));
      std::memcpy(&frame_, frame, copy_size);
      frame_.struct_size = static_cast<uint32_t>(copy_size);
      frame_.retain(frame_.owner);
      valid_ = true;
    }
  }

  NativeVideoFrameRef(const NativeVideoFrameRef& other)
      : NativeVideoFrameRef(other.Get()) {}

  NativeVideoFrameRef(NativeVideoFrameRef&& other) noexcept
      : frame_(other.frame_), valid_(std::exchange(other.valid_, false)) {
    other.frame_ = {};
  }

  NativeVideoFrameRef& operator=(NativeVideoFrameRef other) noexcept {
    Swap(other);
    return *this;
  }

  ~NativeVideoFrameRef() { Reset(); }

  void Reset() {
    if (valid_ && frame_.owner && frame_.release) {
      frame_.release(frame_.owner);
    }
    frame_ = {};
    valid_ = false;
  }

  void Swap(NativeVideoFrameRef& other) noexcept {
    std::swap(frame_, other.frame_);
    std::swap(valid_, other.valid_);
  }

  const MiniRtcNativeVideoFrame* Get() const {
    return valid_ ? &frame_ : nullptr;
  }
  explicit operator bool() const { return valid_; }

 private:
  MiniRtcNativeVideoFrame frame_{};
  bool valid_ = false;
};

const MiniRtcNativeVideoFrame* GetMacNativeFrame(
    const MiniRtcNativeVideoFrame& frame) {
  const MiniRtcNativeVideoFrame* native = &frame;
  if (native->struct_size < kMinNativeFrameStructSize ||
      native->type != MiniRtcNativeVideoFrameCVPixelBuffer ||
      !native->payload.cv_pixel_buffer || !native->owner || !native->retain ||
      !native->release || !native->copy_to_nv12 || native->width == 0 ||
      native->height == 0 || (native->width & 1U) != 0 ||
      (native->height & 1U) != 0 ||
      native->width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
      native->height >
          static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    return nullptr;
  }
  return native;
}

// Slint's winit backend creates AppKit windows with transparent backing so
// transparent Slint items can be composited. Keep the content out of the
// titlebar. The stream uses a black backing under its video and titlebar views.
bool ConfigureNativeWindowChrome(NSWindow* window,
                                 BOOL titlebar_transparent) {
  if (window == nil ||
      (window.styleMask & NSWindowStyleMaskTitled) == 0) {
    return false;
  }

  bool layout_changed = false;
  if ((window.styleMask & NSWindowStyleMaskFullSizeContentView) != 0) {
    window.styleMask &= ~NSWindowStyleMaskFullSizeContentView;
    layout_changed = true;
  }
  if (window.titlebarAppearsTransparent != titlebar_transparent) {
    window.titlebarAppearsTransparent = titlebar_transparent;
    layout_changed = true;
  }
  window.opaque = YES;
  window.backgroundColor =
      titlebar_transparent ? NSColor.blackColor : NSColor.windowBackgroundColor;

  // Removing FullSizeContentView changes the titlebar's layout guide. Commit
  // the public titlebar-accessory layout before the next frame is presented.
  if (layout_changed) {
    NSView* frame_view = window.contentView.superview;
    frame_view.needsLayout = YES;
    [frame_view layoutSubtreeIfNeeded];
  }
  return (window.styleMask & NSWindowStyleMaskFullSizeContentView) == 0 &&
         window.titlebarAppearsTransparent == titlebar_transparent &&
         window.opaque;
}

bool RestoreNativeWindowChrome(NSWindow* window) {
  return ConfigureNativeWindowChrome(window, NO);
}

bool ConfigureStreamWindowChrome(NSWindow* window) {
  if (window.styleMask & NSWindowStyleMaskFullScreen) {
    window.backgroundColor = NSColor.blackColor;
    return true;
  }
  return ConfigureNativeWindowChrome(window, YES);
}

NSTitlebarAccessoryViewController* InstallStreamTitlebar(NSWindow* window) {
  auto* controller = [[NSTitlebarAccessoryViewController alloc] init];
  controller.layoutAttribute = NSLayoutAttributeLeading;
  auto* title = [[CrossDeskStreamTitleView alloc] initWithWindow:window];
  controller.view = title;
  [window addTitlebarAccessoryViewController:controller];
  window.titleVisibility = NSWindowTitleHidden;

  NSView* frame = window.contentView.superview;
  frame.needsLayout = YES;
  [frame layoutSubtreeIfNeeded];
  title.windowLayoutHandler = ^BOOL(NSWindow* owner) {
    const bool restored = ConfigureStreamWindowChrome(owner);
    owner.titleVisibility = NSWindowTitleHidden;
    return restored && owner.titleVisibility == NSWindowTitleHidden;
  };
  return controller;
}

size_t AlignUp(size_t value, size_t alignment) {
  if (alignment <= 1) {
    return value;
  }
  return ((value + alignment - 1) / alignment) * alignment;
}

enum class SlotUse {
  available,
  pending,
  in_flight,
};

struct Nv12Color {
  uint32_t full_range = 0;
  uint32_t bt709 = 0;
  float detail = 0.0f;
  uint32_t upscale_mode = 0;
  // 0 = bi-planar YCbCr (4:2:0 NV12/P010 or full-res 4:4:4 NV24), 1 = BGRA/RGB.
  uint32_t pixel_mode = 0;
  // Non-zero for exact 1:1 or integer-multiple pixel-aligned presentation.
  uint32_t point_sample = 0;
  // 0 = BT.601, 1 = BT.709, 2 = BT.2020.
  uint32_t color_matrix = 0;
  // 0 = SDR, 1 = ST.2084 PQ, 2 = HLG.
  uint32_t transfer = 0;
  // 0 = 8-bit, 1 = 10-bit MSB-aligned ('x420'/'xf20').
  uint32_t is_10bit = 0;
  // 0 = SDR sRGB [0..1], 1 = EDR Extended Linear BT.2020 (1.0 = 203 nits).
  uint32_t output_mode = 0;
  // Source mastering / CLL peak luminance in nits (default 1000.0 for HDR).
  float content_peak_nits = 1000.0f;
  // Live display EDR headroom (>= 1.0).
  float edr_headroom = 1.0f;
};
static_assert(sizeof(Nv12Color) == 48, "Nv12Color must match MSL uniform layout");

void QueryScreenEdrState(NSWindow* window, bool* out_hdr_capable,
                         float* out_edr_headroom) {
  bool capable = false;
  float headroom = 1.0f;
  NSScreen* screen = (window != nil && window.screen != nil) ? window.screen
                                                             : NSScreen.mainScreen;
  if (screen != nil) {
    if (@available(macOS 10.15, *)) {
      const double potential = static_cast<double>(
          screen.maximumPotentialExtendedDynamicRangeColorComponentValue);
      const double current = static_cast<double>(
          screen.maximumExtendedDynamicRangeColorComponentValue);
      capable = (potential > 1.01);
      if (current > 1.05) {
        headroom = static_cast<float>(current);
      } else if (capable) {
        // Before wantsExtendedDynamicRangeContent is first enabled on the
        // layer, AppKit can briefly report current headroom as 1.0 while
        // potential > 1.0. Seed with a safe headroom until the screen update
        // notification supplies the live brightness-adjusted headroom.
        headroom = static_cast<float>((std::min)(potential, 8.0));
      }
    }
  }
  if (out_hdr_capable) *out_hdr_capable = capable;
  if (out_edr_headroom) *out_edr_headroom = (std::max)(1.0f, headroom);
}

float QueryScreenMaxRefreshHz(NSWindow* window) {
  NSScreen* screen = (window != nil && window.screen != nil) ? window.screen
                                                             : NSScreen.mainScreen;
  if (screen != nil) {
    if (@available(macOS 12.0, *)) {
      const NSInteger max_fps = screen.maximumFramesPerSecond;
      if (max_fps >= 24 && max_fps <= 240) {
        return static_cast<float>(max_fps);
      }
    }
  }
  return 60.0f;
}

Nv12Color ResolveCvPixelBufferColor(CVPixelBufferRef pixel_buffer,
                                    OSType pixel_format,
                                    const MiniRtcNativeVideoFrame* native) {
  Nv12Color color{};
  const VideoRenderer::VideoColorSpace native_cs =
      VideoRenderer::ColorSpaceFromMiniRtc(native);

  if (pixel_format == kMacCvFmt32Bgra) {
    color.full_range = 1u;
    color.bt709 = 1u;
    color.color_matrix = 1u;
    color.pixel_mode = 1u;
    return color;
  }

  const bool has_native_meta =
      native != nullptr &&
      native->struct_size >= kColorMetadataNativeFrameStructSize;
  const bool is_10bit_fmt =
      pixel_format == kMacCvFmt420BiPlanar10VideoRange ||
      pixel_format == kMacCvFmt420BiPlanar10FullRange;

  color.pixel_mode = 0u;
  color.is_10bit = (is_10bit_fmt || native_cs.bit_depth_10) ? 1u : 0u;

  if (pixel_format == kMacCvFmt420BiPlanarFullRange ||
      pixel_format == kMacCvFmt444BiPlanarFullRange ||
      pixel_format == kMacCvFmt420BiPlanar10FullRange) {
    color.full_range = 1u;
  } else if (pixel_format == kMacCvFmt420BiPlanarVideoRange ||
             pixel_format == kMacCvFmt444BiPlanarVideoRange ||
             pixel_format == kMacCvFmt420BiPlanar10VideoRange) {
    color.full_range = 0u;
  } else if (pixel_format == kMacCvFmt444Packed) {
    ScopedCfRef<CFTypeRef> full_range_att(
        CVBufferCopyAttachment(pixel_buffer, CFSTR("FullRangeVideo"), nullptr));
    if (full_range_att) {
      color.full_range = (full_range_att.Get() == kCFBooleanTrue) ? 1u : 0u;
    } else if (has_native_meta) {
      color.full_range = native_cs.full_range ? 1u : 0u;
    }
  }

  ScopedCfRef<CFTypeRef> matrix(CVBufferCopyAttachment(
      pixel_buffer, kCVImageBufferYCbCrMatrixKey, nullptr));
  if (matrix) {
    if (CFEqual(matrix.Get(), kCVImageBufferYCbCrMatrix_ITU_R_2020)) {
      color.color_matrix = 2u;
      color.bt709 = 0u;
    } else if (CFEqual(matrix.Get(), kCVImageBufferYCbCrMatrix_ITU_R_709_2)) {
      color.color_matrix = 1u;
      color.bt709 = 1u;
    } else {
      color.color_matrix = 0u;
      color.bt709 = 0u;
    }
  } else if (has_native_meta) {
    if (native_cs.bt2020) {
      color.color_matrix = 2u;
      color.bt709 = 0u;
    } else if (native_cs.bt709) {
      color.color_matrix = 1u;
      color.bt709 = 1u;
    }
  }

  ScopedCfRef<CFTypeRef> transfer(CVBufferCopyAttachment(
      pixel_buffer, kCVImageBufferTransferFunctionKey, nullptr));
  if (transfer) {
    if (CFEqual(transfer.Get(), kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ)) {
      color.transfer = 1u;
    } else if (CFEqual(transfer.Get(), kCVImageBufferTransferFunction_ITU_R_2100_HLG)) {
      color.transfer = 2u;
    }
  }
  if (color.transfer == 0u) {
    if (native_cs.pq_st2084) {
      color.transfer = 1u;
    } else if (native_cs.hlg) {
      color.transfer = 2u;
    }
  }
  if (color.transfer != 0u && color.color_matrix == 0u) {
    // HDR PQ/HLG streams without explicit matrix attachment use BT.2020.
    color.color_matrix = 2u;
  }

  float peak = 1000.0f;
  if (native_cs.max_cll_nits > 0.0f) {
    peak = native_cs.max_cll_nits;
  } else if (native_cs.max_mastering_luminance_nits > 0.0f) {
    peak = native_cs.max_mastering_luminance_nits;
  }
  color.content_peak_nits = std::clamp(peak, 203.0f, 10000.0f);
  return color;
}

struct FrameSlot {
  Nv12Color color;
  id<MTLBuffer> y_buffer = nil;
  id<MTLBuffer> uv_buffer = nil;
  id<MTLTexture> y_texture = nil;
  id<MTLTexture> uv_texture = nil;
  CVMetalTextureRef y_cv_texture = nullptr;
  CVMetalTextureRef uv_cv_texture = nullptr;
  NativeVideoFrameRef native_frame;
  size_t y_stride = 0;
  size_t uv_stride = 0;
  int width = 0;
  int height = 0;
  bool chroma_444 = false;
  std::string remote_id;
  uint64_t sequence = 0;
  VideoLatencyFrame timing;
  SlotUse use = SlotUse::available;
  bool valid = false;

  void ReleaseResources() {
    y_texture = nil;
    uv_texture = nil;
    if (y_cv_texture) {
      CFRelease(y_cv_texture);
      y_cv_texture = nullptr;
    }
    if (uv_cv_texture) {
      CFRelease(uv_cv_texture);
      uv_cv_texture = nullptr;
    }
    native_frame.Reset();
    color = {};
    y_buffer = nil;
    uv_buffer = nil;
    y_stride = 0;
    uv_stride = 0;
    width = 0;
    height = 0;
    chroma_444 = false;
    valid = false;
  }

  ~FrameSlot() { ReleaseResources(); }
};

struct SharedFrameState {
  enum class PipelineState {
    kIdle,
    kScheduled,
    kInFlight,
  };

  mutable std::mutex mutex;
  id<MTLCommandQueue> command_queue = nil;
  id<MTLRenderPipelineState> pipeline = nil;
  id<MTLRenderPipelineState> hdr_pipeline = nil;
  CGColorSpaceRef srgb_colorspace = nullptr;
  CGColorSpaceRef edr_colorspace = nullptr;
  dispatch_queue_t render_queue = nil;

  std::array<FrameSlot, kFrameSlotCount> slots;
  std::string selected_stream;
  uint64_t next_sequence = 1;
  uint64_t content_generation = 1;

  // Off-main-thread single-in-flight presentation state (guarded by mutex).
  PipelineState pipeline_state = PipelineState::kIdle;
  uint64_t render_epoch = 1;
  uint64_t geometry_generation = 1;
  bool attached = false;
  CAMetalLayer* metal_layer = nil;
  double raster_width = 0.0;
  double raster_height = 0.0;
  bool surface_visible = false;
  bool direct_scanout_active = false;
  // Serialized CAMetalLayer properties: mutated ONLY on render_queue while
  // attached (or on main thread before attach / after render_queue drain).
  double desired_contents_scale = 1.0;
  bool desired_direct_scanout = false;
  bool layer_config_dirty = false;
  RenderSharpnessMode sharpness_mode = RenderSharpnessMode::Standard;
  RenderScaleMode scale_mode = RenderScaleMode::Fit;
  bool local_display_hdr_capable = false;
  float local_display_edr_headroom = 1.0f;
  bool layer_edr_active = false;
  bool allow_cached_redraw = true;
  std::string rendered_stream;
  uint64_t rendered_content_generation = 0;
  VideoRenderer::RenderOutcome latest_outcome{};
  std::string latest_outcome_stream;
  uint64_t latest_outcome_generation = 0;
  uint64_t last_counted_sequence = 0;
  int presented_since_sync = 0;
  bool ui_outcome_dirty = false;
  std::function<void()> notify_ui;
  std::shared_ptr<std::atomic<bool>> native_surface_needs_redraw =
      std::make_shared<std::atomic<bool>>(true);
  std::atomic<bool> local_display_hdr_capable_atomic{false};
  std::atomic<bool> hdr_output_active_atomic{false};
  std::atomic<bool> receiving_hdr_atomic{false};
  // macOS 14+ CAMetalDisplayLink ProMotion VSync scheduler (off-main-thread).
  std::shared_ptr<MacMetalDisplayLinkScheduler> display_link_scheduler;
  bool display_link_active = false;
  std::atomic<bool> display_link_active_atomic{false};
  double last_display_link_target_ts = 0.0;
  double last_display_link_present_ts = 0.0;

  ~SharedFrameState() {
    if (srgb_colorspace != nullptr) {
      CGColorSpaceRelease(srgb_colorspace);
      srgb_colorspace = nullptr;
    }
    if (edr_colorspace != nullptr) {
      CGColorSpaceRelease(edr_colorspace);
      edr_colorspace = nullptr;
    }
  }

  // Prefer the first free slots so steady playback only allocates the surfaces
  // it needs. Keep the latest valid snapshot if another slot is writable.
  FrameSlot* WritableSlot() {
    FrameSlot* available = nullptr;
    FrameSlot* oldest_pending = nullptr;
    size_t pending = 0;
    for (auto& slot : slots) {
      if (slot.use == SlotUse::pending) {
        ++pending;
        if (!oldest_pending || slot.sequence < oldest_pending->sequence) {
          oldest_pending = &slot;
        }
      } else if (slot.use == SlotUse::available &&
                 (!available ||
                  (available->valid &&
                   (!slot.valid || slot.sequence < available->sequence)))) {
        available = &slot;
      }
    }
    return available && pending < kMaxPendingFrames ? available : oldest_pending;
  }

  // Called with mutex held. Picks the newest pending slot for |remote_id|, or
  // the newest valid available slot when a cached surface redraw is needed.
  size_t SelectSlotLocked(std::string_view remote_id, bool redraw_cached_frame,
                          bool& matching_frame_in_flight,
                          uint64_t& sequence) const {
    size_t slot_index = kFrameSlotCount;
    sequence = 0;
    matching_frame_in_flight = false;
    for (size_t index = 0; index < slots.size(); ++index) {
      const auto& slot = slots[index];
      matching_frame_in_flight |= slot.valid &&
          slot.use == SlotUse::in_flight && slot.remote_id == remote_id;
      if (slot.valid && slot.use == SlotUse::pending &&
          slot.remote_id == remote_id && slot.sequence > sequence) {
        slot_index = index;
        sequence = slot.sequence;
      }
    }
    if (slot_index == kFrameSlotCount && redraw_cached_frame) {
      for (size_t index = 0; index < slots.size(); ++index) {
        const auto& slot = slots[index];
        if (slot.valid && slot.use == SlotUse::available &&
            slot.remote_id == remote_id &&
            (slot_index == kFrameSlotCount || slot.sequence > sequence)) {
          slot_index = index;
          sequence = slot.sequence;
        }
      }
    }
    return slot_index;
  }

  bool HasPendingWorkLocked() const {
    if (selected_stream.empty()) return false;
    for (const auto& slot : slots) {
      if (slot.valid && slot.use == SlotUse::pending &&
          slot.remote_id == selected_stream) {
        return true;
      }
    }
    return allow_cached_redraw &&
           (rendered_stream != selected_stream ||
            rendered_content_generation != content_generation ||
            native_surface_needs_redraw->load(std::memory_order_acquire));
  }

  // Called with mutex held. Returns a non-zero render_epoch when the caller
  // must dispatch ExecuteRenderOnQueue (or wake CAMetalDisplayLink) after
  // unlocking mutex.
  uint64_t TryScheduleLocked(bool allow_cached) {
    if (allow_cached) allow_cached_redraw = true;
    if (!attached || metal_layer == nil || command_queue == nil ||
        pipeline == nil || render_queue == nil) {
      return 0;
    }
    if (!surface_visible || raster_width <= 0.0 || raster_height <= 0.0) {
      return 0;
    }
    if (!HasPendingWorkLocked()) return 0;
    if (display_link_active) {
      return render_epoch;
    }
    if (pipeline_state != PipelineState::kIdle) return 0;
    pipeline_state = PipelineState::kScheduled;
    return render_epoch;
  }

  // Called after acquiring a drawable, with mutex held. Always present the
  // newest pending frame and release any superseded decoded surfaces promptly.
  size_t SelectForDrawable(size_t newest) {
    const auto& latest = slots[newest];
    for (size_t i = 0; i < slots.size(); ++i) {
      auto& slot = slots[i];
      if (i == newest || slot.use != SlotUse::pending ||
          slot.remote_id != latest.remote_id) {
        continue;
      }
      if (slot.sequence < latest.sequence) {
        slot.timing.MarkStage(VideoFrameStage::replaced);
        slot.use = SlotUse::available;
        slot.ReleaseResources();
      }
    }
    return newest;
  }

  // Keep the newest completed frame available for a cached redraw. Return old
  // VideoToolbox surfaces to the decoder and trim CPU buffers borrowed for a burst.
  // Caller must hold mutex.
  void CompleteFrameLocked(size_t index, uint64_t sequence) {
    if (index >= slots.size()) return;
    auto& completed = slots[index];
    if (completed.sequence != sequence || completed.use != SlotUse::in_flight) return;
    completed.use = SlotUse::available;
    if (!completed.valid) {
      completed.ReleaseResources();
      return;
    }
    // Two in-flight GPU frames and one incoming frame cover steady playback.
    constexpr size_t reusable_cpu_slots = 3;
    for (size_t i = 0; i < slots.size(); ++i) {
      auto& slot = slots[i];
      if (slot.use == SlotUse::available && slot.remote_id == completed.remote_id &&
          slot.sequence < sequence &&
          (slot.native_frame || (i >= reusable_cpu_slots && slot.y_buffer != nil))) {
        slot.ReleaseResources();
      }
    }
  }
};

void DispatchRender(const std::shared_ptr<SharedFrameState>& frames,
                    uint64_t epoch);

void OnGpuCompleted(const std::shared_ptr<SharedFrameState>& frames,
                    size_t slot_index, uint64_t sequence, uint64_t epoch) {
  if (!frames) return;
  uint64_t next_epoch = 0;
  {
    std::lock_guard lock(frames->mutex);
    frames->CompleteFrameLocked(slot_index, sequence);
    if (epoch == frames->render_epoch &&
        frames->pipeline_state == SharedFrameState::PipelineState::kInFlight) {
      frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
      // Immediately drain any newer frame that arrived while the GPU was busy
      // without round-tripping through the AppKit main thread.
      next_epoch = frames->TryScheduleLocked(false);
    }
  }
  DispatchRender(frames, next_epoch);
}

const void* const kRenderQueueSpecificKey = &kRenderQueueSpecificKey;
constexpr NSUInteger kWindowedMaximumDrawableCount = 3;
constexpr NSUInteger kDirectScanoutMaximumDrawableCount = 2;

void ApplyMetalLayerModeOnRenderQueue(CAMetalLayer* layer, bool direct_scanout,
                                      double contents_scale) {
  if (layer == nil) return;
  const BOOL desired_sync = direct_scanout ? NO : YES;
  const NSUInteger desired_drawables =
      direct_scanout ? kDirectScanoutMaximumDrawableCount
                     : kWindowedMaximumDrawableCount;
  const CGFloat desired_scale =
      std::max<CGFloat>(1.0, static_cast<CGFloat>(contents_scale));
  const bool needs_update =
      (layer.opaque != YES) || (layer.framebufferOnly != YES) ||
      (layer.displaySyncEnabled != desired_sync) ||
      (layer.maximumDrawableCount != desired_drawables) ||
      (layer.contentsScale != desired_scale);
  if (!needs_update) return;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  layer.opaque = YES;
  layer.framebufferOnly = YES;
  layer.maximumDrawableCount = desired_drawables;
  layer.displaySyncEnabled = desired_sync;
  layer.contentsScale = desired_scale;
  [CATransaction commit];
}

void DispatchLayerConfigSync(const std::shared_ptr<SharedFrameState>& frames) {
  if (!frames || frames->render_queue == nil) return;
  uint64_t expected_epoch = 0;
  {
    std::lock_guard lock(frames->mutex);
    if (!frames->attached || frames->metal_layer == nil) return;
    expected_epoch = frames->render_epoch;
  }
  std::shared_ptr<SharedFrameState> state = frames;
  dispatch_async(frames->render_queue, ^{
    @autoreleasepool {
      CAMetalLayer* target_layer = nil;
      bool target_scanout = false;
      double target_scale = 1.0;
      {
        std::lock_guard lock(state->mutex);
        if (expected_epoch != state->render_epoch || !state->attached ||
            state->metal_layer == nil) {
          return;
        }
        target_layer = state->metal_layer;
        target_scanout = state->desired_direct_scanout;
        target_scale = state->desired_contents_scale;
        state->layer_config_dirty = false;
      }
      ApplyMetalLayerModeOnRenderQueue(target_layer, target_scanout,
                                       target_scale);
    }
  });
}

void ExecuteRenderOnQueue(const std::shared_ptr<SharedFrameState>& frames,
                          uint64_t epoch,
                          id<CAMetalDrawable> provided_drawable = nil,
                          double target_timestamp = 0.0,
                          double target_presentation_timestamp = 0.0) {
  if (!frames) return;
  std::string remote_id;
  uint64_t content_generation = 0;
  uint64_t geometry_generation = 0;
  double raster_width = 0.0;
  double raster_height = 0.0;
  bool visible_at_submit = false;
  bool direct_scanout = false;
  bool desired_direct_scanout = false;
  double desired_contents_scale = 1.0;
  bool sync_layer_mode = false;
  RenderSharpnessMode sharpness_mode = RenderSharpnessMode::Standard;
  RenderScaleMode scale_mode = RenderScaleMode::Fit;
  bool display_hdr_capable = false;
  float edr_headroom = 1.0f;
  bool preview_is_hdr = false;
  bool redraw_cached_frame = false;
  int source_width = 0;
  int source_height = 0;
  CAMetalLayer* layer = nil;
  id<MTLCommandQueue> command_queue = nil;
  id<MTLRenderPipelineState> pipeline = nil;
  id<MTLRenderPipelineState> hdr_pipeline = nil;
  CGColorSpaceRef srgb_colorspace = nullptr;
  CGColorSpaceRef edr_colorspace = nullptr;

  bool early_return = false;
  {
    std::lock_guard lock(frames->mutex);
    if (epoch != frames->render_epoch || !frames->attached ||
        frames->metal_layer == nil || frames->command_queue == nil ||
        frames->pipeline == nil) {
      if (epoch == frames->render_epoch) {
        frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
      }
      return;
    }
    layer = frames->metal_layer;
    desired_direct_scanout = frames->desired_direct_scanout;
    desired_contents_scale = frames->desired_contents_scale;
    sync_layer_mode = frames->layer_config_dirty;
    frames->layer_config_dirty = false;
    if (!frames->surface_visible || frames->raster_width <= 0.0 ||
        frames->raster_height <= 0.0 || frames->selected_stream.empty()) {
      frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
      early_return = true;
    } else {
      remote_id = frames->selected_stream;
      content_generation = frames->content_generation;
      geometry_generation = frames->geometry_generation;
      raster_width = frames->raster_width;
      raster_height = frames->raster_height;
      visible_at_submit = frames->surface_visible;
      direct_scanout = frames->direct_scanout_active;
      sharpness_mode = frames->sharpness_mode;
      scale_mode = frames->scale_mode;
      display_hdr_capable = frames->local_display_hdr_capable;
      edr_headroom = frames->local_display_edr_headroom;
      command_queue = frames->command_queue;
      pipeline = frames->pipeline;
      hdr_pipeline = frames->hdr_pipeline;
      srgb_colorspace = frames->srgb_colorspace;
      edr_colorspace = frames->edr_colorspace;

      const bool stream_changed = frames->rendered_stream != remote_id;
      redraw_cached_frame = frames->allow_cached_redraw &&
          (stream_changed ||
           frames->native_surface_needs_redraw->load(std::memory_order_acquire) ||
           frames->rendered_content_generation != content_generation);
      bool matching_in_flight = false;
      uint64_t sequence = 0;
      const size_t preview_slot = frames->SelectSlotLocked(
          remote_id, redraw_cached_frame, matching_in_flight, sequence);
      if (preview_slot == kFrameSlotCount && !redraw_cached_frame) {
        frames->allow_cached_redraw = false;
        frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
        early_return = true;
      } else if (preview_slot != kFrameSlotCount) {
        source_width = frames->slots[preview_slot].width;
        source_height = frames->slots[preview_slot].height;
        preview_is_hdr = frames->slots[preview_slot].color.transfer != 0u;
      }
    }
  }

  // Apply DirectScanout / VSync / drawable count / contentsScale strictly on
  // render_queue so CAMetalLayer is never mutated concurrently from main thread.
  // Even on early_return, apply pending layer transitions (e.g., restoring
  // VSync when exiting DirectScanout).
  if (early_return) {
    if (sync_layer_mode) {
      ApplyMetalLayerModeOnRenderQueue(layer, desired_direct_scanout,
                                       desired_contents_scale);
    }
    return;
  }
  ApplyMetalLayerModeOnRenderQueue(layer, desired_direct_scanout,
                                   desired_contents_scale);

  // Atomically switch CAMetalLayer between native 16-bit float EDR (for HDR
  // frames on EDR-capable displays) and 8-bit BGRA sRGB (for SDR frames or SDR
  // screens) before acquiring the next drawable.
  const bool want_edr =
      preview_is_hdr && display_hdr_capable && hdr_pipeline != nil &&
      edr_colorspace != nullptr;
  const MTLPixelFormat desired_pixel_format =
      want_edr ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
  BOOL current_wants_edr = NO;
  if (@available(macOS 10.11, *)) {
    current_wants_edr = layer.wantsExtendedDynamicRangeContent;
  }
  const bool needs_edr_transition =
      (layer.pixelFormat != desired_pixel_format) ||
      ((current_wants_edr != NO) != want_edr);
  if (needs_edr_transition) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.pixelFormat = desired_pixel_format;
    if (@available(macOS 10.11, *)) {
      layer.wantsExtendedDynamicRangeContent = want_edr ? YES : NO;
    }
    CGColorSpaceRef target_cs = want_edr ? edr_colorspace : srgb_colorspace;
    if (target_cs != nullptr) {
      layer.colorspace = target_cs;
    }
    [CATransaction commit];
    {
      std::lock_guard lock(frames->mutex);
      frames->layer_edr_active = want_edr;
      if (provided_drawable != nil) {
        frames->native_surface_needs_redraw->store(true,
                                                   std::memory_order_release);
      }
    }
    if (want_edr) {
      LOG_INFO("macOS Metal output switched to native EDR "
               "(RGBA16Float, ExtendedLinearITUR_2020, headroom={:.2f})",
               edr_headroom);
    } else {
      LOG_INFO("macOS Metal output restored to SDR (BGRA8Unorm, sRGB)");
    }
  }

  // Always size CAMetalLayer to exact physical display pixels (raster_width x
  // raster_height) regardless of direct_scanout state, paired with
  // kCAGravityResize and an exact Metal MTLViewport. This guarantees that
  // WindowServer never bilinear-stretches a source-sized drawable (e.g. 1080p
  // onto a Retina panel) when windowed, hovering UI controls, or exiting
  // DirectScanout, while preserving 1:1 physical alignment for DirectScanout
  // and Integer / Original scaling modes.
  const CGSize physical_drawable_size = CGSizeMake(
      std::max<CGFloat>(1.0, std::round(raster_width)),
      std::max<CGFloat>(1.0, std::round(raster_height)));
  const bool size_changed =
      !CGSizeEqualToSize(layer.drawableSize, physical_drawable_size);
  if (size_changed) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.drawableSize = physical_drawable_size;
    [CATransaction commit];
    if (provided_drawable != nil) {
      std::lock_guard lock(frames->mutex);
      frames->allow_cached_redraw = true;
      frames->native_surface_needs_redraw->store(true,
                                                 std::memory_order_release);
    }
  }
  const bool provided_drawable_stale =
      (provided_drawable != nil) && (needs_edr_transition || size_changed);

  NSString* desired_gravity = kCAGravityResize;
  const bool needs_gravity_transition =
      ![layer.contentsGravity isEqualToString:desired_gravity];
  struct ScopedTransactionPresent {
    CAMetalLayer* target = nil;
    bool active = false;
    ~ScopedTransactionPresent() {
      if (active && target != nil) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        target.presentsWithTransaction = NO;
        [CATransaction commit];
      }
    }
  } transaction_present{layer, false};
  if (needs_gravity_transition) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.presentsWithTransaction = YES;
    [CATransaction commit];
    transaction_present.active = true;
  }

  id<CAMetalDrawable> drawable = provided_drawable;
  double drawable_wait_ms = 0.0;
  if (drawable == nil) {
    const auto start = VideoLatencyFrame::Clock::now();
    drawable = [layer nextDrawable];
    drawable_wait_ms = std::chrono::duration<double, std::milli>(
        VideoLatencyFrame::Clock::now() - start).count();
  } else if (target_timestamp > 0.0 || target_presentation_timestamp > 0.0) {
    std::lock_guard lock(frames->mutex);
    if (epoch == frames->render_epoch) {
      frames->last_display_link_target_ts = target_timestamp;
      frames->last_display_link_present_ts = target_presentation_timestamp;
    }
  }
  if (!drawable) {
    std::lock_guard lock(frames->mutex);
    if (epoch == frames->render_epoch) {
      frames->native_surface_needs_redraw->store(true, std::memory_order_release);
      frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
    }
    return;
  }

  size_t slot_index = kFrameSlotCount;
  uint64_t sequence = 0;
  bool matching_frame_in_flight = false;
  uint64_t retry_epoch = 0;
  bool should_abort = false;
  id<MTLTexture> y_texture = nil;
  id<MTLTexture> uv_texture = nil;
  Nv12Color color;
  VideoLatencyFrame timing;
  {
    std::lock_guard lock(frames->mutex);
    if (epoch != frames->render_epoch || !frames->attached) {
      return;
    }
    // Discard/reselect, window resize, backing-scale change, scanout toggle,
    // or surface invalidation can stale the drawable while nextDrawable ran.
    if (frames->selected_stream != remote_id ||
        frames->content_generation != content_generation ||
        frames->geometry_generation != geometry_generation ||
        frames->direct_scanout_active != direct_scanout ||
        frames->sharpness_mode != sharpness_mode ||
        frames->scale_mode != scale_mode) {
      frames->native_surface_needs_redraw->store(true, std::memory_order_release);
      frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
      retry_epoch = frames->TryScheduleLocked(true);
      should_abort = true;
    } else {
      slot_index = frames->SelectSlotLocked(
          remote_id, redraw_cached_frame, matching_frame_in_flight, sequence);
      if (slot_index != kFrameSlotCount) {
        const auto& latest = frames->slots[slot_index];
        if (latest.width != source_width || latest.height != source_height) {
          frames->native_surface_needs_redraw->store(true, std::memory_order_release);
          frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
          retry_epoch = frames->TryScheduleLocked(true);
          should_abort = true;
        } else {
          slot_index = frames->SelectForDrawable(slot_index);
          auto& slot = frames->slots[slot_index];
          sequence = slot.sequence;
          slot.use = SlotUse::in_flight;
          y_texture = slot.y_texture;
          uv_texture = slot.uv_texture;
          timing = slot.timing;
          color = slot.color;
          frames->pipeline_state = SharedFrameState::PipelineState::kInFlight;
          frames->allow_cached_redraw = provided_drawable_stale;
          frames->native_surface_needs_redraw->store(
              provided_drawable_stale, std::memory_order_release);
        }
      } else if (redraw_cached_frame) {
        frames->pipeline_state = SharedFrameState::PipelineState::kInFlight;
        frames->allow_cached_redraw = provided_drawable_stale;
        frames->native_surface_needs_redraw->store(
            matching_frame_in_flight || provided_drawable_stale,
            std::memory_order_release);
      } else {
        frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
        should_abort = true;
      }
    }
  }
  if (should_abort) {
    // Drop the stale/mismatched drawable and retry immediately if scheduled.
    DispatchRender(frames, retry_epoch);
    return;
  }

  if (slot_index == kFrameSlotCount) {
    MTLRenderPassDescriptor* clear_pass =
        [MTLRenderPassDescriptor renderPassDescriptor];
    clear_pass.colorAttachments[0].texture = drawable.texture;
    clear_pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    clear_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    clear_pass.colorAttachments[0].clearColor =
        MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLCommandBuffer> clear_command = [command_queue commandBuffer];
    id<MTLRenderCommandEncoder> clear_encoder =
        [clear_command renderCommandEncoderWithDescriptor:clear_pass];
    if (clear_command == nil || clear_encoder == nil) {
      std::lock_guard lock(frames->mutex);
      if (epoch == frames->render_epoch) {
        frames->native_surface_needs_redraw->store(true, std::memory_order_release);
        frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
      }
      return;
    }
    [clear_encoder endEncoding];
    std::function<void()> notify;
    {
      std::lock_guard lock(frames->mutex);
      if (epoch == frames->render_epoch) {
        frames->rendered_stream.assign(remote_id);
        frames->rendered_content_generation = content_generation;
        frames->hdr_output_active_atomic.store(false, std::memory_order_release);
        frames->receiving_hdr_atomic.store(false, std::memory_order_release);
        const VideoRenderer::RenderOutcome outcome{VideoRenderer::RenderResult::empty};
        const bool outcome_changed =
            frames->latest_outcome.result != outcome.result ||
            frames->latest_outcome_stream != remote_id ||
            frames->latest_outcome_generation != content_generation;
        frames->latest_outcome = outcome;
        frames->latest_outcome_stream = remote_id;
        frames->latest_outcome_generation = content_generation;
        if (outcome_changed) {
          frames->ui_outcome_dirty = true;
          notify = frames->notify_ui;
        }
      }
    }
    std::shared_ptr<SharedFrameState> completion_frames = frames;
    [clear_command addCompletedHandler:^(id<MTLCommandBuffer>) {
      OnGpuCompleted(completion_frames, kFrameSlotCount, 0, epoch);
    }];
    if (transaction_present.active) {
      [clear_command commit];
      [clear_command waitUntilScheduled];
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.contentsGravity = desired_gravity;
      [drawable present];
      [CATransaction commit];
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.presentsWithTransaction = NO;
      [CATransaction commit];
      transaction_present.active = false;
    } else {
      [clear_command presentDrawable:drawable];
      [clear_command commit];
    }
    if (notify) notify();
    return;
  }

  if (y_texture == nil || uv_texture == nil) {
    std::lock_guard lock(frames->mutex);
    auto& slot = frames->slots[slot_index];
    if (slot.sequence == sequence && slot.use == SlotUse::in_flight) {
      slot.use = SlotUse::available;
    }
    if (epoch == frames->render_epoch) {
      frames->native_surface_needs_redraw->store(true, std::memory_order_release);
      frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
    }
    return;
  }

  MTLViewport metal_viewport{};
  bool use_metal_viewport = false;
  bool full_drawable_opaque_cover = true;
  PhysicalVideoViewport physical_vp{};
  const int drawable_w = static_cast<int>(drawable.texture.width);
  const int drawable_h = static_cast<int>(drawable.texture.height);
  if (drawable_w >= 1 && drawable_h >= 1 &&
      source_width > 0 && source_height > 0) {
    physical_vp = ComputePhysicalVideoViewport(
        source_width, source_height, drawable_w, drawable_h, scale_mode);
    if (physical_vp.width > 0 && physical_vp.height > 0) {
      metal_viewport = {
          static_cast<double>(physical_vp.x),
          static_cast<double>(physical_vp.y),
          static_cast<double>(physical_vp.width),
          static_cast<double>(physical_vp.height),
          0.0,
          1.0};
      use_metal_viewport = true;
      full_drawable_opaque_cover = physical_vp.full_cover;
    }
  }

  MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
  pass.colorAttachments[0].texture = drawable.texture;
  // When the opaque triangle strip covers every pixel of the drawable,
  // MTLLoadActionDontCare avoids redundant TBDR clear bandwidth. In direct
  // scanout mode with letterboxing, clear the exposed border bars to black.
  pass.colorAttachments[0].loadAction =
      full_drawable_opaque_cover ? MTLLoadActionDontCare : MTLLoadActionClear;
  pass.colorAttachments[0].storeAction = MTLStoreActionStore;
  if (!full_drawable_opaque_cover) {
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
  }

  id<MTLCommandBuffer> command_buffer = [command_queue commandBuffer];
  id<MTLRenderCommandEncoder> encoder =
      [command_buffer renderCommandEncoderWithDescriptor:pass];
  if (command_buffer == nil || encoder == nil) {
    std::lock_guard lock(frames->mutex);
    auto& slot = frames->slots[slot_index];
    if (slot.sequence == sequence && slot.use == SlotUse::in_flight) {
      slot.use = SlotUse::available;
    }
    if (epoch == frames->render_epoch) {
      frames->native_surface_needs_redraw->store(true, std::memory_order_release);
      frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
    }
    return;
  }

  if (use_metal_viewport) {
    [encoder setViewport:metal_viewport];
  }

  // Use bit-exact nearest sampling for 1:1 / exact integer multiples (or
  // Integer / Original modes when the source fits unscaled). For fractional
  // enlargement, run the full 9-tap Catmull-Rom upscaler (for both luma/RGB
  // and chroma) followed by bounded desktop text sharpening controlled by
  // sharpness_mode.
  const double enlargement = use_metal_viewport
      ? physical_vp.enlargement
      : std::min(raster_width / std::max<double>(1.0, static_cast<double>(y_texture.width)),
                 raster_height / std::max<double>(1.0, static_cast<double>(y_texture.height)));
  if (use_metal_viewport && physical_vp.point_sample) {
    color.detail = 0.0f;
    // upscale_mode == 1u with point_sample == 1u keeps bit-exact nearest luma
    // while still applying 9-tap Catmull-Rom to subsampled 4:2:0 chroma when
    // integer-magnified (e.g. 2x 1080p 4:2:0 on 4K/5K).
    color.upscale_mode = (enlargement > 1.001) ? 1u : 0u;
    color.point_sample = 1u;
  } else if (enlargement > 1.001) {
    color.detail = ComputeSharpnessStrength(sharpness_mode, enlargement);
    color.upscale_mode = 2u;
    color.point_sample = 0u;
  } else {
    color.detail = 0.0f;
    color.upscale_mode = 0u;
    color.point_sample = 0u;
  }
  const bool drawable_is_fp16 =
      drawable.texture.pixelFormat == MTLPixelFormatRGBA16Float;
  id<MTLRenderPipelineState> active_pipeline =
      (drawable_is_fp16 && hdr_pipeline != nil) ? hdr_pipeline : pipeline;
  color.output_mode = drawable_is_fp16 ? 1u : 0u;
  color.edr_headroom = edr_headroom;
  const bool slot_is_hdr = color.transfer != 0u;
  const bool want_edr_for_slot =
      slot_is_hdr && display_hdr_capable && hdr_pipeline != nil &&
      edr_colorspace != nullptr;
  const bool prev_receiving_hdr =
      frames->receiving_hdr_atomic.exchange(slot_is_hdr,
                                            std::memory_order_acq_rel);
  const bool prev_hdr_active = frames->hdr_output_active_atomic.exchange(
      drawable_is_fp16 && slot_is_hdr, std::memory_order_acq_rel);
  const bool hdr_state_changed =
      (prev_receiving_hdr != slot_is_hdr) ||
      (prev_hdr_active != (drawable_is_fp16 && slot_is_hdr)) ||
      needs_edr_transition;
  if (drawable_is_fp16 != want_edr_for_slot) {
    // Frame SDR/HDR polarity raced with drawable acquisition; current frame
    // still renders with accurate transfer/tone-map, and we schedule an
    // immediate follow-up pass to flip CAMetalLayer pixelFormat cleanly.
    std::lock_guard lock(frames->mutex);
    frames->allow_cached_redraw = true;
    frames->native_surface_needs_redraw->store(true, std::memory_order_release);
  }
  [encoder setRenderPipelineState:active_pipeline];
  [encoder setFragmentBytes:&color length:sizeof(color) atIndex:0];
  [encoder setFragmentTexture:y_texture atIndex:0];
  [encoder setFragmentTexture:uv_texture atIndex:1];
  [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip
              vertexStart:0
              vertexCount:4];
  [encoder endEncoding];

  std::function<void()> notify;
  {
    std::lock_guard lock(frames->mutex);
    if (epoch == frames->render_epoch) {
      frames->rendered_stream.assign(remote_id);
      frames->rendered_content_generation = content_generation;
      const VideoRenderer::RenderOutcome outcome{
          VideoRenderer::RenderResult::rendered, source_width, source_height, sequence};
      const bool outcome_changed =
          frames->latest_outcome.result != outcome.result ||
          frames->latest_outcome.width != outcome.width ||
          frames->latest_outcome.height != outcome.height ||
          frames->latest_outcome_stream != remote_id ||
          frames->latest_outcome_generation != content_generation;
      frames->latest_outcome = outcome;
      frames->latest_outcome_stream = remote_id;
      frames->latest_outcome_generation = content_generation;
      if (sequence != 0 && frames->last_counted_sequence != sequence) {
        frames->last_counted_sequence = sequence;
        ++frames->presented_since_sync;
      }
      if (outcome_changed || hdr_state_changed) {
        frames->ui_outcome_dirty = true;
        notify = frames->notify_ui;
      }
    }
  }

  std::shared_ptr<SharedFrameState> completion_frames = frames;
  [command_buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
    OnGpuCompleted(completion_frames, slot_index, sequence, epoch);
    // Some macOS/display environments return zero for every presentedTime,
    // even while the video is visible. Keep a labelled GPU-end estimate so
    // that missing presentation feedback does not leave latency blank. A
    // real presentedTime takes precedence in VideoLatencyStats. Never use
    // callback arrival time, which can be delayed by seconds.
    const auto now = VideoLatencyFrame::Clock::now();
    const double gpu_end = completed.GPUEndTime;
    const auto rendered_at = VideoLatencyFrame::FromHostTime(
        gpu_end, CACurrentMediaTime(), now);
    const bool gpu_completed =
        completed.status == MTLCommandBufferStatusCompleted;
    if (gpu_completed && visible_at_submit) {
      timing.MarkStage(VideoFrameStage::gpu_completed, now);
    }
    if (gpu_completed && visible_at_submit && rendered_at) {
      timing.MarkEstimated(*rendered_at);
    }
  }];
  [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
    // presentedTime uses the Core Animation host clock. Translate its age
    // into our steady clock, excluding callback scheduling delay. Capturing
    // timing by value keeps this safe after a session/renderer is destroyed.
    const double presented_time = presented.presentedTime;
    const auto now = VideoLatencyFrame::Clock::now();
    const double host_now = CACurrentMediaTime();
    const auto presented_at = VideoLatencyFrame::FromHostTime(
        presented_time, host_now, now);
    if (visible_at_submit && presented_at) {
      timing.MarkPresented(*presented_at);
    }
  }];
  if (transaction_present.active) {
    // Atomically commit the new drawable together with the matching
    // contentsGravity on the single mode-transition frame so WindowServer
    // never stretches the previous drawable across a mismatched aspect ratio.
    timing.MarkStage(VideoFrameStage::committed, VideoLatencyFrame::Clock::now(),
                     drawable_wait_ms);
    [command_buffer commit];
    [command_buffer waitUntilScheduled];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.contentsGravity = desired_gravity;
    [drawable present];
    [CATransaction commit];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.presentsWithTransaction = NO;
    [CATransaction commit];
    transaction_present.active = false;
  } else {
    [command_buffer presentDrawable:drawable];
    timing.MarkStage(VideoFrameStage::committed, VideoLatencyFrame::Clock::now(),
                     drawable_wait_ms);
    [command_buffer commit];
  }
  if (notify) notify();
}

void DispatchRender(const std::shared_ptr<SharedFrameState>& frames,
                    uint64_t epoch) {
  if (epoch == 0 || !frames) return;
  std::shared_ptr<MacMetalDisplayLinkScheduler> display_link;
  {
    std::lock_guard lock(frames->mutex);
    if (epoch != frames->render_epoch || !frames->attached) return;
    if (frames->display_link_active && frames->display_link_scheduler) {
      display_link = frames->display_link_scheduler;
    }
  }
  if (display_link) {
    display_link->SignalWork();
    return;
  }
  if (frames->render_queue == nil) return;
  std::shared_ptr<SharedFrameState> state = frames;
  dispatch_async(frames->render_queue, ^{
    @autoreleasepool {
      ExecuteRenderOnQueue(state, epoch);
    }
  });
}

bool AllocateSlot(id<MTLDevice> device, FrameSlot& slot, int width,
                  int height, bool chroma_444 = false) {
  if (slot.y_buffer != nil && slot.uv_buffer != nil &&
      slot.y_texture != nil && slot.uv_texture != nil &&
      slot.width == width && slot.height == height &&
      slot.chroma_444 == chroma_444) {
    return true;
  }

  slot.ReleaseResources();

  const int uv_width = chroma_444 ? width : (width / 2);
  const int uv_height = chroma_444 ? height : (height / 2);
  const size_t y_alignment = std::max<size_t>(
      1, [device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatR8Unorm]);
  const size_t uv_alignment = std::max<size_t>(
      1, [device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRG8Unorm]);
  slot.y_stride = AlignUp(static_cast<size_t>(width), y_alignment);
  slot.uv_stride = AlignUp(static_cast<size_t>(uv_width) * 2U, uv_alignment);

  const size_t y_length = slot.y_stride * static_cast<size_t>(height);
  const size_t uv_length = slot.uv_stride * static_cast<size_t>(uv_height);
  const MTLResourceOptions options =
      MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined;
  slot.y_buffer = [device newBufferWithLength:y_length options:options];
  slot.uv_buffer = [device newBufferWithLength:uv_length options:options];
  if (slot.y_buffer == nil || slot.uv_buffer == nil) {
    slot.ReleaseResources();
    return false;
  }

  MTLTextureDescriptor* y_descriptor =
      [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                         width:width
                                                        height:height
                                                     mipmapped:NO];
  // A linear texture must match its backing buffer's storage and CPU cache mode.
  y_descriptor.resourceOptions = options;
  y_descriptor.usage = MTLTextureUsageShaderRead;
  slot.y_texture = [slot.y_buffer newTextureWithDescriptor:y_descriptor
                                                   offset:0
                                              bytesPerRow:slot.y_stride];

  MTLTextureDescriptor* uv_descriptor =
      [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                         width:uv_width
                                                        height:uv_height
                                                     mipmapped:NO];
  uv_descriptor.resourceOptions = options;
  uv_descriptor.usage = MTLTextureUsageShaderRead;
  slot.uv_texture = [slot.uv_buffer newTextureWithDescriptor:uv_descriptor
                                                     offset:0
                                                bytesPerRow:slot.uv_stride];
  if (slot.y_texture == nil || slot.uv_texture == nil) {
    slot.ReleaseResources();
    return false;
  }

  slot.width = width;
  slot.height = height;
  slot.chroma_444 = chroma_444;
  return true;
}

NSString* Nv12ShaderSource() {
  return @R"metal(
#include <metal_stdlib>
using namespace metal;

struct RasterData {
  float4 position [[position]];
  float2 texcoord;
};

vertex RasterData nv12_vertex(uint vertex_id [[vertex_id]]) {
  constexpr float2 positions[] = {
    float2(-1.0, -1.0), float2( 1.0, -1.0),
    float2(-1.0,  1.0), float2( 1.0,  1.0)
  };
  constexpr float2 texcoords[] = {
    float2(0.0, 1.0), float2(1.0, 1.0),
    float2(0.0, 0.0), float2(1.0, 0.0)
  };
  RasterData out;
  out.position = float4(positions[vertex_id], 0.0, 1.0);
  out.texcoord = texcoords[vertex_id];
  return out;
}

struct Nv12Color {
  uint full_range;
  uint bt709;
  float detail;
  uint upscale_mode;
  uint pixel_mode;
  uint point_sample;
  uint color_matrix;
  uint transfer;
  uint is_10bit;
  uint output_mode;
  float content_peak_nits;
  float edr_headroom;
};

static inline float pq_eotf_scalar(float pq) {
  constexpr float m1 = 2610.0 / 16384.0;
  constexpr float m2 = 2523.0 / 4096.0 * 128.0;
  constexpr float c1 = 3424.0 / 4096.0;
  constexpr float c2 = 2413.0 / 4096.0 * 32.0;
  constexpr float c3 = 2392.0 / 4096.0 * 32.0;
  float n = pow(clamp(pq, 0.0, 1.0), 1.0 / m2);
  float num = max(n - c1, 0.0);
  float den = max(c2 - c3 * n, 1e-6);
  return pow(num / den, 1.0 / m1);
}

static inline float3 pq_eotf(float3 pq) {
  return float3(pq_eotf_scalar(pq.r), pq_eotf_scalar(pq.g), pq_eotf_scalar(pq.b));
}

static inline float pq_oetf_scalar(float lin) {
  constexpr float m1 = 2610.0 / 16384.0;
  constexpr float m2 = 2523.0 / 4096.0 * 128.0;
  constexpr float c1 = 3424.0 / 4096.0;
  constexpr float c2 = 2413.0 / 4096.0 * 32.0;
  constexpr float c3 = 2392.0 / 4096.0 * 32.0;
  float y = pow(clamp(lin, 0.0, 1.0), m1);
  return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

static inline float hlg_inv_oetf_scalar(float e) {
  constexpr float a = 0.17883277;
  constexpr float b = 0.28466892;
  constexpr float c = 0.55991073;
  e = clamp(e, 0.0, 1.0);
  return (e <= 0.5) ? (e * e) / 3.0 : (exp((e - c) / a) + b) / 12.0;
}

static inline float3 hlg_to_linear_nits(float3 hlg) {
  float3 lin = float3(hlg_inv_oetf_scalar(hlg.r),
                      hlg_inv_oetf_scalar(hlg.g),
                      hlg_inv_oetf_scalar(hlg.b));
  float ys = dot(lin, float3(0.2627, 0.6780, 0.0593));
  float ootf = 1000.0 * pow(max(ys, 1e-6), 0.2);
  return lin * ootf;
}

// ITU-R BT.2390 EETF soft-shoulder roll-off in PQ domain.
static inline float bt2390_eetf(float e_pq, float src_peak_nits, float dst_peak_nits) {
  if (src_peak_nits <= dst_peak_nits + 1.0) {
    return clamp(e_pq, 0.0, 1.0);
  }
  float e_src_max = max(pq_oetf_scalar(src_peak_nits / 10000.0), 1e-5);
  float e_dst_max = pq_oetf_scalar(dst_peak_nits / 10000.0);
  float e1 = clamp(e_pq / e_src_max, 0.0, 1.0);
  float max_lum = clamp(e_dst_max / e_src_max, 0.01, 1.0);
  float ks = 1.5 * max_lum - 0.5;
  float e2 = e1;
  if (e1 > ks && ks < 1.0) {
    float span = max(1.0 - ks, 1e-5);
    float b = clamp((e1 - ks) / span, 0.0, 1.0);
    float b2 = b * b;
    float b3 = b2 * b;
    float h00 = 2.0 * b3 - 3.0 * b2 + 1.0;
    float h10 = b3 - 2.0 * b2 + b;
    float h01 = -2.0 * b3 + 3.0 * b2;
    e2 = h00 * ks + h10 * span + h01 * max_lum;
  }
  return clamp(e2 * e_src_max, 0.0, e_dst_max);
}

static inline float3 bt2020_to_bt709(float3 rgb2020) {
  float3 rgb709 = float3(
      dot(rgb2020, float3( 1.6604910, -0.5876411, -0.0728499)),
      dot(rgb2020, float3(-0.1245505,  1.1328999, -0.0083494)),
      dot(rgb2020, float3(-0.0181508, -0.1005789,  1.1187297)));
  float lowest = min(rgb709.r, min(rgb709.g, rgb709.b));
  if (lowest < 0.0) {
    float lum = dot(rgb709, float3(0.2126, 0.7152, 0.0722));
    if (lum <= 0.0) {
      rgb709 = float3(0.0);
    } else {
      float scale = lum / (lum - lowest);
      rgb709 = mix(float3(lum), rgb709, scale);
    }
  }
  return saturate(rgb709);
}

static inline float3 bt709_to_bt2020(float3 rgb709) {
  return max(float3(
      dot(rgb709, float3(0.6274040, 0.3292820, 0.0433136)),
      dot(rgb709, float3(0.0690970, 0.9195400, 0.0113612)),
      dot(rgb709, float3(0.0163916, 0.0880132, 0.8955950))), float3(0.0));
}

static inline float3 linear_to_srgb(float3 lin) {
  lin = saturate(lin);
  float3 lo = 12.92 * lin;
  float3 hi = 1.055 * pow(max(lin, float3(0.0031308)), float3(1.0 / 2.4)) - 0.055;
  return select(hi, lo, lin <= float3(0.0031308));
}

static inline float3 srgb_to_linear(float3 srgb) {
  srgb = saturate(srgb);
  float3 lo = srgb / 12.92;
  float3 hi = pow(max((srgb + 0.055) / 1.055, float3(0.0)), float3(2.4));
  return select(hi, lo, srgb <= float3(0.04045));
}

static inline float3 map_linear2020_nits_bt2390(float3 rgb_nits, float src_peak, float dst_peak) {
  rgb_nits = max(rgb_nits, float3(0.0));
  if (src_peak <= dst_peak + 1.0) {
    return min(rgb_nits, float3(dst_peak));
  }
  float max_c = max(rgb_nits.r, max(rgb_nits.g, rgb_nits.b));
  if (max_c <= 1e-5) {
    return float3(0.0);
  }
  float pq_max = pq_oetf_scalar(max_c / 10000.0);
  float pq_mapped = bt2390_eetf(pq_max, src_peak, dst_peak);
  float mapped_max_nits = pq_eotf_scalar(pq_mapped) * 10000.0;
  float scale = mapped_max_nits / max_c;
  return min(rgb_nits * scale, float3(dst_peak));
}

// Full 9-tap bilinear-optimized Catmull-Rom Bicubic sampler covering all 16
// texels of the 4x4 support (including all 4 diagonal corner terms). Works
// uniformly for luma, full-res 4:4:4 chroma, subsampled 4:2:0 chroma, and BGRA.
static inline float4 sample_catmull_rom_9tap(
    texture2d<float, access::sample> tex, sampler s, float2 uv) {
  float2 tex_size = max(float2(float(tex.get_width()),
                               float(tex.get_height())),
                        float2(1.0));
  float2 inv_tex_size = float2(1.0) / tex_size;
  float2 sample_pos = uv * tex_size;
  float2 p1 = floor(sample_pos - 0.5);
  float2 f = (sample_pos - 0.5) - p1;
  float2 f2 = f * f;

  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  float2 w1 = 1.0 + f2 * (-2.5 + 1.5 * f);
  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  float2 w3 = f2 * (-0.5 + 0.5 * f);

  float2 w12 = w1 + w2;
  float2 offset12 = w2 / max(w12, float2(1e-6));

  float2 min_tc = inv_tex_size * 0.5;
  float2 max_tc = float2(1.0) - min_tc;
  float2 tc0 = clamp((p1 - 0.5) * inv_tex_size, min_tc, max_tc);
  float2 tc12 = clamp((p1 + 0.5 + offset12) * inv_tex_size, min_tc, max_tc);
  float2 tc3 = clamp((p1 + 2.5) * inv_tex_size, min_tc, max_tc);

  float4 row0 = tex.sample(s, float2(tc0.x,  tc0.y))  * w0.x
              + tex.sample(s, float2(tc12.x, tc0.y))  * w12.x
              + tex.sample(s, float2(tc3.x,  tc0.y))  * w3.x;
  float4 row1 = tex.sample(s, float2(tc0.x,  tc12.y)) * w0.x
              + tex.sample(s, float2(tc12.x, tc12.y)) * w12.x
              + tex.sample(s, float2(tc3.x,  tc12.y)) * w3.x;
  float4 row2 = tex.sample(s, float2(tc0.x,  tc3.y))  * w0.x
              + tex.sample(s, float2(tc12.x, tc3.y))  * w12.x
              + tex.sample(s, float2(tc3.x,  tc3.y))  * w3.x;
  return row0 * w0.y + row1 * w12.y + row2 * w3.y;
}

// Desktop text-friendly bounded sharpening using an independent 1-texel
// 8-neighborhood plus the nearest source texel. Unlike classic CAS
// min(min_luma, 1 - max_luma), this stays fully active on #FFFFFF white and
// #000000 black desktop backgrounds while bounding overshoot to <= 0.025 so
// 1px strokes sharpen crisply with zero dark/light ringing halos.
static inline float desktop_bounded_sharpen(
    float y_base, float y_nearest,
    float y_n, float y_s, float y_w, float y_e,
    float y_nw, float y_ne, float y_sw, float y_se,
    float strength) {
  if (strength <= 0.0) {
    return y_base;
  }
  float min_cross = min(y_base, min(min(y_n, y_s), min(y_w, y_e)));
  float max_cross = max(y_base, max(max(y_n, y_s), max(y_w, y_e)));
  float min_diag = min(min(y_nw, y_ne), min(y_sw, y_se));
  float max_diag = max(max(y_nw, y_ne), max(y_sw, y_se));
  float min_n = min(min(min_cross, min_diag), y_nearest);
  float max_n = max(max(max_cross, max_diag), y_nearest);

  float contrast = max_n - min_n;
  float edge_gate = smoothstep(0.02, 0.14, contrast);

  float ring_avg = (2.0 * (y_n + y_s + y_w + y_e) +
                    (y_nw + y_ne + y_sw + y_se)) * (1.0 / 12.0);
  float hp = y_base - ring_avg;

  float candidate = y_base + hp * (strength * edge_gate);
  float max_overshoot = min(0.025, 0.025 * contrast * clamp(strength, 0.0, 1.0));
  float lo = max(0.0, min_n - max_overshoot);
  float hi = min(1.0, max_n + max_overshoot);
  return clamp(candidate, lo, hi);
}

fragment half4 nv12_fragment(
    RasterData in [[stage_in]],
    texture2d<float, access::sample> y_texture [[texture(0)]],
    texture2d<float, access::sample> uv_texture [[texture(1)]],
    constant Nv12Color& color [[buffer(0)]]) {
  constexpr sampler video_sampler(coord::normalized,
                                  address::clamp_to_edge,
                                  filter::linear);
  constexpr sampler point_sampler(coord::normalized,
                                  address::clamp_to_edge,
                                  filter::nearest);

  // pixel_mode == 1u: zero-copy BGRA/RGB texture (hardware swizzled to RGB).
  if (color.pixel_mode == 1u) {
    float3 rgb;
    if (color.upscale_mode == 2u) {
      rgb = saturate(sample_catmull_rom_9tap(y_texture, video_sampler, in.texcoord).rgb);
      if (color.detail > 0.0) {
        const float3 luma_w = float3(0.2126, 0.7152, 0.0722);
        float lc = dot(rgb, luma_w);
        float l_near = dot(y_texture.sample(point_sampler, in.texcoord).rgb, luma_w);
        float ln = dot(y_texture.sample(video_sampler, in.texcoord, int2( 0, -1)).rgb, luma_w);
        float ls = dot(y_texture.sample(video_sampler, in.texcoord, int2( 0,  1)).rgb, luma_w);
        float lw = dot(y_texture.sample(video_sampler, in.texcoord, int2(-1,  0)).rgb, luma_w);
        float le = dot(y_texture.sample(video_sampler, in.texcoord, int2( 1,  0)).rgb, luma_w);
        float lnw = dot(y_texture.sample(video_sampler, in.texcoord, int2(-1, -1)).rgb, luma_w);
        float lne = dot(y_texture.sample(video_sampler, in.texcoord, int2( 1, -1)).rgb, luma_w);
        float lsw = dot(y_texture.sample(video_sampler, in.texcoord, int2(-1,  1)).rgb, luma_w);
        float lse = dot(y_texture.sample(video_sampler, in.texcoord, int2( 1,  1)).rgb, luma_w);
        float sharp_luma = desktop_bounded_sharpen(
            lc, l_near, ln, ls, lw, le, lnw, lne, lsw, lse, color.detail);
        rgb = saturate(rgb + float3(sharp_luma - lc));
      }
    } else {
      rgb = color.point_sample
          ? y_texture.sample(point_sampler, in.texcoord).rgb
          : y_texture.sample(video_sampler, in.texcoord).rgb;
    }
    if (color.output_mode == 1u) {
      return half4(half3(bt709_to_bt2020(srgb_to_linear(rgb))), 1.0h);
    }
    return half4(half3(saturate(rgb)), 1.0h);
  }

  // pixel_mode == 0u: bi-planar YCbCr (4:2:0 NV12/P010 or full-res 4:4:4 NV24).
  float y;
  // Mode 2 (fractional physical-pixel enlargement): full 9-tap Catmull-Rom
  // Bicubic luma followed by independent 1-texel 8-neighbor bounded desktop
  // text sharpening when color.detail > 0. Mode 0/1: untouched single fetch
  // (point_sampler when 1:1 or exact integer multiple, linear otherwise).
  if (color.upscale_mode == 2u) {
    y = saturate(sample_catmull_rom_9tap(y_texture, video_sampler, in.texcoord).r);
    if (color.detail > 0.0) {
      float y_near = y_texture.sample(point_sampler, in.texcoord).r;
      float y_n = y_texture.sample(video_sampler, in.texcoord, int2( 0, -1)).r;
      float y_s = y_texture.sample(video_sampler, in.texcoord, int2( 0,  1)).r;
      float y_w = y_texture.sample(video_sampler, in.texcoord, int2(-1,  0)).r;
      float y_e = y_texture.sample(video_sampler, in.texcoord, int2( 1,  0)).r;
      float y_nw = y_texture.sample(video_sampler, in.texcoord, int2(-1, -1)).r;
      float y_ne = y_texture.sample(video_sampler, in.texcoord, int2( 1, -1)).r;
      float y_sw = y_texture.sample(video_sampler, in.texcoord, int2(-1,  1)).r;
      float y_se = y_texture.sample(video_sampler, in.texcoord, int2( 1,  1)).r;
      y = desktop_bounded_sharpen(
          y, y_near, y_n, y_s, y_w, y_e, y_nw, y_ne, y_sw, y_se, color.detail);
    }
  } else {
    y = color.point_sample
        ? y_texture.sample(point_sampler, in.texcoord).r
        : y_texture.sample(video_sampler, in.texcoord).r;
  }
  // Chroma sampling: use bit-exact nearest for 1:1 / integer full-res 4:4:4;
  // use full 9-tap Catmull-Rom for fractional enlargement (both 4:4:4 and
  // 4:2:0, using uv_texture's actual dimensions) as well as integer-magnified
  // 4:2:0 chroma so ClearType subpixel text edges stay crisp without color blur.
  const bool full_res_uv =
      uv_texture.get_width() == y_texture.get_width() &&
      uv_texture.get_height() == y_texture.get_height();
  float2 uv_raw;
  if (color.point_sample != 0u && full_res_uv) {
    uv_raw = uv_texture.sample(point_sampler, in.texcoord).rg;
  } else if (color.upscale_mode == 2u ||
             (color.upscale_mode == 1u && !full_res_uv)) {
    uv_raw = saturate(
        sample_catmull_rom_9tap(uv_texture, video_sampler, in.texcoord).rg);
  } else {
    uv_raw = uv_texture.sample(video_sampler, in.texcoord).rg;
  }
  float2 uv;
  if (color.is_10bit != 0u) {
    // 10-bit MSB-aligned P010 / 'x420' / 'xf20' sampled via R16Unorm/RG16Unorm:
    // code10 << 6 mapped onto [0, 65535].
    uv = uv_raw - float2(32768.0 / 65535.0);
    if (color.full_range == 0u) {
      y = (y - (4096.0 / 65535.0)) * (65535.0 / 56064.0);
      uv *= (65535.0 / 57344.0);
    } else {
      y *= (65535.0 / 65472.0);
      uv *= (65535.0 / 65472.0);
    }
  } else {
    uv = uv_raw - float2(128.0 / 255.0);
    if (color.full_range == 0u) {
      y = (y - (16.0 / 255.0)) * (255.0 / 219.0);
      uv *= (255.0 / 224.0);
    }
  }

  float3 rgb;
  if (color.color_matrix == 2u) {
    // ITU-R BT.2020 Non-Constant Luminance
    rgb = float3(
        y + 1.4746 * uv.y,
        y - 0.164553 * uv.x - 0.571353 * uv.y,
        y + 1.8814 * uv.x);
  } else if (color.color_matrix == 1u || color.bt709 != 0u) {
    // ITU-R BT.709
    rgb = float3(
        y + 1.5748 * uv.y,
        y - 0.187324 * uv.x - 0.468124 * uv.y,
        y + 1.8556 * uv.x);
  } else {
    // ITU-R BT.601
    rgb = float3(
        y + 1.402 * uv.y,
        y - .344136 * uv.x - .714136 * uv.y,
        y + 1.772 * uv.x);
  }
  rgb = saturate(rgb);

  if (color.transfer != 0u) {
    constexpr float kRefWhiteNits = 203.0;
    float3 linear_2020_nits = (color.transfer == 1u)
        ? (pq_eotf(rgb) * 10000.0)
        : hlg_to_linear_nits(rgb);
    float src_peak = clamp(color.content_peak_nits, kRefWhiteNits, 10000.0);
    if (color.output_mode == 1u) {
      // Native macOS EDR output (MTLPixelFormatRGBA16Float, ExtendedLinearITUR_2020):
      // 1.0 == referenceWhite (203 nits). Apply gentle BT.2390 shoulder only if
      // content peak exceeds live display EDR headroom.
      float edr_peak_nits = max(color.edr_headroom, 1.0) * kRefWhiteNits;
      float3 mapped_nits = map_linear2020_nits_bt2390(
          linear_2020_nits, src_peak, edr_peak_nits);
      return half4(half3(mapped_nits / kRefWhiteNits), 1.0h);
    }
    // SDR screen: BT.2390 soft-shoulder Tone-Map -> BT.2020->BT.709 -> sRGB OETF.
    float3 mapped_nits = map_linear2020_nits_bt2390(
        linear_2020_nits, src_peak, kRefWhiteNits);
    float3 lin_709 = bt2020_to_bt709(mapped_nits / kRefWhiteNits);
    return half4(half3(linear_to_srgb(lin_709)), 1.0h);
  }

  if (color.output_mode == 1u) {
    // Transient SDR frame rendered on an FP16 ExtendedLinearITUR_2020 drawable.
    float3 lin = srgb_to_linear(rgb);
    float3 lin_2020 = (color.color_matrix == 2u) ? lin : bt709_to_bt2020(lin);
    return half4(half3(lin_2020), 1.0h);
  }
  return half4(half3(rgb), 1.0h);
}
)metal";
}

}  // namespace

bool ConfigureDetachedDisplayTab(void* slint_view, const std::string& label,
                                 const std::string& full_name, const std::string& fullscreen_label) {
  @autoreleasepool {
    NSWindow* window = ((__bridge NSView*)slint_view).window;
    if (!window.contentView.superview || !(window.styleMask & NSWindowStyleMaskTitled)) return false;
    CrossDeskStreamTitleView* title = nil;
    for (NSTitlebarAccessoryViewController* controller in window.titlebarAccessoryViewControllers) {
      if ([controller.view isKindOfClass:CrossDeskStreamTitleView.class]) {
        title = static_cast<CrossDeskStreamTitleView*>(controller.view);
        break;
      }
    }
    if (!title) {
      ConfigureStreamWindowChrome(window);
      title = static_cast<CrossDeskStreamTitleView*>(InstallStreamTitlebar(window).view);
    }
    [title setDisplays:{label} fullNames:{full_name} selected:0 canOpen:NO openLabel:{} openHelp:{} activate:{}];
    [title addDetachedFullscreenButton:[NSString stringWithUTF8String:fullscreen_label.c_str()]];
    return true;
  }
}

void ToggleMacDisplayWindowFullscreen(void* slint_view) {
  [((__bridge NSView*)slint_view).window toggleFullScreen:nil];
}

struct MacMetalVideoRenderer::Impl {
  struct DirectScanoutStatsState
      : std::enable_shared_from_this<DirectScanoutStatsState> {
    std::mutex mutex;
    VideoRenderer::DirectScanoutStatsOverlay latest_overlay;
    std::atomic<bool> alive{true};
    std::atomic<bool> direct_scanout_active{false};
    std::atomic<bool> panel_visible_atomic{false};

    // Main-thread only AppKit state.
    __weak NSView* slint_view = nil;
    __weak NSWindow* observed_window = nil;
    __weak NSWindow* attached_parent = nil;
    CrossDeskStatsOverlayPanel* __strong panel = nil;
    CrossDeskStatsOverlayView* __strong view = nil;
    NSMutableArray<id<NSObject>>* __strong observers = nil;
    VideoRenderer::DirectScanoutStatsOverlay rendered_overlay;
    NSSize card_size = NSZeroSize;

    void RemoveObserversOnMainThread() {
      if (observers == nil) {
        observed_window = nil;
        return;
      }
      NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
      for (id<NSObject> token in observers) {
        [center removeObserver:token];
      }
      [observers removeAllObjects];
      observers = nil;
      observed_window = nil;
    }

    void InstallObserversOnMainThread(NSWindow* window) {
      NSWindow* current_observed = observed_window;
      if (current_observed == window && observers != nil) return;
      RemoveObserversOnMainThread();
      if (window == nil) return;
      observed_window = window;
      NSMutableArray<id<NSObject>>* observer_list = [NSMutableArray array];
      observers = observer_list;
      NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
      std::weak_ptr<DirectScanoutStatsState> weak_state = shared_from_this();

      const auto add_observer = [center, observer_list, weak_state](
                                    NSNotificationName name, id object,
                                    bool force_hide) {
        std::weak_ptr<DirectScanoutStatsState> callback_weak = weak_state;
        id<NSObject> token = [center addObserverForName:name
                                                 object:object
                                                  queue:nil
                                             usingBlock:^(NSNotification*) {
          if ([NSThread isMainThread]) {
            if (auto locked = callback_weak.lock()) {
              if (force_hide) {
                locked->HidePanelOnMainThread();
              } else {
                locked->SyncOnMainThread();
              }
            }
            return;
          }
          std::weak_ptr<DirectScanoutStatsState> async_weak = callback_weak;
          dispatch_async(dispatch_get_main_queue(), ^{
            @autoreleasepool {
              if (auto locked = async_weak.lock()) {
                if (force_hide) {
                  locked->HidePanelOnMainThread();
                } else {
                  locked->SyncOnMainThread();
                }
              }
            }
          });
        }];
        if (token != nil) {
          [observer_list addObject:token];
        }
      };

      NSApplication* app = NSApplication.sharedApplication;
      add_observer(NSWindowWillExitFullScreenNotification, window, true);
      add_observer(NSWindowDidExitFullScreenNotification, window, true);
      add_observer(NSWindowDidResignKeyNotification, window, true);
      add_observer(NSWindowWillMiniaturizeNotification, window, true);
      add_observer(NSWindowDidMiniaturizeNotification, window, true);
      add_observer(NSWindowWillCloseNotification, window, true);
      if (app != nil) {
        add_observer(NSApplicationDidResignActiveNotification, app, true);
      }

      add_observer(NSWindowDidBecomeKeyNotification, window, false);
      add_observer(NSWindowDidResizeNotification, window, false);
      add_observer(NSWindowDidMoveNotification, window, false);
      add_observer(NSWindowDidChangeOcclusionStateNotification, window, false);
      if (app != nil) {
        add_observer(NSApplicationDidBecomeActiveNotification, app, false);
      }
    }

    void AttachViewOnMainThread(NSView* view_to_attach) {
      slint_view = view_to_attach;
      InstallObserversOnMainThread(view_to_attach.window);
      SyncOnMainThread();
    }

    void HidePanelOnMainThread() {
      panel_visible_atomic.store(false, std::memory_order_release);
      NSWindow* strong_attached = attached_parent;
      if (panel == nil) {
        attached_parent = nil;
        return;
      }
      NSWindow* current_parent = panel.parentWindow ?: strong_attached;
      if (current_parent != nil) {
        [current_parent removeChildWindow:panel];
      }
      attached_parent = nil;
      [panel orderOut:nil];
    }

    void DetachOnMainThread() {
      direct_scanout_active.store(false, std::memory_order_release);
      RemoveObserversOnMainThread();
      HidePanelOnMainThread();
      if (panel != nil) {
        [panel close];
        panel = nil;
      }
      view = nil;
      slint_view = nil;
      rendered_overlay = {};
      card_size = NSZeroSize;
    }

    static void DetachState(const std::shared_ptr<DirectScanoutStatsState>& state,
                            bool mark_dead) {
      if (!state) return;
      if (mark_dead) {
        state->alive.store(false, std::memory_order_release);
      }
      state->direct_scanout_active.store(false, std::memory_order_release);
      if ([NSThread isMainThread]) {
        @autoreleasepool {
          state->DetachOnMainThread();
        }
        return;
      }
      std::shared_ptr<DirectScanoutStatsState> cleanup = state;
      dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
          cleanup->DetachOnMainThread();
        }
      });
    }

    void RepositionPanelOnMainThread(NSWindow* parent) {
      if (panel == nil || parent == nil ||
          card_size.width <= 0.0 || card_size.height <= 0.0) {
        return;
      }
      NSView* content = parent.contentView;
      const NSRect anchor_screen = content != nil
          ? [parent convertRectToScreen:
                [content convertRect:content.bounds toView:nil]]
          : parent.frame;
      constexpr CGFloat kOverlayMargin = 16.0;
      const CGFloat x = std::max(
          NSMinX(anchor_screen) + kOverlayMargin,
          NSMaxX(anchor_screen) - card_size.width - kOverlayMargin);
      const CGFloat y = std::max(
          NSMinY(anchor_screen) + kOverlayMargin,
          NSMaxY(anchor_screen) - card_size.height - kOverlayMargin);
      const NSRect target_frame = NSMakeRect(
          std::round(x), std::round(y), card_size.width, card_size.height);
      if (!NSEqualRects(panel.frame, target_frame)) {
        [panel setFrame:target_frame display:YES];
      }
    }

    void SyncOnMainThread() {
      if (!alive.load(std::memory_order_acquire)) {
        DetachOnMainThread();
        return;
      }
      VideoRenderer::DirectScanoutStatsOverlay overlay;
      {
        std::lock_guard lock(mutex);
        overlay = latest_overlay;
      }
      NSView* host_view = slint_view;
      NSWindow* parent = host_view.window;
      NSWindow* current_observed = observed_window;
      if (parent != current_observed) {
        InstallObserversOnMainThread(parent);
      }
      const bool parent_fullscreen =
          host_view != nil &&
          parent != nil &&
          (parent.styleMask & NSWindowStyleMaskFullScreen) != 0 &&
          !IsStreamWindowFullscreenTransitioning((__bridge void*)host_view);
      const bool parent_active_visible =
          parent != nil &&
          NSApplication.sharedApplication.isActive &&
          parent.isVisible &&
          !parent.isMiniaturized &&
          parent.isKeyWindow &&
          (parent.occlusionState & NSWindowOcclusionStateVisible) != 0;
      const bool has_content =
          !overlay.rows.empty() || !overlay.header_text.empty();
      const bool should_show =
          direct_scanout_active.load(std::memory_order_acquire) &&
          overlay.visible &&
          has_content &&
          host_view != nil &&
          parent_fullscreen &&
          parent_active_visible;
      if (!should_show) {
        HidePanelOnMainThread();
        return;
      }

      if (panel == nil) {
        panel = [[CrossDeskStatsOverlayPanel alloc]
            initWithContentRect:NSMakeRect(0, 0, 220, 120)
                      styleMask:(NSWindowStyleMaskBorderless |
                                 NSWindowStyleMaskNonactivatingPanel)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        panel.ignoresMouseEvents = YES;
        panel.opaque = NO;
        panel.backgroundColor = [NSColor clearColor];
        panel.hasShadow = NO;
        panel.hidesOnDeactivate = YES;
        panel.releasedWhenClosed = NO;
        panel.animationBehavior = NSWindowAnimationBehaviorNone;
        panel.collectionBehavior =
            NSWindowCollectionBehaviorFullScreenAuxiliary |
            NSWindowCollectionBehaviorTransient |
            NSWindowCollectionBehaviorIgnoresCycle;
        view = [[CrossDeskStatsOverlayView alloc]
            initWithFrame:panel.contentView.bounds];
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        panel.contentView = view;
      }

      if (rendered_overlay != overlay ||
          card_size.width <= 0.0 || card_size.height <= 0.0) {
        card_size = [view updateOverlay:overlay];
        rendered_overlay = overlay;
        if (card_size.width <= 0.0 || card_size.height <= 0.0) {
          HidePanelOnMainThread();
          return;
        }
      }

      RepositionPanelOnMainThread(parent);

      NSWindow* strong_attached = attached_parent;
      NSWindow* current_parent = panel.parentWindow ?: strong_attached;
      if (current_parent != nil && current_parent != parent) {
        [current_parent removeChildWindow:panel];
        attached_parent = nil;
      }
      bool needs_order_front = !panel.isVisible;
      if (panel.parentWindow != parent) {
        [parent addChildWindow:panel ordered:NSWindowAbove];
        attached_parent = parent;
        needs_order_front = true;
      }
      if (needs_order_front) {
        [panel orderFront:nil];
      }
      panel_visible_atomic.store(true, std::memory_order_release);
    }
  };

  struct DirectScanoutControlHandleState
      : std::enable_shared_from_this<DirectScanoutControlHandleState> {
    std::mutex mutex;
    VideoRenderer::ControlHandleOverlay latest_overlay;
    std::atomic<bool> alive{true};
    std::atomic<bool> direct_scanout_active{false};
    std::atomic<bool> panel_visible_atomic{false};
    std::atomic<bool> has_valid_overlay_atomic{false};

    // Main-thread only AppKit state.
    __weak NSView* slint_view = nil;
    __weak NSWindow* observed_window = nil;
    __weak NSWindow* attached_parent = nil;
    CrossDeskControlHandlePanel* __strong panel = nil;
    CrossDeskControlHandleView* __strong view = nil;
    NSMutableArray<id<NSObject>>* __strong observers = nil;
    NSMutableArray<id<NSObject>>* __strong workspace_observers = nil;
    bool has_rendered_placement = false;

    void RemoveObserversOnMainThread() {
      if (observers != nil) {
        NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
        for (id<NSObject> token in observers) {
          [center removeObserver:token];
        }
        [observers removeAllObjects];
        observers = nil;
      }
      if (workspace_observers != nil) {
        NSNotificationCenter* ws_center =
            NSWorkspace.sharedWorkspace.notificationCenter;
        for (id<NSObject> token in workspace_observers) {
          [ws_center removeObserver:token];
        }
        [workspace_observers removeAllObjects];
        workspace_observers = nil;
      }
      observed_window = nil;
    }

    void InstallObserversOnMainThread(NSWindow* window) {
      NSWindow* current_observed = observed_window;
      if (current_observed == window && observers != nil) return;
      RemoveObserversOnMainThread();
      if (window == nil) return;
      observed_window = window;
      NSMutableArray<id<NSObject>>* observer_list = [NSMutableArray array];
      observers = observer_list;
      NSMutableArray<id<NSObject>>* ws_observer_list = [NSMutableArray array];
      workspace_observers = ws_observer_list;
      NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
      NSNotificationCenter* ws_center =
          NSWorkspace.sharedWorkspace.notificationCenter;
      std::weak_ptr<DirectScanoutControlHandleState> weak_state =
          shared_from_this();

      const auto add_observer = [weak_state](
                                    NSNotificationCenter* target_center,
                                    NSMutableArray<id<NSObject>>* list,
                                    NSNotificationName name, id object,
                                    bool force_hide) {
        if (target_center == nil) return;
        std::weak_ptr<DirectScanoutControlHandleState> callback_weak =
            weak_state;
        id<NSObject> token = [target_center
            addObserverForName:name
                        object:object
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      if ([NSThread isMainThread]) {
                        if (auto locked = callback_weak.lock()) {
                          if (force_hide) {
                            locked->HidePanelOnMainThread();
                          } else {
                            locked->SyncOnMainThread();
                          }
                        }
                        return;
                      }
                      std::weak_ptr<DirectScanoutControlHandleState> async_weak =
                          callback_weak;
                      dispatch_async(dispatch_get_main_queue(), ^{
                        @autoreleasepool {
                          if (auto locked = async_weak.lock()) {
                            if (force_hide) {
                              locked->HidePanelOnMainThread();
                            } else {
                              locked->SyncOnMainThread();
                            }
                          }
                        }
                      });
                    }];
        if (token != nil) {
          [list addObject:token];
        }
      };

      NSApplication* app = NSApplication.sharedApplication;
      add_observer(center, observer_list, NSWindowWillExitFullScreenNotification,
                   window, true);
      add_observer(center, observer_list, NSWindowDidExitFullScreenNotification,
                   window, true);
      add_observer(center, observer_list, NSWindowDidResignKeyNotification,
                   window, true);
      add_observer(center, observer_list, NSWindowWillMiniaturizeNotification,
                   window, true);
      add_observer(center, observer_list, NSWindowDidMiniaturizeNotification,
                   window, true);
      add_observer(center, observer_list, NSWindowWillCloseNotification, window,
                   true);
      if (app != nil) {
        add_observer(center, observer_list,
                     NSApplicationDidResignActiveNotification, app, true);
      }

      add_observer(center, observer_list, NSWindowDidBecomeKeyNotification,
                   window, false);
      add_observer(center, observer_list, NSWindowDidResizeNotification, window,
                   false);
      add_observer(center, observer_list, NSWindowDidMoveNotification, window,
                   false);
      add_observer(center, observer_list, NSWindowDidChangeScreenNotification,
                   window, false);
      add_observer(center, observer_list,
                   NSWindowDidChangeBackingPropertiesNotification, window,
                   false);
      add_observer(center, observer_list,
                   NSWindowDidChangeOcclusionStateNotification, window, false);
      if (app != nil) {
        add_observer(center, observer_list,
                     NSApplicationDidBecomeActiveNotification, app, false);
      }

      // Hide immediately on display/system sleep and resync upon wake.
      add_observer(ws_center, ws_observer_list,
                   NSWorkspaceWillSleepNotification, nil, true);
      add_observer(ws_center, ws_observer_list,
                   NSWorkspaceScreensDidSleepNotification, nil, true);
      add_observer(ws_center, ws_observer_list, NSWorkspaceDidWakeNotification,
                   nil, false);
      add_observer(ws_center, ws_observer_list,
                   NSWorkspaceScreensDidWakeNotification, nil, false);
    }

    void AttachViewOnMainThread(NSView* view_to_attach) {
      slint_view = view_to_attach;
      InstallObserversOnMainThread(view_to_attach.window);
      SyncOnMainThread();
    }

    void HidePanelOnMainThread() {
      panel_visible_atomic.store(false, std::memory_order_release);
      NSWindow* strong_attached = attached_parent;
      if (panel == nil) {
        attached_parent = nil;
        return;
      }
      NSWindow* current_parent = panel.parentWindow ?: strong_attached;
      if (current_parent != nil) {
        [current_parent removeChildWindow:panel];
      }
      attached_parent = nil;
      [panel orderOut:nil];
    }

    void DetachOnMainThread() {
      direct_scanout_active.store(false, std::memory_order_release);
      RemoveObserversOnMainThread();
      HidePanelOnMainThread();
      if (panel != nil) {
        [panel close];
        panel = nil;
      }
      view = nil;
      slint_view = nil;
      has_rendered_placement = false;
    }

    static void DetachState(
        const std::shared_ptr<DirectScanoutControlHandleState>& state,
        bool mark_dead) {
      if (!state) return;
      if (mark_dead) {
        state->alive.store(false, std::memory_order_release);
      }
      state->direct_scanout_active.store(false, std::memory_order_release);
      if ([NSThread isMainThread]) {
        @autoreleasepool {
          state->DetachOnMainThread();
        }
        return;
      }
      std::shared_ptr<DirectScanoutControlHandleState> cleanup = state;
      dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
          cleanup->DetachOnMainThread();
        }
      });
    }

    void SyncOnMainThread() {
      if (!alive.load(std::memory_order_acquire)) {
        DetachOnMainThread();
        return;
      }
      VideoRenderer::ControlHandleOverlay overlay;
      {
        std::lock_guard lock(mutex);
        overlay = latest_overlay;
      }
      NSView* host_view = slint_view;
      NSWindow* parent = host_view.window;
      NSWindow* current_observed = observed_window;
      if (parent != current_observed) {
        InstallObserversOnMainThread(parent);
      }
      const bool parent_fullscreen =
          host_view != nil &&
          parent != nil &&
          (parent.styleMask & NSWindowStyleMaskFullScreen) != 0 &&
          !IsStreamWindowFullscreenTransitioning((__bridge void*)host_view);
      const bool parent_active_visible =
          parent != nil &&
          NSApplication.sharedApplication.isActive &&
          parent.isVisible &&
          !parent.isMiniaturized &&
          parent.isKeyWindow &&
          (parent.occlusionState & NSWindowOcclusionStateVisible) != 0;
      const bool should_show =
          direct_scanout_active.load(std::memory_order_acquire) &&
          overlay.IsValid() &&
          host_view != nil &&
          parent_fullscreen &&
          parent_active_visible;
      if (!should_show) {
        HidePanelOnMainThread();
        return;
      }

      NSView* content = parent.contentView;
      const NSRect anchor_screen =
          content != nil
              ? [parent convertRectToScreen:
                    [content convertRect:content.bounds toView:nil]]
              : parent.frame;
      const CGFloat backing_scale = (std::max)(
          static_cast<CGFloat>(1.0),
          static_cast<CGFloat>(parent.backingScaleFactor));
      const CrossDeskControlHandlePlacement placement =
          ComputeMacControlHandlePlacement(anchor_screen, overlay,
                                           backing_scale);
      if (!placement.valid) {
        HidePanelOnMainThread();
        return;
      }

      if (panel == nil) {
        panel = [[CrossDeskControlHandlePanel alloc]
            initWithContentRect:placement.panel_screen_frame
                      styleMask:(NSWindowStyleMaskBorderless |
                                 NSWindowStyleMaskNonactivatingPanel)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        panel.ignoresMouseEvents = YES;
        panel.opaque = NO;
        panel.backgroundColor = [NSColor clearColor];
        panel.hasShadow = NO;
        panel.hidesOnDeactivate = YES;
        panel.releasedWhenClosed = NO;
        panel.animationBehavior = NSWindowAnimationBehaviorNone;
        panel.collectionBehavior =
            NSWindowCollectionBehaviorFullScreenAuxiliary |
            NSWindowCollectionBehaviorTransient |
            NSWindowCollectionBehaviorIgnoresCycle;
        view = [[CrossDeskControlHandleView alloc]
            initWithFrame:panel.contentView.bounds];
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        panel.contentView = view;
        has_rendered_placement = false;
      }

      const BOOL content_dirty =
          [view updateCircleOffsetX:placement.circle_offset_x
                            offsetY:placement.circle_offset_y
                         circleSize:placement.circle_size];
      const bool frame_changed =
          !has_rendered_placement ||
          !NSEqualRects(panel.frame, placement.panel_screen_frame);
      const bool size_changed =
          !has_rendered_placement ||
          !NSEqualSizes(panel.frame.size, placement.panel_screen_frame.size);
      if (frame_changed) {
        if (size_changed) {
          view.needsDisplay = YES;
        }
        [panel setFrame:placement.panel_screen_frame
                display:(content_dirty || size_changed ? YES : NO)];
      } else if (content_dirty) {
        [view setNeedsDisplay:YES];
      }
      if (!has_rendered_placement ||
          std::abs(panel.alphaValue - placement.opacity) > 0.002) {
        panel.alphaValue = placement.opacity;
      }
      has_rendered_placement = true;

      NSWindow* strong_attached = attached_parent;
      NSWindow* current_parent = panel.parentWindow ?: strong_attached;
      if (current_parent != nil && current_parent != parent) {
        [current_parent removeChildWindow:panel];
        attached_parent = nil;
      }
      bool needs_order_front = !panel.isVisible;
      if (panel.parentWindow != parent) {
        [parent addChildWindow:panel ordered:NSWindowAbove];
        attached_parent = parent;
        needs_order_front = true;
      }
      if (needs_order_front) {
        [panel orderFront:nil];
      }
      panel_visible_atomic.store(true, std::memory_order_release);
    }
  };

  id<MTLDevice> device = nil;
  id<MTLCommandQueue> command_queue = nil;
  id<MTLRenderPipelineState> pipeline = nil;
  id<MTLRenderPipelineState> hdr_pipeline = nil;
  CVMetalTextureCacheRef texture_cache = nullptr;
  std::shared_ptr<SharedFrameState> frames =
      std::make_shared<SharedFrameState>();
  std::shared_ptr<DirectScanoutStatsState> stats_state =
      std::make_shared<DirectScanoutStatsState>();
  std::shared_ptr<DirectScanoutControlHandleState> control_handle_state =
      std::make_shared<DirectScanoutControlHandleState>();
  NSView* slint_view = nil;
  CrossDeskMetalVideoView* video_view = nil;
  NSLayoutConstraint* video_top = nil;
  NSTitlebarAccessoryViewController* title_accessory_controller = nil;
  CAMetalLayer* metal_layer = nil;
  NSMutableArray<CALayer*>* hidden_slint_layers = nil;
  NSMutableArray<id<NSObject>>* lifecycle_observers = nil;
  std::shared_ptr<std::atomic<bool>> observer_alive =
      std::make_shared<std::atomic<bool>>(true);
  double last_top_inset_points = 0.0;
  bool main_window_attached = true;
  bool direct_scanout_active = false;
  std::atomic<bool> direct_scanout_active_atomic{false};
  std::atomic<bool> direct_scanout_allowed{false};
  std::atomic<bool> attached{false};
  std::atomic<OSType> logged_native_pixel_format{0};
  std::atomic<uint64_t> native_submissions_since_flush{0};
  std::atomic<bool> native_fallback_logged{false};

  Impl() {
    @autoreleasepool {
      const char* requested = std::getenv("CROSSDESK_MACOS_VIDEO_RENDERER");
      const std::string_view mode = requested ? requested : "auto";
      if (mode == "software") {
        LOG_INFO("macOS Metal video disabled by CROSSDESK_MACOS_VIDEO_RENDERER, "
                 "using Slint pixel buffers");
        return;
      }
      if (!mode.empty() && mode != "auto" && mode != "cpu-upload") {
        LOG_WARN("Unknown CROSSDESK_MACOS_VIDEO_RENDERER '{}', using auto", mode);
      }

      device = MTLCreateSystemDefaultDevice();
      if (device == nil) {
        LOG_ERROR("Metal video renderer unavailable: no Metal device");
        return;
      }
      command_queue = [device newCommandQueue];
      if (command_queue == nil) {
        LOG_ERROR("Metal video renderer unavailable: command queue creation failed");
        return;
      }
      if (mode == "cpu-upload") {
        LOG_INFO("macOS native CVPixelBuffer textures disabled by "
                 "CROSSDESK_MACOS_VIDEO_RENDERER, using CPU NV12 upload to Metal");
      } else {
        const CVReturn cache_status = CVMetalTextureCacheCreate(
            kCFAllocatorDefault, nullptr, device, nullptr, &texture_cache);
        if (cache_status != kCVReturnSuccess || !texture_cache) {
          LOG_WARN("Metal CV texture cache unavailable ({}), using CPU NV12 upload",
                   cache_status);
        }
      }

      NSError* library_error = nil;
      id<MTLLibrary> library =
          [device newLibraryWithSource:Nv12ShaderSource()
                               options:nil
                                 error:&library_error];
      if (library == nil) {
        const char* message = library_error.localizedDescription.UTF8String;
        LOG_ERROR("Metal NV12 shader compilation failed: {}",
                  message ? message : "unknown error");
        return;
      }

      id<MTLFunction> vertex = [library newFunctionWithName:@"nv12_vertex"];
      id<MTLFunction> fragment =
          [library newFunctionWithName:@"nv12_fragment"];
      MTLRenderPipelineDescriptor* descriptor =
          [[MTLRenderPipelineDescriptor alloc] init];
      descriptor.label = @"CrossDeck NV12";
      descriptor.vertexFunction = vertex;
      descriptor.fragmentFunction = fragment;
      // Render directly into the single-sample CAMetalLayer drawable.
      descriptor.rasterSampleCount = NSUInteger{1};
      descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

      NSError* pipeline_error = nil;
      pipeline = [device newRenderPipelineStateWithDescriptor:descriptor
                                                        error:&pipeline_error];
      if (pipeline == nil) {
        const char* message = pipeline_error.localizedDescription.UTF8String;
        LOG_ERROR("Metal NV12 pipeline creation failed: {}",
                  message ? message : "unknown error");
        return;
      }

      // Companion RGBA16Float pipeline for native macOS EDR HDR10 output.
      descriptor.label = @"CrossDeck HDR10 EDR";
      descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
      NSError* hdr_pipeline_error = nil;
      hdr_pipeline = [device newRenderPipelineStateWithDescriptor:descriptor
                                                            error:&hdr_pipeline_error];
      if (hdr_pipeline == nil) {
        const char* message = hdr_pipeline_error.localizedDescription.UTF8String;
        LOG_WARN("Metal HDR10 EDR pipeline unavailable (will use SDR tone-mapping): {}",
                 message ? message : "unknown error");
      }

      dispatch_queue_attr_t queue_attr =
          dispatch_queue_attr_make_with_autorelease_frequency(
              dispatch_queue_attr_make_with_qos_class(
                  DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0),
              DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
      frames->command_queue = command_queue;
      frames->pipeline = pipeline;
      frames->hdr_pipeline = hdr_pipeline;
      frames->srgb_colorspace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      frames->edr_colorspace =
          CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearITUR_2020);
      frames->render_queue =
          dispatch_queue_create("io.crossdeck.metal.render", queue_attr);
      if (frames->render_queue != nil) {
        dispatch_queue_set_specific(
            frames->render_queue, kRenderQueueSpecificKey,
            const_cast<void*>(kRenderQueueSpecificKey), nullptr);
      }

      // Seed initial local display EDR capability from the main screen.
      bool initial_hdr = false;
      float initial_headroom = 1.0f;
      QueryScreenEdrState(nil, &initial_hdr, &initial_headroom);
      frames->local_display_hdr_capable = initial_hdr;
      frames->local_display_edr_headroom = initial_headroom;
      frames->local_display_hdr_capable_atomic.store(initial_hdr,
                                                     std::memory_order_release);
    }
  }

  ~Impl() {
    if (observer_alive) {
      observer_alive->store(false, std::memory_order_release);
    }
    if (stats_state) {
      stats_state->alive.store(false, std::memory_order_release);
    }
    if (control_handle_state) {
      control_handle_state->alive.store(false, std::memory_order_release);
    }
    DetachViews();
    DirectScanoutStatsState::DetachState(stats_state, /*mark_dead=*/true);
    DirectScanoutControlHandleState::DetachState(control_handle_state,
                                                 /*mark_dead=*/true);
    stats_state.reset();
    control_handle_state.reset();
    frames.reset();
    if (texture_cache) {
      CVMetalTextureCacheFlush(texture_cache, 0);
      CFRelease(texture_cache);
      texture_cache = nullptr;
    }
  }

  void RemoveLifecycleObserversOnMainThread() {
    if (lifecycle_observers == nil) return;
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    for (id<NSObject> token in lifecycle_observers) {
      [center removeObserver:token];
    }
    [lifecycle_observers removeAllObjects];
    lifecycle_observers = nil;
  }

  void ExitDirectScanoutOnMainThread() {
    const bool restored = ApplyDirectScanoutOnMainThread(false);
    uint64_t dispatch_epoch = 0;
    std::function<void()> notify;
    {
      std::lock_guard lock(frames->mutex);
      if (restored || frames->direct_scanout_active) {
        frames->direct_scanout_active = false;
        ++frames->geometry_generation;
        frames->allow_cached_redraw = true;
        frames->native_surface_needs_redraw->store(
            true, std::memory_order_release);
        dispatch_epoch = frames->TryScheduleLocked(true);
        notify = frames->notify_ui;
      }
    }
    DispatchRender(frames, dispatch_epoch);
    if (notify) notify();
  }

  void InstallLifecycleObserversOnMainThread(NSWindow* window) {
    RemoveLifecycleObserversOnMainThread();
    if (window == nil) return;
    observer_alive = std::make_shared<std::atomic<bool>>(true);
    NSMutableArray<id<NSObject>>* observer_list = [NSMutableArray array];
    lifecycle_observers = observer_list;
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    std::weak_ptr<std::atomic<bool>> weak_alive = observer_alive;
    std::shared_ptr<SharedFrameState> shared_frames = frames;
    Impl* self_ptr = this;

    const auto add_observer = [center, observer_list, weak_alive, shared_frames,
                               self_ptr](NSNotificationName name, id object,
                                         bool force_exit) {
      std::weak_ptr<std::atomic<bool>> callback_weak = weak_alive;
      std::shared_ptr<SharedFrameState> callback_frames = shared_frames;
      Impl* callback_self = self_ptr;
      id<NSObject> token = [center
          addObserverForName:name
                      object:object
                       queue:nil
                  usingBlock:^(NSNotification*) {
                    auto execute_on_main =
                        [](const std::weak_ptr<std::atomic<bool>>& alive_ref,
                           const std::shared_ptr<SharedFrameState>& state,
                           Impl* target_impl, bool exit_scanout) {
                          auto alive = alive_ref.lock();
                          if (!alive ||
                              !alive->load(std::memory_order_acquire)) {
                            return;
                          }
                          if (exit_scanout) {
                            target_impl->ExitDirectScanoutOnMainThread();
                          } else {
                            std::function<void()> notify;
                            {
                              std::lock_guard lock(state->mutex);
                              state->allow_cached_redraw = true;
                              state->native_surface_needs_redraw->store(
                                  true, std::memory_order_release);
                              notify = state->notify_ui;
                            }
                            if (notify) notify();
                          }
                        };
                    if ([NSThread isMainThread]) {
                      execute_on_main(callback_weak, callback_frames,
                                      callback_self, force_exit);
                      return;
                    }
                    std::weak_ptr<std::atomic<bool>> async_weak = callback_weak;
                    std::shared_ptr<SharedFrameState> async_frames =
                        callback_frames;
                    Impl* async_self = callback_self;
                    dispatch_async(dispatch_get_main_queue(), ^{
                      @autoreleasepool {
                        execute_on_main(async_weak, async_frames, async_self,
                                        force_exit);
                      }
                    });
                  }];
      if (token != nil) {
        [observer_list addObject:token];
      }
    };

    NSApplication* app = NSApplication.sharedApplication;
    add_observer(NSWindowWillExitFullScreenNotification, window, true);
    add_observer(NSWindowDidResignKeyNotification, window, true);
    add_observer(NSWindowWillMiniaturizeNotification, window, true);
    if (app != nil) {
      add_observer(NSApplicationDidResignActiveNotification, app, true);
    }
    add_observer(NSWindowDidBecomeKeyNotification, window, false);
    add_observer(NSWindowDidChangeScreenNotification, window, false);
    add_observer(NSWindowDidChangeBackingPropertiesNotification, window, false);
    if (app != nil) {
      add_observer(NSApplicationDidBecomeActiveNotification, app, false);
      add_observer(NSApplicationDidChangeScreenParametersNotification, app,
                   false);
    }
  }

  bool Ready() const {
    return device != nil && command_queue != nil && pipeline != nil &&
           frames && frames->render_queue != nil;
  }

  bool IsSurfaceVisibleOnMainThread() const {
    if (video_view == nil) return false;
    NSWindow* window = video_view.window;
    return window != nil && window.isVisible && !window.isMiniaturized &&
           !video_view.isHiddenOrHasHiddenAncestor &&
           (window.occlusionState & NSWindowOcclusionStateVisible) != 0;
  }

  void DetachViews() {
    @autoreleasepool {
      if (observer_alive) {
        observer_alive->store(false, std::memory_order_release);
      }
      RemoveLifecycleObserversOnMainThread();
      ApplyDirectScanoutOnMainThread(false);
      direct_scanout_active_atomic.store(false, std::memory_order_release);
      DirectScanoutStatsState::DetachState(stats_state, /*mark_dead=*/false);
      DirectScanoutControlHandleState::DetachState(control_handle_state,
                                                   /*mark_dead=*/false);
      attached.store(false, std::memory_order_release);
      dispatch_queue_t queue_to_drain = nil;
      std::shared_ptr<MacMetalDisplayLinkScheduler> display_link_to_stop;
      if (frames) {
        std::lock_guard lock(frames->mutex);
        ++frames->render_epoch;
        ++frames->geometry_generation;
        frames->attached = false;
        frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
        frames->metal_layer = nil;
        display_link_to_stop = std::move(frames->display_link_scheduler);
        frames->display_link_active = false;
        frames->display_link_active_atomic.store(false,
                                                 std::memory_order_release);
        frames->last_display_link_target_ts = 0.0;
        frames->last_display_link_present_ts = 0.0;
        frames->notify_ui = {};
        frames->surface_visible = false;
        frames->direct_scanout_active = false;
        frames->desired_direct_scanout = false;
        frames->layer_config_dirty = false;
        frames->layer_edr_active = false;
        frames->hdr_output_active_atomic.store(false, std::memory_order_release);
        frames->receiving_hdr_atomic.store(false, std::memory_order_release);
        frames->raster_width = 0.0;
        frames->raster_height = 0.0;
        frames->rendered_stream.clear();
        frames->rendered_content_generation = 0;
        frames->latest_outcome = {};
        frames->latest_outcome_stream.clear();
        frames->latest_outcome_generation = 0;
        frames->last_counted_sequence = 0;
        frames->presented_since_sync = 0;
        frames->ui_outcome_dirty = false;
        frames->allow_cached_redraw = true;
        frames->native_surface_needs_redraw->store(true, std::memory_order_release);
        queue_to_drain = frames->render_queue;
      }
      // Always invalidate CAMetalDisplayLink and join its RunLoop thread BEFORE
      // draining render_queue so any in-flight tick completes cleanly with zero
      // deadlock or use-after-free.
      if (display_link_to_stop) {
        display_link_to_stop->Stop();
        display_link_to_stop.reset();
      }
      // Drain any in-flight ExecuteRenderOnQueue block before mutating
      // CAMetalLayer or detaching the view on the main thread. render_queue
      // never synchronously dispatches back to the main thread, and the queue
      // specific guard prevents self-deadlock.
      if (queue_to_drain != nil &&
          dispatch_get_specific(kRenderQueueSpecificKey) == nullptr) {
        dispatch_sync(queue_to_drain, ^{});
      }
      NSWindow* window = slint_view.window;
      if (title_accessory_controller != nil) {
        auto* title = static_cast<CrossDeskStreamTitleView*>(
            title_accessory_controller.view);
        title.resizeVideoHandler = nil;
        title.surfaceInvalidationHandler = nil;
        title.willExitFullscreenHandler = nil;
      }
      if (video_view != nil) {
        [video_view removeFromSuperview];
      }
      if (title_accessory_controller != nil && window != nil) {
        const NSUInteger index = [window.titlebarAccessoryViewControllers
            indexOfObjectIdenticalTo:title_accessory_controller];
        if (index != NSNotFound) {
          [window removeTitlebarAccessoryViewControllerAtIndex:index];
        }
      }
      const bool configured_titlebar = title_accessory_controller != nil;
      title_accessory_controller = nil;
      if (configured_titlebar && window != nil && !IsStreamWindowFullscreen((__bridge void *)slint_view)) {
        RestoreNativeWindowChrome(window);
        window.titleVisibility = NSWindowTitleVisible;
        NSView* frame_view = window.contentView.superview;
        frame_view.needsLayout = YES;
        [frame_view layoutSubtreeIfNeeded];
      }
      if (metal_layer != nil) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        metal_layer.displaySyncEnabled = YES;
        metal_layer.maximumDrawableCount = kWindowedMaximumDrawableCount;
        metal_layer.presentsWithTransaction = NO;
        if (@available(macOS 10.11, *)) {
          metal_layer.wantsExtendedDynamicRangeContent = NO;
        }
        if (frames && frames->srgb_colorspace != nullptr) {
          metal_layer.colorspace = frames->srgb_colorspace;
        }
        [CATransaction commit];
      }
      video_top = nil;
      video_view = nil;
      slint_view = nil;
      metal_layer = nil;
      hidden_slint_layers = nil;
      main_window_attached = true;
      direct_scanout_active = false;
      direct_scanout_active_atomic.store(false, std::memory_order_release);
      last_top_inset_points = 0.0;
    }
  }

  bool RestoreVideoViewOrder() {
    if (!main_window_attached || slint_view == nil || video_view == nil) {
      return false;
    }
    NSView* parent = slint_view.superview;
    if (parent == nil || video_view.superview != parent) {
      return false;
    }

    NSArray<NSView*>* siblings = parent.subviews;
    const NSUInteger video_index = [siblings indexOfObjectIdenticalTo:video_view];
    const NSUInteger slint_index = [siblings indexOfObjectIdenticalTo:slint_view];
    if (direct_scanout_active) {
      if (video_index != NSNotFound && slint_index != NSNotFound &&
          slint_index + 1 == video_index) {
        return false;
      }
      // CrossDeskMetalVideoView::hitTest returns nil so placing it above
      // slint_view keeps all mouse/keyboard input on slint_view while removing
      // any overlay layer above the direct-scanout CAMetalLayer.
      [parent addSubview:video_view
              positioned:NSWindowAbove
              relativeTo:slint_view];
      return true;
    }
    if (video_index != NSNotFound && slint_index != NSNotFound &&
        video_index + 1 == slint_index) {
      return false;
    }

    // AppKit may insert an appearance material view between these siblings
    // while switching themes. Keep the video immediately below Slint so that
    // native window chrome stays below the video instead of covering it.
    [parent addSubview:video_view
             positioned:NSWindowBelow
             relativeTo:slint_view];
    return true;
  }

  bool HideSlintOverlayLayers() {
    if (slint_view == nil || slint_view.layer == nil) return false;
    if (hidden_slint_layers == nil) {
      hidden_slint_layers = [NSMutableArray array];
    }
    bool hid_any = false;
    for (CALayer* layer in slint_view.layer.sublayers) {
      if (layer == metal_layer || layer == video_view.layer) continue;
      if ([layer isKindOfClass:CAMetalLayer.class] && !layer.hidden) {
        layer.hidden = YES;
        if (![hidden_slint_layers containsObject:layer]) {
          [hidden_slint_layers addObject:layer];
        }
        hid_any = true;
      }
    }
    return hid_any;
  }

  bool ComputeDirectScanoutEligible(double top_inset_points) const {
    if (!direct_scanout_allowed.load(std::memory_order_acquire)) return false;
    if (slint_view == nil || video_view == nil || metal_layer == nil) return false;
    NSWindow* window = slint_view.window;
    if (window == nil ||
        (window.styleMask & NSWindowStyleMaskFullScreen) == 0) {
      return false;
    }
    NSApplication* app = NSApplication.sharedApplication;
    if (app == nil || !app.isActive || !window.isKeyWindow ||
        window.attachedSheet != nil || app.modalWindow != nil) {
      return false;
    }
    if (IsStreamWindowFullscreenTransitioning((__bridge void*)slint_view)) {
      return false;
    }
    if (!IsSurfaceVisibleOnMainThread() || top_inset_points > 0.5) return false;
    const NSSize content = window.contentView.bounds.size;
    bool transitioning = false;
    const CGFloat transition_inset = StreamWindowVideoTransitionInset(
        (__bridge void*)video_view, content.width, content.height, &transitioning);
    if (transitioning || std::abs(transition_inset) > 0.5) return false;
    return content.width >= 1.0 && content.height >= 1.0;
  }

  bool ApplyDirectScanoutOnMainThread(bool enable) {
    if (enable == direct_scanout_active) {
      if (enable) {
        bool adjusted = false;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        adjusted |= HideSlintOverlayLayers();
        adjusted |= RestoreVideoViewOrder();
        if (!main_window_attached && video_view != nil &&
            video_view.layer.zPosition != 1) {
          video_view.layer.zPosition = 1;
          adjusted = true;
        }
        [CATransaction commit];
        if (adjusted && slint_view != nil && slint_view.window != nil) {
          [slint_view.window invalidateCursorRectsForView:slint_view];
        }
        return adjusted;
      }
      return false;
    }

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (enable) {
      HideSlintOverlayLayers();
      direct_scanout_active = true;
      direct_scanout_active_atomic.store(true, std::memory_order_release);
      if (stats_state) {
        stats_state->direct_scanout_active.store(true, std::memory_order_release);
      }
      if (control_handle_state) {
        control_handle_state->direct_scanout_active.store(
            true, std::memory_order_release);
      }
      if (main_window_attached) {
        RestoreVideoViewOrder();
      } else if (video_view != nil) {
        video_view.layer.zPosition = 1;
      }
      LOG_INFO("macOS Metal Direct-to-Display scanout enabled");
    } else {
      direct_scanout_active = false;
      direct_scanout_active_atomic.store(false, std::memory_order_release);
      if (stats_state) {
        stats_state->direct_scanout_active.store(false, std::memory_order_release);
      }
      if (control_handle_state) {
        control_handle_state->direct_scanout_active.store(
            false, std::memory_order_release);
      }
      for (CALayer* layer in hidden_slint_layers) {
        layer.hidden = NO;
      }
      [hidden_slint_layers removeAllObjects];
      if (main_window_attached) {
        RestoreVideoViewOrder();
      } else if (video_view != nil) {
        video_view.layer.zPosition = -1;
      }
      if (slint_view != nil) {
        slint_view.needsDisplay = YES;
      }
      LOG_INFO("macOS Metal Direct-to-Display scanout disabled");
    }
    [CATransaction commit];
    // Defer CAMetalLayer displaySyncEnabled / maximumDrawableCount transitions
    // to render_queue so CAMetalLayer is never mutated concurrently from the
    // main thread; exiting DirectScanout symmetrically restores VSync and
    // regular triple-buffering.
    if (frames) {
      bool should_sync = false;
      std::shared_ptr<MacMetalDisplayLinkScheduler> display_link;
      {
        std::lock_guard lock(frames->mutex);
        if (frames->desired_direct_scanout != enable) {
          frames->desired_direct_scanout = enable;
          frames->layer_config_dirty = true;
          should_sync = frames->attached && frames->metal_layer != nil;
        }
        if (frames->display_link_active && frames->display_link_scheduler) {
          display_link = frames->display_link_scheduler;
        }
      }
      if (display_link) {
        display_link->SetDisplayRefreshRate(
            QueryScreenMaxRefreshHz(slint_view ? slint_view.window : nil),
            enable);
      }
      if (should_sync) {
        DispatchLayerConfigSync(frames);
      }
    }
    if (slint_view != nil && slint_view.window != nil) {
      [slint_view.window invalidateCursorRectsForView:slint_view];
    }
    if (stats_state) {
      if (enable) {
        stats_state->SyncOnMainThread();
      } else {
        stats_state->HidePanelOnMainThread();
      }
    }
    if (control_handle_state) {
      if (enable) {
        control_handle_state->SyncOnMainThread();
      } else {
        control_handle_state->HidePanelOnMainThread();
      }
    }
    return true;
  }

  CGSize UpdateVideoGeometry(double top_inset_points, bool* changed = nullptr) {
    last_top_inset_points = top_inset_points;
    if (changed) *changed = false;
    if (slint_view == nil || video_view == nil || metal_layer == nil) {
      return CGSizeZero;
    }
    NSView* parent = slint_view.superview;
    if (parent == nil) {
      return CGSizeZero;
    }

    bool geometry_dirty = false;
    const CGFloat inset = std::clamp<CGFloat>(
        top_inset_points, 0.0, NSHeight(slint_view.bounds));
    if (video_top.constant != inset) {
      video_top.constant = inset;
      [parent layoutSubtreeIfNeeded];
      geometry_dirty = true;
    }

    const bool want_direct_scanout =
        ComputeDirectScanoutEligible(top_inset_points);
    geometry_dirty |= ApplyDirectScanoutOnMainThread(want_direct_scanout);
    geometry_dirty |= RestoreVideoViewOrder();

    const CGFloat scale = (std::max)(
        static_cast<CGFloat>(1.0),
        static_cast<CGFloat>(slint_view.window
                                 ? slint_view.window.backingScaleFactor
                                 : 1.0));

    bool hdr_capable = false;
    float edr_headroom = 1.0f;
    QueryScreenEdrState(slint_view.window, &hdr_capable, &edr_headroom);
    const float screen_max_hz = QueryScreenMaxRefreshHz(slint_view.window);
    std::shared_ptr<MacMetalDisplayLinkScheduler> display_link;
    if (frames) {
      std::lock_guard lock(frames->mutex);
      const bool scale_changed =
          std::abs(frames->desired_contents_scale - static_cast<double>(scale)) > 1e-3;
      if (scale_changed) {
        frames->desired_contents_scale = static_cast<double>(scale);
        frames->layer_config_dirty = true;
        geometry_dirty = true;
      }
      const bool hdr_changed =
          (frames->local_display_hdr_capable != hdr_capable) ||
          (std::abs(frames->local_display_edr_headroom - edr_headroom) >= 0.05f);
      frames->local_display_hdr_capable = hdr_capable;
      frames->local_display_edr_headroom = edr_headroom;
      frames->local_display_hdr_capable_atomic.store(hdr_capable,
                                                     std::memory_order_release);
      if (hdr_changed) {
        geometry_dirty = true;
      }
      if (frames->display_link_active && frames->display_link_scheduler) {
        display_link = frames->display_link_scheduler;
      }
    }
    if (display_link) {
      display_link->SetDisplayRefreshRate(screen_max_hz, direct_scanout_active);
    }
    if (changed) *changed = geometry_dirty;
    const NSSize limit = [video_view updateViewport];
    if (stats_state && direct_scanout_active &&
        stats_state->panel_visible_atomic.load(std::memory_order_acquire)) {
      stats_state->RepositionPanelOnMainThread(slint_view.window);
    }
    if (control_handle_state && direct_scanout_active &&
        (control_handle_state->panel_visible_atomic.load(
             std::memory_order_acquire) ||
         control_handle_state->has_valid_overlay_atomic.load(
             std::memory_order_acquire))) {
      control_handle_state->SyncOnMainThread();
    }
    return CGSizeMake(limit.width * scale, limit.height * scale);
  }
};

MacMetalVideoRenderer::MacMetalVideoRenderer()
    : impl_(std::make_unique<Impl>()) {}

MacMetalVideoRenderer::~MacMetalVideoRenderer() = default;

bool MacMetalVideoRenderer::IsReady() const {
  return impl_ && impl_->Ready();
}

bool MacMetalVideoRenderer::IsActive() const {
  return IsReady() && IsAttached();
}

bool MacMetalVideoRenderer::SetSelectedStream(std::string remote_id) {
  if (!impl_) {
    return false;
  }
  uint64_t dispatch_epoch = 0;
  {
    std::lock_guard lock(impl_->frames->mutex);
    if (impl_->frames->selected_stream == remote_id) {
      return false;
    }
    impl_->frames->selected_stream = std::move(remote_id);
    ++impl_->frames->content_generation;
    for (auto& slot : impl_->frames->slots) {
      if (slot.use == SlotUse::pending) {
        slot.use = SlotUse::available;
      }
    }
    impl_->frames->native_surface_needs_redraw->store(true,
                                                      std::memory_order_release);
    dispatch_epoch = impl_->frames->TryScheduleLocked(true);
  }
  DispatchRender(impl_->frames, dispatch_epoch);
  return true;
}

void MacMetalVideoRenderer::DiscardStream(std::string_view remote_id) {
  if (!impl_ || remote_id.empty()) {
    return;
  }
  uint64_t dispatch_epoch = 0;
  {
    std::lock_guard lock(impl_->frames->mutex);
    bool discarded = false;
    for (auto& slot : impl_->frames->slots) {
      if (!slot.valid || slot.remote_id != remote_id) {
        continue;
      }
      slot.valid = false;
      if (slot.use == SlotUse::pending) {
        slot.use = SlotUse::available;
        slot.ReleaseResources();
      } else if (slot.use == SlotUse::available) {
        slot.ReleaseResources();
      }
      discarded = true;
    }
    if (discarded || impl_->frames->selected_stream == remote_id) {
      ++impl_->frames->content_generation;
      impl_->frames->native_surface_needs_redraw->store(
          true, std::memory_order_release);
      dispatch_epoch = impl_->frames->TryScheduleLocked(true);
    }
  }
  DispatchRender(impl_->frames, dispatch_epoch);
}

void MacMetalVideoRenderer::SetDirectScanoutAllowed(bool allowed) {
  if (!impl_) return;
  const bool previous =
      impl_->direct_scanout_allowed.exchange(allowed, std::memory_order_acq_rel);
  if (!IsAttached()) return;
  if (previous == allowed) {
    if (![NSThread isMainThread]) return;
    if (!allowed && !impl_->direct_scanout_active) return;
    if (allowed && impl_->direct_scanout_active) return;
  }

  @autoreleasepool {
    if ([NSThread isMainThread]) {
      bool geometry_dirty = false;
      const CGSize raster_limit = impl_->UpdateVideoGeometry(
          impl_->last_top_inset_points, &geometry_dirty);
      const bool active = impl_->direct_scanout_active;
      uint64_t dispatch_epoch = 0;
      std::function<void()> notify;
      {
        std::lock_guard lock(impl_->frames->mutex);
        const bool mode_changed =
            impl_->frames->direct_scanout_active != active;
        impl_->frames->direct_scanout_active = active;
        impl_->frames->raster_width = raster_limit.width;
        impl_->frames->raster_height = raster_limit.height;
        if (geometry_dirty || mode_changed) {
          ++impl_->frames->geometry_generation;
          impl_->frames->native_surface_needs_redraw->store(
              true, std::memory_order_release);
          dispatch_epoch = impl_->frames->TryScheduleLocked(true);
          notify = impl_->frames->notify_ui;
        }
      }
      DispatchRender(impl_->frames, dispatch_epoch);
      if (notify) notify();
      return;
    }

    std::function<void()> notify;
    {
      std::lock_guard lock(impl_->frames->mutex);
      impl_->frames->native_surface_needs_redraw->store(
          true, std::memory_order_release);
      notify = impl_->frames->notify_ui;
    }
    if (notify) notify();
  }
}

bool MacMetalVideoRenderer::IsDirectScanoutActive() const {
  return impl_ &&
         impl_->direct_scanout_active_atomic.load(std::memory_order_acquire);
}

void MacMetalVideoRenderer::SetRenderSharpnessMode(RenderSharpnessMode mode) {
  if (!impl_ || !impl_->frames) return;
  uint64_t dispatch_epoch = 0;
  std::function<void()> notify;
  {
    std::lock_guard lock(impl_->frames->mutex);
    if (impl_->frames->sharpness_mode == mode) return;
    impl_->frames->sharpness_mode = mode;
    ++impl_->frames->geometry_generation;
    impl_->frames->allow_cached_redraw = true;
    impl_->frames->native_surface_needs_redraw->store(
        true, std::memory_order_release);
    dispatch_epoch = impl_->frames->TryScheduleLocked(true);
    notify = impl_->frames->notify_ui;
  }
  DispatchRender(impl_->frames, dispatch_epoch);
  if (notify) notify();
}

void MacMetalVideoRenderer::SetRenderScaleMode(RenderScaleMode mode) {
  if (!impl_ || !impl_->frames) return;
  uint64_t dispatch_epoch = 0;
  std::function<void()> notify;
  {
    std::lock_guard lock(impl_->frames->mutex);
    if (impl_->frames->scale_mode == mode) return;
    impl_->frames->scale_mode = mode;
    ++impl_->frames->geometry_generation;
    impl_->frames->allow_cached_redraw = true;
    impl_->frames->native_surface_needs_redraw->store(
        true, std::memory_order_release);
    dispatch_epoch = impl_->frames->TryScheduleLocked(true);
    notify = impl_->frames->notify_ui;
  }
  DispatchRender(impl_->frames, dispatch_epoch);
  if (notify) notify();
}

bool MacMetalVideoRenderer::IsLocalDisplayHdrCapable() const {
  if (!impl_ || !impl_->frames) return false;
  if (!IsAttached() && [NSThread isMainThread]) {
    @autoreleasepool {
      bool capable = false;
      float headroom = 1.0f;
      QueryScreenEdrState(nil, &capable, &headroom);
      impl_->frames->local_display_hdr_capable_atomic.store(
          capable, std::memory_order_release);
      return capable;
    }
  }
  return impl_->frames->local_display_hdr_capable_atomic.load(
      std::memory_order_acquire);
}

bool MacMetalVideoRenderer::IsHdrOutputActive() const {
  return impl_ && impl_->frames &&
         impl_->frames->hdr_output_active_atomic.load(
             std::memory_order_acquire);
}

bool MacMetalVideoRenderer::IsReceivingHdrContent() const {
  return impl_ && impl_->frames &&
         impl_->frames->receiving_hdr_atomic.load(std::memory_order_acquire);
}

void MacMetalVideoRenderer::UpdateDirectScanoutStatsOverlay(
    const DirectScanoutStatsOverlay& overlay) {
  if (!impl_ || !impl_->stats_state) return;
  auto state = impl_->stats_state;
  bool changed = false;
  {
    std::lock_guard lock(state->mutex);
    if (state->latest_overlay != overlay) {
      state->latest_overlay = overlay;
      changed = true;
    }
  }
  const bool direct_active =
      impl_->direct_scanout_active_atomic.load(std::memory_order_acquire);
  const bool panel_visible =
      state->panel_visible_atomic.load(std::memory_order_acquire);
  const bool has_content =
      !overlay.rows.empty() || !overlay.header_text.empty();
  const bool want_visible = direct_active && overlay.visible && has_content;
  if (!changed && want_visible == panel_visible) {
    return;
  }
  if ([NSThread isMainThread]) {
    @autoreleasepool {
      state->SyncOnMainThread();
    }
    return;
  }
  std::weak_ptr<Impl::DirectScanoutStatsState> weak_state = state;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      if (auto locked = weak_state.lock()) {
        locked->SyncOnMainThread();
      }
    }
  });
}

void MacMetalVideoRenderer::SetControlHandleOverlay(
    const ControlHandleOverlay& overlay) {
  if (!impl_ || !impl_->control_handle_state) return;
  auto state = impl_->control_handle_state;
  bool changed = false;
  {
    std::lock_guard lock(state->mutex);
    if (state->latest_overlay != overlay) {
      state->latest_overlay = overlay;
      changed = true;
    }
  }
  const bool valid_overlay = overlay.IsValid();
  state->has_valid_overlay_atomic.store(valid_overlay,
                                        std::memory_order_release);
  const bool direct_active =
      impl_->direct_scanout_active_atomic.load(std::memory_order_acquire);
  const bool panel_visible =
      state->panel_visible_atomic.load(std::memory_order_acquire);
  const bool want_visible = direct_active && valid_overlay;
  if (!changed && want_visible == panel_visible) {
    return;
  }
  if ([NSThread isMainThread]) {
    @autoreleasepool {
      state->SyncOnMainThread();
    }
    return;
  }
  std::weak_ptr<Impl::DirectScanoutControlHandleState> weak_state = state;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      if (auto locked = weak_state.lock()) {
        locked->SyncOnMainThread();
      }
    }
  });
}

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitNv12(std::string_view remote_id,
                                                                      const uint8_t* data,
                                                                      size_t size, int width,
                                                                      int height,
                                                                      VideoLatencyFrame timing) {
  return SubmitNv12Internal(remote_id, data, size, width, height, true,
                            VideoColorSpace{}, timing);
}

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitNv12WithColor(
    std::string_view remote_id, const uint8_t* data, size_t size, int width,
    int height, VideoColorSpace color, VideoLatencyFrame timing) {
  return SubmitNv12Internal(remote_id, data, size, width, height, true, color,
                            timing);
}

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitNativeFrame(
    std::string_view remote_id, const MiniRtcNativeVideoFrame& frame, VideoLatencyFrame timing) {
  if (!IsReady()) {
    return SubmitResult::failed;
  }
  const MiniRtcNativeVideoFrame* native = GetMacNativeFrame(frame);
  if (!native) {
    return SubmitResult::failed;
  }

  {
    std::lock_guard lock(impl_->frames->mutex);
    if (impl_->frames->selected_stream != remote_id) {
      return SubmitResult::not_selected;
    }
  }

  const int width = static_cast<int>(native->width);
  const int height = static_cast<int>(native->height);
  const auto submit_cpu_fallback = [&]() {
    if (impl_->texture_cache && !impl_->native_fallback_logged.exchange(true)) {
      LOG_WARN("macOS native CVPixelBuffer upload unavailable; using CPU NV12 "
               "fallback");
    }
    const size_t y_size = static_cast<size_t>(width) * height;
    thread_local std::vector<unsigned char> packed_nv12;
    packed_nv12.resize(y_size + y_size / 2);
    if (native->copy_to_nv12(native->owner, packed_nv12.data(),
                             packed_nv12.size()) != 0) {
      return SubmitResult::failed;
    }
    return SubmitNv12(remote_id, packed_nv12.data(), packed_nv12.size(), width, height, timing);
  };

  if (!impl_->texture_cache) return submit_cpu_fallback();

  CVPixelBufferRef pixel_buffer =
      static_cast<CVPixelBufferRef>(native->payload.cv_pixel_buffer);
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(pixel_buffer);
  if (CVPixelBufferGetWidth(pixel_buffer) != native->width ||
      CVPixelBufferGetHeight(pixel_buffer) != native->height) {
    return submit_cpu_fallback();
  }

  const bool is_420_biplanar =
      pixel_format == kMacCvFmt420BiPlanarVideoRange ||
      pixel_format == kMacCvFmt420BiPlanarFullRange;
  const bool is_420_10bit_biplanar =
      pixel_format == kMacCvFmt420BiPlanar10VideoRange ||
      pixel_format == kMacCvFmt420BiPlanar10FullRange;
  const bool is_444_biplanar =
      pixel_format == kMacCvFmt444BiPlanarVideoRange ||
      pixel_format == kMacCvFmt444BiPlanarFullRange;
  const bool is_bgra = pixel_format == kMacCvFmt32Bgra;
  const bool is_v308 = pixel_format == kMacCvFmt444Packed;

  if (!is_420_biplanar && !is_420_10bit_biplanar && !is_444_biplanar &&
      !is_bgra && !is_v308) {
    return submit_cpu_fallback();
  }

  const Nv12Color resolved_color =
      ResolveCvPixelBufferColor(pixel_buffer, pixel_format, native);

  const auto log_active_format = [&]() {
    const OSType prev = impl_->logged_native_pixel_format.exchange(
        pixel_format, std::memory_order_acq_rel);
    if (prev != pixel_format) {
      const char* matrix_label =
          resolved_color.pixel_mode
              ? "RGB"
              : (resolved_color.color_matrix == 2u
                     ? "BT.2020"
                     : (resolved_color.color_matrix == 1u ||
                                resolved_color.bt709
                            ? "BT.709"
                            : "BT.601"));
      const char* transfer_label =
          resolved_color.transfer == 1u
              ? "PQ-ST2084"
              : (resolved_color.transfer == 2u ? "HLG" : "SDR");
      LOG_INFO("macOS VideoToolbox-to-Metal native path active: format={}, "
               "matrix={}, range={}, transfer={}, bit_depth={}",
               NativePixelFormatLabel(pixel_format), matrix_label,
               resolved_color.full_range ? "full" : "limited", transfer_label,
               resolved_color.is_10bit ? 10 : 8);
    }
  };

  // Packed 4:4:4 'v308' (24-bit [Cr, Y, Cb] per pixel) has no native 24-bit
  // Metal pixel format; unpack directly into full-res 4:4:4 shared Metal slots.
  if (is_v308) {
    if (CVPixelBufferIsPlanar(pixel_buffer)) {
      return submit_cpu_fallback();
    }
    ScopedPixelBufferReadLock pb_lock(pixel_buffer);
    if (!pb_lock) {
      return submit_cpu_fallback();
    }
    const auto* src_base =
        static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixel_buffer));
    const size_t src_stride = CVPixelBufferGetBytesPerRow(pixel_buffer);
    if (!src_base || src_stride < static_cast<size_t>(width) * 3U) {
      pb_lock.Unlock();
      return submit_cpu_fallback();
    }

    auto& frames = *impl_->frames;
    uint64_t dispatch_epoch = 0;
    bool allocate_failed = false;
    {
      std::lock_guard lock(frames.mutex);
      if (frames.selected_stream != remote_id) {
        return SubmitResult::not_selected;
      }
      FrameSlot* target = frames.WritableSlot();
      if (!target) {
        timing.MarkStage(VideoFrameStage::busy);
        return SubmitResult::dropped;
      }
      const VideoLatencyFrame replaced_timing =
          target->use == SlotUse::pending ? target->timing : VideoLatencyFrame{};
      if (!AllocateSlot(impl_->device, *target, width, height,
                        /*chroma_444=*/true)) {
        target->use = SlotUse::available;
        replaced_timing.MarkStage(VideoFrameStage::replaced);
        allocate_failed = true;
      } else {
        replaced_timing.MarkStage(VideoFrameStage::replaced);

        auto* y_dst = static_cast<uint8_t*>(target->y_buffer.contents);
        auto* uv_dst = static_cast<uint8_t*>(target->uv_buffer.contents);
        for (int row = 0; row < height; ++row) {
          const uint8_t* src_row =
              src_base + static_cast<size_t>(row) * src_stride;
          uint8_t* y_row = y_dst + static_cast<size_t>(row) * target->y_stride;
          uint8_t* uv_row =
              uv_dst + static_cast<size_t>(row) * target->uv_stride;
          for (int col = 0; col < width; ++col) {
            const size_t src_off = static_cast<size_t>(col) * 3U;
            // CoreVideo kCVPixelFormatType_444YpCbCr8 ('v308'): [Cr, Y, Cb].
            uv_row[static_cast<size_t>(col) * 2U + 1U] = src_row[src_off + 0U];
            y_row[col] = src_row[src_off + 1U];
            uv_row[static_cast<size_t>(col) * 2U + 0U] = src_row[src_off + 2U];
          }
        }

        target->color = resolved_color;
        target->remote_id.assign(remote_id);
        target->sequence = frames.next_sequence++;
        target->timing = timing;
        target->use = SlotUse::pending;
        target->valid = true;
        timing.MarkStage(VideoFrameStage::accepted);
        dispatch_epoch = frames.TryScheduleLocked(false);
      }
    }
    pb_lock.Unlock();
    if (allocate_failed) {
      return submit_cpu_fallback();
    }
    DispatchRender(impl_->frames, dispatch_epoch);
    log_active_format();
    return SubmitResult::submitted;
  }

  // Zero-copy IOSurface -> CVMetalTextureCache path for 4:2:0, 4:4:4 bi-planar,
  // and 32BGRA CVPixelBuffers.
  NativeVideoFrameRef retained(native);
  if (!retained) {
    return submit_cpu_fallback();
  }

  const bool format_changed =
      impl_->logged_native_pixel_format.load(std::memory_order_acquire) !=
      pixel_format;
  const uint64_t flush_count = impl_->native_submissions_since_flush.fetch_add(
      1, std::memory_order_relaxed);
  if (format_changed || (flush_count & 31U) == 0U) {
    CVMetalTextureCacheFlush(impl_->texture_cache, 0);
  }

  ScopedCfRef<CVMetalTextureRef> y_cv_texture;
  ScopedCfRef<CVMetalTextureRef> uv_cv_texture;
  id<MTLTexture> y_texture = nil;
  id<MTLTexture> uv_texture = nil;

  if (is_bgra) {
    if (CVPixelBufferIsPlanar(pixel_buffer)) {
      return submit_cpu_fallback();
    }
    const CVReturn bgra_status = CVMetalTextureCacheCreateTextureFromImage(
        kCFAllocatorDefault, impl_->texture_cache, pixel_buffer, nullptr,
        MTLPixelFormatBGRA8Unorm, native->width, native->height, 0,
        y_cv_texture.Receive());
    if (bgra_status != kCVReturnSuccess || !y_cv_texture) {
      return submit_cpu_fallback();
    }
    y_texture = CVMetalTextureGetTexture(y_cv_texture.Get());
    if (y_texture == nil) {
      return submit_cpu_fallback();
    }
    // Bind texture slot 1 to the same valid texture so Metal validation stays clean.
    uv_texture = y_texture;
  } else {
    const size_t uv_width = is_444_biplanar ? native->width : (native->width / 2U);
    const size_t uv_height = is_444_biplanar ? native->height : (native->height / 2U);
    if (!CVPixelBufferIsPlanar(pixel_buffer) ||
        CVPixelBufferGetPlaneCount(pixel_buffer) < 2 ||
        CVPixelBufferGetWidthOfPlane(pixel_buffer, 0) != native->width ||
        CVPixelBufferGetHeightOfPlane(pixel_buffer, 0) != native->height ||
        CVPixelBufferGetWidthOfPlane(pixel_buffer, 1) != uv_width ||
        CVPixelBufferGetHeightOfPlane(pixel_buffer, 1) != uv_height) {
      return submit_cpu_fallback();
    }
    const MTLPixelFormat y_format =
        is_420_10bit_biplanar ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
    const MTLPixelFormat uv_format =
        is_420_10bit_biplanar ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;
    const CVReturn y_status = CVMetalTextureCacheCreateTextureFromImage(
        kCFAllocatorDefault, impl_->texture_cache, pixel_buffer, nullptr,
        y_format, native->width, native->height, 0,
        y_cv_texture.Receive());
    if (y_status != kCVReturnSuccess || !y_cv_texture) {
      return submit_cpu_fallback();
    }
    const CVReturn uv_status = CVMetalTextureCacheCreateTextureFromImage(
        kCFAllocatorDefault, impl_->texture_cache, pixel_buffer, nullptr,
        uv_format, uv_width, uv_height, 1,
        uv_cv_texture.Receive());
    if (uv_status != kCVReturnSuccess || !uv_cv_texture) {
      return submit_cpu_fallback();
    }
    y_texture = CVMetalTextureGetTexture(y_cv_texture.Get());
    uv_texture = CVMetalTextureGetTexture(uv_cv_texture.Get());
    if (y_texture == nil || uv_texture == nil) {
      return submit_cpu_fallback();
    }
  }

  auto& frames = *impl_->frames;
  uint64_t dispatch_epoch = 0;
  {
    std::lock_guard lock(frames.mutex);
    if (frames.selected_stream != remote_id) {
      return SubmitResult::not_selected;
    }

    FrameSlot* target = frames.WritableSlot();
    if (!target) {
      timing.MarkStage(VideoFrameStage::busy);
      return SubmitResult::dropped;
    }

    if (target->use == SlotUse::pending) {
      target->timing.MarkStage(VideoFrameStage::replaced);
    }
    target->ReleaseResources();
    target->y_cv_texture = y_cv_texture.Release();
    target->uv_cv_texture = uv_cv_texture.Release();
    target->y_texture = y_texture;
    target->uv_texture = uv_texture;
    target->native_frame = std::move(retained);
    target->color = resolved_color;
    target->width = width;
    target->height = height;
    target->chroma_444 = is_444_biplanar || is_bgra;
    target->remote_id.assign(remote_id);
    target->sequence = frames.next_sequence++;
    target->timing = timing;
    target->use = SlotUse::pending;
    target->valid = true;
    timing.MarkStage(VideoFrameStage::accepted);
    dispatch_epoch = frames.TryScheduleLocked(false);
  }
  DispatchRender(impl_->frames, dispatch_epoch);
  log_active_format();
  return SubmitResult::submitted;
}

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitCachedNv12(
    std::string_view remote_id, const uint8_t* data, size_t size, int width, int height,
    VideoLatencyFrame timing) {
  return SubmitNv12Internal(remote_id, data, size, width, height, false,
                            VideoColorSpace{}, timing);
}

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitCachedNv12WithColor(
    std::string_view remote_id, const uint8_t* data, size_t size, int width,
    int height, VideoColorSpace color, VideoLatencyFrame timing) {
  return SubmitNv12Internal(remote_id, data, size, width, height, false, color,
                            timing);
}

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitNv12Internal(
    std::string_view remote_id, const uint8_t* data, size_t size, int width, int height,
    bool replace_pending, VideoColorSpace color, VideoLatencyFrame timing) {
  if (!IsReady()) {
    return SubmitResult::failed;
  }

  auto& frames = *impl_->frames;
  uint64_t dispatch_epoch = 0;
  {
    std::lock_guard lock(frames.mutex);
    if (frames.selected_stream != remote_id) {
      return SubmitResult::not_selected;
    }
    if (data == nullptr || width <= 0 || height <= 0 || (width & 1) != 0 ||
        (height & 1) != 0) {
      return SubmitResult::failed;
    }
    const size_t y_size = static_cast<size_t>(width) * height;
    const size_t required_size = y_size + y_size / 2;
    if (size < required_size) {
      return SubmitResult::failed;
    }

    if (!replace_pending) {
      for (const auto& slot : frames.slots) {
        if (slot.valid && slot.remote_id == remote_id && slot.use != SlotUse::available)
          return SubmitResult::dropped;
      }
    }
    FrameSlot* target = frames.WritableSlot();
    if (target == nullptr) {
      timing.MarkStage(VideoFrameStage::busy);
      return SubmitResult::dropped;
    }
    const VideoLatencyFrame replaced_timing =
        target->use == SlotUse::pending ? target->timing : VideoLatencyFrame{};
    if (!AllocateSlot(impl_->device, *target, width, height)) {
      // A resize can release the previous textures before allocation fails.
      target->use = SlotUse::available;
      replaced_timing.MarkStage(VideoFrameStage::replaced);
      return SubmitResult::failed;
    }
    replaced_timing.MarkStage(VideoFrameStage::replaced);

    auto* y_destination = static_cast<uint8_t*>(target->y_buffer.contents);
    auto* uv_destination = static_cast<uint8_t*>(target->uv_buffer.contents);
    const uint8_t* uv_source = data + y_size;
    for (int row = 0; row < height; ++row) {
      std::memcpy(y_destination + static_cast<size_t>(row) * target->y_stride,
                  data + static_cast<size_t>(row) * width, width);
    }
    for (int row = 0; row < height / 2; ++row) {
      std::memcpy(uv_destination + static_cast<size_t>(row) * target->uv_stride,
                  uv_source + static_cast<size_t>(row) * width, width);
    }

    Nv12Color slot_color{};
    slot_color.full_range = color.full_range ? 1u : 0u;
    slot_color.bt709 = color.bt709 ? 1u : 0u;
    slot_color.color_matrix =
        color.bt2020 ? 2u : (color.bt709 ? 1u : 0u);
    slot_color.transfer =
        color.pq_st2084 ? 1u : (color.hlg ? 2u : 0u);
    slot_color.is_10bit = color.bit_depth_10 ? 1u : 0u;
    float peak = 1000.0f;
    if (color.max_cll_nits > 0.0f) {
      peak = color.max_cll_nits;
    } else if (color.max_mastering_luminance_nits > 0.0f) {
      peak = color.max_mastering_luminance_nits;
    }
    slot_color.content_peak_nits = std::clamp(peak, 203.0f, 10000.0f);
    target->color = slot_color;
    target->remote_id.assign(remote_id);
    target->sequence = frames.next_sequence++;
    target->timing = timing;
    target->use = SlotUse::pending;
    target->valid = true;
    timing.MarkStage(VideoFrameStage::accepted);
    dispatch_epoch = frames.TryScheduleLocked(false);
  }
  DispatchRender(impl_->frames, dispatch_epoch);
  return SubmitResult::submitted;
}

bool MacMetalVideoRenderer::Attach(void* opaque_slint_view,
                                   std::function<void()> drawable_ready, bool main_window) {
  if (!IsReady() || opaque_slint_view == nullptr) {
    return false;
  }
  @autoreleasepool {
    NSView* requested_view = (__bridge NSView*)opaque_slint_view;
    if (impl_->slint_view == requested_view && impl_->video_view != nil &&
        impl_->video_view.superview != nil) {
      if (main_window && !IsStreamWindowFullscreen(opaque_slint_view)) {
        ConfigureStreamWindowChrome(requested_view.window);
        requested_view.window.titleVisibility = NSWindowTitleHidden;
      }
      return true;
    }
    NSWindow* window = requested_view.window;
    if (requested_view.superview == nil || window == nil) {
      return false;
    }
    // Both windows put Slint above the video. A software surface (including
    // Skia's fallback after wgpu initialization fails) covers it with opaque
    // pixels. An unconfigured Metal layer left by wgpu is not sufficient.
    bool has_metal_overlay = false;
    for (CALayer* layer in requested_view.layer.sublayers) {
      if ([layer isKindOfClass:CAMetalLayer.class] && ((CAMetalLayer*)layer).device) {
        has_metal_overlay = true;
        break;
      }
    }
    if (!has_metal_overlay) return false;

    impl_->DetachViews();
    impl_->main_window_attached = main_window;
    if (main_window) ConfigureStreamWindowChrome(window);
    impl_->slint_view = requested_view;
    impl_->slint_view.wantsLayer = YES;
    impl_->slint_view.layer.opaque = NO;
    impl_->slint_view.layer.backgroundColor = NSColor.clearColor.CGColor;
    if (impl_->stats_state) {
      impl_->stats_state->AttachViewOnMainThread(requested_view);
    }
    if (impl_->control_handle_state) {
      impl_->control_handle_state->AttachViewOnMainThread(requested_view);
    }

    impl_->video_view =
        [[CrossDeskMetalVideoView alloc] initWithFrame:requested_view.frame];
    impl_->video_view.translatesAutoresizingMaskIntoConstraints = NO;
    impl_->metal_layer = impl_->video_view.surface;
    impl_->metal_layer.device = impl_->device;
    impl_->metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    impl_->metal_layer.framebufferOnly = YES;
    impl_->metal_layer.opaque = YES;
    impl_->metal_layer.backgroundColor = NSColor.blackColor.CGColor;
    // Start in regular windowed presentation mode (VSync enabled, standard
    // triple buffering). DirectScanout switches to displaySyncEnabled=NO and
    // maximumDrawableCount=2 and restores these symmetrically on exit.
    impl_->metal_layer.maximumDrawableCount = kWindowedMaximumDrawableCount;
    impl_->metal_layer.displaySyncEnabled = YES;
    impl_->metal_layer.allowsNextDrawableTimeout = YES;
    impl_->metal_layer.presentsWithTransaction = NO;
    impl_->metal_layer.contentsGravity = kCAGravityResize;
    const CGFloat initial_scale = std::max<CGFloat>(
        1.0, window.backingScaleFactor);
    impl_->metal_layer.contentsScale = initial_scale;

    NSView* video = impl_->video_view;
    if (main_window) {
      [requested_view.superview addSubview:video positioned:NSWindowBelow relativeTo:requested_view];
    } else {
      // Keep the detached video inside its client area, below Slint's overlays.
      [requested_view addSubview:video positioned:NSWindowBelow relativeTo:nil];
      video.layer.zPosition = -1;  // Under Slint's Metal surface, including the cursor.
    }
    impl_->video_top =
        [video.topAnchor constraintEqualToAnchor:requested_view.topAnchor];
    [NSLayoutConstraint activateConstraints:@[
        impl_->video_top,
        [video.bottomAnchor constraintEqualToAnchor:requested_view.bottomAnchor],
        [video.leadingAnchor constraintEqualToAnchor:requested_view.leadingAnchor],
        [video.trailingAnchor constraintEqualToAnchor:requested_view.trailingAnchor],
    ]];

    impl_->InstallLifecycleObserversOnMainThread(window);

    if (main_window) {
      impl_->title_accessory_controller = InstallStreamTitlebar(window);
      auto* title_view = static_cast<CrossDeskStreamTitleView*>(impl_->title_accessory_controller.view);
      const auto frames = impl_->frames;
      std::weak_ptr<std::atomic<bool>> weak_alive = impl_->observer_alive;
      Impl* impl_ptr = impl_.get();
      title_view.surfaceInvalidationHandler = ^{
        auto alive = weak_alive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) return;
        std::function<void()> notify;
        {
          std::lock_guard lock(frames->mutex);
          ++frames->geometry_generation;
          frames->allow_cached_redraw = true;
          frames->native_surface_needs_redraw->store(
              true, std::memory_order_release);
          notify = frames->notify_ui;
        }
        if (notify) notify();
      };
      title_view.willExitFullscreenHandler = ^{
        // Restore any hidden Slint overlay layers immediately before AppKit
        // runs the fullscreen exit animation.
        auto alive = weak_alive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) return;
        impl_ptr->ExitDirectScanoutOnMainThread();
      };
      title_view.resizeVideoHandler = ^(NSWindow* resized_window) {
        auto alive = weak_alive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) return;
        // Native zoom runs a nested AppKit loop. Update geometry on the main
        // thread and trigger an async render without blocking AppKit.
        if (resized_window.isMiniaturized ||
            !(resized_window.occlusionState & NSWindowOcclusionStateVisible)) return;
        bool geometry_dirty = false;
        const CGSize raster_limit = impl_ptr->UpdateVideoGeometry(
            impl_ptr->last_top_inset_points, &geometry_dirty);
        const bool direct_scanout = impl_ptr->direct_scanout_active;
        uint64_t dispatch_epoch = 0;
        {
          std::lock_guard lock(impl_ptr->frames->mutex);
          if (impl_ptr->frames->rendered_stream.empty()) return;
          const bool size_changed =
              std::abs(impl_ptr->frames->raster_width - raster_limit.width) >= 1.0 ||
              std::abs(impl_ptr->frames->raster_height - raster_limit.height) >= 1.0 ||
              impl_ptr->frames->direct_scanout_active != direct_scanout;
          if (geometry_dirty || size_changed) {
            ++impl_ptr->frames->geometry_generation;
            impl_ptr->frames->native_surface_needs_redraw->store(
                true, std::memory_order_release);
          }
          impl_ptr->frames->raster_width = raster_limit.width;
          impl_ptr->frames->raster_height = raster_limit.height;
          impl_ptr->frames->surface_visible = true;
          impl_ptr->frames->direct_scanout_active = direct_scanout;
          dispatch_epoch =
              impl_ptr->frames->TryScheduleLocked(geometry_dirty || size_changed);
        }
        DispatchRender(impl_ptr->frames, dispatch_epoch);
      };
    }
    impl_->RestoreVideoViewOrder();
    const CGSize raster_limit = impl_->UpdateVideoGeometry(0.0);
    const bool visible = impl_->IsSurfaceVisibleOnMainThread();
    const bool direct_scanout = impl_->direct_scanout_active;
    const bool attached = impl_->video_view.superview != nil;
    const float screen_max_hz = QueryScreenMaxRefreshHz(window);
    {
      std::lock_guard lock(impl_->frames->mutex);
      ++impl_->frames->render_epoch;
      ++impl_->frames->geometry_generation;
      impl_->frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
      impl_->frames->attached = attached;
      impl_->frames->metal_layer = attached ? impl_->metal_layer : nil;
      impl_->frames->display_link_scheduler.reset();
      impl_->frames->display_link_active = false;
      impl_->frames->display_link_active_atomic.store(false,
                                                      std::memory_order_release);
      impl_->frames->notify_ui = std::move(drawable_ready);
      impl_->frames->raster_width = raster_limit.width;
      impl_->frames->raster_height = raster_limit.height;
      impl_->frames->surface_visible = visible;
      impl_->frames->direct_scanout_active = direct_scanout;
      impl_->frames->desired_direct_scanout = direct_scanout;
      impl_->frames->desired_contents_scale = static_cast<double>(initial_scale);
      impl_->frames->layer_config_dirty = true;
      impl_->frames->native_surface_needs_redraw->store(true, std::memory_order_release);
    }

    // On macOS 14+, bind CAMetalDisplayLink on a dedicated presentation thread
    // to pace frames directly against ProMotion 120Hz VSync targetTimestamp.
    // Older macOS versions fall back seamlessly to the async render_queue path.
    if (attached && impl_->metal_layer != nil &&
        MacMetalDisplayLinkScheduler::IsRuntimeSupported()) {
      auto scheduler = std::make_shared<MacMetalDisplayLinkScheduler>();
      std::weak_ptr<SharedFrameState> weak_frames = impl_->frames;
      auto on_display_link_update =
          [weak_frames](const MacMetalDisplayLinkScheduler::Update& update) -> bool {
            auto state = weak_frames.lock();
            if (!state) return false;
            uint64_t tick_epoch = 0;
            dispatch_queue_t queue = nil;
            bool gpu_busy = false;
            {
              std::lock_guard lock(state->mutex);
              if (!state->attached || !state->display_link_active ||
                  state->metal_layer == nil || state->command_queue == nil ||
                  state->pipeline == nil || state->render_queue == nil) {
                return false;
              }
              if (!state->surface_visible || state->raster_width <= 0.0 ||
                  state->raster_height <= 0.0 ||
                  state->selected_stream.empty()) {
                return false;
              }
              if (!state->HasPendingWorkLocked()) {
                return false;
              }
              if (state->pipeline_state !=
                  SharedFrameState::PipelineState::kIdle) {
                gpu_busy = true;
              } else {
                state->pipeline_state =
                    SharedFrameState::PipelineState::kScheduled;
                tick_epoch = state->render_epoch;
                queue = state->render_queue;
              }
            }
            if (gpu_busy) {
              return true;
            }
            if (tick_epoch == 0 || queue == nil) {
              return false;
            }
            id<CAMetalDrawable> drawable =
                update.drawable
                    ? (__bridge id<CAMetalDrawable>)update.drawable
                    : nil;
            if (drawable == nil) {
              std::lock_guard lock(state->mutex);
              if (tick_epoch == state->render_epoch &&
                  state->pipeline_state ==
                      SharedFrameState::PipelineState::kScheduled) {
                state->pipeline_state =
                    SharedFrameState::PipelineState::kIdle;
              }
              return true;
            }
            const double target_ts = update.target_timestamp;
            const double present_ts = update.target_presentation_timestamp;
            dispatch_sync(queue, ^{
              @autoreleasepool {
                ExecuteRenderOnQueue(state, tick_epoch, drawable, target_ts,
                                     present_ts);
              }
            });
            return true;
          };
      if (scheduler->Start((__bridge void*)impl_->metal_layer,
                           std::move(on_display_link_update), screen_max_hz,
                           direct_scanout)) {
        {
          std::lock_guard lock(impl_->frames->mutex);
          impl_->frames->display_link_scheduler = std::move(scheduler);
          impl_->frames->display_link_active = true;
          impl_->frames->display_link_active_atomic.store(
              true, std::memory_order_release);
        }
        const auto range = ComputeMetalDisplayLinkFrameRateRange(
            screen_max_hz, direct_scanout);
        LOG_INFO("macOS CAMetalDisplayLink ProMotion pacing active: "
                 "display_max_hz={:.0f}, range=[{:.0f},{:.0f}]Hz",
                 screen_max_hz, range.minimum, range.maximum);
      }
    }

    uint64_t dispatch_epoch = 0;
    {
      std::lock_guard lock(impl_->frames->mutex);
      dispatch_epoch = impl_->frames->TryScheduleLocked(true);
    }
    impl_->attached.store(attached, std::memory_order_release);
    DispatchRender(impl_->frames, dispatch_epoch);
    return attached;
  }
}

void MacMetalVideoRenderer::Detach() {
  if (impl_) {
    impl_->DetachViews();
  }
}

void MacMetalVideoRenderer::SetDisplayTabs(const std::vector<std::string>& labels,
                                           const std::vector<std::string>& full_names, int selected,
                                           bool can_open, const std::string& open_label,
                                           const std::string& open_help,
                                           std::function<void(int, bool)> activate) {
  auto* title = static_cast<CrossDeskStreamTitleView*>(impl_->title_accessory_controller.view);
  [title setDisplays:labels fullNames:full_names selected:selected canOpen:can_open openLabel:open_label
            openHelp:open_help activate:std::move(activate)];
}

void MacMetalVideoRenderer::SetSelectedDisplayTab(int selected) {
  auto* title = static_cast<CrossDeskStreamTitleView*>(impl_->title_accessory_controller.view);
  [title setSelectedDisplay:selected animated:YES];
}

MacMetalVideoRenderer::DisplayTabHover MacMetalVideoRenderer::HoveredDisplayTab() const {
  auto* title = static_cast<CrossDeskStreamTitleView*>(impl_->title_accessory_controller.view);
  return title ? [title hoveredDisplayTab] : DisplayTabHover{};
}

bool MacMetalVideoRenderer::IsAttached() const {
  return impl_ && impl_->attached.load(std::memory_order_acquire);
}

bool MacMetalVideoRenderer::IsMetalDisplayLinkActive() const {
  return impl_ && impl_->frames &&
         impl_->frames->display_link_active_atomic.load(
             std::memory_order_acquire);
}

bool MacMetalVideoRenderer::NeedsSurfaceRedraw() const {
  if (!IsReady() || !IsAttached()) {
    return false;
  }

  @autoreleasepool {
    NSWindow* window = impl_->slint_view.window;
    if (window == nil || !window.isVisible || window.isMiniaturized) {
      return false;
    }
  }

  if (impl_->frames->native_surface_needs_redraw->load(
          std::memory_order_acquire)) {
    return true;
  }
  std::lock_guard lock(impl_->frames->mutex);
  return impl_->frames->ui_outcome_dirty ||
         impl_->frames->presented_since_sync > 0;
}

MacMetalVideoRenderer::RenderOutcome MacMetalVideoRenderer::RenderLatest(
    std::string_view remote_id, double top_inset_points) {
  if (!IsReady() || !IsAttached()) {
    return {RenderResult::failed};
  }

  @autoreleasepool {
    bool geometry_dirty = false;
    const CGSize raster_limit =
        impl_->UpdateVideoGeometry(top_inset_points, &geometry_dirty);
    const bool visible = impl_->IsSurfaceVisibleOnMainThread();
    const bool direct_scanout = impl_->direct_scanout_active;
    uint64_t dispatch_epoch = 0;
    RenderOutcome outcome{RenderResult::idle};
    {
      std::lock_guard lock(impl_->frames->mutex);
      const bool geometry_changed =
          geometry_dirty ||
          std::abs(impl_->frames->raster_width - raster_limit.width) >= 1.0 ||
          std::abs(impl_->frames->raster_height - raster_limit.height) >= 1.0 ||
          impl_->frames->direct_scanout_active != direct_scanout ||
          (!impl_->frames->surface_visible && visible);
      impl_->frames->raster_width = raster_limit.width;
      impl_->frames->raster_height = raster_limit.height;
      impl_->frames->surface_visible = visible;
      impl_->frames->direct_scanout_active = direct_scanout;
      if (geometry_changed) {
        ++impl_->frames->geometry_generation;
        impl_->frames->native_surface_needs_redraw->store(
            true, std::memory_order_release);
      }
      if (impl_->frames->selected_stream == remote_id) {
        dispatch_epoch = impl_->frames->TryScheduleLocked(true);
        if (impl_->frames->latest_outcome_stream == remote_id &&
            impl_->frames->latest_outcome_generation ==
                impl_->frames->content_generation) {
          outcome = impl_->frames->latest_outcome;
          impl_->frames->ui_outcome_dirty = false;
        }
      }
    }
    DispatchRender(impl_->frames, dispatch_epoch);
    return outcome;
  }
}

int MacMetalVideoRenderer::TakePresentedFrameCount() {
  if (!impl_) {
    return 0;
  }
  std::lock_guard lock(impl_->frames->mutex);
  return std::exchange(impl_->frames->presented_since_sync, 0);
}

bool MacMetalVideoRenderer::CopyLatestNv12(
    std::string_view remote_id, std::vector<unsigned char>* output,
    int* width, int* height) const {
  if (!impl_ || output == nullptr || width == nullptr || height == nullptr) {
    return false;
  }

  NativeVideoFrameRef native_frame;
  {
    std::lock_guard lock(impl_->frames->mutex);
    const FrameSlot* newest = nullptr;
    for (const auto& slot : impl_->frames->slots) {
      if (!slot.valid || slot.remote_id != remote_id || slot.sequence == 0 ||
          (!slot.native_frame &&
           (slot.y_buffer == nil || slot.uv_buffer == nil))) {
        continue;
      }
      if (newest == nullptr || slot.sequence > newest->sequence) {
        newest = &slot;
      }
    }
    if (newest == nullptr || newest->width <= 0 || newest->height <= 0) {
      return false;
    }

    *width = newest->width;
    *height = newest->height;
    native_frame = newest->native_frame;
    if (!native_frame) {
      const size_t y_size =
          static_cast<size_t>(newest->width) * newest->height;
      output->resize(y_size + y_size / 2);
      auto* y_source =
          static_cast<const uint8_t*>(newest->y_buffer.contents);
      auto* uv_source =
          static_cast<const uint8_t*>(newest->uv_buffer.contents);
      for (int row = 0; row < newest->height; ++row) {
        std::memcpy(output->data() +
                        static_cast<size_t>(row) * newest->width,
                    y_source + static_cast<size_t>(row) * newest->y_stride,
                    newest->width);
      }
      uint8_t* uv_destination = output->data() + y_size;
      if (!newest->chroma_444) {
        for (int row = 0; row < newest->height / 2; ++row) {
          std::memcpy(uv_destination +
                          static_cast<size_t>(row) * newest->width,
                      uv_source + static_cast<size_t>(row) * newest->uv_stride,
                      newest->width);
        }
      } else {
        const int uv_rows = newest->height / 2;
        const int uv_cols = newest->width / 2;
        for (int row = 0; row < uv_rows; ++row) {
          const uint8_t* src0 =
              uv_source + static_cast<size_t>(row * 2) * newest->uv_stride;
          const uint8_t* src1 =
              uv_source + static_cast<size_t>(row * 2 + 1) * newest->uv_stride;
          uint8_t* dst =
              uv_destination + static_cast<size_t>(row) * newest->width;
          for (int col = 0; col < uv_cols; ++col) {
            const size_t s0 = static_cast<size_t>(col * 2) * 2U;
            const size_t s1 = static_cast<size_t>(col * 2 + 1) * 2U;
            const unsigned u = static_cast<unsigned>(src0[s0]) + src0[s1] +
                               src1[s0] + src1[s1];
            const unsigned v = static_cast<unsigned>(src0[s0 + 1U]) +
                               src0[s1 + 1U] + src1[s0 + 1U] + src1[s1 + 1U];
            dst[static_cast<size_t>(col) * 2U] =
                static_cast<uint8_t>((u + 2U) >> 2);
            dst[static_cast<size_t>(col) * 2U + 1U] =
                static_cast<uint8_t>((v + 2U) >> 2);
          }
        }
      }
      return true;
    }
  }

  const MiniRtcNativeVideoFrame* native = native_frame.Get();
  const size_t y_size = static_cast<size_t>(native->width) * native->height;
  output->resize(y_size + y_size / 2);
  return native->copy_to_nv12(native->owner, output->data(), output->size()) ==
         0;
}

bool ConsumeMacSystemWake() {
  static std::atomic<uint64_t> g_wake_generation{0};
  static std::atomic<uint64_t> g_consumed_generation{0};
  static dispatch_once_t g_wake_observer_once;
  static id<NSObject> g_wake_observer = nil;
  dispatch_once(&g_wake_observer_once, ^{
    NSNotificationCenter* ws_center =
        NSWorkspace.sharedWorkspace.notificationCenter;
    g_wake_observer =
        [ws_center addObserverForName:NSWorkspaceDidWakeNotification
                               object:nil
                                queue:nil
                           usingBlock:^(__unused NSNotification* note) {
                             g_wake_generation.fetch_add(
                                 1, std::memory_order_release);
                           }];
  });
  const uint64_t current = g_wake_generation.load(std::memory_order_acquire);
  uint64_t consumed = g_consumed_generation.load(std::memory_order_relaxed);
  while (current != consumed) {
    if (g_consumed_generation.compare_exchange_weak(
            consumed, current, std::memory_order_acq_rel,
            std::memory_order_relaxed)) {
      return true;
    }
  }
  return false;
}

}  // namespace crossdesk
