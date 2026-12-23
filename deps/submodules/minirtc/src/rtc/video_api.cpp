#include "minirtc.h"

#include <algorithm>

#include "resolution_adapter/video_bitrate.h"

MiniRtcVideoBitrateEstimate MiniRtcEstimateVideoBitrate(
    MiniRtcVideoContentType content_type, MiniRtcVideoQuality quality,
    int width, int height, int frame_rate) {
  if (static_cast<unsigned>(quality) >
          static_cast<unsigned>(MiniRtcVideoQualityOriginal) ||
      width < 0 || height < 0 || (width == 0) != (height == 0) || frame_rate <= 0)
    return {};

  const int pixels = minirtc::video_bitrate::EffectivePixels(quality, width, height);
  switch (content_type) {
    case MiniRtcVideoContentTypeScreenContent: {
      auto estimate = minirtc::video_bitrate::ScreenRates(pixels, frame_rate);
      const int quality_cap =
          minirtc::video_bitrate::MaxBitrateBpsForVideoQuality(quality);
      estimate.maximum_bps = (std::min)(estimate.maximum_bps, quality_cap);
      estimate.recommended_bps =
          (std::min)(estimate.recommended_bps, estimate.maximum_bps);
      return estimate;
    }
    case MiniRtcVideoContentTypeRealtimeVideo:
      return {minirtc::video_bitrate::RealtimeRate(pixels), 0};
    default:
      return {};
  }
}
