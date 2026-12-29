/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AMF_RATE_CONTROL_POLICY_H_
#define _AMF_RATE_CONTROL_POLICY_H_

#include <algorithm>
#include <cstdint>

#include "bitrate_limits.h"

namespace minirtc {

struct AmfScreenRateControl {
  int64_t target_bitrate_bps = 0;
  int64_t peak_bitrate_bps = 0;
  int64_t vbv_buffer_bits = 0;
  int64_t max_au_size_bits = 0;
  bool enforce_hrd = false;
};

// Keep interactive desktop bursts bounded to ~2 frame periods (at least
// 200 kb so low-bitrate keyframes remain viable without starving deltas, while
// giving 1080p/2K text scrolls enough headroom to stay sharp without adding
// frame buffering latency).
inline int64_t ComputeAmfScreenVbvBits(int target_bitrate_bps, int frame_rate) {
  if (target_bitrate_bps <= 0) return 200'000;
  const int clamped_fps = std::clamp(frame_rate, 15, 240);
  return std::max<int64_t>(
      200'000, (static_cast<int64_t>(target_bitrate_bps) * 2) / clamped_fps);
}

// Bound single Access Unit peaks to ~3 frame periods (with a 500 kb floor so
// keyframes and window transitions retain sharp 1080p text, and a 2.5 Mb hard
// ceiling so high-motion P-frames do not blast multi-hundred-KB spikes into
// the pacer).
inline int64_t ComputeAmfScreenMaxAuBits(int target_bitrate_bps,
                                         int frame_rate) {
  if (target_bitrate_bps <= 0) return 500'000;
  const int clamped_fps = std::clamp(frame_rate, 15, 240);
  const int64_t three_frames_bits =
      (static_cast<int64_t>(target_bitrate_bps) * 3) / clamped_fps;
  return std::clamp<int64_t>(three_frames_bits, 500'000, 2'500'000);
}

// Computes the per-frame CTB (64x64 for HEVC) or MB (16x16 for H.264) count
// for gradual Periodic Intra Refresh across `refresh_frames` frames, avoiding
// periodic giant IDR spikes on low-latency desktop streams.
inline int64_t ComputeAmfIntraRefreshUnitsPerSlot(int width, int height,
                                                  int unit_size,
                                                  int refresh_frames = 120) {
  if (width <= 0 || height <= 0 || unit_size <= 0 || refresh_frames <= 0) {
    return 0;
  }
  const int64_t cols = (static_cast<int64_t>(width) + unit_size - 1) / unit_size;
  const int64_t rows = (static_cast<int64_t>(height) + unit_size - 1) / unit_size;
  const int64_t total_units = cols * rows;
  return std::max<int64_t>(1, (total_units + refresh_frames - 1) / refresh_frames);
}

inline AmfScreenRateControl ComputeAmfScreenRateControl(
    int target_bitrate_bps, int max_bitrate_bps, int frame_rate,
    bool screen_content) {
  const int effective_max = std::max(1, max_bitrate_bps);
  const int clamped_target =
      ClampEncoderTargetBitrate(std::max(1, target_bitrate_bps), effective_max);
  AmfScreenRateControl control;
  control.target_bitrate_bps = clamped_target;
  control.peak_bitrate_bps =
      EncoderPeakBitrate(clamped_target, effective_max);
  if (screen_content) {
    control.vbv_buffer_bits =
        ComputeAmfScreenVbvBits(clamped_target, frame_rate);
    control.max_au_size_bits =
        ComputeAmfScreenMaxAuBits(clamped_target, frame_rate);
    control.enforce_hrd = true;
  }
  return control;
}

struct AmfH264ZeroReorderDecision {
  bool allow_ltr = false;
  int64_t max_num_reframes = 1;
  bool allow_intra_refresh = false;
};

// AMF H.264 (High/Main + CABAC) does not expose a standalone VUI
// max_num_reorder_frames property; zero-reorder DPB signaling depends on
// AMF_VIDEO_ENCODER_LOWLATENCY_MODE (which enforces POC mode 2) together with
// zero B-frames. Only raise max_num_reframes to 3 for 2-slot LTR when
// low-latency POC mode 2 is confirmed active; otherwise clamp to 1 reference
// frame so hardware decoders never buffer 1-2 extra frames (+16.7-33.3 ms at
// 60 fps). Per the AMF Video Encode API, user-controlled LTR and intra-refresh
// are mutually exclusive on H.264.
inline AmfH264ZeroReorderDecision ResolveAmfH264ZeroReorderPolicy(
    bool low_latency_poc2_active, bool zero_b_frames, bool ltr_requested,
    bool desktop_realtime) {
  AmfH264ZeroReorderDecision decision;
  decision.allow_ltr =
      low_latency_poc2_active && zero_b_frames && ltr_requested;
  decision.max_num_reframes = decision.allow_ltr ? 3 : 1;
  decision.allow_intra_refresh = desktop_realtime && !decision.allow_ltr;
  return decision;
}

}  // namespace minirtc

#endif
