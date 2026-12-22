#include <cstdint>
#include <iostream>
#include <limits>

#include "relative_mouse_injection.h"

namespace {

using crossdesk::ComputeLinearRelativeCursorTarget;
using crossdesk::ShouldUseRawRelativeMouseMove;
using crossdesk::relative_mouse::Point;
using crossdesk::relative_mouse::Rect;

bool Expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    return false;
  }
  return true;
}

bool TestRawVsLinearRouting() {
  bool ok = true;
  const Rect full_hd{0, 0, 1920, 1080};
  const Rect empty_rect{0, 0, 0, 0};

  // Hidden cursor (3D FPS/TPS/camera-locked game) always uses raw relative move.
  ok &= Expect(ShouldUseRawRelativeMouseMove(false, false, empty_rect),
               "hidden cursor without clip must use raw relative move");
  ok &= Expect(ShouldUseRawRelativeMouseMove(false, true, full_hd),
               "hidden cursor with fullscreen clip must use raw relative move");
  ok &= Expect(ShouldUseRawRelativeMouseMove(false, true, Rect{960, 540, 961, 541}),
               "hidden cursor with 1x1 clip must use raw relative move");

  // Visible cursor confined to <= 1px width or height uses raw relative move.
  ok &= Expect(ShouldUseRawRelativeMouseMove(true, true, Rect{960, 540, 961, 541}),
               "1x1 clip must use raw relative move");
  ok &= Expect(ShouldUseRawRelativeMouseMove(true, true, Rect{960, 540, 960, 540}),
               "0x0 clip must use raw relative move");
  ok &= Expect(ShouldUseRawRelativeMouseMove(true, true, Rect{100, 0, 101, 1080}),
               "1px-wide clip must use raw relative move");
  ok &= Expect(ShouldUseRawRelativeMouseMove(true, true, Rect{0, 100, 1920, 101}),
               "1px-tall clip must use raw relative move");
  ok &= Expect(ShouldUseRawRelativeMouseMove(true, true, Rect{-500, -300, -499, -299}),
               "negative-coordinate 1x1 clip must use raw relative move");
  ok &= Expect(ShouldUseRawRelativeMouseMove(true, true, Rect{500, 500, 400, 400}),
               "inverted clip rect must use raw relative move");

  // Visible cursor with no clip or >= 2x2 clip uses linear 1:1 positioning.
  ok &= Expect(!ShouldUseRawRelativeMouseMove(true, false, empty_rect),
               "visible cursor without clip must use linear relative positioning");
  ok &= Expect(!ShouldUseRawRelativeMouseMove(true, false, Rect{10, 10, 11, 11}),
               "ignored clip (has_clip=false) must not force raw mode");
  ok &= Expect(!ShouldUseRawRelativeMouseMove(true, true, full_hd),
               "visible cursor with desktop clip must use linear positioning");
  ok &= Expect(!ShouldUseRawRelativeMouseMove(true, true, Rect{10, 20, 12, 22}),
               "visible cursor with 2x2 clip must use linear positioning");
  ok &= Expect(!ShouldUseRawRelativeMouseMove(true, true, Rect{-1920, -1080, 1920, 1080}),
               "visible cursor with multi-monitor negative clip must use linear positioning");

  // Extreme int64_t clip bounds must not trigger signed overflow UB.
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  ok &= Expect(!ShouldUseRawRelativeMouseMove(true, true, Rect{kMin, kMin, kMax, kMax}),
               "full int64_t span clip must not overflow and must use linear mode");
  ok &= Expect(ShouldUseRawRelativeMouseMove(true, true, Rect{kMin, 0, kMin + 1, 100}),
               "kMin..kMin+1 width=1 clip must use raw mode without overflow");
  ok &= Expect(ShouldUseRawRelativeMouseMove(true, true, Rect{0, kMax - 1, 100, kMax}),
               "kMax-1..kMax height=1 clip must use raw mode without overflow");

  return ok;
}

