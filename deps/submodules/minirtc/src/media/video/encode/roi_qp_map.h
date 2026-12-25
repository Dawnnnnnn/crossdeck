/*
 * Dirty-Rectangles -> ROI QP-Delta / Importance Map builder for hardware
 * encoders (NVENC qpDeltaMap, AMD AMF AMF_VIDEO_ENCODER_ROI_DATA, and Linux
 * VA-API VAEncMiscParameterBufferROI).
 *
 * Pure C++17, zero external dependencies. Gives active/dirty desktop regions
 * (typing, menus, moving windows, sharp UI text) negative QP delta (sharper
 * text) and large static regions positive QP delta (20-40% lower office
 * bandwidth), with 1-block halo smoothing and automatic full-motion bypass.
 */

#ifndef _ROI_QP_MAP_H_
#define _ROI_QP_MAP_H_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "minirtc_types.h"

namespace minirtc {

constexpr size_t kMaxDirtyRectsPerFrame = 64;

struct RoiQpConfig {
  int8_t focused_active_delta_qp = -5;   // Focused updates (<15% area): extra-crisp text
  int8_t active_delta_qp = -4;           // Standard dirty regions
  int8_t halo_delta_qp = -1;             // 1-block border smoothing around dirty regions
  int8_t static_delta_qp = +4;           // Large static office background
  float focused_area_threshold = 0.15f;  // Below this ratio, boost active sharpness
  float max_active_area_ratio = 0.75f;   // Above this ratio (full-screen motion), bypass ROI
};

struct RoiQpMapResult {
  uint32_t cols = 0;
  uint32_t rows = 0;
  uint32_t active_blocks = 0;
  uint32_t total_blocks = 0;
  float active_ratio = 0.0f;
  int8_t applied_active_delta = 0;
  int8_t applied_static_delta = 0;
  bool applied = false;
};

// Scales dirty rectangles proportionally when capture resolution is downscaled
// to an encoder target resolution, clamping strictly inside [0, dst_w] x [0, dst_h].
inline std::vector<MiniRtcDirtyRect> ScaleDirtyRects(
    const std::vector<MiniRtcDirtyRect>& rects, uint32_t src_w, uint32_t src_h,
    uint32_t dst_w, uint32_t dst_h) {
  std::vector<MiniRtcDirtyRect> scaled;
  if (rects.empty() || src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
    return scaled;
  }
  const size_t count = (std::min)(rects.size(), kMaxDirtyRectsPerFrame);
  scaled.reserve(count);
  const double sx = static_cast<double>(dst_w) / static_cast<double>(src_w);
  const double sy = static_cast<double>(dst_h) / static_cast<double>(src_h);
  const int32_t max_x = static_cast<int32_t>(dst_w);
  const int32_t max_y = static_cast<int32_t>(dst_h);
  for (size_t i = 0; i < count; ++i) {
    const auto& r = rects[i];
    if (r.right <= r.left || r.bottom <= r.top) continue;
    int32_t left = static_cast<int32_t>(std::floor(r.left * sx));
    int32_t top = static_cast<int32_t>(std::floor(r.top * sy));
    int32_t right = static_cast<int32_t>(std::ceil(r.right * sx));
    int32_t bottom = static_cast<int32_t>(std::ceil(r.bottom * sy));
    left = std::clamp(left, 0, max_x);
    top = std::clamp(top, 0, max_y);
    right = std::clamp(right, 0, max_x);
    bottom = std::clamp(bottom, 0, max_y);
    if (right > left && bottom > top) {
      scaled.push_back(MiniRtcDirtyRect{left, top, right, bottom});
    }
  }
  return scaled;
}

// Block granularity in pixels for NVENC NV_ENC_PIC_PARAMS::qpDeltaMap:
// - H.264: 16x16 macroblocks
// - HEVC:  32x32 CTUs (NVENC SDK maxCUSize = 32x32)
// - AV1:   64x64 superblocks
inline uint32_t NvencRoiBlockSizePixels(bool is_hevc, bool is_av1) {
  if (is_av1) return 64u;
  if (is_hevc) return 32u;
  return 16u;
}

// Block granularity in pixels for AMD AMF AMF_VIDEO_ENCODER_*_ROI_DATA:
// - H.264: 16x16 MBs
// - HEVC / AV1: 64x64 CTBs / SBs
inline uint32_t AmfRoiBlockSizePixels(bool is_hevc, bool is_av1) {
  return (is_hevc || is_av1) ? 64u : 16u;
}

// Builds a raster-order signed int8 QP-delta map (compatible directly with
// NVENC NV_ENC_QP_MAP_DELTA). Returns RoiQpMapResult with `applied == true`
// when a valid ROI map was generated, or `applied == false` when the rects
// are empty/invalid or cover >= max_active_area_ratio (full-screen motion).
inline RoiQpMapResult BuildDirtyRectQpDeltaMap(
    uint32_t frame_width, uint32_t frame_height, uint32_t block_size,
    const MiniRtcDirtyRect* rects, size_t rect_count,
    std::vector<int8_t>* out_map, const RoiQpConfig& cfg = {}) {
  RoiQpMapResult result;
  if (!out_map || frame_width == 0 || frame_height == 0 || block_size == 0 ||
      !rects || rect_count == 0) {
    if (out_map) out_map->clear();
    return result;
  }

  const uint32_t cols = (frame_width + block_size - 1u) / block_size;
  const uint32_t rows = (frame_height + block_size - 1u) / block_size;
  const uint64_t total_u64 =
      static_cast<uint64_t>(cols) * static_cast<uint64_t>(rows);
  if (total_u64 == 0 || total_u64 > 1'048'576u) {
    out_map->clear();
    return result;
  }
  const uint32_t total = static_cast<uint32_t>(total_u64);
  result.cols = cols;
  result.rows = rows;
  result.total_blocks = total;

  // Mark active blocks in a temporary mask (0 = static, 1 = halo, 2 = active).
  std::vector<uint8_t> mask(total, 0u);
  const int32_t fw = static_cast<int32_t>(frame_width);
  const int32_t fh = static_cast<int32_t>(frame_height);
  const size_t clamped_count = (std::min)(rect_count, kMaxDirtyRectsPerFrame);

  uint32_t active_blocks = 0;
  for (size_t i = 0; i < clamped_count; ++i) {
    const int32_t l = std::clamp(rects[i].left, 0, fw);
    const int32_t t = std::clamp(rects[i].top, 0, fh);
    const int32_t r = std::clamp(rects[i].right, 0, fw);
    const int32_t b = std::clamp(rects[i].bottom, 0, fh);
    if (r <= l || b <= t) continue;

    const uint32_t bx0 = static_cast<uint32_t>(l) / block_size;
    const uint32_t by0 = static_cast<uint32_t>(t) / block_size;
    const uint32_t bx1 =
        (std::min)(cols - 1u, static_cast<uint32_t>(r - 1) / block_size);
    const uint32_t by1 =
        (std::min)(rows - 1u, static_cast<uint32_t>(b - 1) / block_size);

    for (uint32_t by = by0; by <= by1; ++by) {
      uint8_t* row_ptr = mask.data() + static_cast<size_t>(by) * cols;
      for (uint32_t bx = bx0; bx <= bx1; ++bx) {
        if (row_ptr[bx] != 2u) {
          row_ptr[bx] = 2u;
          ++active_blocks;
        }
      }
    }
  }

  result.active_blocks = active_blocks;
  result.active_ratio =
      static_cast<float>(active_blocks) / static_cast<float>(total);

  if (active_blocks == 0 || result.active_ratio >= cfg.max_active_area_ratio) {
    out_map->clear();
    return result;
  }

  // Add a 1-block smoothing halo around active dirty regions so QP transitions
  // at text/window borders avoid sharp block artifacts.
  for (uint32_t by = 0; by < rows; ++by) {
    for (uint32_t bx = 0; bx < cols; ++bx) {
      if (mask[static_cast<size_t>(by) * cols + bx] != 2u) continue;
      const uint32_t y0 = by > 0 ? by - 1 : 0;
      const uint32_t y1 = (std::min)(rows - 1u, by + 1u);
      const uint32_t x0 = bx > 0 ? bx - 1 : 0;
      const uint32_t x1 = (std::min)(cols - 1u, bx + 1u);
      for (uint32_t ny = y0; ny <= y1; ++ny) {
        uint8_t* nrow = mask.data() + static_cast<size_t>(ny) * cols;
        for (uint32_t nx = x0; nx <= x1; ++nx) {
          if (nrow[nx] == 0u) nrow[nx] = 1u;
        }
      }
    }
  }

  const int8_t active_delta =
      (result.active_ratio <= cfg.focused_area_threshold)
          ? cfg.focused_active_delta_qp
          : cfg.active_delta_qp;
  const int8_t static_delta = cfg.static_delta_qp;

  out_map->resize(total);
  for (uint32_t idx = 0; idx < total; ++idx) {
    if (mask[idx] == 2u) {
      (*out_map)[idx] = active_delta;
    } else if (mask[idx] == 1u) {
      (*out_map)[idx] = cfg.halo_delta_qp;
    } else {
      (*out_map)[idx] = static_delta;
    }
  }

  result.applied_active_delta = active_delta;
  result.applied_static_delta = static_delta;
  result.applied = true;
  return result;
}

// Converts a signed QP-delta map into AMD AMF AMF_SURFACE_GRAY32 importance
// values in [0, 10] (0 = lowest priority / static background, 5 = neutral,
// 8-10 = highest quality / sharp dirty text).
inline RoiQpMapResult BuildAmfRoiImportanceMap(
    uint32_t frame_width, uint32_t frame_height, uint32_t block_size,
    const MiniRtcDirtyRect* rects, size_t rect_count,
    std::vector<uint32_t>* out_importance, const RoiQpConfig& cfg = {}) {
  std::vector<int8_t> qp_map;
  RoiQpMapResult result = BuildDirtyRectQpDeltaMap(
      frame_width, frame_height, block_size, rects, rect_count, &qp_map, cfg);
  if (!out_importance) return result;
  if (!result.applied) {
    out_importance->clear();
    return result;
  }
  out_importance->resize(qp_map.size());
  for (size_t i = 0; i < qp_map.size(); ++i) {
    // Map delta QP [-5..+5] -> AMF importance [10..0] (centered at 5).
    const int mapped = std::clamp(5 - static_cast<int>(qp_map[i]), 0, 10);
    (*out_importance)[i] = static_cast<uint32_t>(mapped);
  }
  return result;
}

}  // namespace minirtc

#endif
