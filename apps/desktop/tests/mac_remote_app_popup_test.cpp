/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <type_traits>
#include <vector>

#include "platform/macos/screen_capturer/sck_capture_policy.h"
#include "platform/macos/screen_capturer/sck_remote_app_popup_policy.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include "screen_capturer.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include "platform/macos/screen_capturer/screen_capturer_sck.h"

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
  Expect(std::abs((a) - (b)) <= (eps), #a " ~= " #b, __LINE__)

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using namespace crossdesk;

void TestLockedInterfaceContract() {
  // Byte-level contract check for MacRemoteAppWindowState tail fields and
  // GetCurrentMacRemoteAppFrameBounds declaration.
  MacRemoteAppWindowState state{};
  static_assert(std::is_same_v<decltype(state.frame_left), int>);
  static_assert(std::is_same_v<decltype(state.frame_top), int>);
  static_assert(std::is_same_v<decltype(state.frame_bounds_width), int>);
  static_assert(std::is_same_v<decltype(state.frame_bounds_height), int>);
  static_assert(std::is_same_v<decltype(state.has_popup), bool>);

  EXPECT_EQ(state.frame_left, 0);
  EXPECT_EQ(state.frame_top, 0);
  EXPECT_EQ(state.frame_bounds_width, 0);
  EXPECT_EQ(state.frame_bounds_height, 0);
  EXPECT_FALSE(state.has_popup);

  using FrameBoundsFn = bool (*)(int*, int*, int*, int*, bool*);
  static_assert(
      std::is_same_v<decltype(&GetCurrentMacRemoteAppFrameBounds), FrameBoundsFn>);
}

MacSckWindowCandidate MakeCandidate(uint64_t id, uint32_t pid, int layer,
                                    MacPointRect frame,
                                    const std::string& title = "",
                                    const std::string& bundle = "com.apple.TextEdit",
                                    const std::string& app = "TextEdit") {
  MacSckWindowCandidate c{};
  c.window_id = id;
  c.pid = pid;
  c.window_layer = layer;
  c.on_screen = true;
  c.alpha = 1.0;
  c.frame = frame;
  c.title = title;
  c.bundle_id = bundle;
  c.app_name = app;
  return c;
}

void TestWindowFamilyFilteringAndPrivacyIsolation() {
  constexpr uint64_t kTargetId = 100;
  constexpr uint32_t kTargetPid = 4242;
  const MacPointRect kDisplay{0.0, 0.0, 1920.0, 1080.0};
  const MacPointRect kTarget{200.0, 150.0, 800.0, 600.0};

  MacRemoteAppPopupEvalInput in{};
  in.target_window_id = kTargetId;
  in.target_pid = kTargetPid;
  in.target_frame = kTarget;
  in.display_frame = kDisplay;
  in.target_app_is_frontmost = true;
  in.frontmost_pid = kTargetPid;

  // Target window itself must never be duplicated as a popup.
  in.candidates.push_back(
      MakeCandidate(kTargetId, kTargetPid, kMacWindowLayerNormal, kTarget, "Notes.txt"));

  // 1. Valid same-PID context menu (layer 101).
  in.candidates.push_back(MakeCandidate(
      201, kTargetPid, kMacWindowLayerPopUpMenu, {420.0, 300.0, 220.0, 260.0}));
  // 2. Valid same-PID modal alert / sheet (layer 8).
  in.candidates.push_back(MakeCandidate(
      202, kTargetPid, kMacWindowLayerModalPanel, {350.0, 200.0, 420.0, 180.0}));
  // 3. Valid same-PID floating popover (layer 3).
  in.candidates.push_back(MakeCandidate(
      203, kTargetPid, kMacWindowLayerFloating, {820.0, 210.0, 260.0, 300.0}));
  // 4. Valid same-PID untitled sheet at layer 0 overlapping target.
  in.candidates.push_back(MakeCandidate(
      204, kTargetPid, kMacWindowLayerNormal, {300.0, 170.0, 400.0, 220.0}, ""));
  // 5. Valid same-PID titled modal dialog at layer 0 confirmed by AX hint.
  {
    auto modal_dialog = MakeCandidate(
        205, kTargetPid, kMacWindowLayerNormal, {400.0, 220.0, 500.0, 320.0}, "Save");
    modal_dialog.is_modal_or_panel_hint = true;
    in.candidates.push_back(modal_dialog);
  }
  // 6. Valid XPC Open/Save file chooser while target app is frontmost.
  in.candidates.push_back(MakeCandidate(
      206, 9001, kMacWindowLayerNormal, {260.0, 180.0, 960.0, 640.0}, "Open",
      "com.apple.appkit.xpc.openAndSavePanelService",
      "openAndSavePanelService"));
  // 7. Valid XPC Open/Save dropdown menu matched via app_name fallback.
  in.candidates.push_back(MakeCandidate(
      207, 9001, kMacWindowLayerPopUpMenu, {500.0, 260.0, 200.0, 180.0}, "",
      "", "openAndSavePanelService"));

  // --- STRICTLY EXCLUDED CANDIDATES (zero privacy leak!) ---

  // A. Same-PID independent regular document window (layer 0, non-empty title,
  //    no modal hint), even when overlapping the target window!
  in.candidates.push_back(MakeCandidate(
      301, kTargetPid, kMacWindowLayerNormal, {250.0, 180.0, 700.0, 500.0},
      "Secrets.txt"));
  // B. Same-PID untitled layer 0 window far away (outside 64pt proximity).
  in.candidates.push_back(MakeCandidate(
      302, kTargetPid, kMacWindowLayerNormal, {1300.0, 700.0, 300.0, 200.0}, ""));
  // C. Same-PID full-display layer 0 untitled backdrop helper window.
  in.candidates.push_back(MakeCandidate(
      303, kTargetPid, kMacWindowLayerNormal, {0.0, 0.0, 1920.0, 1080.0}, ""));
  // D. Privacy cover window (flagged excluded).
  {
    auto privacy = MakeCandidate(
        304, kTargetPid, kMacWindowLayerModalPanel, {0.0, 0.0, 1920.0, 1080.0});
    privacy.is_privacy_excluded = true;
    in.candidates.push_back(privacy);
  }
  // E. Screen-saver / high-level overlay (layer >= 1000).
  in.candidates.push_back(MakeCandidate(
      305, kTargetPid, kMacWindowLayerScreenSaver, {220.0, 180.0, 400.0, 300.0}));
  // F. Status bar icon (layer 25) and main menu bar (layer 24) and strip rect.
  in.candidates.push_back(MakeCandidate(
      306, kTargetPid, kMacWindowLayerStatus, {1600.0, 0.0, 32.0, 24.0}));
  in.candidates.push_back(MakeCandidate(
      307, kTargetPid, kMacWindowLayerMainMenu, {0.0, 0.0, 1920.0, 24.0}));
  in.candidates.push_back(MakeCandidate(
      308, kTargetPid, kMacWindowLayerPopUpMenu, {1500.0, 0.0, 40.0, 38.0}));
  // G. System overlay process (SystemUIServer / ControlCenter / Dock / Window Server).
  in.candidates.push_back(MakeCandidate(
      309, kTargetPid, kMacWindowLayerPopUpMenu, {300.0, 200.0, 200.0, 200.0}, "",
      "com.apple.controlcenter", "Control Center"));
  // H. Unrelated process window and popup menu.
  in.candidates.push_back(MakeCandidate(
      310, 7777, kMacWindowLayerPopUpMenu, {300.0, 200.0, 200.0, 200.0}, "",
      "com.google.Chrome", "Google Chrome"));
  // I. Invisible ghost (alpha == 0), off-screen, tiny (< 8pt), off-display.
  {
    auto ghost = MakeCandidate(
        311, kTargetPid, kMacWindowLayerPopUpMenu, {300.0, 200.0, 200.0, 200.0});
    ghost.alpha = 0.0;
    in.candidates.push_back(ghost);

    auto offscreen = MakeCandidate(
        312, kTargetPid, kMacWindowLayerPopUpMenu, {300.0, 200.0, 200.0, 200.0});
    offscreen.on_screen = false;
    in.candidates.push_back(offscreen);

    in.candidates.push_back(MakeCandidate(
        313, kTargetPid, kMacWindowLayerPopUpMenu, {300.0, 200.0, 4.0, 4.0}));
    in.candidates.push_back(MakeCandidate(
        314, kTargetPid, kMacWindowLayerPopUpMenu, {2200.0, 200.0, 200.0, 200.0}));
  }

  const auto res = EvaluateMacRemoteAppPopups(in);
  const std::vector<uint64_t> expected_ids = {201, 202, 203, 204, 205, 206, 207};
  EXPECT_EQ(res.sorted_popup_ids, expected_ids);
  EXPECT_EQ(res.popups.size(), expected_ids.size());

  // Cross-app privacy: when another app is frontmost and target has no active
  // panel hint, XPC Open/Save panel must NOT be captured!
  MacRemoteAppPopupEvalInput bg_in{};
  bg_in.target_window_id = kTargetId;
  bg_in.target_pid = kTargetPid;
  bg_in.target_frame = kTarget;
  bg_in.display_frame = kDisplay;
  bg_in.target_app_is_frontmost = false;
  bg_in.frontmost_pid = 8888;  // Another app (e.g., Safari) is frontmost.
  bg_in.target_has_active_panel_hint = false;
  bg_in.candidates.push_back(MakeCandidate(
      401, 9001, kMacWindowLayerNormal, {260.0, 180.0, 960.0, 640.0}, "Open",
      "com.apple.appkit.xpc.openAndSavePanelService",
      "openAndSavePanelService"));
  EXPECT_TRUE(EvaluateMacRemoteAppPopups(bg_in).popups.empty());

  // When AX confirms target has an active panel/sheet, XPC panel is included.
  bg_in.target_has_active_panel_hint = true;
  EXPECT_EQ(EvaluateMacRemoteAppPopups(bg_in).sorted_popup_ids,
            (std::vector<uint64_t>{401}));

  // Deduplication and kMaxMacTrackedPopups cap (8).
  MacRemoteAppPopupEvalInput cap_in = in;
  cap_in.candidates.clear();
  for (uint64_t i = 0; i < 12; ++i) {
    cap_in.candidates.push_back(MakeCandidate(
        520 - i, kTargetPid, kMacWindowLayerPopUpMenu,
        {300.0, 200.0, 150.0, 100.0}));
  }
  // Duplicate first entry.
  cap_in.candidates.push_back(cap_in.candidates.front());
  const auto cap_res = EvaluateMacRemoteAppPopups(cap_in);
  EXPECT_EQ(cap_res.popups.size(), kMaxMacTrackedPopups);
  EXPECT_EQ(cap_res.sorted_popup_ids.size(), kMaxMacTrackedPopups);
  EXPECT_TRUE(std::is_sorted(cap_res.sorted_popup_ids.begin(),
                             cap_res.sorted_popup_ids.end()));
}

void TestUnionBoundsSourceRectAndPixelSizing() {
  // Primary display: popup extending left/top and right/bottom of target.
  const MacPointRect primary_display{0.0, 0.0, 1920.0, 1080.0};
  const MacPointRect target{400.0, 300.0, 600.0, 400.0};
  std::vector<MacSckWindowCandidate> popups;
  popups.push_back(MakeCandidate(
      11, 100, kMacWindowLayerPopUpMenu, {280.0, 250.0, 220.0, 300.0}));
  popups.push_back(MakeCandidate(
      12, 100, kMacWindowLayerModalPanel, {700.0, 500.0, 450.0, 350.0}));

  const MacIntRect union_primary =
      ComputeMacPopupUnionBounds(target, popups, primary_display);
  EXPECT_EQ(union_primary, (MacIntRect{280, 250, 870, 600}));

  const MacPointRect src_primary =
      ComputeSckSourceRect(union_primary, primary_display);
  EXPECT_NEAR(src_primary.left, 280.0, 1e-6);
  EXPECT_NEAR(src_primary.top, 250.0, 1e-6);
  EXPECT_NEAR(src_primary.width, 870.0, 1e-6);
  EXPECT_NEAR(src_primary.height, 600.0, 1e-6);

  // Secondary display with negative/offset origin + overhanging popup clamped
  // strictly inside SCDisplay.frame.
  const MacPointRect left_display{-1920.0, -200.0, 1920.0, 1080.0};
  const MacPointRect sec_target{-1800.0, -100.0, 500.0, 400.0};
  std::vector<MacSckWindowCandidate> overhang_popups;
  overhang_popups.push_back(MakeCandidate(
      21, 100, kMacWindowLayerPopUpMenu, {-2000.0, -260.0, 300.0, 200.0}));
  overhang_popups.push_back(MakeCandidate(
      22, 100, kMacWindowLayerModalPanel, {-100.0, 750.0, 300.0, 250.0}));

  const MacIntRect union_sec =
      ComputeMacPopupUnionBounds(sec_target, overhang_popups, left_display);
  // Clamped to [-1920, 0] x [-200, 880].
  EXPECT_EQ(union_sec, (MacIntRect{-1920, -200, 1920, 1080}));

  const MacPointRect src_sec = ComputeSckSourceRect(union_sec, left_display);
  EXPECT_NEAR(src_sec.left, 0.0, 1e-6);
  EXPECT_NEAR(src_sec.top, 0.0, 1e-6);
  EXPECT_NEAR(src_sec.width, 1920.0, 1e-6);
  EXPECT_NEAR(src_sec.height, 1080.0, 1e-6);

  // Secondary display on the right with positive offset origin.
  const MacPointRect right_display{2560.0, 140.0, 1920.0, 1080.0};
  const MacPointRect r_target{2700.0, 240.0, 600.0, 500.0};
  std::vector<MacSckWindowCandidate> r_popups = {
      MakeCandidate(31, 100, kMacWindowLayerPopUpMenu, {3200.0, 300.0, 300.0, 200.0}),
  };
  const MacIntRect union_r =
      ComputeMacPopupUnionBounds(r_target, r_popups, right_display);
  EXPECT_EQ(union_r, (MacIntRect{2700, 240, 800, 500}));
  const MacPointRect src_r = ComputeSckSourceRect(union_r, right_display);
  EXPECT_NEAR(src_r.left, 140.0, 1e-6);  // 2700 - 2560
  EXPECT_NEAR(src_r.top, 100.0, 1e-6);   // 240 - 140
  EXPECT_NEAR(src_r.width, 800.0, 1e-6);
  EXPECT_NEAR(src_r.height, 500.0, 1e-6);

  // Pixel sizing: Retina 2x even alignment, fractional 1.5x, and <= 4096 cap.
  const auto px_1x_odd = ComputeMacPopupCapturePixelSize(801.0, 601.0, 1.0);
  EXPECT_EQ(px_1x_odd.first, 800);
  EXPECT_EQ(px_1x_odd.second, 600);

  const auto px_2x = ComputeMacPopupCapturePixelSize(801.5, 601.5, 2.0);
  EXPECT_EQ(px_2x.first, 1602);
  EXPECT_EQ(px_2x.second, 1202);
  EXPECT_EQ(px_2x.first % 2, 0);
  EXPECT_EQ(px_2x.second % 2, 0);

  const auto px_5k_wide = ComputeMacPopupCapturePixelSize(2500.0, 1000.0, 2.0);
  EXPECT_TRUE(px_5k_wide.first <= kMacRemoteAppMaxCaptureDimension);
  EXPECT_TRUE(px_5k_wide.second <= kMacRemoteAppMaxCaptureDimension);
  EXPECT_EQ(px_5k_wide.first % 2, 0);
  EXPECT_EQ(px_5k_wide.second % 2, 0);
  EXPECT_TRUE(static_cast<int64_t>(px_5k_wide.first) * px_5k_wide.second <=
              kMacRemoteAppMaxCapturePixels);

  const auto px_invalid = ComputeMacPopupCapturePixelSize(
      std::numeric_limits<double>::quiet_NaN(), 500.0, 2.0);
  EXPECT_EQ(px_invalid.first, 0);
  EXPECT_EQ(px_invalid.second, 0);
}

void TestExitDebounceCooldownStateMachine() {
  const auto t0 = Clock::now();
  const MacPointRect display{0.0, 0.0, 1920.0, 1080.0};
  const MacPointRect target{200.0, 200.0, 600.0, 400.0};
  const std::vector<MacSckWindowCandidate> menu_a = {
      MakeCandidate(10, 42, kMacWindowLayerPopUpMenu, {700.0, 240.0, 200.0, 300.0}),
  };
  const std::vector<MacSckWindowCandidate> menu_b = {
      MakeCandidate(11, 42, kMacWindowLayerPopUpMenu, {120.0, 240.0, 200.0, 260.0}),
  };

  MacRemoteAppPopupTracker tracker;

  // Normal steady state: zero popups -> inactive, single-window bounds.
  auto d = tracker.Update(t0, target, display, {});
  EXPECT_FALSE(d.popup_active);
  EXPECT_FALSE(d.in_exit_cooldown);
  EXPECT_EQ(d.frame_bounds, (MacIntRect{200, 200, 600, 400}));
  EXPECT_TRUE(d.popup_window_ids.empty());

  // Menu A opens -> immediate transition to popup active with union bounds.
  d = tracker.Update(t0 + 20ms, target, display, menu_a);
  EXPECT_TRUE(d.popup_active);
  EXPECT_FALSE(d.in_exit_cooldown);
  EXPECT_EQ(d.frame_bounds, (MacIntRect{200, 200, 700, 400}));
  EXPECT_EQ(d.popup_window_ids, (std::vector<uint64_t>{10}));

  // Menu A closes at t0 + 100ms -> enters 150ms exit debounce cooldown.
  d = tracker.Update(t0 + 100ms, target, display, {});
  EXPECT_TRUE(d.popup_active);
  EXPECT_TRUE(d.in_exit_cooldown);
  EXPECT_EQ(d.frame_bounds, (MacIntRect{200, 200, 700, 400}));

  // Still inside 150ms at t0 + 200ms (100ms elapsed) -> holds popup mode.
  d = tracker.Update(t0 + 200ms, target, display, {});
  EXPECT_TRUE(d.popup_active);
  EXPECT_TRUE(d.in_exit_cooldown);

  // Menu B opens at t0 + 220ms (120ms elapsed < 150ms) -> cancels cooldown
  // seamlessly without ever exiting popup mode!
  d = tracker.Update(t0 + 220ms, target, display, menu_b);
  EXPECT_TRUE(d.popup_active);
  EXPECT_FALSE(d.in_exit_cooldown);
  EXPECT_EQ(d.frame_bounds, (MacIntRect{120, 200, 680, 400}));
  EXPECT_EQ(d.popup_window_ids, (std::vector<uint64_t>{11}));

  // Menu B closes at t0 + 300ms -> fresh 150ms cooldown begins.
  d = tracker.Update(t0 + 300ms, target, display, {});
  EXPECT_TRUE(d.popup_active);
  EXPECT_TRUE(d.in_exit_cooldown);

  // 149ms elapsed -> still held.
  d = tracker.Update(t0 + 449ms, target, display, {});
  EXPECT_TRUE(d.popup_active);
  EXPECT_TRUE(d.in_exit_cooldown);

  // 150ms elapsed -> cleanly exits popup mode back to single-window bounds.
  d = tracker.Update(t0 + 450ms, target, display, {});
  EXPECT_FALSE(d.popup_active);
  EXPECT_FALSE(d.in_exit_cooldown);
  EXPECT_EQ(d.frame_bounds, (MacIntRect{200, 200, 600, 400}));
  EXPECT_TRUE(d.popup_window_ids.empty());
}

void TestSckCapturePolicyPopupModeSwitching() {
  SckAppliedPopupSignature single_win{};
  single_win.applied_popup_filter_active = false;
  single_win.applied_display_id = 0;
  single_win.applied_window_id = 42;
  single_win.source_left = 200;
  single_win.source_top = 150;
  single_win.source_width = 800;
  single_win.source_height = 600;
  single_win.pixel_width = 1600;
  single_win.pixel_height = 1200;

  SckAppliedPopupSignature popup_d1{};
  popup_d1.applied_popup_filter_active = true;
  popup_d1.applied_display_id = 100;
  popup_d1.applied_window_id = 42;
  popup_d1.applied_popup_window_ids = {201};
  popup_d1.source_left = 200;
  popup_d1.source_top = 150;
  popup_d1.source_width = 1000;
  popup_d1.source_height = 600;
  popup_d1.pixel_width = 2000;
  popup_d1.pixel_height = 1200;

  // No stream yet -> always rebuild.
  EXPECT_EQ(EvaluateSckPopupFilterTransition(false, single_win, single_win),
            SckPopupFilterTransition::kRebuildStream);

  // desktopIndependentWindow -> display+includingWindows MUST rebuild SCStream.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 0, 100, 42, 42, false, true));
  EXPECT_EQ(EvaluateSckPopupFilterTransition(true, single_win, popup_d1),
            SckPopupFilterTransition::kRebuildStream);

  // display+includingWindows -> desktopIndependentWindow MUST rebuild SCStream.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 100, 0, 42, 42, true, false));
  EXPECT_EQ(EvaluateSckPopupFilterTransition(true, popup_d1, single_win),
            SckPopupFilterTransition::kRebuildStream);

  // Identical popup signature on same display -> kNoChange (zero churn).
  EXPECT_EQ(EvaluateSckPopupFilterTransition(true, popup_d1, popup_d1),
            SckPopupFilterTransition::kNoChange);

  // Submenu added on same display -> in-place update without SCStream rebuild.
  SckAppliedPopupSignature popup_d1_sub = popup_d1;
  popup_d1_sub.applied_popup_window_ids = {201, 202};
  EXPECT_FALSE(ShouldRebuildSckStream(true, 100, 100, 42, 42, true, true));
  EXPECT_EQ(EvaluateSckPopupFilterTransition(true, popup_d1, popup_d1_sub),
            SckPopupFilterTransition::kUpdateInPlace);

  // Popup moved (sourceRect origin changed) on same display -> in-place update.
  SckAppliedPopupSignature popup_d1_moved = popup_d1;
  popup_d1_moved.source_left = 180;
  EXPECT_EQ(EvaluateSckPopupFilterTransition(true, popup_d1, popup_d1_moved),
            SckPopupFilterTransition::kUpdateInPlace);

  // Target moved to another SCDisplay while in popup mode -> MUST rebuild.
  SckAppliedPopupSignature popup_d2 = popup_d1;
  popup_d2.applied_display_id = 200;
  EXPECT_TRUE(ShouldRebuildSckStream(true, 100, 200, 42, 42, true, true));
  EXPECT_EQ(EvaluateSckPopupFilterTransition(true, popup_d1, popup_d2),
            SckPopupFilterTransition::kRebuildStream);

  // Switching from popup window capture back to full-display capture on the
  // SAME display ID MUST rebuild SCStream.
  EXPECT_TRUE(ShouldRebuildSckStream(true, 100, 100, 42, 0, true, false));
}

void TestActivateAntiFocusStealingPolicy() {
  // Frontmost + associated popup -> skip BOTH activate & kAXRaiseAction.
  const auto front_popup = EvaluateMacActivateWindowPolicy(
      {/*target_app_is_frontmost=*/true, /*has_associated_popup=*/true,
       /*in_menu_tracking=*/false, /*target_window_minimized=*/false});
  EXPECT_FALSE(front_popup.call_activate_app);
  EXPECT_FALSE(front_popup.perform_ax_raise);

  // Frontmost + menu tracking -> skip BOTH activate & kAXRaiseAction.
  const auto front_menu = EvaluateMacActivateWindowPolicy(
      {true, false, true, false});
  EXPECT_FALSE(front_menu.call_activate_app);
  EXPECT_FALSE(front_menu.perform_ax_raise);

  // Frontmost + no popup -> normal activate + raise.
  const auto front_plain = EvaluateMacActivateWindowPolicy(
      {true, false, false, false});
  EXPECT_TRUE(front_plain.call_activate_app);
  EXPECT_TRUE(front_plain.perform_ax_raise);

  // Not frontmost + active Sheet/OpenPanel -> activate app to bring app+panel
  // to front, but SKIP kAXRaiseAction on main window so panel stays above it.
  const auto bg_popup = EvaluateMacActivateWindowPolicy(
      {false, true, false, false});
  EXPECT_TRUE(bg_popup.call_activate_app);
  EXPECT_FALSE(bg_popup.perform_ax_raise);

  // Minimized window -> always restore/activate/raise cleanly.
  const auto minimized = EvaluateMacActivateWindowPolicy(
      {true, true, true, true});
  EXPECT_TRUE(minimized.call_activate_app);
  EXPECT_TRUE(minimized.perform_ax_raise);
}

}  // namespace

int main() {
  TestLockedInterfaceContract();
  TestWindowFamilyFilteringAndPrivacyIsolation();
  TestUnionBoundsSourceRectAndPixelSizing();
  TestExitDebounceCooldownStateMachine();
  TestSckCapturePolicyPopupModeSwitching();
  TestActivateAntiFocusStealingPolicy();

  if (g_failures != 0) {
    std::cerr << g_failures << " test(s) failed\n";
    return 1;
  }
  std::cout << "All macOS RemoteApp popup policy tests passed!\n";
  return 0;
}