bool TestLinearCursorTargetAndClamping() {
  bool ok = true;
  const Rect single_hd{0, 0, 1920, 1080};

  // Exact 1:1 linear translation.
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{500, 300}, 17, -23,
                                                 single_hd, nullptr) ==
                   Point{517, 277},
               "1:1 linear translation must add dx/dy directly");
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{500, 300}, 0, 0,
                                                 single_hd, nullptr) ==
                   Point{500, 300},
               "zero delta must preserve cursor position");

  // Single-monitor edge clamping to [0, 1919] x [0, 1079].
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{1910, 1075}, 50, 50,
                                                 single_hd, nullptr) ==
                   Point{1919, 1079},
               "target must clamp to virtual desktop right-1/bottom-1");
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{5, 10}, -50, -50,
                                                 single_hd, nullptr) ==
                   Point{0, 0},
               "target must clamp to virtual desktop left/top");

  // Multi-monitor virtual desktop with negative left and top coordinates.
  const Rect multi_desktop{-1920, -1080, 3840, 2160};
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{5, 10}, -20, -30,
                                                 multi_desktop, nullptr) ==
                   Point{-15, -20},
               "crossing origin into negative multi-monitor coordinates must work");
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{-1900, -1070}, -100, -100,
                                                 multi_desktop, nullptr) ==
                   Point{-1920, -1080},
               "negative virtual desktop left/top clamp must work");
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{3830, 2150}, 100, 100,
                                                 multi_desktop, nullptr) ==
                   Point{3839, 2159},
               "multi-monitor virtual desktop right-1/bottom-1 clamp must work");

  // MOBA / 2D fullscreen ClipCursor boundary inside multi-monitor virtual desktop.
  const Rect moba_clip{0, 0, 1920, 1080};
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{10, 500}, -100, 0,
                                                 multi_desktop, &moba_clip) ==
                   Point{0, 500},
               "MOBA clip must stop cursor at clip.left");
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{1900, 1070}, 100, 100,
                                                 multi_desktop, &moba_clip) ==
                   Point{1919, 1079},
               "MOBA clip must stop cursor at clip.right-1 and clip.bottom-1");

  // Negative-coordinate monitor ClipCursor boundary.
  const Rect left_monitor_clip{-1920, 0, 0, 1080};
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{-10, 100}, 50, -200,
                                                 multi_desktop, &left_monitor_clip) ==
                   Point{-1, 0},
               "negative-coordinate ClipCursor must clamp to [-1920,-1] x [0,1079]");

  // Clip rect extending beyond virtual desktop is still bounded by virtual desktop.
  const Rect oversized_clip{-5000, -5000, 5000, 5000};
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{0, 0}, -4000, 4000,
                                                 multi_desktop, &oversized_clip) ==
                   Point{-1920, 2159},
               "virtual desktop clamp must still bound oversized clip rects");

  // Empty/invalid clip rect must be ignored safely.
  const Rect invalid_clip{500, 500, 500, 600};
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{100, 100}, 25, -25,
                                                 single_hd, &invalid_clip) ==
                   Point{125, 75},
               "empty clip rect must be ignored");

  // Large delta overflow protection (no signed overflow UB under UBSan).
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{1000, 500}, kMax, kMax,
                                                 multi_desktop, &moba_clip) ==
                   Point{1919, 1079},
               "huge positive delta must saturate and clamp without overflow");
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{-1000, -500}, kMin, kMin,
                                                 multi_desktop, nullptr) ==
                   Point{-1920, -1080},
               "huge negative delta must saturate and clamp without overflow");
  ok &= Expect(ComputeLinearRelativeCursorTarget(Point{kMax - 5, kMin + 5}, 100, -100,
                                                 multi_desktop, nullptr) ==
                   Point{3839, -1080},
               "extreme current_pos + delta must saturate safely");

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestRawVsLinearRouting();
  ok &= TestLinearCursorTargetAndClamping();
  if (!ok) {
    return 1;
  }
  std::cout << "relative_mouse_injection_test: PASS\n";
  return 0;
}
