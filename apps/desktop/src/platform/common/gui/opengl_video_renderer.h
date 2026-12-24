#ifndef CROSSDESK_GUI_PLATFORM_OPENGL_VIDEO_RENDERER_H_
#define CROSSDESK_GUI_PLATFORM_OPENGL_VIDEO_RENDERER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "platform/video_renderer.h"

namespace crossdesk {

// NV12 underlay for Slint's FemtoVG OpenGL renderer on Windows and Linux.
// MiniRTC submits cross-platform native NV12 descriptors or tightly packed CPU
// fallback frames from its decode callback thread. CUDA frames rotate through
// fenced OpenGL upload resources; CPU descriptors expose their planes without
// an intermediate queue copy. Superseded pending frames are discarded so the
// newest decoded frame is always presented first.
class OpenGlVideoRenderer final : public VideoRenderer {
public:
  OpenGlVideoRenderer();
  ~OpenGlVideoRenderer() override;

  OpenGlVideoRenderer(const OpenGlVideoRenderer &) = delete;
  OpenGlVideoRenderer &operator=(const OpenGlVideoRenderer &) = delete;

  // These methods must run while Slint's OpenGL context is current, from the
  // RenderingSetup and RenderingTeardown notifier states respectively.
  bool Setup();
  void Teardown();
#if defined(_WIN32)
  // Called with the window's GL context current, including idle repaints.
  void SetWindowMoving(bool moving);

  // Windows D3D11 Flip Model DirectScanout & windowed Flip hooks driven by
  // SlintVideoPresenter.
  void SetDirectScanoutAllowed(bool allowed) override;
  bool IsDirectScanoutActive() const override;
  void SetWindowedD3D11Allowed(bool allowed, int x = 0, int y = 0,
                               int width = 0, int height = 0,
                               int corner_radius = 0);
  void SetWindowedControlHandleRequired(bool required);
  void SetWindowedControlHandle(bool visible, int x, int y, int size,
                                bool docked_left, bool idle, float opacity);
  bool IsWindowedD3D11Active() const;
  bool IsD3D11PresentationActive() const;
  void UpdateDirectScanoutStatsOverlay(
      const DirectScanoutStatsOverlay &overlay) override;
  bool AttachDirectScanoutHost(void *hwnd,
                               std::function<void()> dirty_callback);
  void DetachDirectScanoutHost();
  void SyncDirectScanoutUi(bool window_visible);
  void SyncDirectScanoutUi(bool window_visible, int fallback_video_x,
                           int fallback_video_y, int fallback_video_width,
                           int fallback_video_height, int corner_radius,
                           bool window_moving_or_resizing);
  bool HasDirectScanoutPendingUpdate() const;
  RenderOutcome PollDirectScanoutOutcome(int *presented_frames);
  // Transparent clear for the WGL surface while windowed D3D11 owns the video
  // rect and Slint repaints its titlebar / chrome above it. For ChildHwndFlip,
  // scissors strictly to the top titlebar band [0, top_inset_pixels] so the
  // underlying WGL video frame is preserved without a 1-frame black flash.
  void ClearForExternalVideoUnderlay(int target_width, int target_height,
                                     int top_inset_pixels = 0);
#endif
  void SetControlHandleOverlay(const ControlHandleOverlay &overlay) override;
  void SetLowLatencyMode(bool enabled) override;
  void SetRenderSharpnessMode(RenderSharpnessMode mode) override;
  void SetRenderScaleMode(RenderScaleMode mode) override;
  bool IsLocalDisplayHdrCapable() const override;
  bool IsHdrOutputActive() const override;
  bool IsReceivingHdrContent() const override;
  bool IsReady() const override;
  bool IsActive() const override;
  bool HasPendingFrame(std::string_view remote_id) const;
  // Visibility can change without a GL callback. Limit the queue to the
  // latest snapshot then trim completed uploads only with the context current.
  void SetSuspended(bool suspended);
  void TrimIdleUploads();

  // Only the selected stream is queued for upload. Frames for other tabs are
  // retained by GuiRuntime at a throttled rate for thumbnail/tab restoration.
  bool SetSelectedStream(std::string remote_id) override;
  void DiscardStream(std::string_view remote_id) override;

  // Thread-safe; called from MiniRTC's decode callback thread.
  SubmitResult SubmitNv12(std::string_view remote_id, const uint8_t *data,
                          size_t size, int width, int height,
                          VideoLatencyFrame timing = {}) override;
  SubmitResult SubmitCachedNv12(std::string_view remote_id, const uint8_t *data,
                                size_t size, int width, int height,
                                VideoLatencyFrame timing = {}) override;
  SubmitResult SubmitNv12WithColor(std::string_view remote_id,
                                   const uint8_t *data, size_t size, int width,
                                   int height, VideoColorSpace color,
                                   VideoLatencyFrame timing = {}) override;
  SubmitResult SubmitCachedNv12WithColor(
      std::string_view remote_id, const uint8_t *data, size_t size, int width,
      int height, VideoColorSpace color,
      VideoLatencyFrame timing = {}) override;
  SubmitResult SubmitNativeFrame(std::string_view remote_id,
                                 const MiniRtcNativeVideoFrame &frame,
                                 VideoLatencyFrame timing = {}) override;

  // Draws below Slint while its OpenGL context is current. All dimensions are
  // physical pixels in the window client area. corner_radius_pixels clips the
  // underlay to Slint's custom rounded window surface.
  RenderOutcome RenderLatest(std::string_view remote_id, int target_width,
                             int target_height, int top_inset_pixels,
                             int corner_radius_pixels, bool transparent_top_inset = false);

  // Used during disconnect cleanup so thumbnail generation does not require a
  // second per-frame CPU copy during normal playback.
  bool CopyLatestNv12(std::string_view remote_id,
                      std::vector<unsigned char> *output, int *width,
                      int *height) const override;

private:
  SubmitResult SubmitNv12Internal(std::string_view remote_id,
                                  const uint8_t *data, size_t size, int width,
                                  int height, bool live, VideoColorSpace color,
                                  VideoLatencyFrame timing);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace crossdesk

#endif // CROSSDESK_GUI_PLATFORM_OPENGL_VIDEO_RENDERER_H_
