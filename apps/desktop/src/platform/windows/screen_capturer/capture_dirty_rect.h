/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef CROSSDESK_CAPTURE_DIRTY_RECT_H_
#define CROSSDESK_CAPTURE_DIRTY_RECT_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace crossdesk {

// Pixel-space dirty rectangle in captured frame coordinates: [left, right) x [top, bottom).
struct CaptureDirtyRect {
  int32_t left = 0;
  int32_t top = 0;
  int32_t right = 0;
  int32_t bottom = 0;

  constexpr int32_t width() const noexcept {
    return right > left ? (right - left) : 0;
  }
  constexpr int32_t height() const noexcept {
    return bottom > top ? (bottom - top) : 0;
  }
  constexpr bool empty() const noexcept { return width() <= 0 || height() <= 0; }
  constexpr int64_t area() const noexcept {
    return empty() ? 0 : static_cast<int64_t>(width()) * height();
  }
  constexpr bool operator==(const CaptureDirtyRect& other) const noexcept {
    return left == other.left && top == other.top && right == other.right &&
           bottom == other.bottom;
  }
  constexpr bool operator!=(const CaptureDirtyRect& other) const noexcept {
    return !(*this == other);
  }
};

// Transforms a dirty rectangle from pre-rotation desktop surface coordinates
// into post-rotation upright frame coordinates (clockwise 0/90/180/270 deg).
inline CaptureDirtyRect RotateDirtyRect(const CaptureDirtyRect& rect,
                                        int32_t src_width, int32_t src_height,
                                        int rotation_degrees) noexcept {
  if (rect.empty() || src_width <= 0 || src_height <= 0) return {};
  const int32_t l = (std::clamp)(rect.left, 0, src_width);
  const int32_t t = (std::clamp)(rect.top, 0, src_height);
  const int32_t r = (std::clamp)(rect.right, 0, src_width);
  const int32_t b = (std::clamp)(rect.bottom, 0, src_height);
  if (r <= l || b <= t) return {};

  switch (rotation_degrees) {
    case 90:
      // 90 deg CW: (x, y) -> (src_height - y, x)
      return {src_height - b, l, src_height - t, r};
    case 180:
      // 180 deg: (x, y) -> (src_width - x, src_height - y)
      return {src_width - r, src_height - b, src_width - l, src_height - t};
    case 270:
      // 270 deg CW (90 CCW): (x, y) -> (y, src_width - x)
      return {t, src_width - r, b, src_width - l};
    default:
      return {l, t, r, b};
  }
}

namespace dirty_rect_detail {

inline bool RectsTouchOrOverlap(const CaptureDirtyRect& a,
                                const CaptureDirtyRect& b,
                                int32_t gap) noexcept {
  return a.left <= b.right + gap && b.left <= a.right + gap &&
         a.top <= b.bottom + gap && b.top <= a.bottom + gap;
}

inline CaptureDirtyRect UnionRect(const CaptureDirtyRect& a,
                                  const CaptureDirtyRect& b) noexcept {
  return {(std::min)(a.left, b.left), (std::min)(a.top, b.top),
          (std::max)(a.right, b.right), (std::max)(a.bottom, b.bottom)};
}

}  // namespace dirty_rect_detail

