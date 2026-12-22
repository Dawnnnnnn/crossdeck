/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-23
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MINIRTC_HDR_MODE_POLICY_H_
#define _MINIRTC_HDR_MODE_POLICY_H_

#include <cstddef>
#include <cstdint>

#include "../api/minirtc_types.h"

namespace minirtc {

inline constexpr uint32_t kLegacyVideoCapabilitiesStructSize =
    static_cast<uint32_t>(offsetof(MiniRtcVideoCapabilities, hevc_444_hw_decode) +
                          sizeof(MiniRtcVideoCapabilities::hevc_444_hw_decode));

inline constexpr uint32_t kHdrVideoCapabilitiesStructSize =
    static_cast<uint32_t>(sizeof(MiniRtcVideoCapabilities));

struct VideoColorModeState {
  MiniRtcVideoChromaFormat chroma_format = MiniRtcVideoChroma420;
  bool hdr_10bit = false;

  bool operator==(const VideoColorModeState& other) const {
    return chroma_format == other.chroma_format && hdr_10bit == other.hdr_10bit;
  }

  bool operator!=(const VideoColorModeState& other) const {
    return !(*this == other);
  }
};

struct VideoColorModeTransition {
  VideoColorModeState next;
  bool changed = false;
  bool cleared_chroma_444 = false;
  bool cleared_hdr_10bit = false;
};

// HDR 10-bit and 4:4:4 chroma are mutually exclusive (consumer hardware
// decoders/encoders do not support 10-bit 4:4:4 broadly). Enabling HDR10
// automatically resets chroma_format to 4:2:0.
inline constexpr VideoColorModeTransition ApplyHdrModeRequest(
    VideoColorModeState current, bool enable_hdr_10bit) {
  VideoColorModeTransition result{};
  result.next = current;
  result.next.hdr_10bit = enable_hdr_10bit;
  if (enable_hdr_10bit && current.chroma_format != MiniRtcVideoChroma420) {
    result.next.chroma_format = MiniRtcVideoChroma420;
    result.cleared_chroma_444 = true;
  }
  result.changed =
      (result.next.hdr_10bit != current.hdr_10bit) ||
      (result.next.chroma_format != current.chroma_format);
  return result;
}

// Enabling 4:4:4 chroma automatically disables HDR 10-bit.
inline constexpr VideoColorModeTransition ApplyChromaFormatRequest(
    VideoColorModeState current, MiniRtcVideoChromaFormat requested) {
  VideoColorModeTransition result{};
  const MiniRtcVideoChromaFormat normalized =
      requested <= MiniRtcVideoChroma444
          ? requested
          : static_cast<MiniRtcVideoChromaFormat>(MiniRtcVideoChroma420);
  result.next = current;
  result.next.chroma_format = normalized;
  if (normalized == MiniRtcVideoChroma444 && current.hdr_10bit) {
    result.next.hdr_10bit = false;
    result.cleared_hdr_10bit = true;
  }
  result.changed =
      (result.next.hdr_10bit != current.hdr_10bit) ||
      (result.next.chroma_format != current.chroma_format);
  return result;
}

struct ProbedVideoCapabilities {
  bool hevc_hw_encode = false;
  bool hevc_hw_decode = false;
  bool hevc_444_hw_encode = false;
  bool hevc_444_hw_decode = false;
  bool hevc_10bit_hw_encode = false;
  bool hevc_10bit_hw_decode = false;
  bool av1_10bit_hw_encode = false;
  bool av1_10bit_hw_decode = false;
};

// Backwards-compatible struct_size-guarded population of MiniRtcVideoCapabilities.
inline int PopulateVideoCapabilities(MiniRtcVideoCapabilities* caps,
                                     const ProbedVideoCapabilities& probed) {
  if (!caps || caps->struct_size < kLegacyVideoCapabilitiesStructSize) {
    return -1;
  }
  caps->hevc_hw_encode = probed.hevc_hw_encode;
  caps->hevc_hw_decode = probed.hevc_hw_decode;
  caps->hevc_444_hw_encode = probed.hevc_444_hw_encode;
  caps->hevc_444_hw_decode = probed.hevc_444_hw_decode;
  if (caps->struct_size >= kHdrVideoCapabilitiesStructSize) {
    caps->hevc_10bit_hw_encode = probed.hevc_10bit_hw_encode;
    caps->hevc_10bit_hw_decode = probed.hevc_10bit_hw_decode;
    caps->av1_10bit_hw_encode = probed.av1_10bit_hw_encode;
    caps->av1_10bit_hw_decode = probed.av1_10bit_hw_decode;
  }
  return 0;
}

}  // namespace minirtc

#endif
