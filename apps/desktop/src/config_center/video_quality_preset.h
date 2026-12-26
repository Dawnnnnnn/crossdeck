/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_CONFIG_CENTER_VIDEO_QUALITY_PRESET_H_
#define CROSSDESK_CONFIG_CENTER_VIDEO_QUALITY_PRESET_H_

#include <algorithm>

namespace crossdesk {

// 4 unified crisp scene presets + Custom marker when user overrides
// individual advanced parameters. Custom preserves wire/storage value 5 so
// legacy value 4 (removed LowBandwidth) migrates cleanly back to SmartBalanced.
enum class VideoQualityPreset : int {
  SmartBalanced = 0,  // Default: daily office & multi-tasking
  OfficeText = 1,     // Crisp code/docs/spreadsheets (4:4:4 + TextEnhance)
  CinemaOriginal = 2, // High-bitrate video/HDR/color grading
  Esports = 3,        // High-FPS lowest-latency gaming
  Custom = 5,         // Manual advanced override
};

inline constexpr int kLegacyLowBandwidthPresetValue = 4;
inline constexpr int kMinVideoQualityPreset =
    static_cast<int>(VideoQualityPreset::SmartBalanced);
inline constexpr int kMaxVideoQualityPreset =
    static_cast<int>(VideoQualityPreset::Custom);

inline constexpr VideoQualityPreset NormalizeVideoQualityPreset(int value) noexcept {
  if (value == kLegacyLowBandwidthPresetValue) {
    return VideoQualityPreset::SmartBalanced;
  }
  switch (value) {
    case static_cast<int>(VideoQualityPreset::SmartBalanced):
    case static_cast<int>(VideoQualityPreset::OfficeText):
    case static_cast<int>(VideoQualityPreset::CinemaOriginal):
    case static_cast<int>(VideoQualityPreset::Esports):
    case static_cast<int>(VideoQualityPreset::Custom):
      return static_cast<VideoQualityPreset>(value);
    default:
      return VideoQualityPreset::SmartBalanced;
  }
}

struct VideoQualityPresetProfile {
  int quality = 2;              // 0..4 (4M/10M/20M/35M/50M)
  int frame_rate_index = 1;     // 0=30, 1=60, 2=120, 3=144
  int adaptation_policy = 1;    // 0=FrameRate, 1=Quality, 2=Balanced
  bool prefer_true_color_444 = false;
  bool prefer_hdr_10bit = false;
  int sharpness_mode = 1;       // 0=Off, 1=Standard, 2=TextEnhance
  bool low_load_encoding = true;
};

struct VideoQualityPresetContext {
  bool high_frame_rate_supported = false;
  bool extended_quality_supported = true;
  bool true_color_444_supported = false;
  bool hdr_10bit_available = false;
  bool is_relay = false;
};

inline VideoQualityPresetProfile ResolveVideoQualityPreset(
    VideoQualityPreset preset, const VideoQualityPresetContext& ctx) noexcept {
  VideoQualityPresetProfile p{};
  switch (preset) {
    case VideoQualityPreset::SmartBalanced:
    case VideoQualityPreset::Custom:
      p.quality = 2;  // High (20M)
      p.frame_rate_index = 1;  // 60 FPS
      p.adaptation_policy = 1;  // Quality priority
      p.prefer_true_color_444 = ctx.true_color_444_supported && !ctx.is_relay;
      p.prefer_hdr_10bit = false;
      p.sharpness_mode = 1;  // Standard
      p.low_load_encoding = true;
      break;
    case VideoQualityPreset::OfficeText:
      p.quality = ctx.extended_quality_supported ? 3 : 2;  // Ultra (35M)
      p.frame_rate_index = 1;  // 60 FPS
      p.adaptation_policy = 1;  // Quality priority
      p.prefer_true_color_444 = ctx.true_color_444_supported;
      p.prefer_hdr_10bit = false;
      p.sharpness_mode = 2;  // TextEnhance
      p.low_load_encoding = false;
      break;
    case VideoQualityPreset::CinemaOriginal:
      p.quality = ctx.extended_quality_supported ? 4 : 2;  // Original (50M)
      p.frame_rate_index = 1;  // 60 FPS
      p.adaptation_policy = 1;  // Quality priority
      p.prefer_hdr_10bit = ctx.hdr_10bit_available;
      p.prefer_true_color_444 =
          !p.prefer_hdr_10bit && ctx.true_color_444_supported;
      p.sharpness_mode = 1;  // Standard
      p.low_load_encoding = false;
      break;
    case VideoQualityPreset::Esports:
      p.quality = ctx.extended_quality_supported ? 3 : 2;  // Ultra (35M)
      p.frame_rate_index = ctx.high_frame_rate_supported ? 2 : 1;  // 120 or 60 FPS
      p.adaptation_policy = 0;  // Frame rate priority
      p.prefer_true_color_444 = false;
      p.prefer_hdr_10bit = false;
      p.sharpness_mode = 0;  // Off
      p.low_load_encoding = true;
      break;
  }
  return p;
}

inline VideoQualityPreset InferVideoQualityPreset(
    int quality, int frame_rate_index, int adaptation_policy,
    bool true_color_444, bool hdr_10bit, int sharpness_mode,
    const VideoQualityPresetContext& ctx) noexcept {
  constexpr VideoQualityPreset kCandidates[] = {
      VideoQualityPreset::SmartBalanced,
      VideoQualityPreset::OfficeText,
      VideoQualityPreset::CinemaOriginal,
      VideoQualityPreset::Esports,
  };
  for (auto preset : kCandidates) {
    const auto p = ResolveVideoQualityPreset(preset, ctx);
    if (p.quality == quality &&
        p.frame_rate_index == frame_rate_index &&
        p.adaptation_policy == adaptation_policy &&
        p.prefer_true_color_444 == true_color_444 &&
        p.prefer_hdr_10bit == hdr_10bit &&
        p.sharpness_mode == sharpness_mode) {
      return preset;
    }
  }
  return VideoQualityPreset::Custom;
}

}  // namespace crossdesk

#endif  // CROSSDESK_CONFIG_CENTER_VIDEO_QUALITY_PRESET_H_
