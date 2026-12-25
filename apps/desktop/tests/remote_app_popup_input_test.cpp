/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#define CROSSDESK_WINDOWS_WINDOW_PICKER_POLICY_ONLY 1

#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include <remote_app_protocol.h>

#include "platform/windows/screen_capturer/windows_window_picker.h"

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

crossdesk::WindowsPopupCandidateInfo MakePopup(
    uint64_t hwnd, uint32_t pid, uint32_t tid, std::string_view class_name,
    crossdesk::RemoteAppRect bounds) {
  crossdesk::WindowsPopupCandidateInfo info{};
  info.hwnd = hwnd;
  info.pid = pid;
  info.tid = tid;
  info.visible = true;
  info.class_name = class_name;
  info.bounds = bounds;
  return info;
}

}  // namespace

int main() {
  bool ok = true;

  // 1. Protocol backward/forward compatibility & sanitization for popup fields.
  {
    crossdesk::RemoteAppState st{};
    st.active = true;
    st.slot = 0;
    st.window_id = 0x123456;
    st.title = "Untitled - Notepad";
    st.app_name = "Notepad.exe";
    st.left = 300;
    st.top = 200;
    st.width = 800;
    st.height = 600;

    const std::string plain_wire = crossdesk::EncodeRemoteAppMessage(
        crossdesk::MakeWindowStateEvent(st, 1));
    ok &= Expect(!plain_wire.empty() &&
                     plain_wire.find("has_popup") == std::string::npos &&
                     plain_wire.find("frame_offset_x") == std::string::npos &&
                     plain_wire.find("frame_offset_y") == std::string::npos,
                 "non-popup state must omit optional popup wire fields");

    st.has_popup = true;
    st.frame_offset_x = 128;
    st.frame_offset_y = 64;
    const auto evt = crossdesk::MakeWindowStateEvent(st, 2);
    const std::string popup_wire = crossdesk::EncodeRemoteAppMessage(evt);
    crossdesk::RemoteAppMessage decoded{};
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(popup_wire, &decoded) &&
                     decoded == evt && decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 128 &&
                     decoded.state.frame_offset_y == 64,
                 "popup state with offsets must round-trip cleanly");

    // Legacy host without popup fields resets decoded state cleanly.
    const std::string legacy_json =
        R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":1193046,"left":300,"top":200,"width":800,"height":600}})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(legacy_json, &decoded) &&
                     !decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 0 &&
                     decoded.state.frame_offset_y == 0,
                 "legacy JSON must default popup fields to false/0/0");

    // Negative and out-of-range offsets are sanitized on decode.
    const std::string dirty_json =
        R"({"type":"remote_app","version":1,"action":"window_state","slot":0,"state":{"active":true,"slot":0,"window_id":1193046,"width":800,"height":600,"has_popup":true,"frame_offset_x":-15,"frame_offset_y":999999}})";
    ok &= Expect(crossdesk::DecodeRemoteAppMessage(dirty_json, &decoded) &&
                     decoded.state.has_popup &&
                     decoded.state.frame_offset_x == 0 &&
                     decoded.state.frame_offset_y ==
                         crossdesk::kMaxRemoteAppDimension,
                 "negative and oversized frame offsets must be sanitized");

    // Composite popup geometry (zero DWM border) maps normalized pointer & cursor
    // coordinates onto the exact physical pixel inside an expanded union frame.
    crossdesk::RemoteAppFrameGeometry popup_geom{};
    popup_geom.window_bounds = {180, 140, 1000, 720};
    popup_geom.encoded_width = 1000;
    popup_geom.encoded_height = 720;
    popup_geom.scale_factor = 1.0;
    crossdesk::RemoteAppScreenPoint mapped_pt{};
    ok &= Expect(crossdesk::MapWindowNormalizedToScreen(0.05f, 0.5f, popup_geom,
                                                        &mapped_pt) &&
                     mapped_pt.pixel_x == 230 && mapped_pt.pixel_y == 500,
                 "composite popup frame must map clicks outside main window accurately");
    crossdesk::RemoteAppCursorMapping cur{};
    ok &= Expect(crossdesk::MapScreenCursorToWindow(230.0, 500.0, popup_geom,
                                                    &cur) &&
                     cur.inside && std::abs(cur.x - 0.05f) < 1e-4f &&
                     std::abs(cur.y - 0.5f) < 1e-4f,
                 "composite popup frame must inverse-map cursor accurately");
  }

  // 2. Windows target family identification & popup hit-test Z-order rules.
  {
    crossdesk::WindowsMainWindowContext main_ctx{};
    main_ctx.main_hwnd = 0x1000;
    main_ctx.main_pid = 4200;
    main_ctx.main_tid = 4201;
    main_ctx.main_enabled = true;
    main_ctx.in_menu_mode = false;
    main_ctx.foreground_in_family = true;
    main_ctx.main_bounds = {300, 200, 800, 600};

    // Main window itself.
    auto main_cand =
        MakePopup(0x1000, 4200, 4201, "Notepad", main_ctx.main_bounds);
    ok &= Expect(crossdesk::EvaluateWindowsTargetFamilyMember(
                     main_cand, main_ctx, /*allow_same_as_main=*/true) &&
                     !crossdesk::EvaluateWindowsTargetFamilyMember(
                         main_cand, main_ctx, /*allow_same_as_main=*/false),
                 "main_hwnd family check must honor allow_same_as_main");

    // Rule 1: Owned modal save prompt / #32770 / cross-process PickerHost.exe.
    auto save_dialog =
        MakePopup(0x2001, 4200, 4201, "#32770", {500, 350, 420, 180});
    save_dialog.owner_hits_main = true;
    save_dialog.direct_owner_hwnd = 0x1000;
    auto picker_host =
        MakePopup(0x2002, 9900, 9901, "#32770", {100, 100, 960, 640});
    picker_host.owner_hits_main = true;
    picker_host.direct_owner_hwnd = 0x1000;
    ok &= Expect(crossdesk::EvaluateWindowsTargetFamilyMember(save_dialog,
                                                              main_ctx) &&
                     crossdesk::EvaluateWindowsTargetFamilyMember(picker_host,
                                                                  main_ctx),
                 "owned #32770 and cross-process PickerHost dialogs must belong to family");

    // Independent second main window with WS_EX_APPWINDOW must be excluded when
    // main window is enabled (even if owned).
    auto second_app =
        MakePopup(0x2003, 4200, 4201, "Notepad", {1200, 200, 800, 600});
    second_app.owner_hits_main = true;
    second_app.is_app_window = true;
    second_app.is_popup = false;
    ok &= Expect(!crossdesk::EvaluateWindowsTargetFamilyMember(second_app,
                                                               main_ctx),
                 "independent second WS_EX_APPWINDOW main window must not leak into family");

    // Rule 2: Classic Win32 menu (#32768) & ComboLBox (often unowned).
    auto classic_menu =
        MakePopup(0x2010, 4200, 4201, "#32768", {320, 230, 220, 300});
    auto combo_drop =
        MakePopup(0x2011, 4200, 4202, "ComboLBox", {350, 260, 180, 140});
    ok &= Expect(crossdesk::EvaluateWindowsTargetFamilyMember(classic_menu,
                                                              main_ctx) &&
                     crossdesk::EvaluateWindowsTargetFamilyMember(combo_drop,
                                                                  main_ctx),
                 "classic #32768 and ComboLBox menus must match family");

    // Rule 3: Win11 XAML Islands / WinUI3 popup menu (unowned, same PID, nearby).
    auto xaml_menu = MakePopup(0x2020, 4200, 4201, "Xaml_WindowedPopupClass",
                               {260, 240, 240, 320});
    xaml_menu.is_popup = true;
    auto xaml_far_other_notepad = MakePopup(
        0x2021, 4200, 4201, "Xaml_WindowedPopupClass", {1500, 240, 240, 320});
    xaml_far_other_notepad.is_popup = true;
    ok &= Expect(crossdesk::EvaluateWindowsTargetFamilyMember(xaml_menu,
                                                              main_ctx) &&
                     !crossdesk::EvaluateWindowsTargetFamilyMember(
                         xaml_far_other_notepad, main_ctx),
                 "Win11 XAML popup must match nearby window and reject distant sibling window menu");

    // Rule 4: Generic transient WS_POPUP without WS_EX_APPWINDOW vs normal window.
    auto generic_popup =
        MakePopup(0x2030, 4200, 4201, "Chrome_WidgetWin_1", {350, 250, 200, 260});
    generic_popup.is_popup = true;
    auto same_pid_overlapped =
        MakePopup(0x2031, 4200, 4201, "Chrome_WidgetWin_1", {350, 250, 700, 500});
    same_pid_overlapped.is_popup = false;
    auto app_popup =
        MakePopup(0x2032, 4200, 4201, "Chrome_WidgetWin_1", {350, 250, 200, 260});
    app_popup.is_popup = true;
    app_popup.is_app_window = true;
    ok &= Expect(crossdesk::EvaluateWindowsTargetFamilyMember(generic_popup,
                                                              main_ctx) &&
                     !crossdesk::EvaluateWindowsTargetFamilyMember(
                         same_pid_overlapped, main_ctx) &&
                     !crossdesk::EvaluateWindowsTargetFamilyMember(app_popup,
                                                                   main_ctx),
                 "generic transient WS_POPUP must exclude overlapped and WS_EX_APPWINDOW windows");

    // Hard exclusions: privacy covers, cloaked XAML cache, zero-alpha layered, SysShadow.
    auto privacy_cover = MakePopup(0x2040, 4200, 4201, "CrossDeck.PrivacyWindow",
                                   {0, 0, 1920, 1080});
    privacy_cover.is_popup = true;
    auto high_band_privacy = MakePopup(
        0x2041, 4200, 4201, "CrossDeck.HighBandPrivacy", {0, 0, 1920, 1080});
    high_band_privacy.owner_hits_main = true;
    auto cloaked_xaml = MakePopup(0x2042, 4200, 4201, "Xaml_WindowedPopupClass",
                                  {310, 210, 200, 200});
    cloaked_xaml.cloaked = true;
    auto ghost_layered = MakePopup(0x2043, 4200, 4201, "PopupHost",
                                   {310, 210, 200, 200});
    ghost_layered.fully_transparent_layered = true;
    auto sys_shadow =
        MakePopup(0x2044, 4200, 4201, "SysShadow", {310, 210, 200, 200});
    sys_shadow.is_popup = true;
    ok &= Expect(!crossdesk::EvaluateWindowsTargetFamilyMember(privacy_cover,
                                                               main_ctx) &&
                     !crossdesk::EvaluateWindowsTargetFamilyMember(
                         high_band_privacy, main_ctx) &&
                     !crossdesk::EvaluateWindowsTargetFamilyMember(cloaked_xaml,
                                                                   main_ctx) &&
                     !crossdesk::EvaluateWindowsTargetFamilyMember(
                         ghost_layered, main_ctx) &&
                     !crossdesk::EvaluateWindowsTargetFamilyMember(sys_shadow,
                                                                   main_ctx),
                 "privacy covers, cloaked, zero-alpha layered, and SysShadow must be excluded");

    // Z-order hit-test: popup above main_hwnd intercepts, popup below main_hwnd
    // does not, click-through tooltip does not, and secondary #32768 hanging off
    // cross-process PickerHost.exe is resolved via 1-round transitive closure.
    auto picker_dropdown =
        MakePopup(0x2050, 9900, 9901, "#32768", {120, 140, 160, 200});
    auto hover_tooltip =
        MakePopup(0x2051, 4200, 4201, "tooltips_class32", {300, 200, 300, 40});
    hover_tooltip.is_popup = true;
    hover_tooltip.is_transparent_ex = true;
    auto below_popup =
        MakePopup(0x2052, 4200, 4201, "PopupHost", {700, 210, 200, 100});
    below_popup.is_popup = true;

    std::vector<crossdesk::WindowsPopupCandidateInfo> z_list = {
        hover_tooltip,
        picker_dropdown,
        picker_host,
        main_cand,
        below_popup,
    };
    ok &= Expect(crossdesk::ResolveWindowsPopupHitForPoint(z_list, main_ctx,
                                                           150, 180) &&
                     crossdesk::ResolveWindowsPopupHitForPoint(z_list, main_ctx,
                                                               500, 300) &&
                     !crossdesk::ResolveWindowsPopupHitForPoint(
                         z_list, main_ctx, 1080, 210) &&
                     !crossdesk::ResolveWindowsPopupHitForPoint(
                         z_list, main_ctx, 1070, 220),
                 "Z-order popup hit-test must include transitive cross-process menus and ignore below-main / tooltips");
    // Click right on hover_tooltip over main titlebar (outside picker_host x=100..1060?
    // Move tooltip to x=1065..1095 so it's strictly outside picker_host).
    z_list[0].bounds = {1065, 205, 30, 25};
    ok &= Expect(!crossdesk::ResolveWindowsPopupHitForPoint(z_list, main_ctx,
                                                            1075, 215),
                 "transparent tooltip above titlebar must not trigger popup hit");
  }

  // 3. Focus anti-stealing decision (DecideWindowsHostActivation).
  {
    using Action = crossdesk::WindowsActivationAction;
    // Foreground already in target family (menu or dialog) -> NEVER pull focus back.
    ok &= Expect(crossdesk::DecideWindowsHostActivation(
                     /*main_is_iconic=*/false, /*foreground_in_family=*/true,
                     /*target_in_menu_mode=*/false,
                     /*has_visible_last_active_popup=*/true) ==
                     Action::SkipAlreadyInFamily,
                 "must skip activation when foreground is already in target family");
    // Target is in Win32 menu mode -> NEVER pull focus back.
    ok &= Expect(crossdesk::DecideWindowsHostActivation(
                     /*main_is_iconic=*/false, /*foreground_in_family=*/false,
                     /*target_in_menu_mode=*/true,
                     /*has_visible_last_active_popup=*/false) ==
                     Action::SkipAlreadyInFamily,
                 "must skip activation when target window thread is in menu mode");
    // Unrelated app is foreground, target has visible modal/last-active popup ->
    // activate the popup instead of the disabled main window.
    ok &= Expect(crossdesk::DecideWindowsHostActivation(
                     /*main_is_iconic=*/false, /*foreground_in_family=*/false,
                     /*target_in_menu_mode=*/false,
                     /*has_visible_last_active_popup=*/true) ==
                     Action::ActivateLastActivePopup,
                 "must activate visible GetLastActivePopup when foreground is elsewhere");
    // Unrelated app is foreground, no active popup -> activate main window.
    ok &= Expect(crossdesk::DecideWindowsHostActivation(
                     /*main_is_iconic=*/false, /*foreground_in_family=*/false,
                     /*target_in_menu_mode=*/false,
                     /*has_visible_last_active_popup=*/false) ==
                     Action::ActivateMainWindow,
                 "must activate main window when no popup is active");
    // Minimized main window must still restore/activate rather than skip.
    ok &= Expect(crossdesk::DecideWindowsHostActivation(
                     /*main_is_iconic=*/true, /*foreground_in_family=*/true,
                     /*target_in_menu_mode=*/true,
                     /*has_visible_last_active_popup=*/false) ==
                     Action::ActivateMainWindow,
                 "minimized main window must not skip restoration/activation");
  }

  // 4. WM_NCHITTEST / left_drag_probe_active popup bypass decision.
  {
    ok &= Expect(crossdesk::ShouldBypassWindowsCaptionHitTest(
                     /*has_popup=*/true, /*hit_popup=*/true,
                     /*main_enabled=*/true, /*in_menu=*/false) &&
                     crossdesk::ShouldBypassWindowsCaptionHitTest(
                         /*has_popup=*/false, /*hit_popup=*/true,
                         /*main_enabled=*/true, /*in_menu=*/false) &&
                     crossdesk::ShouldBypassWindowsCaptionHitTest(
                         /*has_popup=*/false, /*hit_popup=*/false,
                         /*main_enabled=*/false, /*in_menu=*/false) &&
                     crossdesk::ShouldBypassWindowsCaptionHitTest(
                         /*has_popup=*/false, /*hit_popup=*/false,
                         /*main_enabled=*/true, /*in_menu=*/true),
                 "caption hit-test must be bypassed on popup hits, disabled modal main, and menu mode");
    ok &= Expect(!crossdesk::ShouldBypassWindowsCaptionHitTest(
                     /*has_popup=*/false, /*hit_popup=*/false,
                     /*main_enabled=*/true, /*in_menu=*/false) &&
                     !crossdesk::ShouldBypassWindowsCaptionHitTest(
                         /*has_popup=*/true, /*hit_popup=*/false,
                         /*main_enabled=*/true, /*in_menu=*/false),
                 "caption hit-test must still run when clicking enabled main window outside popups");
  }

  // 5. Controller 500ms ResizeWindow suppression during/after popup.
  {
    ok &= Expect(crossdesk::ShouldSuppressRemoteAppLocalResize(true, false, 0) &&
                     crossdesk::ShouldSuppressRemoteAppLocalResize(true, true,
                                                                   5000) &&
                     crossdesk::ShouldSuppressRemoteAppLocalResize(false, true,
                                                                   0) &&
                     crossdesk::ShouldSuppressRemoteAppLocalResize(false, true,
                                                                   250) &&
                     crossdesk::ShouldSuppressRemoteAppLocalResize(false, true,
                                                                   499),
                 "ResizeWindow must be suppressed while popup is active and for 500ms after exit");
    ok &= Expect(!crossdesk::ShouldSuppressRemoteAppLocalResize(false, true,
                                                                500) &&
                     !crossdesk::ShouldSuppressRemoteAppLocalResize(false, true,
                                                                    1200) &&
                     !crossdesk::ShouldSuppressRemoteAppLocalResize(false,
                                                                    false, 0),
                 "ResizeWindow must resume once 500ms post-popup cooldown elapses");
  }

  // 6. Controller viewport reverse translation & work-area clamping math.
  {
    const crossdesk::RemoteAppRect work_1080p{0, 0, 1920, 1040};

    // (a) Windows 100% DPI (eff_scale=1.0, desk_scale=1.0): popup expands left
    //     150px & up 80px, then cascades further left to 210px, then closes to 0.
    const auto step1 = crossdesk::ComputeRemoteAppAnchoredPosition(
        500.0, 300.0, 0, 0, 150, 80, 0, 0, 1.0, 1.0, work_1080p, 950.0, 680.0);
    ok &= Expect(step1.pos_x == 350 && step1.pos_y == 220 &&
                     step1.applied_delta_x == -150 &&
                     step1.applied_delta_y == -80 &&
                     step1.next_anchor_shift_x == -150 &&
                     step1.next_anchor_shift_y == -80,
                 "100% DPI left/up popup must reverse-translate exact (-150, -80)");

    const auto step2 = crossdesk::ComputeRemoteAppAnchoredPosition(
        step1.pos_x, step1.pos_y, 150, 80, 210, 80, step1.next_anchor_shift_x,
        step1.next_anchor_shift_y, 1.0, 1.0, work_1080p, 1010.0, 680.0);
    ok &= Expect(step2.pos_x == 290 && step2.pos_y == 220 &&
                     step2.next_anchor_shift_x == -210 &&
                     step2.next_anchor_shift_y == -80,
                 "cascading submenu expansion must accumulate reverse shift accurately");

    const auto step3 = crossdesk::ComputeRemoteAppAnchoredPosition(
        step2.pos_x, step2.pos_y, 210, 80, 0, 0, step2.next_anchor_shift_x,
        step2.next_anchor_shift_y, 1.0, 1.0, work_1080p, 800.0, 600.0);
    ok &= Expect(step3.pos_x == 500 && step3.pos_y == 300 &&
                     step3.next_anchor_shift_x == 0 &&
                     step3.next_anchor_shift_y == 0,
                 "closing popups must restore controller window to exact original anchor");

    // (b) Windows 150% DPI (eff_scale=1.5, desk_scale=1.5): desktop units are
    //     physical pixels, so 150px video offset moves -150 physical pixels.
    const auto dpi150 = crossdesk::ComputeRemoteAppAnchoredPosition(
        600.0, 400.0, 0, 0, 150, 60, 0, 0, 1.5, 1.5, {0, 0, 2880, 1728},
        1100.0, 760.0);
    ok &= Expect(dpi150.pos_x == 450 && dpi150.pos_y == 340,
                 "Windows 150% DPI must translate in physical desktop pixels");

    // (c) macOS Retina 2.0x (eff_scale=2.0, desk_scale=1.0): desktop units are
    //     points, so 150 video-pixel offset shifts -75 points and restores +75 points.
    const crossdesk::RemoteAppRect mac_work{0, 25, 1512, 957};
    const auto mac_open = crossdesk::ComputeRemoteAppAnchoredPosition(
        400.0, 200.0, 0, 0, 150, 80, 0, 0, 2.0, 1.0, mac_work, 550.0, 400.0);
    ok &= Expect(mac_open.pos_x == 325 && mac_open.pos_y == 160 &&
                     mac_open.next_anchor_shift_x == -75 &&
                     mac_open.next_anchor_shift_y == -40,
                 "macOS Retina 2x must reverse-translate by -offset/2.0 points");
    const auto mac_close = crossdesk::ComputeRemoteAppAnchoredPosition(
        mac_open.pos_x, mac_open.pos_y, 150, 80, 0, 0,
        mac_open.next_anchor_shift_x, mac_open.next_anchor_shift_y, 2.0, 1.0,
        mac_work, 475.0, 360.0);
    ok &= Expect(mac_close.pos_x == 400 && mac_close.pos_y == 200,
                 "macOS Retina 2x close must return to exact (400, 200) points");

    // (d) Edge clamping & symmetric restoration: window sits at (20, 15) near
    //     top-left of work area; popup wants (-150, -80) -> clamped to (0, 0),
    //     so closing popup restores by (+20, +15) back to (20, 15), NOT (150, 80)!
    const auto edge_open = crossdesk::ComputeRemoteAppAnchoredPosition(
        20.0, 15.0, 0, 0, 150, 80, 0, 0, 1.0, 1.0, work_1080p, 950.0, 680.0);
    ok &= Expect(edge_open.pos_x == 0 && edge_open.pos_y == 0 &&
                     edge_open.next_anchor_shift_x == -20 &&
                     edge_open.next_anchor_shift_y == -15,
                 "top-left edge clamp must record only actual applied shift");
    const auto edge_close = crossdesk::ComputeRemoteAppAnchoredPosition(
        edge_open.pos_x, edge_open.pos_y, 150, 80, 0, 0,
        edge_open.next_anchor_shift_x, edge_open.next_anchor_shift_y, 1.0, 1.0,
        work_1080p, 800.0, 600.0);
    ok &= Expect(edge_close.pos_x == 20 && edge_close.pos_y == 15 &&
                     edge_close.next_anchor_shift_x == 0 &&
                     edge_close.next_anchor_shift_y == 0,
                 "edge-clamped popup close must restore exact original (20, 15) with zero drift");

    // (e) Multi-monitor negative-origin work area & oversized window clamping.
    const crossdesk::RemoteAppRect neg_monitor{-1920, -1080, 1920, 1080};
    const auto neg_clamp = crossdesk::ComputeRemoteAppAnchoredPosition(
        -1900.0, -1060.0, 0, 0, 200, 100, 0, 0, 1.0, 1.0, neg_monitor, 2200.0,
        1200.0);
    ok &= Expect(neg_clamp.pos_x == -1920 && neg_clamp.pos_y == -1080,
                 "negative-origin monitor and oversized window must clamp cleanly to work-area origin");
  }

  return ok ? 0 : 1;
}
