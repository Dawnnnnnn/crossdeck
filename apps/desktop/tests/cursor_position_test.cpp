#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

#include <remote_action.h>
#include <remote_app_protocol.h>

#include "captured_cursor_image.h"
#include "cursor_image.h"
#include "cursor_position.h"
#include "cursor_presentation.h"
#include "display_info.h"
#include "features/input/pointer_motion.h"

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << message << '\n';
  return false;
}

}  // namespace

int main() {
  const std::vector<crossdesk::DisplayInfo> displays = {
      crossdesk::DisplayInfo("Test Display", 0, 0, 1920, 1080)};
  crossdesk::CursorState normalized_cursor{};
  bool ok = Expect(
      crossdesk::NormalizeCursorPosition(960.0, 540.0, displays, 0,
                                         &normalized_cursor) &&
          normalized_cursor.position_valid &&
          normalized_cursor.x == 0.5f && normalized_cursor.y == 0.5f,
      "cursor position should use continuous display extents");
  crossdesk::CursorImageCache<int> images;
  for (int id = 1; id <= 64; ++id) images.Insert(id, id);
  ok &= Expect(images.Touch(1), "the existing cursor image should be reusable");
  images.Insert(65, 65);
  ok &= Expect(images.Find(1) && !images.Find(2) && images.Find(65),
               "eviction must follow wire reference order");
  images.Clear();
  ok &= Expect(!images.Find(1) && !images.Find(65),
               "a new connection must start with an empty cursor cache");
  ok &= Expect(crossdesk::StraightCursorChannel(64, 128) == 128 &&
                   crossdesk::StraightCursorChannel(32, 128) == 64 &&
                   crossdesk::StraightCursorChannel(255, 0) == 0,
               "premultiplied cursor channels must convert to straight RGBA");

  using Mode = crossdesk::CursorRenderMode;
  using Shape = crossdesk::RemoteCursorShape;
  using Reason = crossdesk::CursorHiddenReason;
  using Platform = crossdesk::HostPlatform;
  using Presentation = crossdesk::CursorPresentation;
  normalized_cursor.visible = true;
  normalized_cursor.render_mode = Mode::embedded;
  ok &= Expect(Presentation::SuppressCursor(normalized_cursor, Shape::default_cursor),
               "embedded must suppress the local pointer even with an arrow selected");

  normalized_cursor.visible = false;
  normalized_cursor.render_mode = Mode::hidden;
  normalized_cursor.hidden_reason = Reason::no_pointing_device;
  Presentation windows;
  windows.Observe(normalized_cursor, 100);
  ok &= Expect(Presentation::SuppressCursor(normalized_cursor, windows.Resolve(100, Platform::Windows)),
               "Windows without a pointing device should wait for input before showing a fallback");
  windows.NoteInput(200);
  const auto windows_shape = windows.Resolve(200, Platform::Windows);
  ok &= Expect(windows_shape == Shape::default_cursor &&
                   !Presentation::SuppressCursor(normalized_cursor, windows_shape),
               "Windows without a pointing device must show its fallback arrow during input");

  normalized_cursor.render_mode = Mode::separate;
  normalized_cursor.visible = true;
  normalized_cursor.shape = Shape::default_cursor;
  Presentation mac;
  mac.Observe(normalized_cursor, 100);
  normalized_cursor.render_mode = Mode::hidden;
  normalized_cursor.visible = false;
  normalized_cursor.hidden_reason = Reason::system_hidden;
  mac.Observe(normalized_cursor, 200);
  const auto mac_shape = mac.Resolve(200, Platform::MacOS);
  ok &= Expect(mac_shape == Shape::default_cursor &&
                   !Presentation::SuppressCursor(normalized_cursor, mac_shape),
               "macOS hiding its cursor after typing must retain its local locator");

  const auto frame = crossdesk::ContainedVideoBounds(1280, 720, 1024, 768);
  if (!Expect(frame && frame->left == 160 && frame->right == 1120 &&
                  !frame->Normalize({1120, 360}) && !frame->Normalize({640, 720}),
              "normalization must exclude the right and bottom edges of the video")) {
    return 1;
  }
  crossdesk::PointerMotion motion;
  motion.Start({640, 360}, *frame);
  for (int i = 0; i < 4; ++i) motion.Move(0.25, 0.25, *frame, 50);
  ok &= Expect(motion.Position().x == 640.5f && motion.Position().y == 360.5f,
               "fractional raw movement must accumulate at low sensitivity");
  auto point = motion.Move(1000, 800, *frame, 50);
  ok &= Expect(frame->Contains(point) && point.x == frame->LastPoint().x &&
                   point.y == frame->LastPoint().y && motion.ExitEdge() == crossdesk::VideoEdge::Bottom &&
                   !frame->Contains(motion.ProjectedPosition()),
               "relative capture must reach the last point and use the dominant diagonal exit");
  point = motion.Move(-1, -1, *frame, 200);
  ok &= Expect(point.x < frame->LastPoint().x && point.y < frame->LastPoint().y &&
                   !motion.ExitEdge(),
               "reversing at a clamped edge must respond immediately");
  motion.Start({1118, 360}, *frame);
  motion.Move(2, 0, *frame, 200);
  ok &= Expect(!motion.ExitEdge(), "initial contact must not release capture");
  motion.Move(4, 0, *frame, 200);
  ok &= Expect(motion.ExitEdge() == crossdesk::VideoEdge::Right,
               "continued outward motion must release capture");

  using crossdesk::VideoEdge;
  using crossdesk::VideoPoint;
  struct EdgeCase {
    VideoEdge edge;
    double dx, dy;
    VideoPoint outside, near_edge, inside;
  };
  const EdgeCase edges[] = {
      {VideoEdge::Left, -1200, 0, {156, 360}, {161, 360}, {162, 360}},
      {VideoEdge::Top, 0, -1200, {640, -4}, {640, 1}, {640, 2}},
      {VideoEdge::Right, 1200, 0, {1124, 360}, {1119, 360}, {1118, 360}},
      {VideoEdge::Bottom, 0, 1200, {640, 724}, {640, 719}, {640, 718}},
  };
  for (const int sensitivity : {50, 200}) {
    for (const auto& test : edges) {
      motion.Start({640, 360}, *frame);
      const auto hotspot = motion.Move(test.dx, test.dy, *frame, sensitivity);
      const auto outside = frame->OffsetFromEdge(hotspot, test.edge, 4);
      ok &= Expect(motion.ExitEdge() == test.edge && outside.x == test.outside.x &&
                       outside.y == test.outside.y && !frame->Contains(outside),
                   "edge handoff must land outside without moving along the edge");
      ok &= Expect(!frame->HasReenteredFrom(outside, test.edge, 2) &&
                       !frame->HasReenteredFrom(test.near_edge, test.edge, 2) &&
                       frame->HasReenteredFrom(test.inside, test.edge, 2),
                   "reentry must cross the inset of the exit edge");
      for (const float pixel : {0.5f, 1.0f}) {
        const auto fallback = frame->Clamp(frame->OffsetFromEdge(hotspot, test.edge, -pixel));
        ok &= Expect(frame->Contains(fallback) &&
                         !frame->HasReenteredFrom(fallback, test.edge, 2),
                     "screen-edge fallback must land in-frame without triggering reentry");
      }
    }
  }
  ok &= Expect(frame->HasReenteredFrom({161, 2}, VideoEdge::Top, 2),
               "top reentry must not also require an inset from the side edge");

  motion.Start({640, 360}, *frame);
  point = motion.Update({1279, 719}, *frame, 200);
  ok &= Expect(frame->Normalize(point) && point.x == frame->LastPoint().x &&
                   point.y == frame->LastPoint().y,
               "absolute fallback must clamp the adjusted hotspot inside the contained video");

  // RemoteApp window coordinate mapping, even-alignment floor crop, DWM
  // extended border compensation, drag anchor anti-oscillation, and cursor
  // inverse mapping.
  {
    const auto near = [](double a, double b, double eps = 1e-4) {
      return std::abs(a - b) <= eps;
    };

    // 1. Standard even window + multi-monitor negative origin.
    crossdesk::RemoteAppFrameGeometry even_geom{};
    even_geom.window_bounds = {-1920, 100, 800, 600};
    even_geom.encoded_width = 800;
    even_geom.encoded_height = 600;
    crossdesk::RemoteAppScreenPoint mapped{};
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.0f, 0.0f, even_geom,
                                                        &mapped) &&
                     near(mapped.x, -1920.0) && near(mapped.y, 100.0) &&
                     mapped.pixel_x == -1920 && mapped.pixel_y == 100,
                 "RemoteApp origin mapping failed on negative monitor bounds");
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.5f, 0.5f, even_geom,
                                                        &mapped) &&
                     near(mapped.x, -1520.0) && near(mapped.y, 400.0) &&
                     mapped.pixel_x == -1520 && mapped.pixel_y == 400,
                 "RemoteApp midpoint mapping failed");
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(1.0f, 1.0f, even_geom,
                                                        &mapped) &&
                     near(mapped.x, -1120.0) && near(mapped.y, 700.0) &&
                     mapped.pixel_x == -1121 && mapped.pixel_y == 699,
                 "RemoteApp bottom-right pixel must clamp inside exclusive edge");

    // 2. Odd-dimension floor-even crop compensation (801x601 -> 800x600 GPU NV12 crop).
    crossdesk::RemoteAppFrameGeometry odd_geom{};
    odd_geom.window_bounds = {100, 200, 801, 601};
    odd_geom.encoded_width = 800;
    odd_geom.encoded_height = 600;
    odd_geom.scale_factor = 1.0;
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.5f, 0.5f, odd_geom,
                                                        &mapped) &&
                     near(mapped.x, 500.0) && near(mapped.y, 500.0) &&
                     mapped.pixel_x == 500 && mapped.pixel_y == 500,
                 "odd-cropped window must map against 800x600 cropped extent, not 801x601");
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(1.0f, 1.0f, odd_geom,
                                                        &mapped) &&
                     near(mapped.x, 900.0) && near(mapped.y, 800.0) &&
                     mapped.pixel_x == 899 && mapped.pixel_y == 799,
                 "odd-cropped window upper bound must stop before the cropped 1px margin");

    // 3. Downscaled frame (3840x2160 -> 1920x1080) must span full window extent.
    crossdesk::RemoteAppFrameGeometry scaled_geom{};
    scaled_geom.window_bounds = {0, 0, 3840, 2160};
    scaled_geom.encoded_width = 1920;
    scaled_geom.encoded_height = 1080;
    scaled_geom.scale_factor = 1.0;
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.5f, 0.5f, scaled_geom,
                                                        &mapped) &&
                     near(mapped.x, 1920.0) && near(mapped.y, 1080.0),
                 "downscaled RemoteApp frame must still span full logical window");

    // 4. macOS Retina 2x backingScaleFactor (points <-> physical pixels).
    crossdesk::RemoteAppFrameGeometry retina_geom{};
    retina_geom.window_bounds = {50, 80, 801, 601};
    retina_geom.encoded_width = 1602;
    retina_geom.encoded_height = 1202;
    retina_geom.scale_factor = 2.0;
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.5f, 0.5f, retina_geom,
                                                        &mapped) &&
                     near(mapped.x, 450.5) && near(mapped.y, 380.5),
                 "Retina 2x window frame mapping failed");

    // 5. Windows DWM invisible border compensation (GetWindowRect vs DWMWA_EXTENDED_FRAME_BOUNDS).
    const crossdesk::RemoteAppRect win_rect{100, 100, 815, 608};
    const crossdesk::RemoteAppRect dwm_rect{107, 100, 801, 601};
    const auto dwm_geom = crossdesk::MakeRemoteAppFrameGeometryWithDwm(
        win_rect, dwm_rect, 800, 600, 1.0);
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.0f, 0.0f, dwm_geom,
                                                        &mapped) &&
                     near(mapped.x, 107.0) && near(mapped.y, 100.0) &&
                     mapped.pixel_x == 107 && mapped.pixel_y == 100,
                 "DWM extended border compensation must eliminate ~7px left shadow offset");
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.5f, 0.5f, dwm_geom,
                                                        &mapped) &&
                     near(mapped.x, 507.0) && near(mapped.y, 400.0),
                 "DWM + odd-crop combined mapping must align with visible cropped frame");
    // When capture surface spans full GetWindowRect, keep raw window origin.
    const auto raw_geom = crossdesk::MakeRemoteAppFrameGeometryWithDwm(
        win_rect, dwm_rect, 814, 608, 1.0);
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.0f, 0.0f, raw_geom,
                                                        &mapped) &&
                     near(mapped.x, 100.0) && near(mapped.y, 100.0),
                 "raw window capture must retain GetWindowRect origin");

    // 6. Drag anchor anti-oscillation state machine.
    crossdesk::RemoteAppDragAnchor anchor;
    crossdesk::RemoteAppFrameGeometry live_geom{};
    live_geom.window_bounds = {100, 100, 800, 600};
    live_geom.encoded_width = 800;
    live_geom.encoded_height = 600;

    ok &= Expect(!anchor.IsAnchored() &&
                     anchor.OnButtonDown(1u, 0.50f, 0.02f, live_geom, &mapped) &&
                     anchor.IsAnchored() && near(mapped.x, 500.0) &&
                     near(mapped.y, 112.0),
                 "drag anchor must latch on button down");
    // First drag step moves cursor +40px -> OS moves window origin 100 -> 140.
    ok &= Expect(anchor.OnMove(0.55f, 0.02f, live_geom, &mapped) &&
                     near(mapped.x, 540.0) && near(mapped.y, 112.0),
                 "initial drag step should advance by +40px");
    live_geom.window_bounds.left = 140;
    // Next drag step (+8px in normalized space) must NOT jump to 140 + 0.56*800 = 588.
    ok &= Expect(anchor.OnMove(0.56f, 0.02f, live_geom, &mapped) &&
                     near(mapped.x, 548.0) && near(mapped.y, 112.0),
                 "drag anchor must prevent feedback oscillation when window moves");
    // Secondary button press/release must not drop anchor while primary is held.
    ok &= Expect(anchor.OnButtonDown(2u, 0.56f, 0.02f, live_geom, &mapped) &&
                     anchor.PressedButtonsMask() == 3u &&
                     anchor.OnButtonUp(2u, 0.56f, 0.02f, live_geom, &mapped) &&
                     anchor.IsAnchored() && anchor.PressedButtonsMask() == 1u,
                 "releasing a secondary button must keep primary drag anchored");
    // Releasing primary button finalizes drag and synchronizes next move to new window bounds.
    live_geom.window_bounds.left = 260;
    ok &= Expect(anchor.OnButtonUp(1u, 0.70f, 0.02f, live_geom, &mapped) &&
                     near(mapped.x, 660.0) && !anchor.IsAnchored() &&
                     anchor.OnMove(0.50f, 0.50f, live_geom, &mapped) &&
                     near(mapped.x, 660.0) && near(mapped.y, 400.0),
                 "button release must unanchor and resync subsequent moves to moved window");
    // Reset clears active drag anchor cleanly.
    ok &= Expect(anchor.OnButtonDown(1u, 0.25f, 0.25f, live_geom, &mapped) &&
                     anchor.IsAnchored(),
                 "re-latching drag anchor failed");
    anchor.Reset();
    ok &= Expect(!anchor.IsAnchored() && anchor.PressedButtonsMask() == 0u,
                 "Reset must clear drag anchor state");

    // 7. Inverse cursor mapping & inside/outside detection.
    crossdesk::RemoteAppCursorMapping cur{};
    ok &= Expect(crossdesk::MapScreenCursorToWindow(507.0, 400.0, dwm_geom,
                                                    &cur) &&
                     cur.inside && near(cur.x, 0.5) && near(cur.y, 0.5),
                 "cursor inside DWM-compensated window must invert normalized coordinates");
    ok &= Expect(crossdesk::MapScreenCursorToWindow(107.0, 100.0, dwm_geom,
                                                    &cur) &&
                     cur.inside && near(cur.x, 0.0) && near(cur.y, 0.0),
                 "cursor at top-left visible corner must be inside");
    // Inside the 7px invisible DWM shadow border (x=104 < 107) -> outside.
    ok &= Expect(crossdesk::MapScreenCursorToWindow(104.0, 200.0, dwm_geom,
                                                    &cur) &&
                     !cur.inside && near(cur.x, 0.0),
                 "cursor in invisible DWM border must be classified outside");
    // In the 1px odd-cropped right edge (x=907 == 107 + 800) -> outside.
    ok &= Expect(crossdesk::MapScreenCursorToWindow(907.0, 400.0, dwm_geom,
                                                    &cur) &&
                     !cur.inside && near(cur.x, 1.0),
                 "cursor on exclusive right/odd-cropped edge must be classified outside");

    // 8. Reject NaN / Inf / degenerate geometry.
    const float nan_val = std::numeric_limits<float>::quiet_NaN();
    crossdesk::RemoteAppFrameGeometry bad_geom{};
    bad_geom.window_bounds = {0, 0, 0, 0};
    ok &= Expect(!crossdesk::MapWindowNormalizedToScreen(nan_val, 0.5f, dwm_geom,
                                                         &mapped) &&
                     !crossdesk::MapWindowNormalizedToScreen(0.5f, 0.5f, bad_geom,
                                                             &mapped) &&
                     !crossdesk::MapScreenCursorToWindow(nan_val, 10.0, dwm_geom,
                                                         &cur) &&
                     !crossdesk::MapScreenCursorToWindow(10.0, 10.0, bad_geom,
                                                         &cur),
                 "NaN coordinates and degenerate window rects must be rejected");
  }
  return ok ? 0 : 1;
}
