#ifndef CROSSDESK_GUI_PLATFORM_VIDEO_RENDERER_H_
#define CROSSDESK_GUI_PLATFORM_VIDEO_RENDERER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minirtc.h"
#include "rendering/video_geometry.h"
#include "rendering/video_latency.h"

namespace crossdesk {

// Platform-independent contract for the native stream video renderer.
//
// Frame submission and snapshot methods may be called from MiniRTC callback
// threads. Surface setup, rendering and teardown remain backend-specific and
// are driven by the Slint presentation module on the UI thread.
class VideoRenderer {
public:
  enum class SubmitResult {
    submitted,
    not_selected,
    dropped,
    failed,
  };

  enum class RenderResult {
    rendered,
    idle,
    empty,
    failed,
  };

  struct RenderOutcome {
    RenderResult result = RenderResult::failed;
    int width = 0;
    int height = 0;
    uint64_t sequence = 0;
  };

  struct VideoColorSpace {
    bool full_range = false;
    bool bt709 = false;
    bool bt2020 = false;
    bool pq_st2084 = false;
    bool hlg = false;
    bool bit_depth_10 = false;
    float max_cll_nits = 0.0f;
    float max_fall_nits = 0.0f;
    float max_mastering_luminance_nits = 0.0f;
    float min_mastering_luminance_nits = 0.0f;

    bool IsHdr() const noexcept { return pq_st2084 || hlg; }

    bool operator==(const VideoColorSpace& other) const {
      return full_range == other.full_range && bt709 == other.bt709 &&
             bt2020 == other.bt2020 && pq_st2084 == other.pq_st2084 &&
             hlg == other.hlg && bit_depth_10 == other.bit_depth_10 &&
             max_cll_nits == other.max_cll_nits &&
             max_fall_nits == other.max_fall_nits &&
             max_mastering_luminance_nits ==
                 other.max_mastering_luminance_nits &&
             min_mastering_luminance_nits ==
                 other.min_mastering_luminance_nits;
    }
  };

  static inline VideoColorSpace ColorSpaceFromMiniRtc(
      const MiniRtcNativeVideoFrame* native) noexcept {
    VideoColorSpace out{};
    if (!native) return out;
    MiniRtcVideoColorSpace cs = MiniRtcNativeVideoFrameGetColorSpace(native);
    // Fallback to payload-specific HDR fields if top-level metadata was left at
    // default zeros on a P010 descriptor.
    if (native->type == MiniRtcNativeVideoFrameD3D11DecodedP010 &&
        cs.matrix == MiniRtcColorMatrixBt601 &&
        cs.transfer == MiniRtcColorTransferSdr &&
        cs.range == MiniRtcColorRangeLimited) {
      cs.range = native->payload.d3d11_decoded_p010.full_range
                     ? MiniRtcColorRangeFull
                     : MiniRtcColorRangeLimited;
      cs.matrix = native->payload.d3d11_decoded_p010.color_matrix;
      cs.transfer = native->payload.d3d11_decoded_p010.color_transfer;
    } else if (native->type == MiniRtcNativeVideoFrameCudaP010 &&
               cs.matrix == MiniRtcColorMatrixBt601 &&
               cs.transfer == MiniRtcColorTransferSdr &&
               cs.range == MiniRtcColorRangeLimited) {
      cs.range = native->payload.cuda_p010.full_range
                     ? MiniRtcColorRangeFull
                     : MiniRtcColorRangeLimited;
      cs.matrix = native->payload.cuda_p010.color_matrix;
      cs.transfer = native->payload.cuda_p010.color_transfer;
    }
    out.full_range = (cs.range == MiniRtcColorRangeFull);
    out.bt709 = (cs.matrix == MiniRtcColorMatrixBt709);
    out.bt2020 = (cs.matrix == MiniRtcColorMatrixBt2020);
    out.pq_st2084 = (cs.transfer == MiniRtcColorTransferPqSt2084);
    out.hlg = (cs.transfer == MiniRtcColorTransferHlg);
    out.bit_depth_10 = (cs.bit_depth == MiniRtcVideoBitDepth10);
    if (cs.hdr_metadata.valid) {
      out.max_cll_nits = static_cast<float>(cs.hdr_metadata.max_cll);
      out.max_fall_nits = static_cast<float>(cs.hdr_metadata.max_fall);
      out.max_mastering_luminance_nits =
          static_cast<float>(cs.hdr_metadata.max_display_mastering_luminance);
      out.min_mastering_luminance_nits =
          static_cast<float>(cs.hdr_metadata.min_display_mastering_luminance) *
          0.0001f;
    }
    return out;
  }

  struct DirectScanoutStatsOverlay {
    enum class Style {
      Translucent = 0,
      Transparent = 1,
    };

    enum class Tone {
      Neutral = 0,
      Good,
      Warning,
      Danger,
      Accent,
    };

    bool visible = false;
    Style style = Style::Translucent;
    bool compact = false;
    // Optional compact header line (e.g. connection mode + status dot + Direct badge).
    std::string header_text;
    Tone header_tone = Tone::Neutral;
    std::string header_badge;
    std::vector<std::pair<std::string, std::string>> rows;
    // Optional per-row value semantic tone matching rows[i] (defaults to Neutral).
    std::vector<Tone> row_tones;
    bool operator==(const DirectScanoutStatsOverlay& other) const {
      return visible == other.visible && style == other.style &&
             compact == other.compact && header_text == other.header_text &&
             header_tone == other.header_tone &&
             header_badge == other.header_badge && rows == other.rows &&
             row_tones == other.row_tones;
    }
    bool operator!=(const DirectScanoutStatsOverlay& other) const {
      return !(*this == other);
    }
  };

