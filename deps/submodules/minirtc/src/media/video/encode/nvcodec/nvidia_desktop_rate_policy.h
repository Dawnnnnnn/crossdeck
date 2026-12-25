#ifndef _NVIDIA_DESKTOP_RATE_POLICY_H_
#define _NVIDIA_DESKTOP_RATE_POLICY_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

#include "minirtc_types.h"
#include "../../../../shared/sdr_color.h"

namespace minirtc {

enum class NvencDesktopCodec : uint8_t {
  kH264 = 0,
  kH265 = 1,
  kAv1 = 2,
};

inline constexpr uint64_t kDesktop4kPixelThreshold = 3840ull * 2160ull;
inline constexpr uint64_t kMinDesktopVbvBits = 200'000u;
inline constexpr uint32_t kDesktopMotionDeltaQp = 46u;
inline constexpr uint32_t kDesktopMotionDeltaQpMaintainResolution = 35u;
inline constexpr uint32_t kDesktopMaxIntraQpMaintainResolution = 33u;
inline constexpr uint32_t kDesktopSharpBitrateFloorBps = 1'500'000u;
inline constexpr uint32_t kDesktopSharpBitrateFullBps = 4'000'000u;
inline constexpr uint32_t kDesktopLowFreqRecoverTriggerQp = 34u;
inline constexpr uint32_t kDesktopLowFreqRecoverTargetQp = 36u;
inline constexpr int64_t kDesktopLowFreqIntervalMs = 65;
inline constexpr int64_t kDesktopLowFreqSlowIntervalMs = 100;
inline constexpr int64_t kDesktopIdleRefineIntervalMs = 200;
inline constexpr uint32_t kDesktopIdleFloorQpMaintainResolution = 18u;
inline constexpr uint32_t kDesktopIdleFloorQpDefault = 34u;
inline constexpr uint32_t kDesktopIdleStep = 4u;
inline constexpr uint32_t kDesktopRefineMinBitrateBps = 1'000'000u;

struct NvencMinQpConfig {
  uint32_t qp_intra = 18u;
  uint32_t qp_inter_p = 20u;
  uint32_t qp_inter_b = 22u;
};

struct NvencVuiColorSpec {
  uint32_t full_range_flag = 0u;
  uint32_t color_primaries = 1u;          // ITU-R BT.709
  uint32_t transfer_characteristics = 1u;  // ITU-R BT.709
  uint32_t matrix_coeffs = 6u;            // SMPTE 170M (BT.601) or 1 (BT.709)
};

struct NvencHevcChromaDecision {
  bool use_444 = false;
  bool fell_back_to_420 = false;
  uint32_t chroma_format_idc = 1u;
};

struct Nvenc10BitDecision {
  bool use_10bit = false;
  bool fell_back_to_8bit = false;
  uint32_t pixel_bit_depth_minus8 = 0u;
};

struct NvencSpatialAqConfig {
  uint32_t enable_aq = 0;
  uint32_t aq_strength = 0;
  bool allow_temporal_aq = false;
  bool retry_without_aq_on_init_error = false;
};

struct NvidiaDesktopDetailState {
  int64_t last_input_ms = -1;
  int64_t last_interval_ms = -1;
  std::optional<uint64_t> idle_signature;

