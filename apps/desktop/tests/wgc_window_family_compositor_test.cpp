/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#define CROSSDESK_WGC_WINDOW_FAMILY_POLICY_ONLY 1

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include "screen_capturer.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "wgc_plugin_api.h"
#include "wgc_window_family.h"

namespace {

using crossdesk::ComputeCompositeCanvasBounds;
using crossdesk::ComputeDwmSourceCrop;
using crossdesk::IsWgcFamilyExcludedClassName;
using crossdesk::kMaxTrackedPopups;
using crossdesk::kPopupExitCooldownMs;
using crossdesk::kWgcDisplayAffinityExclude;
using crossdesk::kWgcExStyleAppWindow;
using crossdesk::kWgcExStyleLayered;
using crossdesk::kWgcStyleChild;
using crossdesk::kWgcStylePopup;
using crossdesk::PopupCompositeDebounceState;
using crossdesk::PrefersPrintWindowCaptureClass;
using crossdesk::SelectWindowFamilyPopups;
using crossdesk::WgcMainWindowContext;
using crossdesk::WgcPixelRect;
using crossdesk::WgcWindowCandidate;

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

std::filesystem::path FindRepoRoot() {
  std::filesystem::path current = std::filesystem::current_path();
  while (!current.empty()) {
    if (std::filesystem::exists(current / "xmake.lua") &&
        std::filesystem::exists(
            current /
            "apps/desktop/src/platform/windows/screen_capturer/wgc_window_compositor.h")) {
      return current;
    }
    const auto parent = current.parent_path();
    if (parent == current) break;
    current = parent;
  }
  return {};
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return {};
  std::ostringstream ss;
  ss << file.rdbuf();
  return ss.str();
}

WgcMainWindowContext MakeMainContext() {
  WgcMainWindowContext main{};
  main.hwnd = 0x1000u;
  main.pid = 4242u;
  main.tid = 101u;
  main.enabled = true;
  main.in_menu_mode = false;
  main.foreground_hwnd = 0x1000u;
  main.ext_rect = {100, 100, 800, 600};
  main.raw_rect = {93, 100, 814, 607};
  main.virtual_desktop = {0, 0, 1920, 1080};
  return main;
}

WgcWindowCandidate MakeBaseCandidate(uint64_t hwnd, const char* class_name,
                                     WgcPixelRect rect) {
  WgcWindowCandidate c{};
  c.hwnd = hwnd;
  c.pid = 4242u;
  c.tid = 101u;
  c.visible = true;
  c.iconic = false;
  c.enabled = true;
  c.class_name = class_name;
  c.ext_rect = rect;
  c.raw_rect = rect;
  return c;
}

bool TestHardFiltersAndPrivacyExclusions() {
  bool ok = true;
  const auto main = MakeMainContext();

  std::vector<WgcWindowCandidate> candidates;

  // 1. DWMWA_CLOAKED != 0 (hidden XAML cache / other virtual desktop)
  {
    auto c = MakeBaseCandidate(0x2001u, "Xaml_WindowedPopupClass",
                               {120, 140, 200, 300});
    c.style = kWgcStylePopup;
    c.cloaked = true;
    candidates.push_back(c);
  }
  // 2. WS_EX_LAYERED zero-alpha ghost window
  {
    auto c = MakeBaseCandidate(0x2002u, "Xaml_WindowedPopupClass",
                               {120, 140, 200, 300});
    c.style = kWgcStylePopup;
    c.ex_style = kWgcExStyleLayered;
    c.layered_zero_alpha = true;
    candidates.push_back(c);
  }
  // 3. CrossDeck.* privacy overlay windows
  {
    auto c = MakeBaseCandidate(0x2003u, "CrossDeck.PrivacyWindow",
                               {100, 100, 800, 600});
    c.owner_hwnd = main.hwnd;
    c.style = kWgcStylePopup;
    candidates.push_back(c);
  }
  {
    auto c = MakeBaseCandidate(0x2004u, "CrossDeck.HighBandPrivacy",
                               {100, 100, 800, 600});
    c.owner_hwnd = main.hwnd;
    c.style = kWgcStylePopup;
    candidates.push_back(c);
  }
  // 4. WDA_EXCLUDEFROMCAPTURE window
  {
    auto c = MakeBaseCandidate(0x2005u, "#32770", {200, 200, 400, 300});
    c.owner_hwnd = main.hwnd;
    c.display_affinity = kWgcDisplayAffinityExclude;
    candidates.push_back(c);
  }
  // 5. SysShadow & InputSite & Shell windows
  {
    auto c = MakeBaseCandidate(0x2006u, "SysShadow", {120, 140, 210, 310});
    c.style = kWgcStylePopup;
    candidates.push_back(c);
  }
  {
    auto c = MakeBaseCandidate(0x2007u, "Windows.UI.Input.InputSite.WindowClass",
                               {120, 140, 200, 300});
    c.style = kWgcStylePopup;
    candidates.push_back(c);
  }
  {
    auto c = MakeBaseCandidate(0x2008u, "ApplicationFrameInputSinkWindow",
                               {120, 140, 200, 300});
    c.style = kWgcStylePopup;
    candidates.push_back(c);
  }
  // 6. < 2x2 degenerate window
  {
    auto c = MakeBaseCandidate(0x2009u, "Xaml_WindowedPopupClass",
                               {120, 140, 1, 200});
    c.style = kWgcStylePopup;
    candidates.push_back(c);
  }
  // 7. Offscreen (-32000, -32000) and outside virtual desktop
  {
    auto c = MakeBaseCandidate(0x200Au, "#32770", {-32000, -32000, 400, 300});
    c.owner_hwnd = main.hwnd;
    candidates.push_back(c);
  }
  {
    auto c = MakeBaseCandidate(0x200Bu, "#32770", {2500, 100, 400, 300});
    c.owner_hwnd = main.hwnd;
    candidates.push_back(c);
  }
  // 8. WS_CHILD, hidden, iconic, and main hwnd itself
  {
    auto c = MakeBaseCandidate(0x200Cu, "#32770", {150, 150, 200, 100});
    c.owner_hwnd = main.hwnd;
    c.style = kWgcStyleChild;
    candidates.push_back(c);
  }
  {
    auto c = MakeBaseCandidate(0x200Du, "#32770", {150, 150, 200, 100});
    c.owner_hwnd = main.hwnd;
    c.visible = false;
    candidates.push_back(c);
  }
  {
    auto c = MakeBaseCandidate(0x200Eu, "#32770", {150, 150, 200, 100});
    c.owner_hwnd = main.hwnd;
    c.iconic = true;
    candidates.push_back(c);
  }
  {
    auto c = MakeBaseCandidate(main.hwnd, "Notepad", main.ext_rect);
    candidates.push_back(c);
  }

  const auto selected = SelectWindowFamilyPopups(main, candidates);
  ok &= Expect(selected.empty(),
               "all cloaked/ghost/privacy/shadow/inputsite/tiny/offscreen/child "
               "windows must be filtered out");
  ok &= Expect(IsWgcFamilyExcludedClassName("CrossDeck.CustomOverlay"),
               "CrossDeck.* prefix must be excluded");
  ok &= Expect(PrefersPrintWindowCaptureClass("#32768") &&
                   PrefersPrintWindowCaptureClass("ComboLBox") &&
                   PrefersPrintWindowCaptureClass("tooltips_class32") &&
                   !PrefersPrintWindowCaptureClass("Xaml_WindowedPopupClass") &&
                   !PrefersPrintWindowCaptureClass("#32770"),
               "PrintWindow class routing must match classic menu/tooltip classes");
  return ok;
}

bool TestFourRulesAndCrossWindowIsolation() {
  bool ok = true;
  auto main = MakeMainContext();

  // Rule 1: Owner chain up to 8 hops + cross-process PickerHost.exe + 2nd main
  // window isolation.
  {
    auto hop1 = MakeBaseCandidate(0x3001u, "#32770", {220, 180, 420, 240});
    hop1.owner_hwnd = main.hwnd;

    // Cross-process PickerHost.exe file open dialog via pre-resolved hidden
    // intermediate owner chain.
    auto picker =
        MakeBaseCandidate(0x3002u, "ApplicationFrameWindow", {50, 80, 960, 640});
    picker.pid = 9999u;
    picker.tid = 888u;
    picker.owner_hwnd = 0x9990u;  // hidden intermediate helper
    picker.owner_chain[0] = 0x9990u;
    picker.owner_chain[1] = main.hwnd;
    picker.owner_chain_len = 2;

    // Independent second main window of the same process (owned or unowned)
    // must NOT be pulled in when main is enabled.
    auto second_main_unowned =
        MakeBaseCandidate(0x3003u, "Notepad", {110, 110, 800, 600});
    second_main_unowned.ex_style = kWgcExStyleAppWindow;

    auto second_main_owned =
        MakeBaseCandidate(0x3004u, "Notepad", {120, 120, 800, 600});
    second_main_owned.owner_hwnd = main.hwnd;
    second_main_owned.ex_style = kWgcExStyleAppWindow;

    // Unrelated app popup (different PID, no owner).
    auto other_app_popup =
        MakeBaseCandidate(0x3005u, "Chrome_WidgetWin_1", {150, 150, 200, 200});
    other_app_popup.pid = 7777u;
    other_app_popup.tid = 777u;
    other_app_popup.style = kWgcStylePopup;

    // Top-to-bottom order: picker on top of hop1.
    std::vector<WgcWindowCandidate> input{
        picker, second_main_unowned, second_main_owned, other_app_popup, hop1};
    const auto selected = SelectWindowFamilyPopups(main, input);
    ok &= Expect(selected.size() == 2,
                 "Rule 1 must capture owned #32770 and cross-process PickerHost "
                 "while excluding second main windows and other-PID popups");
    if (selected.size() == 2) {
      ok &= Expect(selected[0].hwnd == hop1.hwnd &&
                       selected[1].hwnd == picker.hwnd,
                   "selected windows must be returned in strict bottom-to-top Z-order");
    }
  }

  // Owner chain depth boundary: 8 hops accepted, 9 hops rejected, cycles safe.
  {
    std::vector<WgcWindowCandidate> chain;
    uint64_t prev = main.hwnd;
    for (int hop = 1; hop <= 9; ++hop) {
      auto node = MakeBaseCandidate(0x3100u + static_cast<uint64_t>(hop),
                                    "#32770", {200, 200, 300, 200});
      node.owner_hwnd = prev;
      prev = node.hwnd;
      chain.push_back(node);
    }
    // Add an owner cycle that does not touch main.hwnd.
    auto cyc_a = MakeBaseCandidate(0x3201u, "#32770", {200, 200, 300, 200});
    auto cyc_b = MakeBaseCandidate(0x3202u, "#32770", {200, 200, 300, 200});
    cyc_a.owner_hwnd = cyc_b.hwnd;
    cyc_b.owner_hwnd = cyc_a.hwnd;
    chain.push_back(cyc_a);
    chain.push_back(cyc_b);

    // Note: pass 2 (1-round transitive closure) legitimately extends depth by
    // 1 hop from already-selected hop 8 -> hop 9. Test pure 8-hop limit via
    // OwnerChainContainsTarget directly as well.
    std::unordered_map<uint64_t, uint64_t> owner_lookup;
    for (const auto& c : chain) owner_lookup.emplace(c.hwnd, c.owner_hwnd);
    const std::unordered_set<uint64_t> target{main.hwnd};
    ok &= Expect(crossdesk::OwnerChainContainsTarget(chain[7], target,
                                                     owner_lookup),
                 "8-hop owner chain must hit main window");
    ok &= Expect(!crossdesk::OwnerChainContainsTarget(chain[8], target,
                                                      owner_lookup),
                 "9-hop owner chain must stop at 8-hop cap");
    ok &= Expect(!crossdesk::OwnerChainContainsTarget(cyc_a, target,
                                                      owner_lookup),
                 "cyclic owner chain must terminate safely without matching");
  }

  // Rule 2: Classic Win32 menu (#32768 / ComboLBox).
  {
    auto menu_same_tid =
        MakeBaseCandidate(0x4001u, "#32768", {150, 140, 180, 260});
    menu_same_tid.style = kWgcStylePopup;

    auto combo_menu_mode =
        MakeBaseCandidate(0x4002u, "ComboLBox", {950, 140, 180, 200});
    combo_menu_mode.tid = 202u;  // different thread, same PID
    combo_menu_mode.style = kWgcStylePopup;

    auto menu_owned_by_other =
        MakeBaseCandidate(0x4003u, "#32768", {150, 140, 180, 260});
    menu_owned_by_other.owner_hwnd = 0x9999u;
    menu_owned_by_other.style = kWgcStylePopup;

    main.in_menu_mode = true;
    const auto selected = SelectWindowFamilyPopups(
        main, {menu_same_tid, combo_menu_mode, menu_owned_by_other});
    ok &= Expect(selected.size() == 2,
                 "Rule 2 must match same-tid #32768 and menu-mode ComboLBox "
                 "while skipping menus owned by another window");
    main.in_menu_mode = false;
  }

  // Rule 3: Win11 WinUI3 / XAML Islands popup + dual Notepad anti-bleed.
  {
    auto notepad_menu = MakeBaseCandidate(0x5001u, "Xaml_WindowedPopupClass",
                                          {110, 130, 220, 340});
    notepad_menu.style = kWgcStylePopup;

    // Far-away menu belonging to a second Notepad instance in the same process
    // (> 32px away from main window rect [100..900, 100..700]).
    auto second_notepad_menu = MakeBaseCandidate(
        0x5002u, "Xaml_WindowedPopupClass", {1050, 130, 220, 340});
    second_notepad_menu.style = kWgcStylePopup;

    // Overlapping PopupHost explicitly owned by another main window.
    auto foreign_owned_popup =
        MakeBaseCandidate(0x5003u, "PopupHost", {120, 140, 200, 200});
    foreign_owned_popup.owner_hwnd = 0x8888u;
    foreign_owned_popup.style = kWgcStylePopup;

    const auto selected = SelectWindowFamilyPopups(
        main, {notepad_menu, second_notepad_menu, foreign_owned_popup});
    ok &= Expect(selected.size() == 1 && selected[0].hwnd == notepad_menu.hwnd,
                 "Rule 3 must capture adjacent Win11 XAML menu and reject far "
                 "or foreign-owned popups in same PID");
  }

  // Rule 4: Generic same-process transient WS_POPUP (Chrome/Electron/Qt/WPF).
  {
    auto context_menu = MakeBaseCandidate(0x6001u, "Chrome_WidgetWin_1",
                                          {890, 200, 240, 320});
    context_menu.tid = 555u;  // adjacent within 16px
    context_menu.style = kWgcStylePopup;

    auto far_same_tid_popup =
        MakeBaseCandidate(0x6002u, "Qt5QWindowPopupDropShadowSaveBits",
                          {1200, 200, 200, 200});
    far_same_tid_popup.style = kWgcStylePopup;  // same tid + fg in family

    auto app_popup_rejected = MakeBaseCandidate(0x6003u, "Chrome_WidgetWin_1",
                                                {200, 200, 400, 300});
    app_popup_rejected.style = kWgcStylePopup;
    app_popup_rejected.ex_style = kWgcExStyleAppWindow;

    auto far_other_tid_popup = MakeBaseCandidate(0x6004u, "Chrome_WidgetWin_1",
                                                 {1400, 200, 200, 200});
    far_other_tid_popup.tid = 555u;
    far_other_tid_popup.style = kWgcStylePopup;

    const auto selected = SelectWindowFamilyPopups(
        main, {context_menu, far_same_tid_popup, app_popup_rejected,
               far_other_tid_popup});
    ok &= Expect(selected.size() == 2 &&
                     selected[0].hwnd == far_same_tid_popup.hwnd &&
                     selected[1].hwnd == context_menu.hwnd,
                 "Rule 4 must include near/same-tid-fg WS_POPUP and exclude "
                 "WS_EX_APPWINDOW or distant other-thread popups");
  }

  return ok;
}

bool TestTransitiveClosureAndMaxCap() {
  bool ok = true;
  const auto main = MakeMainContext();

  // Cross-process PickerHost.exe file dialog owned by main, plus a secondary
  // #32768 dropdown menu opened inside PickerHost (same PID as PickerHost,
  // different PID from main, no GW_OWNER).
  auto picker_dialog =
      MakeBaseCandidate(0x7001u, "#32770", {120, 120, 960, 640});
  picker_dialog.pid = 9001u;
  picker_dialog.tid = 9101u;
  picker_dialog.owner_hwnd = main.hwnd;

  auto secondary_dropdown =
      MakeBaseCandidate(0x7002u, "ComboLBox", {300, 620, 240, 180});
  secondary_dropdown.pid = 9001u;
  secondary_dropdown.tid = 9101u;
  secondary_dropdown.style = kWgcStylePopup;

  auto secondary_xaml_flyout =
      MakeBaseCandidate(0x7003u, "Xaml_WindowedPopupClass", {450, 200, 200, 260});
  secondary_xaml_flyout.pid = 9001u;
  secondary_xaml_flyout.tid = 9102u;
  secondary_xaml_flyout.style = kWgcStylePopup;

  // Input top-to-bottom: flyout > dropdown > picker_dialog.
  const auto selected = SelectWindowFamilyPopups(
      main, {secondary_xaml_flyout, secondary_dropdown, picker_dialog});
  ok &= Expect(selected.size() == 3,
               "1-round transitive closure must capture secondary menus on "
               "cross-process file dialogs");
  if (selected.size() == 3) {
    ok &= Expect(selected[0].hwnd == picker_dialog.hwnd &&
                     selected[1].hwnd == secondary_dropdown.hwnd &&
                     selected[2].hwnd == secondary_xaml_flyout.hwnd,
                 "transitive closure must preserve strict bottom-to-top Z-order");
  }

  // Max tracked cap (kMaxTrackedPopups = 8): keep topmost 8, bottom-to-top.
  std::vector<WgcWindowCandidate> many;
  for (uint64_t i = 0; i < 12; ++i) {
    auto p = MakeBaseCandidate(0x7100u + i, "#32770", {150, 150, 200, 150});
    p.owner_hwnd = main.hwnd;
    many.push_back(p);
  }
  const auto capped = SelectWindowFamilyPopups(main, many);
  ok &= Expect(capped.size() == kMaxTrackedPopups,
               "must enforce kMaxTrackedPopups = 8 cap");
  if (capped.size() == kMaxTrackedPopups) {
    // Topmost 8 are indices 0..7; reversed bottom-to-top means 7..0.
    ok &= Expect(capped.front().hwnd == 0x7107u && capped.back().hwnd == 0x7100u,
                 "capped popups must retain topmost 8 in bottom-to-top order");
  }
  return ok;
}

bool TestDwmSourceCrop() {
  bool ok = true;
  const WgcPixelRect raw{93, 100, 814, 607};
  const WgcPixelRect ext{100, 100, 800, 600};

  // Texture matches raw_rect -> strip 7px left/right/bottom DWM borders.
  const WgcPixelRect raw_crop = ComputeDwmSourceCrop(814, 607, raw, ext);
  ok &= Expect(raw_crop == WgcPixelRect{7, 0, 800, 600},
               "raw-sized texture must crop invisible DWM borders precisely");

  // Texture already matches ext_rect -> keep full texture uncropped.
  const WgcPixelRect ext_crop = ComputeDwmSourceCrop(800, 600, raw, ext);
  ok &= Expect(ext_crop == WgcPixelRect{0, 0, 800, 600},
               "ext-sized texture must not be double-cropped");

  // No DWM border (XAML popup / borderless window).
  const WgcPixelRect xaml_rect{110, 130, 220, 340};
  const WgcPixelRect xaml_crop =
      ComputeDwmSourceCrop(220, 340, xaml_rect, xaml_rect);
  ok &= Expect(xaml_crop == WgcPixelRect{0, 0, 220, 340},
               "borderless popup must keep full texture");

  // 1px rounding tolerance on raw-sized surface.
  const WgcPixelRect tol_crop = ComputeDwmSourceCrop(815, 607, raw, ext);
  ok &= Expect(tol_crop == WgcPixelRect{7, 0, 801, 600},
               "1px tolerance on raw texture must still trim DWM border");
  return ok;
}

bool TestCompositeCanvasBounds() {
  bool ok = true;
  const WgcPixelRect vdesk{0, 0, 1920, 1080};

  // 1. Standard union with popup extending above and left of main window.
  {
    const WgcPixelRect main_ext{100, 100, 800, 600};
    const WgcPixelRect popup{50, 80, 200, 300};
    const WgcPixelRect canvas =
        ComputeCompositeCanvasBounds(main_ext, {popup}, vdesk);
    ok &= Expect(canvas == WgcPixelRect{50, 80, 850, 620},
                 "union canvas must enclose main + top-left overflowing popup");
  }

  // 2. Odd dimensions floor-aligned to even NV12 dimensions.
  {
    const WgcPixelRect main_ext{100, 100, 801, 601};
    const WgcPixelRect canvas =
        ComputeCompositeCanvasBounds(main_ext, {}, vdesk);
    ok &= Expect(canvas == WgcPixelRect{100, 100, 800, 600} &&
                     ((canvas.width | canvas.height) & 1) == 0,
                 "canvas dimensions must be even-aligned");
  }

  // 3. Clamped to virtual desktop bounds (including negative multi-monitor).
  {
    const WgcPixelRect multi_desk{-1920, 0, 3840, 1080};
    const WgcPixelRect main_ext{-1800, 100, 600, 500};
    const WgcPixelRect popup{-2000, -50, 300, 400};
    const WgcPixelRect canvas =
        ComputeCompositeCanvasBounds(main_ext, {popup}, multi_desk);
    ok &= Expect(canvas == WgcPixelRect{-1920, 0, 720, 600},
                 "canvas must clamp to multi-monitor virtual desktop origin");
  }

  // 4. 4096 cap anchored to preserve main window.
  {
    const WgcPixelRect huge_desk{0, 0, 7680, 4320};
    const WgcPixelRect main_ext{2000, 1000, 800, 600};
    const WgcPixelRect far_popup{0, 0, 6000, 4200};
    const WgcPixelRect canvas =
        ComputeCompositeCanvasBounds(main_ext, {far_popup}, huge_desk);
    ok &= Expect(canvas.valid() && canvas.width == 4096 &&
                     canvas.height == 4096 &&
                     canvas.left <= main_ext.left &&
                     canvas.right() >= main_ext.right() &&
                     canvas.top <= main_ext.top &&
                     canvas.bottom() >= main_ext.bottom(),
                 "canvas must cap at 4096x4096 while keeping main window inside");
  }
  return ok;
}

bool TestExitDebounceCooldownStateMachine() {
  bool ok = true;
  PopupCompositeDebounceState state(kPopupExitCooldownMs);
  const WgcPixelRect main_ext{100, 100, 800, 600};
  const WgcPixelRect menu1_canvas{100, 100, 920, 640};
  const WgcPixelRect menu2_canvas{100, 100, 960, 640};

  // Idle stays idle.
  auto s0 = state.Update(false, main_ext, {}, 1000);
  ok &= Expect(!s0.composite_active && !s0.transitioned_to_active &&
                   !s0.transitioned_to_idle,
               "idle state must remain inactive with no popups");

  // Menu 1 opens -> immediate active.
  auto s1 = state.Update(true, main_ext, menu1_canvas, 1050);
  ok &= Expect(s1.composite_active && s1.transitioned_to_active &&
                   !s1.in_cooldown && s1.canvas_rect == menu1_canvas,
               "popup appearance must enter composite mode immediately");

  // Menu 1 closes at t=1100 -> enters 150ms cooldown holding canvas rect.
  auto s2 = state.Update(false, main_ext, {}, 1100);
  ok &= Expect(s2.composite_active && s2.in_cooldown &&
                   !s2.transitioned_to_idle && s2.canvas_rect == menu1_canvas &&
                   s2.remaining_cooldown_ms == 150,
               "popup exit must enter 150ms cooldown holding prior canvas");

  // Menu 2 ("File -> Edit") opens at t=1180 (< 150ms) -> cancels cooldown.
  auto s3 = state.Update(true, main_ext, menu2_canvas, 1180);
  ok &= Expect(s3.composite_active && !s3.in_cooldown &&
                   !s3.transitioned_to_active && !s3.transitioned_to_idle &&
                   s3.canvas_rect == menu2_canvas,
               "switching menus within 150ms must cancel cooldown seamlessly");

  // Menu 2 closes at t=1200 -> still cooling at t=1349, exits at t=1350.
  auto s4 = state.Update(false, main_ext, {}, 1200);
  auto s5 = state.Update(false, main_ext, {}, 1349);
  ok &= Expect(s4.in_cooldown && s5.composite_active && s5.in_cooldown &&
                   s5.remaining_cooldown_ms == 1,
               "cooldown must stay active until full 150ms elapses");

  auto s6 = state.Update(false, main_ext, {}, 1350);
  ok &= Expect(!s6.composite_active && s6.transitioned_to_idle &&
                   !s6.in_cooldown,
               "cooldown must cleanly exit to idle at 150ms");

  // Moving/resizing main window during cooldown exits immediately.
  state.Update(true, main_ext, menu1_canvas, 2000);
  state.Update(false, main_ext, {}, 2020);
  const WgcPixelRect moved_main{140, 100, 800, 600};
  auto s7 = state.Update(false, moved_main, {}, 2040);
  ok &= Expect(!s7.composite_active && s7.transitioned_to_idle,
               "moving main window during cooldown must exit immediately");
  return ok;
}

bool TestAbiStructAndContracts() {
  bool ok = true;

  // Verify exact ABI layout and helper compatibility checks.
  ok &= Expect(offsetof(CrossDeskWgcWindowState, frame_left) >
                   offsetof(CrossDeskWgcWindowState, maximized),
               "frame_left must follow maximized");
  ok &= Expect(offsetof(CrossDeskWgcWindowState, frame_top) >
                   offsetof(CrossDeskWgcWindowState, frame_left),
               "frame_top must follow frame_left");
  ok &= Expect(offsetof(CrossDeskWgcWindowState, frame_bounds_width) >
                   offsetof(CrossDeskWgcWindowState, frame_top),
               "frame_bounds_width must follow frame_top");
  ok &= Expect(offsetof(CrossDeskWgcWindowState, frame_bounds_height) >
                   offsetof(CrossDeskWgcWindowState, frame_bounds_width),
               "frame_bounds_height must follow frame_bounds_width");
  ok &= Expect(offsetof(CrossDeskWgcWindowState, has_popup) >
                   offsetof(CrossDeskWgcWindowState, frame_bounds_height),
               "has_popup must follow frame_bounds_height");

  CrossDeskWgcWindowState legacy_base{};
  legacy_base.struct_size = static_cast<uint32_t>(
      offsetof(CrossDeskWgcWindowState, active) + sizeof(bool));
  ok &= Expect(!crossdesk::CrossDeskWgcWindowStateHasMaximized(legacy_base) &&
                   !crossdesk::CrossDeskWgcWindowStateHasFrameBounds(legacy_base),
               "legacy base struct_size must report neither maximized nor frame_bounds");

  CrossDeskWgcWindowState mid_maximized{};
  mid_maximized.struct_size = static_cast<uint32_t>(
      offsetof(CrossDeskWgcWindowState, maximized) + sizeof(bool));
  ok &= Expect(crossdesk::CrossDeskWgcWindowStateHasMaximized(mid_maximized) &&
                   !crossdesk::CrossDeskWgcWindowStateHasFrameBounds(mid_maximized),
               "mid struct_size must report maximized=true, frame_bounds=false");

  CrossDeskWgcWindowState full_state{};
  full_state.struct_size = static_cast<uint32_t>(sizeof(CrossDeskWgcWindowState));
  ok &= Expect(crossdesk::CrossDeskWgcWindowStateHasMaximized(full_state) &&
                   crossdesk::CrossDeskWgcWindowStateHasFrameBounds(full_state),
               "full struct_size must report both maximized and frame_bounds");

  // Source-level contract checks for dynamic library loading and MSVC /WX hygiene.
  const auto root = FindRepoRoot();
  if (!root.empty()) {
    const auto dir = root / "apps/desktop/src/platform/windows/screen_capturer";
    const std::string api = ReadTextFile(dir / "wgc_plugin_api.h");
    const std::string capturer = ReadTextFile(dir / "wgc_plugin_capturer.h");
    const std::string entry = ReadTextFile(dir / "wgc_plugin_entry.cpp");
    const std::string family = ReadTextFile(dir / "wgc_window_family.h");
    const std::string compositor = ReadTextFile(dir / "wgc_window_compositor.h");
    const std::string session_impl = ReadTextFile(dir / "wgc_session_impl.cpp");

    ok &= Expect(api.find("CrossDeskWgcFrameBounds(") != std::string::npos,
                 "wgc_plugin_api.h must export CrossDeskWgcFrameBounds");
    ok &= Expect(capturer.find("decltype(&CrossDeskWgcFrameBounds)") !=
                     std::string::npos,
                 "wgc_plugin_capturer.h must use decltype(&CrossDeskWgcFrameBounds)");
    ok &= Expect(capturer.find("GetCurrentFrameBounds(") != std::string::npos,
                 "wgc_plugin_capturer.h must expose GetCurrentFrameBounds");
    ok &= Expect(entry.find("CrossDeskWgcFrameBounds(") != std::string::npos,
                 "wgc_plugin_entry.cpp must implement CrossDeskWgcFrameBounds");
    ok &= Expect(family.find("LOAD_LIBRARY_SEARCH_SYSTEM32") != std::string::npos &&
                     family.find("dwmapi.dll") != std::string::npos,
                 "wgc_window_family.h must dynamically load dwmapi.dll from System32");
    ok &= Expect(compositor.find("LOAD_LIBRARY_SEARCH_SYSTEM32") != std::string::npos &&
                     compositor.find("gdi32.dll") != std::string::npos &&
                     compositor.find("PW_RENDERFULLCONTENT") != std::string::npos &&
                     compositor.find("D3D11_BLEND_INV_SRC_ALPHA") != std::string::npos &&
                     compositor.find("IsCursorCaptureEnabled(false)") != std::string::npos,
                 "wgc_window_compositor.h must dynamically load gdi32.dll, use "
                 "PrintWindow fallback, premultiplied blend, and disable popup cursor");
    ok &= Expect(session_impl.find("WgcWindowCompositor") != std::string::npos &&
                     session_impl.find("ConsumeMainFrameForCompositeLocked") !=
                         std::string::npos,
                 "wgc_session_impl.cpp must integrate WgcWindowCompositor");

    for (const auto& src : {api, capturer, entry, family, compositor}) {
      ok &= Expect(src.find("(std::max)<") == std::string::npos &&
                       src.find("(std::min)<") == std::string::npos,
                   "must not use MSVC-incompatible (std::max)<T>( syntax");
    }
  }
  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestHardFiltersAndPrivacyExclusions();
  ok &= TestFourRulesAndCrossWindowIsolation();
  ok &= TestTransitiveClosureAndMaxCap();
  ok &= TestDwmSourceCrop();
  ok &= TestCompositeCanvasBounds();
  ok &= TestExitDebounceCooldownStateMachine();
  ok &= TestAbiStructAndContracts();
  if (!ok) return 1;
  std::cout << "wgc_window_family_compositor_test: ALL PASSED\n";
  return 0;
}