  // Collapsed floating control handle mirror rendered above DirectScanout /
  // Flip surfaces so the toolbar button remains visible while passing 100% of
  // hover/click input through to Slint. Coordinates and diameter are in
  // host-window client physical pixels (Slint logical coordinates * scale).
  struct ControlHandleOverlay {
    bool visible = false;
    int x = 0;
    int y = 0;
    int size = 0;
    bool docked_left = true;
    bool idle = false;
    float opacity = 1.0f;
    // Backing scale factor used to derive x/y/size from Slint logical points.
    // When <= 0, backends that work in points (macOS) query backingScaleFactor.
    float scale_factor = 0.0f;

    bool IsValid() const noexcept { return visible && size >= 8; }

    bool operator==(const ControlHandleOverlay& other) const noexcept {
      return visible == other.visible && x == other.x && y == other.y &&
             size == other.size && docked_left == other.docked_left &&
             idle == other.idle && opacity == other.opacity &&
             scale_factor == other.scale_factor;
    }

    bool operator!=(const ControlHandleOverlay& other) const noexcept {
      return !(*this == other);
    }
  };

  virtual ~VideoRenderer() = default;

  virtual bool IsReady() const = 0;

  // True only while the renderer can accept and present native frames. Metal
  // additionally requires attachment to an AppKit view; OpenGL requires an
  // active Slint rendering context.
  virtual bool IsActive() const = 0;

  virtual bool SetSelectedStream(std::string remote_id) = 0;
  virtual void DiscardStream(std::string_view remote_id) = 0;

  // Enables or disables low-latency presentation mode (e.g. disabling VSync
  // swap wait on Windows OpenGL during game/low-latency sessions).
  virtual void SetLowLatencyMode(bool /*enabled*/) {}

  // Configures fractional-upscale text sharpening (Off / Standard / TextEnhance).
  virtual void SetRenderSharpnessMode(RenderSharpnessMode /*mode*/) {}

  // Configures display viewport scaling mode (Fit / Integer / Original).
  virtual void SetRenderScaleMode(RenderScaleMode /*mode*/) {}

  // Allows or disallows direct-to-display scanout bypass when fullscreen with
  // no active UI overlays (e.g. macOS Metal direct scanout or Windows D3D11
  // Flip Model DirectScanout). Defaults to false.
  virtual void SetDirectScanoutAllowed(bool /*allowed*/) {}
  virtual bool IsDirectScanoutActive() const { return false; }
  virtual void UpdateDirectScanoutStatsOverlay(
      const DirectScanoutStatsOverlay& /*overlay*/) {}
  virtual void SetControlHandleOverlay(const ControlHandleOverlay& /*overlay*/) {}

  // True when the local display currently hosting this renderer supports
  // native HDR output (macOS EDR headroom > 1.0 or Windows HDR10 display).
  virtual bool IsLocalDisplayHdrCapable() const { return false; }
  // True when actively presenting native HDR output (macOS RGBA16Float EDR or
  // Windows D3D11 Flip R10G10B10A2 + G2084_NONE_P2020).
  virtual bool IsHdrOutputActive() const { return false; }
  // True when the most recently presented frame carried HDR (PQ/HLG) content.
  virtual bool IsReceivingHdrContent() const { return false; }

  virtual SubmitResult SubmitNv12(std::string_view remote_id,
                                  const uint8_t* data, size_t size, int width,
                                  int height,
                                  VideoLatencyFrame timing = {}) = 0;
  virtual SubmitResult SubmitCachedNv12(std::string_view remote_id,
                                        const uint8_t* data, size_t size,
                                        int width, int height,
                                        VideoLatencyFrame timing = {}) = 0;
  // Color-tagged variants preserving BT.709 / Full Range metadata for GPU
  // renderers while keeping default forwarding for software/legacy backends.
  virtual SubmitResult SubmitNv12WithColor(std::string_view remote_id,
                                           const uint8_t* data, size_t size,
                                           int width, int height,
                                           VideoColorSpace /*color*/,
                                           VideoLatencyFrame timing = {}) {
    return SubmitNv12(remote_id, data, size, width, height, timing);
  }
  virtual SubmitResult SubmitCachedNv12WithColor(
      std::string_view remote_id, const uint8_t* data, size_t size, int width,
      int height, VideoColorSpace /*color*/, VideoLatencyFrame timing = {}) {
    return SubmitCachedNv12(remote_id, data, size, width, height, timing);
  }
  // Retains a platform-native decoded frame when the backend supports its
  // storage and handle types. Unsupported backends keep the default fallback.
  virtual SubmitResult SubmitNativeFrame(std::string_view,
                                         const MiniRtcNativeVideoFrame&,
                                         VideoLatencyFrame = {}) {
    return SubmitResult::failed;
  }

  virtual bool CopyLatestNv12(std::string_view remote_id,
                              std::vector<unsigned char>* output, int* width,
                              int* height) const = 0;
};

// Exactly one factory implementation is linked for the target platform.
std::unique_ptr<VideoRenderer> CreateVideoRenderer();

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_PLATFORM_VIDEO_RENDERER_H_
