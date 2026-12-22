#include "platform/macos/gui/metal_video_renderer.h"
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
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "platform/window_drag.h"
#include "rd_log.h"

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
    _surface.contentsGravity = kCAGravityResizeAspect;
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

class NativeVideoFrameRef {
 public:
  NativeVideoFrameRef() = default;

  explicit NativeVideoFrameRef(const MiniRtcNativeVideoFrame* frame) {
    if (frame && frame->owner && frame->retain && frame->release) {
      frame_ = *frame;
      frame_.struct_size = sizeof(frame_);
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
  if (native->struct_size < static_cast<uint32_t>(sizeof(*native)) ||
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
  float detail = 0;
  uint32_t upscale_mode = 0;
};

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
  // must dispatch ExecuteRenderOnQueue after unlocking mutex.
  uint64_t TryScheduleLocked(bool allow_cached) {
    if (allow_cached) allow_cached_redraw = true;
    if (pipeline_state != PipelineState::kIdle) return 0;
    if (!attached || metal_layer == nil || command_queue == nil ||
        pipeline == nil || render_queue == nil) {
      return 0;
    }
    if (!surface_visible || raster_width <= 0.0 || raster_height <= 0.0) {
      return 0;
    }
    if (!HasPendingWorkLocked()) return 0;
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

void ExecuteRenderOnQueue(const std::shared_ptr<SharedFrameState>& frames,
                          uint64_t epoch) {
  if (!frames) return;
  std::string remote_id;
  uint64_t content_generation = 0;
  uint64_t geometry_generation = 0;
  double raster_width = 0.0;
  double raster_height = 0.0;
  bool visible_at_submit = false;
  bool direct_scanout = false;
  bool redraw_cached_frame = false;
  int source_width = 0;
  int source_height = 0;
  CAMetalLayer* layer = nil;
  id<MTLCommandQueue> command_queue = nil;
  id<MTLRenderPipelineState> pipeline = nil;

  {
    std::lock_guard lock(frames->mutex);
    if (epoch != frames->render_epoch || !frames->attached ||
        frames->metal_layer == nil || frames->command_queue == nil ||
        frames->pipeline == nil || !frames->surface_visible ||
        frames->raster_width <= 0.0 || frames->raster_height <= 0.0 ||
        frames->selected_stream.empty()) {
      if (epoch == frames->render_epoch) {
        frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
      }
      return;
    }
    remote_id = frames->selected_stream;
    content_generation = frames->content_generation;
    geometry_generation = frames->geometry_generation;
    raster_width = frames->raster_width;
    raster_height = frames->raster_height;
    visible_at_submit = frames->surface_visible;
    direct_scanout = frames->direct_scanout_active;
    layer = frames->metal_layer;
    command_queue = frames->command_queue;
    pipeline = frames->pipeline;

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
      return;
    }
    if (preview_slot != kFrameSlotCount) {
      source_width = frames->slots[preview_slot].width;
      source_height = frames->slots[preview_slot].height;
    }
  }

  // In direct-scanout mode, align drawableSize 1:1 to physical display pixels
  // so WindowServer can bypass composition and scan out CAMetalLayer directly.
  // Otherwise keep the drawable bounded by source dimensions so WindowServer
  // composition finishes cleanly within a single VSync interval while our
  // lightweight source-resolution CAS pass preserves text contrast.
  if (direct_scanout) {
    const CGSize size = CGSizeMake(
        std::max<CGFloat>(1.0, std::round(raster_width)),
        std::max<CGFloat>(1.0, std::round(raster_height)));
    if (!CGSizeEqualToSize(layer.drawableSize, size)) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.drawableSize = size;
      [CATransaction commit];
    }
  } else if (source_width > 0 && source_height > 0) {
    const CGFloat scale = std::min<CGFloat>(
        {1.0, raster_width / source_width, raster_height / source_height});
    const CGSize size = CGSizeMake(
        std::max<CGFloat>(1.0, std::round(source_width * scale)),
        std::max<CGFloat>(1.0, std::round(source_height * scale)));
    if (!CGSizeEqualToSize(layer.drawableSize, size)) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.drawableSize = size;
      [CATransaction commit];
    }
  } else {
    const CGSize current = layer.drawableSize;
    if (current.width < 1.0 || current.height < 1.0) {
      const CGSize fallback = CGSizeMake(
          std::max<CGFloat>(1.0, std::round(raster_width)),
          std::max<CGFloat>(1.0, std::round(raster_height)));
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.drawableSize = fallback;
      [CATransaction commit];
    }
  }

  NSString* desired_gravity =
      direct_scanout ? kCAGravityResize : kCAGravityResizeAspect;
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

  const auto start = VideoLatencyFrame::Clock::now();
  id<CAMetalDrawable> drawable = [layer nextDrawable];
  const double drawable_wait_ms = std::chrono::duration<double, std::milli>(
      VideoLatencyFrame::Clock::now() - start).count();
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
        frames->direct_scanout_active != direct_scanout) {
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
          frames->allow_cached_redraw = false;
          frames->native_surface_needs_redraw->store(false, std::memory_order_release);
        }
      } else if (redraw_cached_frame) {
        frames->pipeline_state = SharedFrameState::PipelineState::kInFlight;
        frames->allow_cached_redraw = false;
        frames->native_surface_needs_redraw->store(
            matching_frame_in_flight, std::memory_order_release);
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

  MTLViewport direct_viewport{};
  bool use_direct_viewport = false;
  bool full_drawable_opaque_cover = true;
  if (direct_scanout) {
    const double drawable_w = static_cast<double>(drawable.texture.width);
    const double drawable_h = static_cast<double>(drawable.texture.height);
    if (drawable_w >= 1.0 && drawable_h >= 1.0 &&
        source_width > 0 && source_height > 0) {
      const double scale = std::min(drawable_w / source_width,
                                    drawable_h / source_height);
      const double vp_w = std::clamp(std::round(source_width * scale), 1.0, drawable_w);
      const double vp_h = std::clamp(std::round(source_height * scale), 1.0, drawable_h);
      const double vp_x = std::floor((drawable_w - vp_w) * 0.5);
      const double vp_y = std::floor((drawable_h - vp_h) * 0.5);
      direct_viewport = {vp_x, vp_y, vp_w, vp_h, 0.0, 1.0};
      use_direct_viewport = true;
      full_drawable_opaque_cover =
          vp_x <= 0.0 && vp_y <= 0.0 && vp_w >= drawable_w && vp_h >= drawable_h;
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

  if (use_direct_viewport) {
    [encoder setViewport:direct_viewport];
  }

  // Leave native-size and reduced video unchanged. Fade the upscale filter in
  // over the first 25% of enlargement to avoid a jump on window resize.
  // Direct-to-Display renders at physical display pixels (mode 2: 5-tap
  // Catmull-Rom + reused-sample CAS); compositor mode renders at source size
  // (mode 1: lightweight 5-tap source-resolution CAS pre-sharpen) to stay
  // within a single VSync interval.
  const double target_video_w = use_direct_viewport
      ? direct_viewport.width
      : raster_width;
  const double target_video_h = use_direct_viewport
      ? direct_viewport.height
      : raster_height;
  const double enlargement = std::min(
      target_video_w / std::max<double>(1.0, static_cast<double>(y_texture.width)),
      target_video_h / std::max<double>(1.0, static_cast<double>(y_texture.height)));
  if (enlargement > 1.001) {
    color.detail =
        static_cast<float>(std::clamp((enlargement - 1.0) * 4.0, 0.0, 1.0));
    color.upscale_mode = use_direct_viewport ? 2u : 1u;
  } else {
    color.detail = 0.0f;
    color.upscale_mode = 0u;
  }
  [encoder setRenderPipelineState:pipeline];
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
      if (outcome_changed) {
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
  if (epoch == 0 || !frames || frames->render_queue == nil) return;
  std::shared_ptr<SharedFrameState> state = frames;
  dispatch_async(frames->render_queue, ^{
    @autoreleasepool {
      ExecuteRenderOnQueue(state, epoch);
    }
  });
}

bool AllocateSlot(id<MTLDevice> device, FrameSlot& slot, int width,
                  int height) {
  if (slot.y_buffer != nil && slot.uv_buffer != nil &&
      slot.y_texture != nil && slot.uv_texture != nil &&
      slot.width == width && slot.height == height) {
    return true;
  }

  slot.ReleaseResources();

  const size_t y_alignment = std::max<size_t>(
      1, [device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatR8Unorm]);
  const size_t uv_alignment = std::max<size_t>(
      1, [device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRG8Unorm]);
  slot.y_stride = AlignUp(static_cast<size_t>(width), y_alignment);
  slot.uv_stride = AlignUp(static_cast<size_t>(width), uv_alignment);

  const size_t y_length = slot.y_stride * static_cast<size_t>(height);
  const size_t uv_length =
      slot.uv_stride * static_cast<size_t>(height / 2);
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
                                                         width:width / 2
                                                        height:height / 2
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
};

fragment half4 nv12_fragment(
    RasterData in [[stage_in]],
    texture2d<float, access::sample> y_texture [[texture(0)]],
    texture2d<float, access::sample> uv_texture [[texture(1)]],
    constant Nv12Color& color [[buffer(0)]]) {
  constexpr sampler video_sampler(coord::normalized,
                                  address::clamp_to_edge,
                                  filter::linear);
  float y;
  // Mode 2 (Direct-to-Display physical-pixel enlargement): 5-tap Catmull-Rom
  // Bicubic luma reusing the 4 cardinal samples for CAS (6 fetches total).
  // Mode 1 (compositor source-size enlargement): lightweight 5-tap source-res
  // CAS pre-sharpen (6 fetches total). Mode 0: untouched single linear fetch.
  if (color.upscale_mode == 2u && color.detail > 0.0) {
    float2 tex_size = float2(float(y_texture.get_width()),
                             float(y_texture.get_height()));
    float2 inv_tex_size = float2(1.0) / max(tex_size, float2(1.0));
    float2 sample_pos = in.texcoord * tex_size;
    float2 p1 = floor(sample_pos - 0.5);
    float2 f = (sample_pos - 0.5) - p1;
    float2 f2 = f * f;

    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f2 * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f2 * (-0.5 + 0.5 * f);

    float2 w12 = w1 + w2;
    float2 offset12 = w2 / w12;

    float2 min_tc = inv_tex_size * 0.5;
    float2 max_tc = float2(1.0) - min_tc;
    float2 tc0 = clamp((p1 - 0.5) * inv_tex_size, min_tc, max_tc);
    float2 tc12 = clamp((p1 + 0.5 + offset12) * inv_tex_size, min_tc, max_tc);
    float2 tc3 = clamp((p1 + 2.5) * inv_tex_size, min_tc, max_tc);

    float wt = w12.x * w0.y;
    float wl = w0.x * w12.y;
    float wc = w12.x * w12.y;
    float wr = w3.x * w12.y;
    float wb = w12.x * w3.y;

    float y_t = y_texture.sample(video_sampler, float2(tc12.x, tc0.y)).r;
    float y_l = y_texture.sample(video_sampler, float2(tc0.x, tc12.y)).r;
    float y_c = y_texture.sample(video_sampler, float2(tc12.x, tc12.y)).r;
    float y_r = y_texture.sample(video_sampler, float2(tc3.x, tc12.y)).r;
    float y_b = y_texture.sample(video_sampler, float2(tc12.x, tc3.y)).r;

    float bicubic_y = y_t * wt + y_l * wl + y_c * wc + y_r * wr + y_b * wb;
    y = saturate(bicubic_y / (wt + wl + wc + wr + wb));

    float min_luma = min(y, min(min(y_t, y_b), min(y_l, y_r)));
    float max_luma = max(y, max(max(y_t, y_b), max(y_l, y_r)));
    float amp = sqrt(clamp(
        min(min_luma, 1.0 - max_luma) / max(max_luma, 0.0001), 0.0, 1.0));
    float weight = amp * (-0.14 * color.detail);
    y = saturate((y + weight * (y_t + y_b + y_l + y_r)) / (1.0 + 4.0 * weight));
  } else if (color.upscale_mode == 1u && color.detail > 0.0) {
    y = y_texture.sample(video_sampler, in.texcoord).r;
    float y_n = y_texture.sample(video_sampler, in.texcoord, int2( 0, -1)).r;
    float y_s = y_texture.sample(video_sampler, in.texcoord, int2( 0,  1)).r;
    float y_w = y_texture.sample(video_sampler, in.texcoord, int2(-1,  0)).r;
    float y_e = y_texture.sample(video_sampler, in.texcoord, int2( 1,  0)).r;
    float min_luma = min(y, min(min(y_n, y_s), min(y_w, y_e)));
    float max_luma = max(y, max(max(y_n, y_s), max(y_w, y_e)));
    float amp = sqrt(clamp(
        min(min_luma, 1.0 - max_luma) / max(max_luma, 0.0001), 0.0, 1.0));
    float weight = amp * (-0.16 * color.detail);
    y = saturate((y + weight * (y_n + y_s + y_w + y_e)) / (1.0 + 4.0 * weight));
  } else {
    y = y_texture.sample(video_sampler, in.texcoord).r;
  }
  float2 uv = uv_texture.sample(video_sampler, in.texcoord).rg - 128.0 / 255.0;
  if (!color.full_range) {
    y = (y - 16.0 / 255.0) * (255.0 / 219.0);
    uv *= 255.0 / 224.0;
  }
  const float3 rgb = color.bt709
      ? float3(y + 1.5748 * uv.y, y - .187324 * uv.x - .468124 * uv.y, y + 1.8556 * uv.x)
      : float3(y + 1.402 * uv.y, y - .344136 * uv.x - .714136 * uv.y, y + 1.772 * uv.x);
  return half4(half3(saturate(rgb)), 1.0h);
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

  id<MTLDevice> device = nil;
  id<MTLCommandQueue> command_queue = nil;
  id<MTLRenderPipelineState> pipeline = nil;
  CVMetalTextureCacheRef texture_cache = nullptr;
  std::shared_ptr<SharedFrameState> frames =
      std::make_shared<SharedFrameState>();
  std::shared_ptr<DirectScanoutStatsState> stats_state =
      std::make_shared<DirectScanoutStatsState>();
  NSView* slint_view = nil;
  CrossDeskMetalVideoView* video_view = nil;
  NSLayoutConstraint* video_top = nil;
  NSTitlebarAccessoryViewController* title_accessory_controller = nil;
  CAMetalLayer* metal_layer = nil;
  NSMutableArray<CALayer*>* hidden_slint_layers = nil;
  double last_top_inset_points = 0.0;
  bool main_window_attached = true;
  bool direct_scanout_active = false;
  std::atomic<bool> direct_scanout_active_atomic{false};
  std::atomic<bool> direct_scanout_allowed{false};
  std::atomic<bool> attached{false};
  std::atomic<bool> native_path_logged{false};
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

      dispatch_queue_attr_t queue_attr =
          dispatch_queue_attr_make_with_autorelease_frequency(
              dispatch_queue_attr_make_with_qos_class(
                  DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0),
              DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
      frames->command_queue = command_queue;
      frames->pipeline = pipeline;
      frames->render_queue =
          dispatch_queue_create("io.crossdeck.metal.render", queue_attr);
    }
  }

  ~Impl() {
    if (stats_state) {
      stats_state->alive.store(false, std::memory_order_release);
    }
    DetachViews();
    DirectScanoutStatsState::DetachState(stats_state, /*mark_dead=*/true);
    stats_state.reset();
    frames.reset();
    if (texture_cache) {
      CVMetalTextureCacheFlush(texture_cache, 0);
      CFRelease(texture_cache);
      texture_cache = nullptr;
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
      ApplyDirectScanoutOnMainThread(false);
      direct_scanout_active_atomic.store(false, std::memory_order_release);
      DirectScanoutStatsState::DetachState(stats_state, /*mark_dead=*/false);
      attached.store(false, std::memory_order_release);
      if (frames) {
        std::lock_guard lock(frames->mutex);
        ++frames->render_epoch;
        ++frames->geometry_generation;
        frames->attached = false;
        frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
        frames->metal_layer = nil;
        frames->notify_ui = {};
        frames->surface_visible = false;
        frames->direct_scanout_active = false;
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
      if (main_window_attached) {
        RestoreVideoViewOrder();
      } else if (video_view != nil) {
        video_view.layer.zPosition = 1;
      }
      if (metal_layer != nil) {
        // contentsGravity switches atomically on the render queue with the
        // first frame rendered for this mode so the previous drawable is never
        // stretched across a mismatched aspect ratio.
        metal_layer.opaque = YES;
        metal_layer.framebufferOnly = YES;
        metal_layer.displaySyncEnabled = NO;
      }
      LOG_INFO("macOS Metal Direct-to-Display scanout enabled");
    } else {
      direct_scanout_active = false;
      direct_scanout_active_atomic.store(false, std::memory_order_release);
      if (stats_state) {
        stats_state->direct_scanout_active.store(false, std::memory_order_release);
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
    if (stats_state) {
      if (enable) {
        stats_state->SyncOnMainThread();
      } else {
        stats_state->HidePanelOnMainThread();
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

    const CGFloat scale = std::max<CGFloat>(
        1.0, slint_view.window ? slint_view.window.backingScaleFactor : 1.0);
    if (metal_layer.contentsScale != scale) {
      metal_layer.contentsScale = scale;
      geometry_dirty = true;
    }
    if (changed) *changed = geometry_dirty;
    const NSSize limit = [video_view updateViewport];
    if (stats_state && direct_scanout_active &&
        stats_state->panel_visible_atomic.load(std::memory_order_acquire)) {
      stats_state->RepositionPanelOnMainThread(slint_view.window);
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

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitNv12(std::string_view remote_id,
                                                                      const uint8_t* data,
                                                                      size_t size, int width,
                                                                      int height,
                                                                      VideoLatencyFrame timing) {
  return SubmitNv12Internal(remote_id, data, size, width, height, true, timing);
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
  if (!CVPixelBufferIsPlanar(pixel_buffer) ||
      CVPixelBufferGetPlaneCount(pixel_buffer) < 2 ||
      CVPixelBufferGetWidth(pixel_buffer) != native->width ||
      CVPixelBufferGetHeight(pixel_buffer) != native->height ||
      (pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
       pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)) {
    return submit_cpu_fallback();
  }

  NativeVideoFrameRef retained(native);
  if (!retained) {
    return submit_cpu_fallback();
  }

  CVMetalTextureRef y_cv_texture = nullptr;
  CVReturn y_status = CVMetalTextureCacheCreateTextureFromImage(
      kCFAllocatorDefault, impl_->texture_cache, pixel_buffer, nullptr,
      MTLPixelFormatR8Unorm, native->width, native->height, 0,
      &y_cv_texture);
  if (y_status != kCVReturnSuccess || !y_cv_texture) {
    return submit_cpu_fallback();
  }

  CVMetalTextureRef uv_cv_texture = nullptr;
  CVReturn uv_status = CVMetalTextureCacheCreateTextureFromImage(
      kCFAllocatorDefault, impl_->texture_cache, pixel_buffer, nullptr,
      MTLPixelFormatRG8Unorm, native->width / 2U, native->height / 2U, 1,
      &uv_cv_texture);
  if (uv_status != kCVReturnSuccess || !uv_cv_texture) {
    CFRelease(y_cv_texture);
    return submit_cpu_fallback();
  }

  id<MTLTexture> y_texture = CVMetalTextureGetTexture(y_cv_texture);
  id<MTLTexture> uv_texture = CVMetalTextureGetTexture(uv_cv_texture);
  if (y_texture == nil || uv_texture == nil) {
    CFRelease(y_cv_texture);
    CFRelease(uv_cv_texture);
    return submit_cpu_fallback();
  }

  auto& frames = *impl_->frames;
  uint64_t dispatch_epoch = 0;
  {
    std::lock_guard lock(frames.mutex);
    if (frames.selected_stream != remote_id) {
      CFRelease(y_cv_texture);
      CFRelease(uv_cv_texture);
      return SubmitResult::not_selected;
    }

    FrameSlot* target = frames.WritableSlot();
    if (!target) {
      CFRelease(y_cv_texture);
      CFRelease(uv_cv_texture);
      timing.MarkStage(VideoFrameStage::busy);
      return SubmitResult::dropped;
    }

    if (target->use == SlotUse::pending) {
      target->timing.MarkStage(VideoFrameStage::replaced);
    }
    target->ReleaseResources();
    target->y_cv_texture = y_cv_texture;
    target->uv_cv_texture = uv_cv_texture;
    target->y_texture = y_texture;
    target->uv_texture = uv_texture;
    target->native_frame = std::move(retained);
    CFTypeRef matrix = CVBufferCopyAttachment(pixel_buffer, kCVImageBufferYCbCrMatrixKey, nullptr);
    target->color = {pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                     matrix && CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)};
    if (matrix) CFRelease(matrix);
    target->width = width;
    target->height = height;
    target->remote_id.assign(remote_id);
    target->sequence = frames.next_sequence++;
    target->timing = timing;
    target->use = SlotUse::pending;
    target->valid = true;
    timing.MarkStage(VideoFrameStage::accepted);
    dispatch_epoch = frames.TryScheduleLocked(false);
  }
  DispatchRender(impl_->frames, dispatch_epoch);
  if (!impl_->native_path_logged.exchange(true, std::memory_order_acq_rel)) {
    LOG_INFO("macOS VideoToolbox-to-Metal native NV12 path enabled");
  }
  return SubmitResult::submitted;
}

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitCachedNv12(
    std::string_view remote_id, const uint8_t* data, size_t size, int width, int height,
    VideoLatencyFrame timing) {
  return SubmitNv12Internal(remote_id, data, size, width, height, false, timing);
}

MacMetalVideoRenderer::SubmitResult MacMetalVideoRenderer::SubmitNv12Internal(
    std::string_view remote_id, const uint8_t* data, size_t size, int width, int height,
    bool replace_pending, VideoLatencyFrame timing) {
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

    target->color = {};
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

    impl_->video_view =
        [[CrossDeskMetalVideoView alloc] initWithFrame:requested_view.frame];
    impl_->video_view.translatesAutoresizingMaskIntoConstraints = NO;
    impl_->metal_layer = impl_->video_view.surface;
    impl_->metal_layer.device = impl_->device;
    impl_->metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    impl_->metal_layer.framebufferOnly = YES;
    impl_->metal_layer.opaque = YES;
    impl_->metal_layer.backgroundColor = NSColor.blackColor.CGColor;
    // Skip VSync wait for immediate presentation and use triple buffering with
    // non-blocking timeout so nextDrawable never stalls bursts or occluded windows.
    impl_->metal_layer.maximumDrawableCount = 3;
    impl_->metal_layer.displaySyncEnabled = NO;
    impl_->metal_layer.allowsNextDrawableTimeout = YES;
    impl_->metal_layer.presentsWithTransaction = NO;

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

    if (main_window) {
      impl_->title_accessory_controller = InstallStreamTitlebar(window);
      auto* title_view = static_cast<CrossDeskStreamTitleView*>(impl_->title_accessory_controller.view);
      const auto frames = impl_->frames;
      title_view.surfaceInvalidationHandler = ^{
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
        const bool restored = impl_->ApplyDirectScanoutOnMainThread(false);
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
      };
      title_view.resizeVideoHandler = ^(NSWindow* resized_window) {
        // Native zoom runs a nested AppKit loop. Update geometry on the main
        // thread and trigger an async render without blocking AppKit.
        if (resized_window.isMiniaturized ||
            !(resized_window.occlusionState & NSWindowOcclusionStateVisible)) return;
        bool geometry_dirty = false;
        const CGSize raster_limit = impl_->UpdateVideoGeometry(
            impl_->last_top_inset_points, &geometry_dirty);
        const bool direct_scanout = impl_->direct_scanout_active;
        uint64_t dispatch_epoch = 0;
        {
          std::lock_guard lock(impl_->frames->mutex);
          if (impl_->frames->rendered_stream.empty()) return;
          const bool size_changed =
              std::abs(impl_->frames->raster_width - raster_limit.width) >= 1.0 ||
              std::abs(impl_->frames->raster_height - raster_limit.height) >= 1.0 ||
              impl_->frames->direct_scanout_active != direct_scanout;
          if (geometry_dirty || size_changed) {
            ++impl_->frames->geometry_generation;
            impl_->frames->native_surface_needs_redraw->store(
                true, std::memory_order_release);
          }
          impl_->frames->raster_width = raster_limit.width;
          impl_->frames->raster_height = raster_limit.height;
          impl_->frames->surface_visible = true;
          impl_->frames->direct_scanout_active = direct_scanout;
          dispatch_epoch =
              impl_->frames->TryScheduleLocked(geometry_dirty || size_changed);
        }
        DispatchRender(impl_->frames, dispatch_epoch);
      };
    }
    impl_->RestoreVideoViewOrder();
    const CGSize raster_limit = impl_->UpdateVideoGeometry(0.0);
    const bool visible = impl_->IsSurfaceVisibleOnMainThread();
    const bool direct_scanout = impl_->direct_scanout_active;
    const bool attached = impl_->video_view.superview != nil;
    uint64_t dispatch_epoch = 0;
    {
      std::lock_guard lock(impl_->frames->mutex);
      ++impl_->frames->render_epoch;
      ++impl_->frames->geometry_generation;
      impl_->frames->pipeline_state = SharedFrameState::PipelineState::kIdle;
      impl_->frames->attached = attached;
      impl_->frames->metal_layer = attached ? impl_->metal_layer : nil;
      impl_->frames->notify_ui = std::move(drawable_ready);
      impl_->frames->raster_width = raster_limit.width;
      impl_->frames->raster_height = raster_limit.height;
      impl_->frames->surface_visible = visible;
      impl_->frames->direct_scanout_active = direct_scanout;
      impl_->frames->native_surface_needs_redraw->store(true, std::memory_order_release);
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
      for (int row = 0; row < newest->height / 2; ++row) {
        std::memcpy(uv_destination +
                        static_cast<size_t>(row) * newest->width,
                    uv_source + static_cast<size_t>(row) * newest->uv_stride,
                    newest->width);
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

}  // namespace crossdesk
