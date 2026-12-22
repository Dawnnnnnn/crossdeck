#ifndef CROSSDESK_WINDOWS_RELATIVE_MOUSE_INJECTION_H_
#define CROSSDESK_WINDOWS_RELATIVE_MOUSE_INJECTION_H_

#include <algorithm>
#include <cstdint>
#include <limits>

#ifdef _WIN32
#include <Windows.h>
#endif

namespace crossdesk {
namespace relative_mouse {

struct Point {
  int64_t x = 0;
  int64_t y = 0;

  constexpr bool operator==(const Point& other) const noexcept {
    return x == other.x && y == other.y;
  }
  constexpr bool operator!=(const Point& other) const noexcept {
    return !(*this == other);
  }
};

struct Rect {
  int64_t left = 0;
  int64_t top = 0;
  int64_t right = 0;
  int64_t bottom = 0;
};

namespace detail {

inline constexpr bool SpanAtMostOne(int64_t lo, int64_t hi) noexcept {
  return hi <= lo ||
         (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo)) <= 1u;
}

inline constexpr int64_t SaturatingAdd(int64_t a, int64_t b) noexcept {
  if (b > 0 && a > (std::numeric_limits<int64_t>::max)() - b) {
    return (std::numeric_limits<int64_t>::max)();
  }
  if (b < 0 && a < (std::numeric_limits<int64_t>::min)() - b) {
    return (std::numeric_limits<int64_t>::min)();
  }
  return a + b;
}

inline constexpr bool IsNonEmptyRect(const Rect& rect) noexcept {
  return rect.right > rect.left && rect.bottom > rect.top;
}

}  // namespace detail

// Hidden cursors and 1px cursor locks belong to camera/raw-input consumers
// that read WM_INPUT directly without pointer ballistics. Visible desktop and
// 2D/MOBA pointers use linear 1:1 absolute positioning to bypass Windows EPP.
inline constexpr bool ShouldUseRawRelativeMouseMove(
    bool cursor_showing, bool has_clip, Rect clip_rect) noexcept {
  if (!cursor_showing) {
    return true;
  }
  if (has_clip && (detail::SpanAtMostOne(clip_rect.left, clip_rect.right) ||
                   detail::SpanAtMostOne(clip_rect.top, clip_rect.bottom))) {
    return true;
  }
  return false;
}

inline constexpr Point ComputeLinearRelativeCursorTarget(
    Point current_pos, int64_t dx, int64_t dy, Rect virtual_desktop,
    const Rect* clip_rect) noexcept {
  int64_t target_x = detail::SaturatingAdd(current_pos.x, dx);
  int64_t target_y = detail::SaturatingAdd(current_pos.y, dy);

  if (clip_rect != nullptr && detail::IsNonEmptyRect(*clip_rect)) {
    target_x = std::clamp(target_x, clip_rect->left, clip_rect->right - 1);
    target_y = std::clamp(target_y, clip_rect->top, clip_rect->bottom - 1);
  }

  if (virtual_desktop.right > virtual_desktop.left) {
    target_x =
        std::clamp(target_x, virtual_desktop.left, virtual_desktop.right - 1);
  }
  if (virtual_desktop.bottom > virtual_desktop.top) {
    target_y =
        std::clamp(target_y, virtual_desktop.top, virtual_desktop.bottom - 1);
  }

  return Point{target_x, target_y};
}

}  // namespace relative_mouse

using relative_mouse::ComputeLinearRelativeCursorTarget;
using relative_mouse::ShouldUseRawRelativeMouseMove;

#ifdef _WIN32
inline bool TryResolveLinearRelativeMouseTarget(int64_t dx, int64_t dy,
                                                POINT& target_out) {
  CURSORINFO ci{};
  ci.cbSize = sizeof(CURSORINFO);
  if (!GetCursorInfo(&ci)) {
    return false;
  }
  const bool cursor_showing = (ci.flags & CURSOR_SHOWING) != 0;

  RECT clip_win{};
  const bool has_clip = GetClipCursor(&clip_win) != FALSE;
  const relative_mouse::Rect clip_rect{
      static_cast<int64_t>(clip_win.left),
      static_cast<int64_t>(clip_win.top),
      static_cast<int64_t>(clip_win.right),
      static_cast<int64_t>(clip_win.bottom),
  };
  if (ShouldUseRawRelativeMouseMove(cursor_showing, has_clip, clip_rect)) {
    return false;
  }

  POINT cur{};
  if (!GetPhysicalCursorPos(&cur)) {
    return false;
  }

  const int virtual_left = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int virtual_top = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int virtual_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const int virtual_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (virtual_width <= 0 || virtual_height <= 0) {
    return false;
  }

  const relative_mouse::Rect virtual_desktop{
      static_cast<int64_t>(virtual_left),
      static_cast<int64_t>(virtual_top),
      static_cast<int64_t>(virtual_left) + static_cast<int64_t>(virtual_width),
      static_cast<int64_t>(virtual_top) + static_cast<int64_t>(virtual_height),
  };
  const relative_mouse::Point target = ComputeLinearRelativeCursorTarget(
      relative_mouse::Point{static_cast<int64_t>(cur.x),
                            static_cast<int64_t>(cur.y)},
      dx, dy, virtual_desktop, has_clip ? &clip_rect : nullptr);
  target_out.x = static_cast<LONG>(std::clamp<int64_t>(
      target.x, (std::numeric_limits<LONG>::min)(),
      (std::numeric_limits<LONG>::max)()));
  target_out.y = static_cast<LONG>(std::clamp<int64_t>(
      target.y, (std::numeric_limits<LONG>::min)(),
      (std::numeric_limits<LONG>::max)()));
  return true;
}
#endif

}  // namespace crossdesk

#endif  // CROSSDESK_WINDOWS_RELATIVE_MOUSE_INJECTION_H_
