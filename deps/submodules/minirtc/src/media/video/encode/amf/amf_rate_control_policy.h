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
  bool enforce_hrd = false;
};

// Keep interactive desktop bursts bounded to ~2.5 frame periods (at least
// 200 kb so low-bitrate keyframes remain viable without starving deltas).
inline int64_t ComputeAmfScreenVbvBits(int target_bitrate_bps, int frame_rate) {
  if (target_bitrate_bps <= 0) return 200'000;
  const int clamped_fps = std::clamp(frame_rate, 15, 240);
  return std::max<int64_t>(
      200'000, (static_cast<int64_t>(target_bitrate_bps) * 5) /
                   (2 * clamped_fps));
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
    control.enforce_hrd = true;
  }
  return control;
}

}  // namespace minirtc

#endif