// Clips raw dirty rects to [0, frame_width) x [0, frame_height), expands
// outward to |align_px| boundaries (default 2px so 4:2:0 chroma blocks are
// never split), merges overlapping/nearby rectangles, bounds count to
// |max_rects| with minimum area bloat, and collapses to a single full-frame
// rect when dirty coverage reaches >= 85%.
inline void NormalizeAndMergeDirtyRects(
    const std::vector<CaptureDirtyRect>& raw, int32_t frame_width,
    int32_t frame_height, std::vector<CaptureDirtyRect>& out,
    size_t max_rects = 16, int32_t align_px = 2, int32_t merge_gap_px = 16) {
  out.clear();
  if (frame_width <= 0 || frame_height <= 0 || raw.empty()) return;

  const int32_t step = align_px > 1 ? align_px : 1;
  const int32_t gap = merge_gap_px >= 0 ? merge_gap_px : 0;
  const size_t limit = max_rects > 0 ? max_rects : 1;

  std::vector<CaptureDirtyRect> clipped;
  clipped.reserve(raw.size());
  for (const auto& r : raw) {
    if (r.empty()) continue;
    int32_t l = (std::clamp)(r.left, 0, frame_width);
    int32_t t = (std::clamp)(r.top, 0, frame_height);
    int32_t ri = (std::clamp)(r.right, 0, frame_width);
    int32_t b = (std::clamp)(r.bottom, 0, frame_height);
    if (ri <= l || b <= t) continue;

    if (step > 1) {
      l = (l / step) * step;
      t = (t / step) * step;
      ri = ((ri + step - 1) / step) * step;
      b = ((b + step - 1) / step) * step;
      if (ri > frame_width) ri = frame_width;
      if (b > frame_height) b = frame_height;
    }
    if (ri > l && b > t) {
      clipped.push_back({l, t, ri, b});
    }
  }
  if (clipped.empty()) return;

  // Iteratively merge touching/overlapping/nearby rectangles until fixed point.
  bool merged_any = true;
  while (merged_any && clipped.size() > 1) {
    merged_any = false;
    for (size_t i = 0; i < clipped.size(); ++i) {
      for (size_t j = i + 1; j < clipped.size();) {
        if (dirty_rect_detail::RectsTouchOrOverlap(clipped[i], clipped[j],
                                                   gap)) {
          clipped[i] = dirty_rect_detail::UnionRect(clipped[i], clipped[j]);
          clipped.erase(clipped.begin() + static_cast<std::ptrdiff_t>(j));
          merged_any = true;
        } else {
          ++j;
        }
      }
    }
  }

  // If still above |limit|, greedily merge the pair minimizing area bloat.
  while (clipped.size() > limit) {
    size_t best_i = 0;
    size_t best_j = 1;
    int64_t best_waste = (std::numeric_limits<int64_t>::max)();
    for (size_t i = 0; i < clipped.size(); ++i) {
      for (size_t j = i + 1; j < clipped.size(); ++j) {
        const auto u = dirty_rect_detail::UnionRect(clipped[i], clipped[j]);
        const int64_t waste = u.area() - (clipped[i].area() + clipped[j].area());
        if (waste < best_waste) {
          best_waste = waste;
          best_i = i;
          best_j = j;
        }
      }
    }
    clipped[best_i] =
        dirty_rect_detail::UnionRect(clipped[best_i], clipped[best_j]);
    clipped.erase(clipped.begin() + static_cast<std::ptrdiff_t>(best_j));
  }

  // Collapse to full-frame rect when total dirty coverage >= 85% of frame.
  const int64_t frame_area =
      static_cast<int64_t>(frame_width) * static_cast<int64_t>(frame_height);
  int64_t dirty_area = 0;
  for (const auto& r : clipped) {
    dirty_area += r.area();
  }
  if (frame_area > 0 && dirty_area * 100 >= frame_area * 85) {
    out.push_back({0, 0, frame_width, frame_height});
    return;
  }

  std::sort(clipped.begin(), clipped.end(),
            [](const CaptureDirtyRect& a, const CaptureDirtyRect& b) {
              if (a.top != b.top) return a.top < b.top;
              return a.left < b.left;
            });
  out = std::move(clipped);
}

// Accumulates dirty rectangles across rate-dropped capture frames so that when
// a frame is submitted for encoding (e.g., 144Hz display capped to 60fps), the
// encoder receives the normalized union of all regions changed since the prior
// encoded frame. Not internally locked; callers serialize under their delivery
// mutex.
class DirtyRectAccumulator {
 public:
  static constexpr size_t kMaxPendingRawRects = 64;
  static constexpr size_t kMaxOutputRects = 32;
  static constexpr int64_t kBypassCoveragePercent = 75;

