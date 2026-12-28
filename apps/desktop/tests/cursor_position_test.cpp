#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <vector>

#include <remote_action.h>
#include <remote_app_protocol.h>

#include "application/local_display_modes.h"
#include "application/local_resolution_match.h"
#include "application/remote_update_reconnect.h"
#include "captured_cursor_image.h"
#include "cursor_image.h"
#include "cursor_position.h"
#include "cursor_presentation.h"
#include "display_info.h"
#include "features/input/pointer_motion.h"
#include "features/settings/remote_display_settings_store.h"
#include "runtime/extended_display_runtime.h"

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

    // 6b. Drag extrapolation outside [0, 1] window bounds clamped to virtual desktop.
    {
      const crossdesk::RemoteAppRect virtual_desktop{-1920, 0, 3840, 1080};
      crossdesk::RemoteAppFrameGeometry drag_geom{};
      drag_geom.window_bounds = {100, 100, 800, 600};
      drag_geom.encoded_width = 800;
      drag_geom.encoded_height = 600;
      crossdesk::RemoteAppDragAnchor ext_anchor;
      ok &= Expect(ext_anchor.OnButtonDown(1u, 0.5f, 0.05f, drag_geom, &mapped,
                                           true, &virtual_desktop) &&
                       near(mapped.x, 500.0) && near(mapped.y, 130.0),
                   "extrapolated drag anchor latch failed");
      // Move far beyond right edge of original window (nx = 1.5 -> x = 1300).
      ok &= Expect(ext_anchor.OnMove(1.5f, -0.25f, drag_geom, &mapped, true,
                                     &virtual_desktop) &&
                       near(mapped.x, 1300.0) && near(mapped.y, 0.0),
                   "extrapolated drag must travel beyond [0,1] window bounds and clamp to virtual desktop");
      // Move far left onto negative secondary monitor (nx = -1.0 -> x = -700).
      ok &= Expect(ext_anchor.OnMove(-1.0f, 0.5f, drag_geom, &mapped, true,
                                     &virtual_desktop) &&
                       near(mapped.x, -700.0) && near(mapped.y, 400.0),
                   "extrapolated drag must support negative multi-monitor coordinates");
      ok &= Expect(ext_anchor.OnButtonUp(1u, -1.0f, 0.5f, drag_geom, &mapped,
                                         true, &virtual_desktop) &&
                       !ext_anchor.IsAnchored(),
                   "extrapolated drag release failed");
    }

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

  // Headless remote-update reconnect tracker (remote_update_only = true).
  {
    using Tracker = crossdesk::RemoteUpdateReconnectTracker;
    using Phase = Tracker::Phase;
    const Tracker::Clock::time_point t0{};
    Tracker tracker;

    Tracker::Target target{};
    target.remote_id = "peer-headless";
    target.password = "secret-pass";
    target.remember_password = true;
    target.remote_update_only = true;
    target.previous_version = "1.7.13-28";
    target.expected_version = "1.7.13-29";
    target.estimated_restart_seconds = 25;

    tracker.Begin(target, t0);
    auto snap = tracker.GetSnapshot(t0);
    ok &= Expect(tracker.Active() && tracker.Matches("peer-headless") &&
                     snap.phase == Phase::WaitingForRestart &&
                     snap.remote_update_only &&
                     !tracker.PollShouldAttempt(t0 + std::chrono::seconds(10)),
                 "headless reconnect tracker must wait for disconnect and preserve remote_update_only");

    tracker.OnDisconnected(t0 + std::chrono::seconds(2));
    snap = tracker.GetSnapshot(t0 + std::chrono::seconds(2));
    ok &= Expect(snap.phase == Phase::Reconnecting && snap.remote_update_only &&
                     !tracker.PollShouldAttempt(t0 + std::chrono::seconds(5)),
                 "headless reconnect must respect initial disconnect delay");
    ok &= Expect(tracker.PollShouldAttempt(t0 + std::chrono::seconds(7)),
                 "headless reconnect must trigger first attempt after delay");
    snap = tracker.GetSnapshot(t0 + std::chrono::seconds(7));
    ok &= Expect(snap.attempts == 1 && snap.attempt_in_flight &&
                     snap.remote_update_only,
                 "headless reconnect snapshot must report in-flight attempt");
    ok &= Expect(!tracker.PollShouldAttempt(t0 + std::chrono::seconds(8)),
                 "must not double-fire while attempt is in flight");

    tracker.OnAttemptFailed(t0 + std::chrono::seconds(9));
    ok &= Expect(tracker.PollShouldAttempt(t0 + std::chrono::seconds(15)),
                 "failed attempt must schedule backoff retry");
    ok &= Expect(tracker.OnReconnectedWithVersion("1.7.13-29") == Phase::Succeeded,
                 "upgraded version must verify as Succeeded");
    snap = tracker.GetSnapshot(t0 + std::chrono::seconds(16));
    ok &= Expect(!tracker.Active() && snap.phase == Phase::Succeeded &&
                     snap.confirmed_version == "1.7.13-29" &&
                     snap.remote_update_only && tracker.target().password.empty(),
                 "Succeeded must confirm version, keep remote_update_only, and scrub password");

    // Version unchanged path.
    tracker.Begin(target, t0);
    tracker.OnDisconnected(t0 + std::chrono::seconds(1));
    ok &= Expect(tracker.OnReconnectedWithVersion("1.7.13-28") ==
                     Phase::VersionUnchanged &&
                     !tracker.Active() && tracker.target().password.empty(),
                 "same version after restart must report VersionUnchanged");

    // Timeout path after 90s.
    tracker.Begin(target, t0);
    tracker.OnDisconnected(t0 + std::chrono::seconds(1));
    ok &= Expect(!tracker.PollShouldAttempt(t0 + std::chrono::seconds(91)) &&
                     tracker.GetSnapshot(t0 + std::chrono::seconds(91)).phase ==
                         Phase::TimedOut &&
                     tracker.target().password.empty(),
                 "exceeding 90s deadline must transition to TimedOut and scrub password");

    tracker.Cancel();
    snap = tracker.GetSnapshot(t0);
    ok &= Expect(!tracker.Active() && snap.phase == Phase::Idle &&
                     !snap.remote_update_only,
                 "Cancel must reset tracker state");

    // Interactive desktop session: repeated host-offline join failures
    // (closing_=true && join_error_!=nullptr -> OnDisconnected + cleanup)
    // must advance through progressive backoff attempts 1..6 instead of
    // stalling at attempt 1, and unchanged version must report VersionUnchanged.
    Tracker::Target interactive{};
    interactive.remote_id = "peer-desktop";
    interactive.password = "desktop-secret";
    interactive.remember_password = true;
    interactive.remote_update_only = false;
    interactive.previous_version = "1.7.13-31";
    interactive.expected_version = "1.7.13-32";
    interactive.estimated_restart_seconds = 30;

    auto now = t0;
    tracker.Begin(interactive, now);
    now += std::chrono::seconds(1);
    tracker.OnDisconnected(now);  // Original session closes for host restart.
    // Initial disconnect delay = clamp(30/5, 4, 8) = 6s.
    ok &= Expect(!tracker.PollShouldAttempt(now + std::chrono::seconds(5)),
                 "desktop reconnect must wait for initial disconnect delay");
    now += std::chrono::seconds(6);
    ok &= Expect(tracker.PollShouldAttempt(now) &&
                     tracker.GetSnapshot(now).attempts == 1 &&
                     tracker.GetSnapshot(now).attempt_in_flight,
                 "desktop reconnect must start attempt 1 after initial delay");

    const std::array<int, 5> expected_backoffs = {5, 6, 8, 10, 12};
    for (std::size_t i = 0; i < expected_backoffs.size(); ++i) {
      // Simulate PollIdJoin result=5 (device offline) -> OnDisconnected + DisconnectSession.
      now += std::chrono::seconds(1);
      tracker.OnDisconnected(now);
      const auto after_fail = tracker.GetSnapshot(now);
      ok &= Expect(tracker.Active() && !after_fail.attempt_in_flight &&
                       after_fail.phase == Phase::Reconnecting &&
                       after_fail.attempts == static_cast<int>(i + 1),
                   "offline join failure must clear in-flight flag and stay active");
      ok &= Expect(!tracker.PollShouldAttempt(
                       now + std::chrono::seconds(expected_backoffs[i] - 1)),
                   "backoff must not fire early after offline join failure");
      now += std::chrono::seconds(expected_backoffs[i]);
      ok &= Expect(tracker.PollShouldAttempt(now) &&
                       tracker.GetSnapshot(now).attempts ==
                           static_cast<int>(i + 2) &&
                       tracker.GetSnapshot(now).attempt_in_flight,
                   "desktop reconnect must advance to the next backoff attempt");
    }
    ok &= Expect(tracker.OnReconnectedWithVersion("1.7.13-31") ==
                     Phase::VersionUnchanged &&
                     !tracker.Active(),
                 "reconnecting to an unchanged host version must report VersionUnchanged");
    tracker.Begin(interactive, t0);
    tracker.OnDisconnected(t0 + std::chrono::seconds(1));
    ok &= Expect(tracker.PollShouldAttempt(t0 + std::chrono::seconds(7)) &&
                     tracker.OnReconnectedWithVersion("1.7.13-32") ==
                         Phase::Succeeded,
                 "reconnecting to the upgraded host version must report Succeeded");
  }

  // ExtendedDisplayRuntime pure policy, cursor remapping, reverse input
  // coordinate mapping (including negative virtual-desktop coordinates), and
  // 10-second unexpected-disconnect grace timer.
  {
    const auto near = [](double a, double b, double eps = 1e-4) {
      return std::abs(a - b) <= eps;
    };

    // 1. Host command policy evaluator.
    crossdesk::ExtendedDisplayAccessContext ctx{};
    ctx.host_supported = true;
    ctx.authorized_controller = true;
    ctx.uses_host_mirror = false;
    ctx.no_screen_only = false;
    ctx.privacy_active = false;
    ctx.screen_locked = false;
    ctx.has_active_owner = false;
    ctx.active_count = 0;
    ctx.max_count = 1;
    ctx.requester_id = "ctrl-a";

    crossdesk::ExtendedDisplayCommand start_cmd{};
    start_cmd.action = crossdesk::ExtendedDisplayAction::start;
    start_cmd.width = 1920;
    start_cmd.height = 1080;
    start_cmd.refresh_rate = 60;
    start_cmd.placement = crossdesk::ExtendedDisplayPlacement::left;

    auto dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(ctx, start_cmd);
    ok &= Expect(dec.allowed && !dec.should_reply_error,
                 "authorized start on supported host must be allowed");

    // Unauthorized controller & host mirror -> silent drop.
    {
      auto bad = ctx;
      bad.authorized_controller = false;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(bad, start_cmd);
      ok &= Expect(!dec.allowed && !dec.should_reply_error,
                   "unauthorized controller must be dropped silently");
      bad = ctx;
      bad.uses_host_mirror = true;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(bad, start_cmd);
      ok &= Expect(!dec.allowed && !dec.should_reply_error,
                   "host mirror must be dropped silently");
    }

    // Unsupported host platform -> reply unsupported.
    {
      auto unsupported = ctx;
      unsupported.host_supported = false;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(unsupported,
                                                            start_cmd);
      ok &= Expect(!dec.allowed && dec.should_reply_error &&
                       dec.reason == crossdesk::kExtendedDisplayReasonUnsupported,
                   "unsupported host must return unsupported reason");
    }

    // No-screen-only controller -> unauthorized.
    {
      auto ns = ctx;
      ns.no_screen_only = true;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(ns, start_cmd);
      ok &= Expect(
          !dec.allowed && dec.should_reply_error &&
              dec.reason == crossdesk::kExtendedDisplayReasonSessionUnauthorized,
          "no-screen-only session must not provision extended display");
    }

    // Privacy screen active -> privacy_active; query still allowed.
    {
      auto priv = ctx;
      priv.privacy_active = true;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(priv, start_cmd);
      ok &= Expect(
          !dec.allowed && dec.should_reply_error &&
              dec.reason == crossdesk::kExtendedDisplayReasonPrivacyActive,
          "start while privacy screen active must return privacy_active");
      crossdesk::ExtendedDisplayCommand query_cmd{};
      query_cmd.action = crossdesk::ExtendedDisplayAction::query;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(priv, query_cmd);
      ok &= Expect(dec.allowed, "read-only query must remain allowed");
    }

    // Screen locked -> unauthorized.
    {
      auto locked = ctx;
      locked.screen_locked = true;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(locked, start_cmd);
      ok &= Expect(
          !dec.allowed && dec.should_reply_error &&
              dec.reason == crossdesk::kExtendedDisplayReasonSessionUnauthorized,
          "start while host screen locked must be denied");
    }

    // Limit reached for another controller, but same owner reconnect allowed.
    {
      auto busy = ctx;
      busy.has_active_owner = true;
      busy.active_owner_id = "ctrl-a";
      busy.active_count = 1;
      busy.requester_id = "ctrl-b";
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(busy, start_cmd);
      ok &= Expect(!dec.allowed && dec.should_reply_error &&
                       dec.reason == crossdesk::kExtendedDisplayReasonLimitReached,
                   "second controller exceeding max_count must receive limit_reached");

      crossdesk::ExtendedDisplayCommand update_cmd = start_cmd;
      update_cmd.action = crossdesk::ExtendedDisplayAction::update_layout;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(busy, update_cmd);
      ok &= Expect(
          !dec.allowed && dec.should_reply_error &&
              dec.reason == crossdesk::kExtendedDisplayReasonSessionUnauthorized,
          "non-owner update_layout must be rejected");

      crossdesk::ExtendedDisplayCommand stop_cmd{};
      stop_cmd.action = crossdesk::ExtendedDisplayAction::stop;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(busy, stop_cmd);
      ok &= Expect(
          !dec.allowed && dec.should_reply_error &&
              dec.reason == crossdesk::kExtendedDisplayReasonSessionUnauthorized,
          "non-owner stop must be rejected");

      busy.requester_id = "ctrl-a";
      ok &= Expect(
          crossdesk::EvaluateExtendedDisplayCommandPolicy(busy, start_cmd).allowed &&
              crossdesk::EvaluateExtendedDisplayCommandPolicy(busy, update_cmd).allowed &&
              crossdesk::EvaluateExtendedDisplayCommandPolicy(busy, stop_cmd).allowed,
          "current owner must be allowed to start/reconnect, update_layout, and stop");
    }

    // Invalid params -> invalid_params.
    {
      auto bad_cmd = start_cmd;
      bad_cmd.width = 100;
      dec = crossdesk::EvaluateExtendedDisplayCommandPolicy(ctx, bad_cmd);
      ok &= Expect(!dec.allowed && dec.should_reply_error &&
                       dec.reason == crossdesk::kExtendedDisplayReasonInvalidParams,
                   "out-of-range resolution must return invalid_params");
    }

    // 2. Host cursor -> extended display normalized remapping.
    float nx = 0.0f;
    float ny = 0.0f;
    bool in_bounds = false;
    // Right placement [1920, 0, 3840, 1080].
    ok &= Expect(crossdesk::MapHostCursorToExtendedDisplay(
                     1920, 0, 3840, 1080, 2880.0, 540.0, &nx, &ny, &in_bounds) &&
                     in_bounds && near(nx, 0.5) && near(ny, 0.5),
                 "right-placed extended display midpoint cursor mapping failed");
    ok &= Expect(crossdesk::MapHostCursorToExtendedDisplay(
                     1920, 0, 3840, 1080, 960.0, 540.0, &nx, &ny, &in_bounds) &&
                     !in_bounds,
                 "cursor on primary monitor must report in_bounds=false");
    ok &= Expect(crossdesk::MapHostCursorToExtendedDisplay(
                     1920, 0, 3840, 1080, 3840.0, 540.0, &nx, &ny, &in_bounds) &&
                     !in_bounds,
                 "cursor on exclusive right edge must report in_bounds=false");

    // Left negative placement [-1920, 0, 0, 1080].
    ok &= Expect(crossdesk::MapHostCursorToExtendedDisplay(
                     -1920, 0, 0, 1080, -1920.0, 0.0, &nx, &ny, &in_bounds) &&
                     in_bounds && near(nx, 0.0) && near(ny, 0.0),
                 "left negative placement origin must map to (0, 0)");
    ok &= Expect(crossdesk::MapHostCursorToExtendedDisplay(
                     -1920, 0, 0, 1080, -960.0, 540.0, &nx, &ny, &in_bounds) &&
                     in_bounds && near(nx, 0.5) && near(ny, 0.5),
                 "left negative placement midpoint must map to (0.5, 0.5)");
    ok &= Expect(crossdesk::MapHostCursorToExtendedDisplay(
                     -1920, 0, 0, 1080, 0.0, 540.0, &nx, &ny, &in_bounds) &&
                     !in_bounds,
                 "left negative placement must exclude primary x=0");

    // Top negative placement [0, -1080, 1920, 0].
    ok &= Expect(crossdesk::MapHostCursorToExtendedDisplay(
                     0, -1080, 1920, 0, 960.0, -540.0, &nx, &ny, &in_bounds) &&
                     in_bounds && near(nx, 0.5) && near(ny, 0.5),
                 "top negative placement midpoint must map to (0.5, 0.5)");
    ok &= Expect(crossdesk::MapHostCursorToExtendedDisplay(
                     0, -1080, 1920, 0, 960.0, 0.0, &nx, &ny, &in_bounds) &&
                     !in_bounds,
                 "top negative placement must exclude primary y=0");

    // NaN / invalid rect rejection.
    const double nan_d = std::numeric_limits<double>::quiet_NaN();
    ok &= Expect(!crossdesk::MapHostCursorToExtendedDisplay(
                     100, 100, 100, 200, 100.0, 150.0, &nx, &ny, &in_bounds) &&
                     !crossdesk::MapHostCursorToExtendedDisplay(
                         0, 0, 1920, 1080, nan_d, 100.0, &nx, &ny, &in_bounds),
                 "degenerate rect and NaN cursor must return false");

    // 3. Reverse controller pointer -> virtual desktop pixel mapping.
    int px = 0;
    int py = 0;
    ok &= Expect(crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                     1920, 0, 3840, 1080, 0.0f, 0.0f, &px, &py) &&
                     px == 1920 && py == 0,
                 "right placement (0,0) reverse mapping failed");
    ok &= Expect(crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                     1920, 0, 3840, 1080, 1.0f, 1.0f, &px, &py) &&
                     px == 3839 && py == 1079,
                 "right placement (1,1) must clamp to right-1, bottom-1");
    ok &= Expect(crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                     -1920, 0, 0, 1080, 0.0f, 0.0f, &px, &py) &&
                     px == -1920 && py == 0,
                 "left negative placement (0,0) reverse mapping failed");
    ok &= Expect(crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                     -1920, 0, 0, 1080, 0.5f, 0.5f, &px, &py) &&
                     px == -960 && py == 540,
                 "left negative placement (0.5,0.5) reverse mapping failed");
    ok &= Expect(crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                     -1920, 0, 0, 1080, 1.0f, 1.0f, &px, &py) &&
                     px == -1 && py == 1079,
                 "left negative placement (1,1) must stay at -1 without bleeding to x=0");
    ok &= Expect(crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                     0, -1080, 1920, 0, 1.0f, 1.0f, &px, &py) &&
                     px == 1919 && py == -1,
                 "top negative placement (1,1) must stay at y=-1");
    ok &= Expect(crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                     -1920, -1080, 0, 0, -0.5f, 2.0f, &px, &py) &&
                     px == -1920 && py == -1,
                 "out-of-range normalized input must clamp inside bounds");
    const float nan_f = std::numeric_limits<float>::quiet_NaN();
    ok &= Expect(!crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                     0, 0, 1920, 1080, nan_f, 0.5f, &px, &py) &&
                     !crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
                         100, 0, 100, 1080, 0.5f, 0.5f, &px, &py),
                 "NaN pointer and degenerate rect must be rejected");

    // 4. 10-second unexpected-disconnect grace timer.
    crossdesk::ExtendedDisplayGraceTimer grace;
    const auto g0 = crossdesk::ExtendedDisplayGraceTimer::Clock::time_point{};
    grace.Enter("ctrl-a", g0);
    ok &= Expect(grace.Active() && grace.OwnerId() == "ctrl-a" &&
                     !grace.IsExpired(g0 + std::chrono::seconds(9)) &&
                     grace.IsExpired(g0 + std::chrono::seconds(10)),
                 "grace timer must expire exactly at 10s");
    ok &= Expect(!grace.TryClaimReconnect("ctrl-b", g0 + std::chrono::seconds(3)) &&
                     grace.Active(),
                 "another peer must not claim grace period");
    ok &= Expect(grace.TryClaimReconnect("ctrl-a", g0 + std::chrono::seconds(5)) &&
                     !grace.Active(),
                 "original owner reconnecting within 10s must seamlessly reclaim");
    grace.Enter("ctrl-a", g0);
    ok &= Expect(!grace.TryClaimReconnect("ctrl-a", g0 + std::chrono::seconds(10)) &&
                     grace.IsExpired(g0 + std::chrono::seconds(10)),
                 "reconnect at or after 10s deadline must fail");
    grace.Cancel();
    ok &= Expect(!grace.Active(), "Cancel must clear grace timer");

    // 5. Live bounds refresh -> cursor & reverse pointer mapping after
    // resolution change and staggered/negative drag.
    {
      // Simulate initial 1920x1080 on right [1920, 0, 3840, 1080], then user
      // resizes to 2560x1440 and drags vertically to y=260 -> [1920, 260, 4480, 1700].
      const crossdesk::DisplayRect stale_bounds{1920, 0, 3840, 1080, false};
      const crossdesk::DisplayRect live_staggered{1920, 260, 4480, 1700, false};
      ok &= Expect(
          crossdesk::MapHostCursorToExtendedDisplay(
              stale_bounds.left, stale_bounds.top, stale_bounds.right,
              stale_bounds.bottom, 4000.0, 1400.0, &nx, &ny, &in_bounds) &&
              !in_bounds,
          "stale bounds would wrongly classify cursor on resized display as out of bounds");
      ok &= Expect(
          crossdesk::MapHostCursorToExtendedDisplay(
              live_staggered.left, live_staggered.top, live_staggered.right,
              live_staggered.bottom, 3200.0, 980.0, &nx, &ny, &in_bounds) &&
              in_bounds && near(nx, 0.5) && near(ny, 0.5),
          "refreshed staggered bounds must keep cursor visible at midpoint");
      ok &= Expect(
          crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
              live_staggered.left, live_staggered.top, live_staggered.right,
              live_staggered.bottom, 0.5f, 0.5f, &px, &py) &&
              px == 3200 && py == 980,
          "reverse mouse midpoint must hit refreshed staggered coordinates");
      ok &= Expect(
          crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
              live_staggered.left, live_staggered.top, live_staggered.right,
              live_staggered.bottom, 1.0f, 1.0f, &px, &py) &&
              px == 4479 && py == 1699,
          "reverse mouse upper edge must clamp inside refreshed staggered rect");

      // Dragged to negative left with negative vertical stagger [-2560, -180, 0, 1260].
      const crossdesk::DisplayRect live_neg_left{-2560, -180, 0, 1260, false};
      ok &= Expect(
          crossdesk::MapHostCursorToExtendedDisplay(
              live_neg_left.left, live_neg_left.top, live_neg_left.right,
              live_neg_left.bottom, -1280.0, 540.0, &nx, &ny, &in_bounds) &&
              in_bounds && near(nx, 0.5) && near(ny, 0.5),
          "negative staggered bounds cursor mapping failed");
      ok &= Expect(
          crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
              live_neg_left.left, live_neg_left.top, live_neg_left.right,
              live_neg_left.bottom, 0.0f, 0.0f, &px, &py) &&
              px == -2560 && py == -180,
          "negative staggered bounds (0,0) reverse mapping failed");
      ok &= Expect(
          crossdesk::MapExtendedDisplayPointerToVirtualDesktop(
              live_neg_left.left, live_neg_left.top, live_neg_left.right,
              live_neg_left.bottom, 1.0f, 1.0f, &px, &py) &&
              px == -1 && py == 1259,
          "negative staggered bounds (1,1) must not bleed onto primary x=0");
    }

    // 6. ResolveExtendedDisplayTargetPosition & InferExtendedDisplayPlacement.
    {
      const std::vector<crossdesk::DisplayRect> primary_only = {
          crossdesk::DisplayRect{0, 0, 1920, 1080, true}};

      // Exact flush staggered custom position on right is preserved verbatim.
      const auto exact_right = crossdesk::ResolveExtendedDisplayTargetPosition(
          primary_only, crossdesk::ExtendedDisplayPlacement::right, 1920, 1080,
          true, 1920, 240);
      ok &= Expect(exact_right.left == 1920 && exact_right.top == 240 &&
                       exact_right.right == 3840 && exact_right.bottom == 1320,
                   "flush staggered right custom position must be preserved verbatim");

      // Exact flush staggered negative left position is preserved verbatim.
      const auto exact_left = crossdesk::ResolveExtendedDisplayTargetPosition(
          primary_only, crossdesk::ExtendedDisplayPlacement::left, 1920, 1080,
          true, -1920, -200);
      ok &= Expect(exact_left.left == -1920 && exact_left.top == -200 &&
                       exact_left.right == 0 && exact_left.bottom == 880,
                   "flush staggered negative left custom position must be preserved");

      // Detached custom position (primary shrank from 2560 -> 1920) snaps flush
      // to x=1920 while preserving vertical stagger y=240.
      const auto snapped_right = crossdesk::ResolveExtendedDisplayTargetPosition(
          primary_only, crossdesk::ExtendedDisplayPlacement::right, 1920, 1080,
          true, 2560, 240);
      ok &= Expect(snapped_right.left == 1920 && snapped_right.top == 240 &&
                       crossdesk::DisplayRectsTouchEdge(primary_only[0], snapped_right),
                   "detached custom position must snap to nearest edge keeping stagger");

      // Overlapping custom position falls back to ComputeExtendedDisplayPosition.
      const auto fallback_overlap = crossdesk::ResolveExtendedDisplayTargetPosition(
          primary_only, crossdesk::ExtendedDisplayPlacement::top, 1920, 1080,
          true, 500, 200);
      ok &= Expect(fallback_overlap.left == 0 && fallback_overlap.top == -1080 &&
                       !crossdesk::DisplayRectsOverlap(primary_only[0], fallback_overlap),
                   "overlapping custom position must fall back to placement default");

      // Placement inference from arbitrary staggered positions.
      ok &= Expect(
          crossdesk::InferExtendedDisplayPlacement(
              primary_only, crossdesk::DisplayRect{1920, 240, 3840, 1320, false}) ==
              crossdesk::ExtendedDisplayPlacement::right,
          "staggered right display must infer right placement");
      ok &= Expect(
          crossdesk::InferExtendedDisplayPlacement(
              primary_only, crossdesk::DisplayRect{-1920, -200, 0, 880, false}) ==
              crossdesk::ExtendedDisplayPlacement::left,
          "staggered negative left display must infer left placement");
      ok &= Expect(
          crossdesk::InferExtendedDisplayPlacement(
              primary_only, crossdesk::DisplayRect{300, -1080, 2220, 0, false}) ==
              crossdesk::ExtendedDisplayPlacement::top,
          "staggered top display must infer top placement");
      ok &= Expect(
          crossdesk::InferExtendedDisplayPlacement(
              primary_only, crossdesk::DisplayRect{-200, 1080, 1720, 2160, false}) ==
              crossdesk::ExtendedDisplayPlacement::bottom,
          "staggered bottom display must infer bottom placement");
    }

    // 7. PlanExtendedDisplayLayoutUpdate & BuildExtendedDisplayUpdateLayoutCommand
    // & ResolveClientExtendedDisplayMouseControl.
    {
      crossdesk::ExtendedDisplayLiveLayoutState live{};
      live.placement = crossdesk::ExtendedDisplayPlacement::right;
      live.width = 2560;
      live.height = 1440;
      live.refresh_rate = 60;
      live.dpi_percent = 125;
      live.bounds = crossdesk::DisplayRect{1920, 240, 4480, 1680, false};
      live.allow_input = true;

      // Pure allow_input toggle without custom position must NOT rebuild topology
      // or reset staggered bounds.
      crossdesk::ExtendedDisplayCommand toggle_cmd{};
      toggle_cmd.action = crossdesk::ExtendedDisplayAction::update_layout;
      toggle_cmd.placement = live.placement;
      toggle_cmd.width = live.width;
      toggle_cmd.height = live.height;
      toggle_cmd.refresh_rate = live.refresh_rate;
      toggle_cmd.dpi_percent = 0;
      toggle_cmd.allow_input = false;
      auto plan = crossdesk::PlanExtendedDisplayLayoutUpdate(live, toggle_cmd);
      ok &= Expect(!plan.need_topology_update && !plan.need_dpi_only_update &&
                       plan.allow_input_changed && plan.input_disabled,
                   "pure allow_input toggle must skip topology and DPI changes");

      // Pure allow_input toggle carrying exact current custom bounds also skips topology.
      toggle_cmd.has_custom_position = true;
      toggle_cmd.custom_left = 1920;
      toggle_cmd.custom_top = 240;
      toggle_cmd.dpi_percent = 125;
      plan = crossdesk::PlanExtendedDisplayLayoutUpdate(live, toggle_cmd);
      ok &= Expect(!plan.need_topology_update && !plan.need_dpi_only_update &&
                       plan.allow_input_changed && plan.input_disabled,
                   "allow_input toggle with matching custom bounds must skip topology");

      // Pure DPI change skips topology rebuild and sets need_dpi_only_update.
      crossdesk::ExtendedDisplayCommand dpi_cmd = toggle_cmd;
      dpi_cmd.allow_input = true;
      dpi_cmd.dpi_percent = 150;
      plan = crossdesk::PlanExtendedDisplayLayoutUpdate(live, dpi_cmd);
      ok &= Expect(!plan.need_topology_update && plan.need_dpi_only_update &&
                       !plan.allow_input_changed,
                   "pure DPI change must use DPI-only fast path without topology rebuild");

      // Dragging custom position triggers topology update.
      crossdesk::ExtendedDisplayCommand move_cmd = toggle_cmd;
      move_cmd.allow_input = true;
      move_cmd.custom_top = 360;
      plan = crossdesk::PlanExtendedDisplayLayoutUpdate(live, move_cmd);
      ok &= Expect(plan.need_topology_update && !plan.need_dpi_only_update,
                   "custom position change must trigger topology update");

      // Changing placement triggers topology update.
      crossdesk::ExtendedDisplayCommand place_cmd = toggle_cmd;
      place_cmd.allow_input = true;
      place_cmd.placement = crossdesk::ExtendedDisplayPlacement::left;
      place_cmd.has_custom_position = false;
      plan = crossdesk::PlanExtendedDisplayLayoutUpdate(live, place_cmd);
      ok &= Expect(plan.need_topology_update,
                   "placement change must trigger topology update");

      // BuildExtendedDisplayUpdateLayoutCommand preserves live status geometry,
      // DPI, and staggered (left, top).
      crossdesk::ExtendedDisplayStatus active_st{};
      active_st.state = crossdesk::ExtendedDisplayState::active;
      active_st.placement = crossdesk::ExtendedDisplayPlacement::left;
      active_st.applied_width = 2560;
      active_st.applied_height = 1440;
      active_st.refresh_rate = 90;
      active_st.dpi_percent = 150;
      active_st.left = -2560;
      active_st.top = -120;
      active_st.right = 0;
      active_st.bottom = 1320;
      active_st.allow_input = true;

      crossdesk::ExtendedDisplayCommand fallback_init{};
      fallback_init.action = crossdesk::ExtendedDisplayAction::start;
      fallback_init.placement = crossdesk::ExtendedDisplayPlacement::right;
      fallback_init.width = 1920;
      fallback_init.height = 1080;
      fallback_init.refresh_rate = 60;
      fallback_init.dpi_percent = 100;
      fallback_init.allow_input = false;

      const auto built_live = crossdesk::BuildExtendedDisplayUpdateLayoutCommand(
          active_st, true, fallback_init);
      ok &= Expect(
          built_live.action == crossdesk::ExtendedDisplayAction::update_layout &&
              built_live.placement == crossdesk::ExtendedDisplayPlacement::left &&
              built_live.width == 2560 && built_live.height == 1440 &&
              built_live.refresh_rate == 90 && built_live.dpi_percent == 150 &&
              built_live.allow_input && built_live.has_custom_position &&
              built_live.custom_left == -2560 && built_live.custom_top == -120,
          "update_layout builder must preserve live staggered geometry and DPI");

      const auto built_init = crossdesk::BuildExtendedDisplayUpdateLayoutCommand(
          crossdesk::ExtendedDisplayStatus{}, false, fallback_init);
      ok &= Expect(
          built_init.action == crossdesk::ExtendedDisplayAction::update_layout &&
              built_init.placement == crossdesk::ExtendedDisplayPlacement::right &&
              built_init.width == 1920 && built_init.height == 1080 &&
              built_init.refresh_rate == 60 && built_init.dpi_percent == 100 &&
              !built_init.allow_input && !built_init.has_custom_position,
          "update_layout builder must fall back to initial command before active");

      // ResolveClientExtendedDisplayMouseControl: only active updates input,
      // transient failed/provisioning states never lock out control_mouse_.
      ok &= Expect(
          crossdesk::ResolveClientExtendedDisplayMouseControl(active_st, false) ==
                  std::optional<bool>(true) &&
              crossdesk::ResolveClientExtendedDisplayMouseControl(active_st, true) ==
                  std::optional<bool>(false),
          "active status must reflect allow_input gated by view_only");
      crossdesk::ExtendedDisplayStatus failed_st{};
      failed_st.state = crossdesk::ExtendedDisplayState::failed;
      failed_st.allow_input = false;
      failed_st.reason = crossdesk::kExtendedDisplayReasonTopologyFailed;
      crossdesk::ExtendedDisplayStatus prov_st{};
      prov_st.state = crossdesk::ExtendedDisplayState::provisioning;
      prov_st.allow_input = false;
      ok &= Expect(
          !crossdesk::ResolveClientExtendedDisplayMouseControl(failed_st, false)
               .has_value() &&
              !crossdesk::ResolveClientExtendedDisplayMouseControl(prov_st, false)
                   .has_value(),
          "failed/provisioning status must not overwrite controller control_mouse_");

      // 7b. Windows device-name prefix stripping & candidate matching
      // ("\\.\DISPLAY2" vs capturer label "DISPLAY2", including WGC/GDI virtual
      // slots with handle == nullptr).
      ok &= Expect(
          crossdesk::StripExtendedDisplayDevicePrefix("\\\\.\\DISPLAY2") ==
                  "DISPLAY2" &&
              crossdesk::StripExtendedDisplayDevicePrefix("DISPLAY2") ==
                  "DISPLAY2" &&
              crossdesk::ExtendedDisplayDeviceNamesMatch("\\\\.\\DISPLAY2",
                                                         "DISPLAY2") &&
              crossdesk::ExtendedDisplayDeviceNamesMatch("display2",
                                                         "\\\\.\\DISPLAY2") &&
              !crossdesk::ExtendedDisplayDeviceNamesMatch("\\\\.\\", "") &&
              !crossdesk::ExtendedDisplayDeviceNamesMatch("", ""),
          "device name matching must strip optional \\\\.\\ prefix case-insensitively");

      int fake_mon_1 = 1;
      int fake_mon_2 = 2;
      const std::vector<crossdesk::DisplayInfo> wgc_candidates = {
          crossdesk::DisplayInfo(&fake_mon_1, "DISPLAY1", true, 0, 0, 1920, 1080),
          crossdesk::DisplayInfo(nullptr, "DISPLAY2", false, 0, 0, 0, 0),
          crossdesk::DisplayInfo(&fake_mon_2, "DISPLAY3", false, 1920, 240, 4480, 1680),
      };
      ok &= Expect(
          crossdesk::FindExtendedDisplayCandidateIndex(
              wgc_candidates, "\\\\.\\DISPLAY2", &fake_mon_2,
              crossdesk::DisplayRect{1920, 240, 4480, 1680, false}) == 1,
          "prefixed device name \\\\.\\DISPLAY2 must match stripped DISPLAY2 slot even when handle is null");
      ok &= Expect(
          crossdesk::FindExtendedDisplayCandidateIndex(
              wgc_candidates, "\\\\.\\DISPLAY9", &fake_mon_2,
              crossdesk::DisplayRect{0, 0, 0, 0, false}) == 2,
          "candidate lookup must fall back to HMONITOR when device name differs");
      ok &= Expect(
          crossdesk::FindExtendedDisplayCandidateIndex(
              wgc_candidates, "", nullptr,
              crossdesk::DisplayRect{1920, 240, 4480, 1680, false}) == 2,
          "candidate lookup must fall back to exact physical bounds");
      ok &= Expect(
          crossdesk::FindExtendedDisplayCandidateIndex(
              wgc_candidates, "\\\\.\\", nullptr,
              crossdesk::DisplayRect{0, 0, 0, 0, false}) == -1,
          "prefix-only device name with degenerate bounds must not match");
    }

    // 8. ExtendedDisplayPreferences value semantics & wire roundtrip (plus full
    // filesystem persistence roundtrip when RemoteDisplaySettingsStore is linked).
    {
      crossdesk::ExtendedDisplayPreferences prefs{};
      prefs.has_saved = true;
      prefs.placement = crossdesk::ExtendedDisplayPlacement::left;
      prefs.width = 2560;
      prefs.height = 1440;
      prefs.refresh_rate = 90;
      prefs.dpi_percent = 150;
      prefs.allow_input = true;
      prefs.use_custom_resolution = true;
      prefs.has_custom_position = true;
      prefs.custom_left = -2560;
      prefs.custom_top = -180;

      crossdesk::ExtendedDisplayPreferences same = prefs;
      crossdesk::ExtendedDisplayPreferences diff = prefs;
      diff.custom_top = -120;
      ok &= Expect(prefs == same && prefs != diff,
                   "ExtendedDisplayPreferences equality must compare all fields");

      crossdesk::RemoteAction cmd_wire{};
      cmd_wire.type = crossdesk::ControlType::extended_display_command;
      cmd_wire.extended_display_cmd.action =
          crossdesk::ExtendedDisplayAction::start;
      cmd_wire.extended_display_cmd.request_id = "pref-rt-1";
      cmd_wire.extended_display_cmd.placement = prefs.placement;
      cmd_wire.extended_display_cmd.width = prefs.width;
      cmd_wire.extended_display_cmd.height = prefs.height;
      cmd_wire.extended_display_cmd.refresh_rate = prefs.refresh_rate;
      cmd_wire.extended_display_cmd.dpi_percent = prefs.dpi_percent;
      cmd_wire.extended_display_cmd.allow_input = prefs.allow_input;
      cmd_wire.extended_display_cmd.has_custom_position =
          prefs.has_custom_position;
      cmd_wire.extended_display_cmd.custom_left = prefs.custom_left;
      cmd_wire.extended_display_cmd.custom_top = prefs.custom_top;
      const std::string cmd_json = cmd_wire.to_json();
      crossdesk::RemoteAction decoded_cmd{};
      ok &= Expect(
          decoded_cmd.from_json(cmd_json) &&
              decoded_cmd.type ==
                  crossdesk::ControlType::extended_display_command &&
              decoded_cmd.extended_display_cmd ==
                  cmd_wire.extended_display_cmd,
          "ExtendedDisplayPreferences command wire roundtrip failed");

      crossdesk::RemoteAction st_wire{};
      st_wire.type = crossdesk::ControlType::extended_display_status;
      st_wire.extended_display_st.state = crossdesk::ExtendedDisplayState::active;
      st_wire.extended_display_st.request_id = "pref-rt-1";
      st_wire.extended_display_st.placement = prefs.placement;
      st_wire.extended_display_st.applied_width = prefs.width;
      st_wire.extended_display_st.applied_height = prefs.height;
      st_wire.extended_display_st.refresh_rate = prefs.refresh_rate;
      st_wire.extended_display_st.dpi_percent = prefs.dpi_percent;
      st_wire.extended_display_st.left = prefs.custom_left;
      st_wire.extended_display_st.top = prefs.custom_top;
      st_wire.extended_display_st.right = prefs.custom_left + prefs.width;
      st_wire.extended_display_st.bottom = prefs.custom_top + prefs.height;
      st_wire.extended_display_st.allow_input = prefs.allow_input;
      const std::string st_json = st_wire.to_json();
      crossdesk::RemoteAction decoded_st{};
      ok &= Expect(
          decoded_st.from_json(st_json) &&
              decoded_st.type ==
                  crossdesk::ControlType::extended_display_status &&
              decoded_st.extended_display_st == st_wire.extended_display_st,
          "ExtendedDisplayStatus with dpi_percent and negative bounds roundtrip failed");

#if defined(CROSSDESK_TEST_SETTINGS_STORE_LINKED)
      const auto tmp_dir =
          std::filesystem::temp_directory_path() /
          "crossdesk_extdisp_prefs_roundtrip_dir";
      const auto tmp_path = tmp_dir / "remote_display_settings.json";
      std::error_code ec;
      std::filesystem::remove_all(tmp_dir, ec);
      {
        crossdesk::RemoteDisplaySettingsStore writer;
        ok &= Expect(writer.Load(tmp_path),
                     "RemoteDisplaySettingsStore initial Load must succeed");
        ok &= Expect(writer.SaveExtendedDisplayPreferences("host-key-1", prefs),
                     "SaveExtendedDisplayPreferences must persist preferences");
        for (int q = crossdesk::kMinVideoQuality;
             q <= crossdesk::kMaxVideoQuality; ++q) {
          crossdesk::VideoSettings vs{};
          vs.quality = q;
          vs.frame_rate = 60;
          vs.preference = 1;
          ok &= Expect(
              writer.RememberVideoSettings("quality-dev-" + std::to_string(q), vs),
              "RememberVideoSettings must accept all 5 quality tiers 0..4");
        }
        crossdesk::VideoSettings invalid_low{};
        invalid_low.quality = crossdesk::kMinVideoQuality - 1;
        invalid_low.frame_rate = 60;
        invalid_low.preference = 1;
        crossdesk::VideoSettings invalid_high{};
        invalid_high.quality = crossdesk::kMaxVideoQuality + 1;
        invalid_high.frame_rate = 60;
        invalid_high.preference = 1;
        ok &= Expect(!writer.RememberVideoSettings("quality-bad-low", invalid_low) &&
                         !writer.RememberVideoSettings("quality-bad-high", invalid_high),
                     "RememberVideoSettings must reject out-of-range video quality");
        ok &= Expect(writer.RememberTrueColor444("host-key-1", false),
                     "RememberTrueColor444 explicit false override must persist");
      }
      {
        crossdesk::RemoteDisplaySettingsStore reader;
        ok &= Expect(reader.Load(tmp_path),
                     "RemoteDisplaySettingsStore reload must succeed");
        const auto loaded = reader.GetExtendedDisplayPreferences("host-key-1");
        ok &= Expect(loaded == prefs,
                     "Reloaded ExtendedDisplayPreferences must roundtrip exactly");
        const auto missing = reader.GetExtendedDisplayPreferences("other-host");
        ok &= Expect(!missing.has_saved,
                     "Unknown device must report has_saved=false");
        for (int q = crossdesk::kMinVideoQuality;
             q <= crossdesk::kMaxVideoQuality; ++q) {
          const auto vs =
              reader.GetVideoSettings("quality-dev-" + std::to_string(q));
          ok &= Expect(vs.has_value() && vs->quality == q && vs->frame_rate == 60,
                       "Reloaded 5-tier video quality must roundtrip 0..4");
        }
        ok &= Expect(!reader.GetVideoSettings("other-host").has_value(),
                     "Unset device video settings must return nullopt (runtime defaults to High=2)");
        const auto explicit_444 = reader.GetTrueColor444("host-key-1");
        ok &= Expect(explicit_444.has_value() && !*explicit_444,
                     "Explicit 4:4:4 preference false must override global default");
        ok &= Expect(!reader.GetTrueColor444("other-host").has_value(),
                     "Unset device 4:4:4 preference must return nullopt to inherit ConfigCenter default");
      }

      // One-time LowBandwidth (1A) persistence self-healing migration test.
      {
        const auto mig_path = tmp_dir / "legacy_low_bw_settings.json";
        {
          std::ofstream out(mig_path, std::ios::binary | std::ios::trunc);
          out << R"({
  "version": 1,
  "devices": {},
  "video_settings": {
    "legacy-preset-4": [0, 30, 2],
    "polluted-tuple": [0, 30, 0],
    "esports-clean": [2, 120, 1]
  },
  "toolbar": {
    "legacy-preset-4": {
      "quality_preset": 4
    },
    "esports-clean": {
      "quality_preset": 3
    }
  }
})";
        }
        crossdesk::RemoteDisplaySettingsStore migrated;
        ok &= Expect(migrated.Load(mig_path),
                     "legacy LowBandwidth settings store Load must succeed");
        const auto dev_a = migrated.GetVideoSettings("legacy-preset-4");
        const auto dev_b = migrated.GetVideoSettings("polluted-tuple");
        const auto dev_c = migrated.GetVideoSettings("esports-clean");
        const auto preset_a = migrated.GetQualityPreset("legacy-preset-4");
        const auto preset_b = migrated.GetQualityPreset("polluted-tuple");
        const auto preset_c = migrated.GetQualityPreset("esports-clean");
        ok &= Expect(dev_a.has_value() && dev_a->quality == 2 &&
                         dev_a->frame_rate == 60 && dev_a->preference == 1 &&
                         preset_a.has_value() && *preset_a == 0,
                     "legacy quality_preset=4 device must migrate to SmartBalanced {2,60,1}");
        ok &= Expect(dev_b.has_value() && dev_b->quality == 2 &&
                         dev_b->frame_rate == 60 && dev_b->preference == 1 &&
                         !preset_b.has_value(),
                     "polluted {0,30,!=1} device must migrate to SmartBalanced {2,60,1} without fabricating toolbar preset");
        ok &= Expect(dev_c.has_value() && dev_c->quality == 2 &&
                         dev_c->frame_rate == 120 && dev_c->preference == 1 &&
                         preset_c.has_value() && *preset_c == 3,
                     "clean Esports device must not be altered by migration");

        // Post-migration explicit custom settings must not be re-migrated.
        crossdesk::VideoSettings manual_low{};
        manual_low.quality = 0;
        manual_low.frame_rate = 30;
        manual_low.preference = 2;
        ok &= Expect(migrated.RememberVideoSettings("polluted-tuple", manual_low),
                     "explicit post-migration custom settings must save");
        crossdesk::RemoteDisplaySettingsStore reloaded;
        ok &= Expect(reloaded.Load(mig_path),
                     "reloading migrated store must succeed");
        const auto kept = reloaded.GetVideoSettings("polluted-tuple");
        ok &= Expect(kept.has_value() && kept->quality == 0 &&
                         kept->frame_rate == 30 && kept->preference == 2,
                     "migration must be one-time and preserve post-migration user override");
      }
      std::filesystem::remove_all(tmp_dir, ec);