  void Reset() {
    last_input_ms = -1;
    last_interval_ms = -1;
    idle_signature.reset();
  }
};

struct NvidiaDesktopDetailInput {
  NvencDesktopCodec codec = NvencDesktopCodec::kH264;
  MiniRtcVideoDegradationPreference degradation_preference =
      MiniRtcVideoDegradationPreferenceMaintainResolution;
  int64_t now_ms = 0;
  bool key_frame = false;
  uint32_t average_bitrate_bps = 0;
  uint32_t min_refine_bitrate_bps = kDesktopRefineMinBitrateBps;
  uint32_t admission_fps = 60;
  uint32_t current_max_delta_qp = kDesktopMotionDeltaQp;
  bool has_last_packet = false;
  size_t last_packet_bytes = 0;
  std::optional<uint32_t> last_packet_qp;
  bool is_d3d11_native_frame = false;
  std::optional<uint64_t> frame_signature;
};

struct NvidiaDesktopDetailDecision {
  uint32_t target_fps = 60;
  uint32_t max_delta_qp = kDesktopMotionDeltaQp;
};

inline constexpr bool IsDesktopFrameBudgetCodec(NvencDesktopCodec codec) {
  return codec == NvencDesktopCodec::kH264 || codec == NvencDesktopCodec::kH265;
}

inline constexpr bool ShouldUseDesktopP2Preset(
    NvencDesktopCodec codec, bool desktop_realtime_rate_control,
    uint32_t max_fps) {
  return codec == NvencDesktopCodec::kH264 && desktop_realtime_rate_control &&
         max_fps <= 60u;
}

inline constexpr NvencSpatialAqConfig ComputeNvencAqConfig(
    NvencDesktopCodec codec,
    bool desktop_realtime_rate_control,
    bool allow_single_pass_aq = true) {
  if (!desktop_realtime_rate_control) {
    return {1u, 8u, true, false};
  }
  if (!allow_single_pass_aq) {
    return {0u, 0u, false, false};
  }
  // Spatial AQ operates strictly within the current frame (0 lookahead,
  // 0 B-frames) and improves text/UI contrast and dark-region fidelity on
  // discrete GPUs. Keep Temporal AQ off to preserve zero-lookahead latency,
  // use moderate strength (5 for H.264/HEVC, 4 for AV1) to bound frame-size
  // variance, and fall back gracefully if a driver rejects single-pass AQ.
  const uint32_t strength = (codec == NvencDesktopCodec::kAv1) ? 4u : 5u;
  return {1u, strength, false, true};
}

inline constexpr uint32_t InterpolateDesktopQp(uint32_t sharp_qp,
                                               uint32_t relaxed_qp,
                                               uint32_t bitrate_bps) {
  if (bitrate_bps >= kDesktopSharpBitrateFullBps || sharp_qp >= relaxed_qp) {
    return sharp_qp;
  }
  if (bitrate_bps <= kDesktopSharpBitrateFloorBps) {
    return relaxed_qp;
  }
  const uint64_t span_bps =
      kDesktopSharpBitrateFullBps - kDesktopSharpBitrateFloorBps;
  const uint64_t deficit_bps = kDesktopSharpBitrateFullBps - bitrate_bps;
  const uint64_t qp_span = relaxed_qp - sharp_qp;
  return sharp_qp +
         static_cast<uint32_t>((deficit_bps * qp_span + span_bps / 2u) /
                               span_bps);
}

inline constexpr uint32_t ComputeDesktopMotionDeltaQp(
    MiniRtcVideoDegradationPreference preference,
    uint32_t bitrate_bps = kDesktopSharpBitrateFullBps) {
  if (preference != MiniRtcVideoDegradationPreferenceMaintainResolution) {
    return kDesktopMotionDeltaQp;
  }
  return InterpolateDesktopQp(kDesktopMotionDeltaQpMaintainResolution,
                              kDesktopMotionDeltaQp, bitrate_bps);
}

inline constexpr uint32_t ComputeDesktopMaxIntraQp(
    NvencDesktopCodec codec, uint32_t width, uint32_t height,
    MiniRtcVideoDegradationPreference preference =
        MiniRtcVideoDegradationPreferenceBalanced,
    uint32_t bitrate_bps = kDesktopSharpBitrateFullBps) {
  const uint64_t pixels =
      static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  const bool is_4k_or_above = pixels >= kDesktop4kPixelThreshold;
  if (is_4k_or_above) {
    return codec == NvencDesktopCodec::kH264 ? 44u : 45u;
  }
  constexpr uint32_t kDefaultSub4kIntraQp = 42u;
  if (preference == MiniRtcVideoDegradationPreferenceMaintainResolution) {
    return InterpolateDesktopQp(kDesktopMaxIntraQpMaintainResolution,
                                kDefaultSub4kIntraQp, bitrate_bps);
  }
  return kDefaultSub4kIntraQp;
}

inline constexpr NvencMinQpConfig ComputeDesktopMinQp(
    MiniRtcVideoDegradationPreference preference, bool desktop) {
  if (desktop &&
      preference == MiniRtcVideoDegradationPreferenceMaintainResolution) {
    return {12u, 14u, 16u};
  }
  return {18u, 20u, 22u};
}

inline constexpr NvencVuiColorSpec ComputeNvencVuiColorSpec(bool full_range,
                                                            bool bt709) {
  return {
      full_range ? 1u : 0u,
      1u,
      1u,
      bt709 ? 1u : 6u,
  };
}

inline constexpr NvencVuiColorSpec ComputeNvencVuiColorSpec(
    MiniRtcColorMatrix matrix, MiniRtcColorRange range,
    MiniRtcColorTransfer transfer) {
  uint32_t primaries = 1u;  // BT.709
  uint32_t matrix_coeffs = 6u;  // SMPTE 170M (BT.601)
  if (matrix == MiniRtcColorMatrixBt2020) {
    primaries = 9u;      // ITU-R BT.2020
    matrix_coeffs = 9u;  // ITU-R BT.2020 NCL
  } else if (matrix == MiniRtcColorMatrixBt709) {
    primaries = 1u;
    matrix_coeffs = 1u;
  }
  uint32_t trc = 1u;  // BT.709
  if (transfer == MiniRtcColorTransferPqSt2084) {
    trc = 16u;  // SMPTE ST 2084 (PQ)
  } else if (transfer == MiniRtcColorTransferHlg) {
    trc = 18u;  // ARIB STD-B67 (HLG)
  }
  return {
      range == MiniRtcColorRangeFull ? 1u : 0u,
      primaries,
      trc,
      matrix_coeffs,
  };
}

inline constexpr Nvenc10BitDecision ResolveNvenc10BitMode(
    NvencDesktopCodec codec, bool requested_hdr_10bit, bool hw_supports_10bit,
    bool hw_supports_p010) {
  const bool codec_ok =
      codec == NvencDesktopCodec::kH265 || codec == NvencDesktopCodec::kAv1;
  if (requested_hdr_10bit && codec_ok && hw_supports_10bit && hw_supports_p010) {
    return {true, false, 2u};
  }
  return {false, requested_hdr_10bit, 0u};
}

inline constexpr NvencHevcChromaDecision ResolveNvencHevcChromaMode(
    NvencDesktopCodec codec, MiniRtcVideoChromaFormat requested,
    bool use_directx, bool hw_supports_yuv444, bool hw_supports_ayuv) {
  const bool want_444 = (requested == MiniRtcVideoChroma444);
  if (want_444 && codec == NvencDesktopCodec::kH265 && use_directx &&
      hw_supports_yuv444 && hw_supports_ayuv) {
    return {true, false, 3u};
  }
  return {false, want_444, 1u};
}

inline bool HasExplicitNativeColorMetadata(
    const MiniRtcNativeVideoFrame* frame) {
  if (!frame) return false;
  const size_t sdr_end =
      offsetof(MiniRtcNativeVideoFrame, color_range) +
      sizeof(frame->color_range);
  if (frame->struct_size < sdr_end) return false;
  if (frame->color_matrix != MiniRtcColorMatrixBt601 ||
      frame->color_range != MiniRtcColorRangeLimited) {
    return true;
  }
  const size_t hdr_end =
      offsetof(MiniRtcNativeVideoFrame, hdr_metadata) +
      sizeof(frame->hdr_metadata);
  if (frame->struct_size >= hdr_end &&
      (frame->color_transfer != MiniRtcColorTransferSdr ||
       frame->bit_depth != 0 || frame->hdr_metadata.valid)) {
    return true;
  }
  return false;
}

inline VideoColorInfo ResolveNvencInputColorimetry(
    const MiniRtcNativeVideoFrame* native_frame,
    const VideoColorInfo& frame_color, const VideoColorInfo& active_color,
    bool hdr10_active) {
  if (hdr10_active) {
    if (!frame_color.IsHdr()) {
      // Keep BT.2020 + PQ VUI stable across transient CPU fallback frames.
      return active_color.IsHdr() ? active_color
                                  : VideoColorInfo::Hdr10Default(false);
    }
    VideoColorInfo resolved = frame_color;
    resolved.bit_depth = MiniRtcVideoBitDepth10;
    return resolved;
  }
  // When a privacy-screen or capture fallback delivers an untagged CpuNv12
  // frame (or raw CPU buffer) after an upstream BT.709 / full-range SDR stream
  // is already active, keep the active SDR signaling to prevent destructive
  // NVENC session rebuild storms and IDR spikes.
  const bool is_untagged_cpu_fallback =
      (!native_frame || native_frame->type == MiniRtcNativeVideoFrameCpuNv12) &&
      !HasExplicitNativeColorMetadata(native_frame);
  if (is_untagged_cpu_fallback && !active_color.IsHdr() &&
      (active_color.IsBt709() || active_color.IsFullRange())) {
    return active_color;
  }
  return frame_color;
}

inline VideoColorInfo ResolveNvencInputColorimetry(
    const MiniRtcNativeVideoFrame* native_frame,
    const VideoColorInfo& active_color, bool hdr10_active) {
  return ResolveNvencInputColorimetry(
      native_frame, VideoColorInfo::FromNativeFrame(native_frame),
      active_color, hdr10_active);
}

inline uint32_t ComputeDesktopVbvBits(
    uint64_t bitrate_bps, uint32_t fps,
    MiniRtcVideoDegradationPreference preference =
        MiniRtcVideoDegradationPreferenceBalanced) {
  const uint64_t safe_fps = std::clamp<uint64_t>(fps, 15u, 240u);
  const uint64_t frame_numerator =
      preference == MiniRtcVideoDegradationPreferenceMaintainResolution ? 5u
                                                                        : 3u;
  const uint64_t frame_budget_bits =
      (bitrate_bps * frame_numerator) / (2u * safe_fps);
  const uint64_t max_vbv_bits = (std::max<uint64_t>)(1u, bitrate_bps / 6u);
  const uint64_t min_vbv_bits = (std::min)(kMinDesktopVbvBits, max_vbv_bits);
  const uint64_t clamped_bits =
      std::clamp<uint64_t>(frame_budget_bits, min_vbv_bits, max_vbv_bits);
  return static_cast<uint32_t>(std::clamp<uint64_t>(
      clamped_bits, 1u, (std::numeric_limits<uint32_t>::max)()));
}

inline bool ShouldSampleDesktopIdleSignature(
    const NvidiaDesktopDetailState& state, int64_t now_ms, bool key_frame,
    uint32_t average_bitrate_bps, bool has_last_packet,
    uint32_t min_refine_bitrate_bps = kDesktopRefineMinBitrateBps) {
  if (key_frame || state.last_input_ms < 0 ||
      average_bitrate_bps < min_refine_bitrate_bps || !has_last_packet) {
    return false;
  }
  return (now_ms - state.last_input_ms) >= kDesktopIdleRefineIntervalMs;
}

inline NvidiaDesktopDetailDecision EvaluateDesktopDetail(
    const NvidiaDesktopDetailInput& input, NvidiaDesktopDetailState& state) {
  const bool has_prev_input = state.last_input_ms >= 0;
  const int64_t interval_ms =
      has_prev_input ? (input.now_ms - state.last_input_ms) : -1;
  const bool can_refine = !input.key_frame && has_prev_input &&
                          input.average_bitrate_bps >=
                              input.min_refine_bitrate_bps &&
                          input.has_last_packet;
  const bool desktop_h26x = IsDesktopFrameBudgetCodec(input.codec);
  const bool maintain_resolution =
      input.degradation_preference ==
      MiniRtcVideoDegradationPreferenceMaintainResolution;

  const uint32_t motion_qp = ComputeDesktopMotionDeltaQp(
      input.degradation_preference, input.average_bitrate_bps);
  uint32_t fps = input.admission_fps;
  uint32_t qp = motion_qp;

  if (can_refine && input.codec == NvencDesktopCodec::kH264 &&
      maintain_resolution && interval_ms >= kDesktopLowFreqIntervalMs) {
    // Low-frequency scrolling or terminal updates can run at 8-15 Hz without
    // going idle. Keep this cadence-budgeting path H.264-only so H.265 never
    // triggers frequent NVENC pipeline Reconfigure() flushes on sparse input.
    const uint32_t budget_fps =
        interval_ms >= kDesktopLowFreqSlowIntervalMs ? 10u : 15u;
    fps = (std::min)(fps, budget_fps);
    const uint64_t single_frame_budget_bytes =
        static_cast<uint64_t>(input.average_bitrate_bps) /
        (8ull * static_cast<uint64_t>(budget_fps));
    if (input.last_packet_qp.has_value() &&
        *input.last_packet_qp >= kDesktopLowFreqRecoverTriggerQp &&
        static_cast<uint64_t>(input.last_packet_bytes) <=
            single_frame_budget_bytes) {
      qp = (std::min)(qp, kDesktopLowFreqRecoverTargetQp);
    }
  }

  if (can_refine && desktop_h26x &&
      interval_ms >= kDesktopIdleRefineIntervalMs) {
    // Refine truly static desktop repeats quickly to crisp text without GPU
    // readback. CPU inputs require matching pixel hashes; D3D11 zero-copy
    // inputs also accept consecutive idle intervals with small delta packets so
    // DXGI texture pool rotation does not interrupt refinement.
    const bool signature_matched =
        input.frame_signature.has_value() && state.idle_signature.has_value() &&
        *state.idle_signature == *input.frame_signature;
    const uint64_t static_probe_budget_bytes =
        static_cast<uint64_t>(input.average_bitrate_bps) / (8ull * 20ull);
    const bool consecutive_static_interval =
        input.is_d3d11_native_frame &&
        state.last_interval_ms >= kDesktopIdleRefineIntervalMs &&
        static_cast<uint64_t>(input.last_packet_bytes) <=
            static_probe_budget_bytes;
    if (signature_matched || consecutive_static_interval) {
      qp = (std::min)(input.current_max_delta_qp, motion_qp);
      const uint64_t step_budget_bytes =
          static_cast<uint64_t>(input.average_bitrate_bps) / (8ull * 15ull);
      if (static_cast<uint64_t>(input.last_packet_bytes) <= step_budget_bytes) {
        const uint32_t floor_qp =
            maintain_resolution ? kDesktopIdleFloorQpMaintainResolution
                                : kDesktopIdleFloorQpDefault;
        qp = qp > floor_qp + kDesktopIdleStep ? qp - kDesktopIdleStep
                                              : floor_qp;
      }
    }
    state.idle_signature = input.frame_signature;
    state.last_interval_ms = interval_ms;
  } else {
    state.idle_signature.reset();
    state.last_interval_ms =
        (input.key_frame || !input.has_last_packet) ? -1 : interval_ms;
  }

  state.last_input_ms = input.now_ms;
  return {fps, qp};
}

}  // namespace minirtc

#endif
