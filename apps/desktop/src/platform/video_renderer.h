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
    bool operator==(const VideoColorSpace& other) const {
      return full_range == other.full_range && bt709 == other.bt709;
    }
  };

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

  // Allows or disallows direct-to-display scanout bypass when fullscreen with
  // no active UI overlays (e.g. macOS Metal direct scanout or Windows D3D11
  // Flip Model DirectScanout). Defaults to false.
  virtual void SetDirectScanoutAllowed(bool /*allowed*/) {}
  virtual bool IsDirectScanoutActive() const { return false; }
  virtual void UpdateDirectScanoutStatsOverlay(
      const DirectScanoutStatsOverlay& /*overlay*/) {}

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
