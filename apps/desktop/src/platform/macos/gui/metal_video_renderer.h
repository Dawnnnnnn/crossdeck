#ifndef CROSSDESK_GUI_PLATFORM_METAL_VIDEO_RENDERER_H_
#define CROSSDESK_GUI_PLATFORM_METAL_VIDEO_RENDERER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "platform/video_renderer.h"

namespace crossdesk {

// Apply the stream titlebar to a detached display, including software-rendered windows.
bool ConfigureDetachedDisplayTab(void* slint_view, const std::string& label,
                                 const std::string& full_name, const std::string& fullscreen_label);
void ToggleMacDisplayWindowFullscreen(void* slint_view);

// Installs a process-wide NSWorkspaceDidWakeNotification observer on first
// call and returns true once per macOS system wake since the previous check.
bool ConsumeMacSystemWake();

// macOS video compositor used by CrossDeck. VideoToolbox CVPixelBuffers
// (4:2:0 NV12, 4:4:4 bi-planar, BGRA, and packed 4:4:4) are sampled directly
// through CVMetalTextureCache / Metal; packed CPU NV12 remains a fallback for
// software decoding and cached snapshots. AppKit attachment and rendering are
// main-thread operations, while frame submission is safe from MiniRTC's decode
// callback thread.
class MacMetalVideoRenderer final : public VideoRenderer {
 public:
  MacMetalVideoRenderer();
  ~MacMetalVideoRenderer() override;

  MacMetalVideoRenderer(const MacMetalVideoRenderer&) = delete;
  MacMetalVideoRenderer& operator=(const MacMetalVideoRenderer&) = delete;

  bool IsReady() const override;
  bool IsActive() const override;

  // The selected stream is the only stream uploaded. Frames for background
  // tabs are intentionally dropped to avoid wasting memory bandwidth.
  bool SetSelectedStream(std::string remote_id) override;
  void DiscardStream(std::string_view remote_id) override;

  // Allows bypassing WindowServer composition via Direct-to-Display hardware
  // scanout when fullscreen with no active Slint overlay. Defaults to false.
  void SetDirectScanoutAllowed(bool allowed) override;
  bool IsDirectScanoutActive() const override;
  void SetRenderSharpnessMode(RenderSharpnessMode mode) override;
  void SetRenderScaleMode(RenderScaleMode mode) override;
  void UpdateDirectScanoutStatsOverlay(
      const DirectScanoutStatsOverlay& overlay) override;
  void SetControlHandleOverlay(const ControlHandleOverlay& overlay) override;
  bool IsLocalDisplayHdrCapable() const override;
  bool IsHdrOutputActive() const override;
  bool IsReceivingHdrContent() const override;
  bool IsMetalDisplayLinkActive() const;

  // Copies one tightly packed NV12 frame into a free shared Metal slot.
  SubmitResult SubmitNv12(std::string_view remote_id, const uint8_t* data,
                          size_t size, int width, int height,
                          VideoLatencyFrame timing = {}) override;

  // Retains an IOSurface-backed VideoToolbox CVPixelBuffer until the Metal
  // command buffer using it has completed.
  SubmitResult SubmitNativeFrame(std::string_view remote_id,
                                 const MiniRtcNativeVideoFrame& frame,
                                 VideoLatencyFrame timing = {}) override;

  // Seeds a newly selected stream from its retained CPU snapshot without
  // replacing a newer decoded frame that is already queued or rendering.
  SubmitResult SubmitCachedNv12(std::string_view remote_id, const uint8_t* data,
                                size_t size, int width, int height,
                                VideoLatencyFrame timing = {}) override;

  SubmitResult SubmitNv12WithColor(std::string_view remote_id,
                                   const uint8_t* data, size_t size, int width,
                                   int height, VideoColorSpace color,
                                   VideoLatencyFrame timing = {}) override;

  SubmitResult SubmitCachedNv12WithColor(
      std::string_view remote_id, const uint8_t* data, size_t size, int width,
      int height, VideoColorSpace color,
      VideoLatencyFrame timing = {}) override;

  // Presents video beneath Slint. The main window also installs its tab controls.
  // |slint_view| is an NSView* kept opaque so this header remains valid C++.
  bool Attach(void* slint_view, std::function<void()> drawable_ready = {},
              bool main_window = true);
  void Detach();
  bool IsAttached() const;
  // Install the monitor selectors in the existing AppKit titlebar accessory.
  void SetDisplayTabs(const std::vector<std::string>& labels,
                      const std::vector<std::string>& full_names, int selected,
                      bool can_open, const std::string& open_label,
                      const std::string& open_help,
                      std::function<void(int, bool)> activate);
  void SetSelectedDisplayTab(int selected);
  struct DisplayTabHover {
    float x = -1;
    float y = 0;
    // A visible hint with no label index belongs to the open-window button.
    int label_index = -1;
  };
  DisplayTabHover HoveredDisplayTab() const;

  // Cheap main-thread geometry check used by the UI frame timer. New decoded
  // frames are tracked by GuiRuntime's dirty flag; this covers native resize,
  // scale, stream selection, and retry work without a full session sync.
  bool NeedsSurfaceRedraw() const;

  // Updates main-thread geometry/visibility and schedules off-main-thread
  // presentation for |remote_id|. top_inset_points reserves Slint's tab strip
  // above the native video surface. Returns the latest committed outcome for
  // |remote_id| without blocking the AppKit main thread on nextDrawable.
  RenderOutcome RenderLatest(std::string_view remote_id,
                             double top_inset_points);

  // Drains the count of unique video frames committed since the previous call
  // so presentation FPS stays accurate when frames complete off the UI thread.
  int TakePresentedFrameCount();

  // Used only when a session closes, so thumbnail generation does not require
  // a second per-frame CPU copy during normal playback.
  bool CopyLatestNv12(std::string_view remote_id,
                      std::vector<unsigned char>* output, int* width,
                      int* height) const override;

 private:
  SubmitResult SubmitNv12Internal(std::string_view remote_id,
                                  const uint8_t* data, size_t size, int width,
                                  int height, bool replace_pending,
                                  VideoColorSpace color,
                                  VideoLatencyFrame timing);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_PLATFORM_METAL_VIDEO_RENDERER_H_