#endif
    }

    // 9. ComputeLocalMatchResolution pixel-budget check &
    // BuildExtendedDisplayResolutionOptions across macOS/Windows/Linux/fallback.
    {
      // MBP 16" (7.72M <= 8.29M) and MBP 14" (5.94M <= 8.29M) hit 1:1 native;
      // 5K (14.7M > 8.29M) and 16:10 4K (9.21M > 8.29M) fall back to 2x logical.
      const auto mbp16 = crossdesk::ComputeLocalMatchResolution(1728, 1117, 2.0f);
      const auto mbp14 = crossdesk::ComputeLocalMatchResolution(1512, 982, 2.0f);
      const auto mba15 = crossdesk::ComputeLocalMatchResolution(1440, 932, 2.0f);
      const auto uhd4k = crossdesk::ComputeLocalMatchResolution(1920, 1080, 2.0f);
      const auto imac5k = crossdesk::ComputeLocalMatchResolution(2560, 1440, 2.0f);
      const auto uhd1610 = crossdesk::ComputeLocalMatchResolution(1920, 1200, 2.0f);
      const auto fhd1x = crossdesk::ComputeLocalMatchResolution(1920, 1080, 1.0f);
      ok &= Expect(mbp16.width == 3456 && mbp16.height == 2234 &&
                       mbp14.width == 3024 && mbp14.height == 1964 &&
                       mba15.width == 2880 && mba15.height == 1864 &&
                       uhd4k.width == 3840 && uhd4k.height == 2160 &&
                       imac5k.width == 2560 && imac5k.height == 1440 &&
                       uhd1610.width == 1920 && uhd1610.height == 1200 &&
                       fhd1x.width == 1920 && fhd1x.height == 1080,
                   "ComputeLocalMatchResolution pixel-budget matching mismatch");

      using Kind = crossdesk::ExtendedDisplayResolutionOption::Kind;

      // Fixture A: macOS MBP 16" default mode (native 3456x2234, logical 1728x1117).
      {
        crossdesk::LocalDisplayModeInventory inv{};
        inv.native_physical_width = 3456;
        inv.native_physical_height = 2234;
        inv.current_logical_width = 1728;
        inv.current_logical_height = 1117;
        inv.display_scale = 2.0f;
        inv.is_hidpi = true;
        inv.supported_modes = {
            {3456, 2234, true, false, 0},
            {2056, 1329, false, false, 0},
            {1728, 1117, false, true, 0},
            {1728, 1117, false, true, 0},  // duplicate
            {1496, 967, false, false, 0},
            {1312, 848, false, false, 0},
            {1168, 755, false, false, 0},
        };
        const auto opts = crossdesk::BuildExtendedDisplayResolutionOptions(inv);
        ok &= Expect(opts.size() == 11 &&
                         opts[0].kind == Kind::MatchLocalNative &&
                         opts[0].width == 3456 && opts[0].height == 2234 &&
                         opts[0].is_native_hidpi &&
                         opts[0].suggested_dpi_percent == 200,
                     "MBP 16 default index 0 must be 3456x2234 native with 200% DPI");
        ok &= Expect(opts[1].kind == Kind::LocalSupported &&
                         opts[1].width == 2056 && opts[1].height == 1328 &&
                         opts[1].suggested_dpi_percent == 100 &&
                         opts[2].kind == Kind::LocalSupported &&
                         opts[2].width == 1728 && opts[2].height == 1116 &&
                         opts[2].is_current_logical &&
                         opts[2].suggested_dpi_percent == 100 &&
                         opts[3].kind == Kind::LocalSupported &&
                         opts[3].width == 1496 && opts[3].height == 966 &&
                         opts[3].suggested_dpi_percent == 100 &&
                         opts[4].width == 1312 && opts[4].height == 848 &&
                         opts[5].width == 1168 && opts[5].height == 754,
                     "MBP 16 local modes must be even-aligned, deduplicated, area-descending, and 100% DPI");
        ok &= Expect(opts.back().kind == Kind::Custom &&
                         crossdesk::FindExtendedDisplayResolutionOptionIndex(
                             opts, 2056, 1328) == 1 &&
                         crossdesk::FindExtendedDisplayResolutionOptionIndex(
                             opts, 3456, 2234) == 0 &&
                         crossdesk::FindExtendedDisplayResolutionOptionIndex(
                             opts, 1600, 900) == -1,
                     "MBP 16 custom item and option lookup mismatch");

        // ResolveAppliedExtendedDisplayUseCustomResolution semantics:
        // - Selected local mode (2056x1328) stays non-custom on active sync.
        // - Explicitly entered Custom (2560x1440 / 2056x1328) stays custom.
        // - Host-side switch to local native, local supported, or common preset
        //   clears custom; switch to unlisted mode sets custom.
        ok &= Expect(
            !crossdesk::ResolveAppliedExtendedDisplayUseCustomResolution(
                opts, 2056, 1328, true, false, 2056, 1328) &&
                crossdesk::ResolveAppliedExtendedDisplayUseCustomResolution(
                    opts, 2056, 1328, true, true, 2056, 1328) &&
                crossdesk::ResolveAppliedExtendedDisplayUseCustomResolution(
                    opts, 2560, 1440, true, true, 2560, 1440) &&
                !crossdesk::ResolveAppliedExtendedDisplayUseCustomResolution(
                    opts, 1728, 1116, true, true, 1600, 900) &&
                !crossdesk::ResolveAppliedExtendedDisplayUseCustomResolution(
                    opts, 3456, 2234, true, false, 1920, 1080) &&
                !crossdesk::ResolveAppliedExtendedDisplayUseCustomResolution(
                    opts, 2560, 1440, false, false, 0, 0) &&
                crossdesk::ResolveAppliedExtendedDisplayUseCustomResolution(
                    opts, 1600, 900, true, false, 2056, 1328) &&
                crossdesk::ResolveAppliedExtendedDisplayUseCustomResolution(
                    opts, 1600, 900, false, false, 0, 0),
            "ResolveAppliedExtendedDisplayUseCustomResolution semantics mismatch");
      }

      // Fixture B: macOS MBP 16" "More Space" (logical 2056x1329, 2x offscreen 4112x2658).
      {
        crossdesk::LocalDisplayModeInventory inv{};
        inv.native_physical_width = 3456;
        inv.native_physical_height = 2234;
        inv.current_logical_width = 2056;
        inv.current_logical_height = 1329;
        inv.display_scale = 2.0f;
        inv.is_hidpi = true;
        inv.supported_modes = {
            {4112, 2658, false, false, 0},  // oversampled buffer must be excluded
            {2056, 1329, false, true, 0},
            {1728, 1117, false, false, 0},
            {1496, 967, false, false, 0},
        };
        const auto opts = crossdesk::BuildExtendedDisplayResolutionOptions(inv);
        ok &= Expect(!opts.empty() && opts[0].kind == Kind::MatchLocalNative &&
                         opts[0].width == 3456 && opts[0].height == 2234 &&
                         opts[0].is_native_hidpi &&
                         opts[0].suggested_dpi_percent == 175 &&
                         opts[1].width == 2056 && opts[1].height == 1328 &&
                         opts[1].is_current_logical &&
                         opts[1].suggested_dpi_percent == 100 &&
                         crossdesk::FindExtendedDisplayResolutionOptionIndex(
                             opts, 4112, 2658) == -1,
                     "MBP 16 More Space must anchor to native 3456x2234 @ 175% DPI and ignore 4112x2658");
      }

      // Fixture C: Windows 4K @ 150% DPI.
      {
        crossdesk::LocalDisplayModeInventory inv{};
        inv.native_physical_width = 3840;
        inv.native_physical_height = 2160;
        inv.current_logical_width = 2560;
        inv.current_logical_height = 1440;
        inv.display_scale = 1.5f;
        inv.is_hidpi = true;
        inv.supported_modes = {
            {3840, 2160, true, false, 0},
            {2560, 1440, false, false, 0},
            {1920, 1080, false, false, 0},
        };
        const auto opts = crossdesk::BuildExtendedDisplayResolutionOptions(inv);
        ok &= Expect(opts.size() == 5 &&
                         opts[0].width == 3840 && opts[0].height == 2160 &&
                         opts[0].is_native_hidpi &&
                         opts[0].suggested_dpi_percent == 150 &&
                         opts[1].kind == Kind::LocalSupported &&
                         opts[1].width == 2560 && opts[1].height == 1440 &&
                         opts[1].suggested_dpi_percent == 100 &&
                         opts[2].kind == Kind::LocalSupported &&
                         opts[2].width == 1920 && opts[2].height == 1080 &&
                         opts[3].kind == Kind::CommonPreset &&
                         opts[3].width == 2560 && opts[3].height == 1600 &&
                         opts[4].kind == Kind::Custom,
                     "Windows 4K 150% options and deduplication mismatch");
      }

      // Fixture D: Windows 1080p @ 100% (non-HiDPI).
      {
        crossdesk::LocalDisplayModeInventory inv{};
        inv.native_physical_width = 1920;
        inv.native_physical_height = 1080;
        inv.current_logical_width = 1920;
        inv.current_logical_height = 1080;
        inv.display_scale = 1.0f;
        inv.is_hidpi = false;
        inv.supported_modes = {
            {1920, 1080, true, true, 0},
            {1600, 900, false, false, 0},
            {1280, 720, false, false, 0},
        };
        const auto opts = crossdesk::BuildExtendedDisplayResolutionOptions(inv);
        ok &= Expect(opts[0].width == 1920 && opts[0].height == 1080 &&
                         !opts[0].is_native_hidpi &&
                         opts[0].suggested_dpi_percent == 0 &&
                         opts[1].kind == Kind::LocalSupported &&
                         opts[1].width == 1600 && opts[1].height == 900 &&
                         opts[1].suggested_dpi_percent == 0 &&
                         opts[2].kind == Kind::LocalSupported &&
                         opts[2].width == 1280 && opts[2].height == 720 &&
                         opts.back().kind == Kind::Custom,
                     "Windows 1080p 100% options mismatch");
      }

      // Fixture E: 5K display falls back safely to 2x logical 2560x1440.
      {
        crossdesk::LocalDisplayModeInventory inv{};
        inv.native_physical_width = 5120;
        inv.native_physical_height = 2880;
        inv.current_logical_width = 2560;
        inv.current_logical_height = 1440;
        inv.display_scale = 2.0f;
        inv.is_hidpi = true;
        inv.supported_modes = {
            {5120, 2880, true, false, 0},
            {2560, 1440, false, true, 0},
            {1920, 1080, false, false, 0},
        };
        const auto opts = crossdesk::BuildExtendedDisplayResolutionOptions(inv);
        ok &= Expect(opts[0].width == 2560 && opts[0].height == 1440 &&
                         !opts[0].is_native_hidpi &&
                         opts[0].suggested_dpi_percent == 0 &&
                         crossdesk::FindExtendedDisplayResolutionOptionIndex(
                             opts, 5120, 2880) == -1,
                     "5K display must safely fall back to 2560x1440 without exposing 5120x2880");
      }

      // Fixture F: Linux Wayland HiDPI multi-mode.
      {
        crossdesk::LocalDisplayModeInventory inv{};
        inv.native_physical_width = 2560;
        inv.native_physical_height = 1600;
        inv.current_logical_width = 1280;
        inv.current_logical_height = 800;
        inv.display_scale = 2.0f;
        inv.is_hidpi = true;
        inv.supported_modes = {
            {2560, 1600, true, false, 0},
            {1920, 1200, false, false, 0},
            {1280, 800, false, true, 0},
        };
        const auto opts = crossdesk::BuildExtendedDisplayResolutionOptions(inv);
        ok &= Expect(opts[0].width == 2560 && opts[0].height == 1600 &&
                         opts[0].is_native_hidpi &&
                         opts[0].suggested_dpi_percent == 200 &&
                         opts[1].width == 1920 && opts[1].height == 1200 &&
                         opts[1].suggested_dpi_percent == 100 &&
                         opts[2].width == 1280 && opts[2].height == 800 &&
                         opts[2].suggested_dpi_percent == 100,
                     "Linux Wayland HiDPI multi-mode options mismatch");
      }

      // Fixture G: Empty / failed enumeration degrades gracefully to 1920x1080.
      {
        crossdesk::LocalDisplayModeInventory empty_inv{};
        const auto opts =
            crossdesk::BuildExtendedDisplayResolutionOptions(empty_inv);
        ok &= Expect(opts.size() == 5 &&
                         opts[0].kind == Kind::MatchLocalNative &&
                         opts[0].width == 1920 && opts[0].height == 1080 &&
                         !opts[0].is_native_hidpi &&
                         opts[0].suggested_dpi_percent == 0 &&
                         opts[1].width == 3840 && opts[1].height == 2160 &&
                         opts[2].width == 2560 && opts[2].height == 1600 &&
                         opts[3].width == 2560 && opts[3].height == 1440 &&
                         opts[4].kind == Kind::Custom,
                     "empty display inventory must fall back cleanly to 1920x1080 + presets + Custom");
      }

      // DPI scale index lookup helper.
      ok &= Expect(crossdesk::ExtendedDisplayDpiScaleIndex(0) == 0 &&
                       crossdesk::ExtendedDisplayDpiScaleIndex(100) == 1 &&
                       crossdesk::ExtendedDisplayDpiScaleIndex(150) == 3 &&
                       crossdesk::ExtendedDisplayDpiScaleIndex(175) == 4 &&
                       crossdesk::ExtendedDisplayDpiScaleIndex(200) == 5 &&
                       crossdesk::ExtendedDisplayDpiScaleIndex(300) == 8,
                   "ExtendedDisplayDpiScaleIndex mapping mismatch");
    }

    // 10. ClassifyHomeRemoteUpdateConnection & failure status normalization.
    {
      using Status = crossdesk::HomeRemoteUpdateTransportStatus;
      using Phase = crossdesk::HomeRemoteUpdateConnectionPhase;
      using State = crossdesk::HomeRemoteUpdateConnectionState;

      // Exact Issue #5 repro: ICE/DTLS reports Connected while host_info
      // handshake finalization is still running (established=false) past the
      // 300ms grace window -> MUST stay Connecting, NEVER TerminalFailure.
      State repro{};
      repro.session_exists = true;
      repro.closing = false;
      repro.established = false;
      repro.elapsed_ms = 800;
      repro.handshake_elapsed_ms = 60;
      repro.status = Status::Connected;
      ok &= Expect(
          crossdesk::ClassifyHomeRemoteUpdateConnection(repro) ==
              Phase::Connecting,
          "Connected + !established past 300ms must stay Connecting, never TerminalFailure");
      repro.elapsed_ms = 5000;
      repro.handshake_elapsed_ms = 5000;
      ok &= Expect(
          crossdesk::ClassifyHomeRemoteUpdateConnection(repro) ==
              Phase::Connecting,
          "Connected + !established within handshake timeout must stay Connecting");
      repro.elapsed_ms = 20000;
      repro.handshake_elapsed_ms =
          crossdesk::kHomeRemoteUpdateHandshakeTimeoutMs;
      ok &= Expect(
          crossdesk::ClassifyHomeRemoteUpdateConnection(repro) ==
              Phase::Connecting,
          "Connected + !established at exact handshake timeout boundary must stay Connecting");
      repro.handshake_elapsed_ms =
          crossdesk::kHomeRemoteUpdateHandshakeTimeoutMs + 1;
      ok &= Expect(
          crossdesk::ClassifyHomeRemoteUpdateConnection(repro) ==
              Phase::TerminalFailure,
          "stalled Connected + !established past handshake timeout must enter TerminalFailure");
      repro.elapsed_ms = 800;
      repro.handshake_elapsed_ms = 60;
      repro.established = true;
      ok &= Expect(
          crossdesk::ClassifyHomeRemoteUpdateConnection(repro) ==
              Phase::Connected,
          "Connected + established must transition cleanly to Connected");
      // Active established session must stay Connected regardless of total elapsed_ms.
      repro.elapsed_ms = crossdesk::kHomeRemoteUpdateConnectTimeoutMs + 60000;
      ok &= Expect(
          crossdesk::ClassifyHomeRemoteUpdateConnection(repro) ==
              Phase::Connected,
          "established Connected session must never time out during long upgrade");

      // Normal negotiation states remain Connecting up to the overall connect
      // timeout, then enter TerminalFailure so the dialog never spins forever.
      for (const auto negotiating : {Status::Connecting, Status::Gathering}) {
        State st{};
        st.session_exists = true;
        st.elapsed_ms = 5000;
        st.status = negotiating;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(st) ==
                Phase::Connecting,
            "Connecting/Gathering must stay Connecting before overall timeout");
        st.elapsed_ms = crossdesk::kHomeRemoteUpdateConnectTimeoutMs;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(st) ==
                Phase::Connecting,
            "Connecting/Gathering at exact overall timeout boundary must stay Connecting");
        st.elapsed_ms = crossdesk::kHomeRemoteUpdateConnectTimeoutMs + 1;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(st) ==
                Phase::TerminalFailure,
            "stalled Connecting/Gathering past overall timeout must enter TerminalFailure");
      }

      // Auth in progress (password prompt, throttle cooldown, or rejoin
      // validation after password submit): stale IncorrectPassword must NEVER
      // trigger TerminalFailure while auth is active.
      {
        State auth_rejoin{};
        auth_rejoin.session_exists = true;
        auth_rejoin.closing = false;
        auth_rejoin.established = false;
        auth_rejoin.auth_in_progress = true;
        auth_rejoin.elapsed_ms = 800;
        auth_rejoin.status = Status::IncorrectPassword;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(auth_rejoin) ==
                Phase::Connecting,
            "auth_in_progress with stale IncorrectPassword must stay Connecting");

        // Even after a long throttle / rejoin wait within overall timeout.
        auth_rejoin.elapsed_ms = crossdesk::kHomeRemoteUpdateConnectTimeoutMs;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(auth_rejoin) ==
                Phase::Connecting,
            "auth_in_progress at overall timeout boundary must stay Connecting");

        // Bounded if auth validation itself somehow stalls indefinitely.
        auth_rejoin.elapsed_ms = crossdesk::kHomeRemoteUpdateConnectTimeoutMs + 1;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(auth_rejoin) ==
                Phase::TerminalFailure,
            "stalled auth_in_progress past overall timeout must enter TerminalFailure");

        // Explicit user cancel of password prompt sets closing=true.
        State auth_cancelled{};
        auth_cancelled.session_exists = true;
        auth_cancelled.closing = true;
        auth_cancelled.auth_in_progress = false;
        auth_cancelled.elapsed_ms = 800;
        auth_cancelled.status = Status::IncorrectPassword;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(auth_cancelled) ==
                Phase::TerminalFailure,
            "cancelled auth session (closing=true) past grace must enter TerminalFailure");
      }

      // All true terminal disconnect/failure statuses enter TerminalFailure
      // after the 300ms startup grace window, and remain Connecting within it.
      for (const auto terminal : {
               Status::Disconnected,
               Status::Failed,
               Status::Closed,
               Status::IncorrectPassword,
               Status::NoSuchTransmissionId,
               Status::RemoteUnavailable,
               Status::ProxyRelayUnavailable,
           }) {
        State within_grace{};
        within_grace.session_exists = true;
        within_grace.elapsed_ms = 300;
        within_grace.status = terminal;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(within_grace) ==
                Phase::Connecting,
            "terminal status within 300ms startup grace must stay Connecting");

        State after_grace = within_grace;
        after_grace.elapsed_ms = 301;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(after_grace) ==
                Phase::TerminalFailure,
            "terminal status past 300ms grace must enter TerminalFailure");

        State long_after = within_grace;
        long_after.elapsed_ms = 800;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(long_after) ==
                Phase::TerminalFailure,
            "terminal status at 800ms must enter TerminalFailure");
      }

      // Quick close + reopen: pending_cleanup or lan_connecting keeps dialog
      // in Connecting even while the previous session is closing/absent.
      {
        State cleanup_closing{};
        cleanup_closing.session_exists = true;
        cleanup_closing.closing = true;
        cleanup_closing.pending_cleanup = true;
        cleanup_closing.elapsed_ms = 800;
        cleanup_closing.status = Status::Closed;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(cleanup_closing) ==
                Phase::Connecting,
            "closing with pending_cleanup must stay Connecting");

        State lan_closing{};
        lan_closing.session_exists = true;
        lan_closing.closing = true;
        lan_closing.lan_connecting = true;
        lan_closing.elapsed_ms = 800;
        lan_closing.status = Status::Closed;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(lan_closing) ==
                Phase::Connecting,
            "closing with lan_connecting must stay Connecting");

        State stalled_cleanup = cleanup_closing;
        stalled_cleanup.elapsed_ms =
            crossdesk::kHomeRemoteUpdateConnectTimeoutMs + 1;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(stalled_cleanup) ==
                Phase::TerminalFailure,
            "stalled pending_cleanup past overall timeout must enter TerminalFailure");

        State unexpected_close_grace{};
        unexpected_close_grace.session_exists = true;
        unexpected_close_grace.closing = true;
        unexpected_close_grace.elapsed_ms = 200;
        unexpected_close_grace.status = Status::Closed;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(unexpected_close_grace) ==
                Phase::Connecting,
            "closing without pending/lan within grace must stay Connecting");

        State unexpected_close{};
        unexpected_close.session_exists = true;
        unexpected_close.closing = true;
        unexpected_close.elapsed_ms = 800;
        unexpected_close.status = Status::Closed;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(unexpected_close) ==
                Phase::TerminalFailure,
            "closing without pending/lan past grace must enter TerminalFailure");

        // Even if closing raced ahead of status update to Closed.
        State closing_still_connected = unexpected_close;
        closing_still_connected.status = Status::Connected;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(closing_still_connected) ==
                Phase::TerminalFailure,
            "closing session past grace must fail even if status is still Connected");

        // Missing session object without pending cleanup / LAN handshake.
        State missing{};
        missing.session_exists = false;
        missing.elapsed_ms = 100;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(missing) ==
                Phase::TerminalFailure,
            "missing session without pending_cleanup/lan_connecting must fail");
        missing.pending_cleanup = true;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(missing) ==
                Phase::Connecting,
            "missing session with pending_cleanup must stay Connecting");
        missing.pending_cleanup = false;
        missing.lan_connecting = true;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(missing) ==
                Phase::Connecting,
            "missing session with lan_connecting must stay Connecting");
      }

      // Interleaved disconnect: established=true but status already switched
      // to Disconnected/Failed/Closed must enter TerminalFailure.
      for (const auto interleaved :
           {Status::Disconnected, Status::Failed, Status::Closed}) {
        State st{};
        st.session_exists = true;
        st.closing = false;
        st.established = true;
        st.elapsed_ms = 800;
        st.status = interleaved;
        ok &= Expect(
            crossdesk::ClassifyHomeRemoteUpdateConnection(st) ==
                Phase::TerminalFailure,
            "interleaved established=true with Disconnected/Failed/Closed must enter TerminalFailure");
      }

      // Failure status normalization never allows Connected/Connecting/Gathering
      // to be rendered as a red error string.
      ok &= Expect(
          crossdesk::NormalizeHomeRemoteUpdateFailureStatus(Status::Connected,
                                                            true) ==
                  Status::Closed &&
              crossdesk::NormalizeHomeRemoteUpdateFailureStatus(
                  Status::Connected, false) == Status::Failed &&
              crossdesk::NormalizeHomeRemoteUpdateFailureStatus(
                  Status::Connecting, true) == Status::Closed &&
              crossdesk::NormalizeHomeRemoteUpdateFailureStatus(
                  Status::Gathering, false) == Status::Failed &&
              crossdesk::NormalizeHomeRemoteUpdateFailureStatus(
                  Status::Disconnected, false) == Status::Disconnected &&
              crossdesk::NormalizeHomeRemoteUpdateFailureStatus(
                  Status::RemoteUnavailable, false) ==
                  Status::RemoteUnavailable &&
              crossdesk::NormalizeHomeRemoteUpdateFailureStatus(
                  Status::NoSuchTransmissionId, false) ==
                  Status::NoSuchTransmissionId &&
              crossdesk::NormalizeHomeRemoteUpdateFailureStatus(
                  Status::ProxyRelayUnavailable, false) ==
                  Status::ProxyRelayUnavailable,
          "NormalizeHomeRemoteUpdateFailureStatus must sanitize non-error statuses and preserve terminal ones");
    }
  }
  return ok ? 0 : 1;
}