  void Reset() {
    pending_.clear();
    width_ = 0;
    height_ = 0;
    stream_id_.clear();
    unknown_change_ = false;
  }

  void RecordDroppedFrame(const std::vector<CaptureDirtyRect>& frame_rects,
                          bool has_dirty_rects, int32_t width, int32_t height,
                          const std::string& stream_id) {
    if (!has_dirty_rects || frame_rects.empty() || width <= 0 || height <= 0 ||
        stream_id.empty()) {
      unknown_change_ = true;
      pending_.clear();
      return;
    }
    if (pending_.empty() && !unknown_change_) {
      width_ = width;
      height_ = height;
      stream_id_ = stream_id;
    } else if (width_ != width || height_ != height ||
               stream_id_ != stream_id) {
      unknown_change_ = true;
      pending_.clear();
      width_ = width;
      height_ = height;
      stream_id_ = stream_id;
      return;
    }
    if (unknown_change_) return;
    if (pending_.size() + frame_rects.size() > kMaxPendingRawRects) {
      std::vector<CaptureDirtyRect> combined;
      combined.reserve(pending_.size() + frame_rects.size());
      combined.insert(combined.end(), pending_.begin(), pending_.end());
      combined.insert(combined.end(), frame_rects.begin(), frame_rects.end());
      NormalizeAndMergeDirtyRects(combined, width, height, pending_,
                                  kMaxOutputRects);
      if (pending_.empty() || pending_.size() > kMaxOutputRects) {
        unknown_change_ = true;
        pending_.clear();
      }
      return;
    }
    pending_.insert(pending_.end(), frame_rects.begin(), frame_rects.end());
  }

  // Produces a bounded, normalized dirty-rect set for the frame being sent, or
  // clears `out` and returns false when ROI hints should be bypassed (keyframe,
  // unknown intermediate frame, empty dirty set, or >= 75% screen coverage).
  bool ConsumeForSend(const std::vector<CaptureDirtyRect>& frame_rects,
                      bool has_dirty_rects, bool force_bypass, int32_t width,
                      int32_t height, const std::string& stream_id,
                      std::vector<CaptureDirtyRect>& out) {
    out.clear();
    const bool geometry_matches =
        !pending_.empty() && width_ == width && height_ == height &&
        stream_id_ == stream_id;
    const bool had_unknown = unknown_change_;
    std::vector<CaptureDirtyRect> combined;
    if (geometry_matches && !had_unknown && !force_bypass) {
      combined.swap(pending_);
    } else {
      pending_.clear();
    }
    unknown_change_ = false;
    width_ = width;
    height_ = height;
    stream_id_ = stream_id;

    if (force_bypass || had_unknown || !has_dirty_rects ||
        frame_rects.empty() || width <= 0 || height <= 0 || stream_id.empty()) {
      return false;
    }
    if (combined.empty()) {
      NormalizeAndMergeDirtyRects(frame_rects, width, height, out,
                                  kMaxOutputRects);
    } else {
      combined.insert(combined.end(), frame_rects.begin(), frame_rects.end());
      NormalizeAndMergeDirtyRects(combined, width, height, out,
                                  kMaxOutputRects);
    }
    if (out.empty() || out.size() > kMaxOutputRects) {
      out.clear();
      return false;
    }
    const int64_t frame_area =
        static_cast<int64_t>(width) * static_cast<int64_t>(height);
    int64_t dirty_area = 0;
    for (const auto& r : out) {
      dirty_area += r.area();
    }
    if (frame_area <= 0 ||
        dirty_area * 100 >= frame_area * kBypassCoveragePercent) {
      out.clear();
      return false;
    }
    return true;
  }

 private:
  std::vector<CaptureDirtyRect> pending_;
  int32_t width_ = 0;
  int32_t height_ = 0;
  std::string stream_id_;
  bool unknown_change_ = false;
};

}  // namespace crossdesk

#endif  // CROSSDESK_CAPTURE_DIRTY_RECT_H_
