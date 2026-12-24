/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_GEOMETRY_H_
#define _VIDEO_GEOMETRY_H_

#include <algorithm>
#include <cmath>
#include <optional>

namespace crossdesk {

enum class RenderSharpnessMode : int {
  Off = 0,
  Standard = 1,
  TextEnhance = 2,
};

enum class RenderScaleMode : int {
  Fit = 0,
  Integer = 1,
  Original = 2,
};

inline constexpr RenderSharpnessMode NormalizeRenderSharpnessMode(int mode) noexcept {
  switch (mode) {
    case 0: return RenderSharpnessMode::Off;
    case 2: return RenderSharpnessMode::TextEnhance;
    default: return RenderSharpnessMode::Standard;
  }
}

inline constexpr RenderScaleMode NormalizeRenderScaleMode(int mode) noexcept {
  switch (mode) {
    case 1: return RenderScaleMode::Integer;
    case 2: return RenderScaleMode::Original;
    default: return RenderScaleMode::Fit;
  }
}

struct PhysicalVideoViewport {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  bool full_cover = false;
  bool point_sample = false;
  double enlargement = 1.0;

  bool operator==(const PhysicalVideoViewport& other) const noexcept {
    return x == other.x && y == other.y && width == other.width &&
           height == other.height && full_cover == other.full_cover &&
           point_sample == other.point_sample;
  }
  bool operator!=(const PhysicalVideoViewport& other) const noexcept {
    return !(*this == other);
  }
};

// Computes the physical-pixel video viewport inside a target surface for the
// selected scaling mode (Fit / Integer / Original). When the target surface is
// smaller than the source resolution, Integer and Original gracefully fall back
// to aspect-preserving Fit downscaling.
inline PhysicalVideoViewport ComputePhysicalVideoViewport(
    int source_width, int source_height, int target_width, int target_height,
    RenderScaleMode scale_mode = RenderScaleMode::Fit) noexcept {
  PhysicalVideoViewport out{};
  if (source_width <= 0 || source_height <= 0 ||
      target_width <= 0 || target_height <= 0) {
    return out;
  }

  const double src_w = static_cast<double>(source_width);
  const double src_h = static_cast<double>(source_height);
  const double dst_w = static_cast<double>(target_width);
  const double dst_h = static_cast<double>(target_height);

  int vp_w = 0;
  int vp_h = 0;
  bool forced_point_sample = false;

  const bool fits_unscaled = (target_width >= source_width &&
                              target_height >= source_height);
  if (scale_mode == RenderScaleMode::Original && fits_unscaled) {
    vp_w = source_width;
    vp_h = source_height;
    forced_point_sample = true;
  } else if (scale_mode == RenderScaleMode::Integer && fits_unscaled) {
    const int k_w = target_width / source_width;
    const int k_h = target_height / source_height;
    const int factor = (std::max)(1, (std::min)(k_w, k_h));
    vp_w = (std::min)(target_width, source_width * factor);
    vp_h = (std::min)(target_height, source_height * factor);
    forced_point_sample = true;
  } else {
    const double scale = (std::min)(dst_w / src_w, dst_h / src_h);
    vp_w = std::clamp(static_cast<int>(std::lround(src_w * scale)), 1, target_width);
    vp_h = std::clamp(static_cast<int>(std::lround(src_h * scale)), 1, target_height);
  }

  const int vp_x = (target_width - vp_w) / 2;
  const int vp_y = (target_height - vp_h) / 2;

  out.x = vp_x;
  out.y = vp_y;
  out.width = vp_w;
  out.height = vp_h;
  out.full_cover = (vp_x <= 0 && vp_y <= 0 &&
                    vp_w >= target_width && vp_h >= target_height);
  out.enlargement = (std::min)(static_cast<double>(vp_w) / src_w,
                               static_cast<double>(vp_h) / src_h);

  const double int_scale = std::round(out.enlargement);
  const bool exact_integer =
      int_scale >= 1.0 &&
      std::abs(static_cast<double>(vp_w) - int_scale * src_w) < 0.5 &&
      std::abs(static_cast<double>(vp_h) - int_scale * src_h) < 0.5;
  out.point_sample = forced_point_sample || exact_integer;
  return out;
}

// Computes the desktop fractional-upscale text sharpening strength fed to the
// GPU shader. Smoothly fades in between 1.0x and 1.25x to avoid resize jumps.
inline float ComputeSharpnessStrength(RenderSharpnessMode mode,
                                      double enlargement) noexcept {
  if (mode == RenderSharpnessMode::Off || enlargement <= 1.001) {
    return 0.0f;
  }
  const double blend = std::clamp((enlargement - 1.0) * 4.0, 0.0, 1.0);
  const double gain = (mode == RenderSharpnessMode::TextEnhance) ? 0.95 : 0.55;
  return static_cast<float>(gain * blend);
}

// Reference CPU implementation of the desktop text-friendly bounded sharpening
// kernel used by the GPU fragment shader. Operates on an independent 1-texel
// 8-neighborhood plus the nearest source texel so contrast edges remain fully
// active on pure #FFFFFF white and #000000 black backgrounds while clamping
// overshoot to <= 0.025 (zero dark/light ringing halos).
inline float ComputeDesktopBoundedSharpen(
    float y_base, float y_nearest,
    float y_n, float y_s, float y_w, float y_e,
    float y_nw, float y_ne, float y_sw, float y_se,
    float strength) noexcept {
  if (!(strength > 0.0f)) {
    return y_base;
  }
  const float min_cross =
      (std::min)(y_base, (std::min)((std::min)(y_n, y_s), (std::min)(y_w, y_e)));
  const float max_cross =
      (std::max)(y_base, (std::max)((std::max)(y_n, y_s), (std::max)(y_w, y_e)));
  const float min_diag =
      (std::min)((std::min)(y_nw, y_ne), (std::min)(y_sw, y_se));
  const float max_diag =
      (std::max)((std::max)(y_nw, y_ne), (std::max)(y_sw, y_se));
  const float min_n = (std::min)((std::min)(min_cross, min_diag), y_nearest);
  const float max_n = (std::max)((std::max)(max_cross, max_diag), y_nearest);

  const float contrast = max_n - min_n;
  const float t = std::clamp((contrast - 0.02f) / (0.14f - 0.02f), 0.0f, 1.0f);
  const float edge_gate = t * t * (3.0f - 2.0f * t);

  const float ring_avg =
      (2.0f * (y_n + y_s + y_w + y_e) + (y_nw + y_ne + y_sw + y_se)) *
      (1.0f / 12.0f);
  const float hp = y_base - ring_avg;

  const float candidate = y_base + hp * (strength * edge_gate);
  const float clamped_strength = std::clamp(strength, 0.0f, 1.0f);
  const float max_overshoot =
      (std::min)(0.025f, 0.025f * contrast * clamped_strength);
  const float lo = (std::max)(0.0f, min_n - max_overshoot);
  const float hi = (std::min)(1.0f, max_n + max_overshoot);
  return std::clamp(candidate, lo, hi);
}

struct VideoPoint {
  float x;
  float y;
};

enum class VideoEdge { Left, Top, Right, Bottom };

// Bounds and positions use logical pixels. The right and bottom edges are exclusive.
struct VideoBounds {
  float left, top, right, bottom;

