/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-13
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_BITRATE_H_
#define _VIDEO_BITRATE_H_

#include <array>
#include <cstdint>

#include "bitrate_limits.h"
#include "minirtc_types.h"

namespace minirtc::video_bitrate {

struct Tier {
  int width;
  int height;
  int recommended_kbps_60;
  int maximum_kbps_60;
};

extern const std::array<Tier, 8> kTiers;

// Minimum adaptive spatial floor for desktop screen-content streams (960x540).
// Sources smaller than 540p are never upscaled and keep their native pixels.
inline constexpr int kMinScreenResolutionWidth = 960;
inline constexpr int kMinScreenResolutionHeight = 540;
inline constexpr int kMinScreenResolutionPixels =
    kMinScreenResolutionWidth * kMinScreenResolutionHeight;

int MinAdaptivePixels(MiniRtcVideoContentType content_type, int max_pixels);

inline constexpr int MaxBitrateBpsForVideoQuality(MiniRtcVideoQuality quality) {
  switch (quality) {
    case MiniRtcVideoQualityLow: return kVideoQualityLowMaxBitrateBps;
    case MiniRtcVideoQualityMedium: return kVideoQualityMediumMaxBitrateBps;
    case MiniRtcVideoQualityHigh: return kVideoQualityHighMaxBitrateBps;
    case MiniRtcVideoQualityUltra: return kVideoQualityUltraMaxBitrateBps;
    case MiniRtcVideoQualityOriginal: return kVideoQualityOriginalMaxBitrateBps;
    default: return kVideoQualityHighMaxBitrateBps;
  }
}

int MaxPixels(MiniRtcVideoQuality quality);
int EffectivePixels(MiniRtcVideoQuality quality, int width, int height);

double ScreenScale(int fps);
MiniRtcVideoBitrateEstimate ScreenRates(int pixels, int fps);

int RealtimeRate(int pixels);
int64_t RealtimePixels(int bitrate_bps);

}  // namespace minirtc::video_bitrate

namespace minirtc {
using video_bitrate::MaxBitrateBpsForVideoQuality;
}  // namespace minirtc

#endif