  bool Contains(VideoPoint point) const {
    return point.x >= left && point.x < right && point.y >= top && point.y < bottom;
  }
  VideoPoint LastPoint() const {
    return {std::nextafter(right, left), std::nextafter(bottom, top)};
  }
  VideoPoint Clamp(VideoPoint point) const {
    const auto last = LastPoint();
    return {std::clamp(point.x, left, last.x), std::clamp(point.y, top, last.y)};
  }
  std::optional<VideoPoint> Normalize(VideoPoint point, float scale_factor = 1.f) const {
    if (!Contains(point)) return std::nullopt;
    const float pixel = 1.f / scale_factor;
    const auto axis = [pixel](float value, float first, float end) {
      // When the video is scaled down, one local pixel can cover several host
      // pixels. Let the first and last physical pixels reach the host edges.
      if (end - first >= 2 * pixel) {
        if (static_cast<double>(value) - first < pixel) return 0.f;
        // Fractional DPI can round the pointer and the frame edge independently.
        if (value >= std::nextafter(end - pixel, first)) return 1.f;
      }
      return (value - first) / (end - first);
    };
    return VideoPoint{axis(point.x, left, right), axis(point.y, top, bottom)};
  }
  VideoPoint OffsetFromEdge(VideoPoint point, VideoEdge edge, float outward_offset) const {
    switch (edge) {
      case VideoEdge::Left: point.x = left - outward_offset; break;
      case VideoEdge::Top: point.y = top - outward_offset; break;
      case VideoEdge::Right: point.x = right + outward_offset; break;
      case VideoEdge::Bottom: point.y = bottom + outward_offset; break;
    }
    return point;
  }
  bool HasReenteredFrom(VideoPoint point, VideoEdge edge, float inset) const {
    if (!Contains(point)) return false;
    switch (edge) {
      case VideoEdge::Left: return point.x >= left + inset;
      case VideoEdge::Top: return point.y >= top + inset;
      case VideoEdge::Right: return point.x <= right - inset;
      case VideoEdge::Bottom: return point.y <= bottom - inset;
    }
    return false;
  }
  bool operator==(const VideoBounds& other) const {
    return left == other.left && top == other.top && right == other.right && bottom == other.bottom;
  }
  bool operator!=(const VideoBounds& other) const { return !(*this == other); }
};

inline std::optional<VideoBounds> ContainedVideoBounds(
    float area_width, float area_height, int video_width, int video_height,
    RenderScaleMode scale_mode = RenderScaleMode::Fit,
    float scale_factor = 1.0f) {
  if (!std::isfinite(area_width) || !std::isfinite(area_height) ||
      area_width <= 0 || area_height <= 0 || video_width <= 0 || video_height <= 0) {
    return std::nullopt;
  }

  if (scale_mode != RenderScaleMode::Fit) {
    const float safe_scale =
        (std::isfinite(scale_factor) && scale_factor > 0.0f) ? scale_factor : 1.0f;
    const int raster_w =
        (std::max)(1, static_cast<int>(std::lround(static_cast<double>(area_width) * safe_scale)));
    const int raster_h =
        (std::max)(1, static_cast<int>(std::lround(static_cast<double>(area_height) * safe_scale)));
    if (raster_w >= video_width && raster_h >= video_height) {
      const PhysicalVideoViewport vp = ComputePhysicalVideoViewport(
          video_width, video_height, raster_w, raster_h, scale_mode);
      if (vp.width > 0 && vp.height > 0) {
        const float left = static_cast<float>(vp.x) / safe_scale;
        const float top = static_cast<float>(vp.y) / safe_scale;
        const float width = static_cast<float>(vp.width) / safe_scale;
        const float height = static_cast<float>(vp.height) / safe_scale;
        return VideoBounds{left, top, left + width, top + height};
      }
    }
  }

  const double scale =
      std::min(static_cast<double>(area_width) / video_width,
               static_cast<double>(area_height) / video_height);
  const float width = static_cast<float>(video_width * scale);
  const float height = static_cast<float>(video_height * scale);
  const float left = (area_width - width) * 0.5f;
  const float top = (area_height - height) * 0.5f;
  return VideoBounds{left, top, left + width, top + height};
}

inline std::optional<VideoPoint> MapVideoPoint(
    float x, float y, float area_width, float area_height,
    int video_width, int video_height, float scale_factor,
    RenderScaleMode scale_mode = RenderScaleMode::Fit) {
  const auto bounds = ContainedVideoBounds(
      area_width, area_height, video_width, video_height, scale_mode, scale_factor);
  return bounds ? bounds->Normalize({x, y}, scale_factor) : std::nullopt;
}

}  // namespace crossdesk

#endif
