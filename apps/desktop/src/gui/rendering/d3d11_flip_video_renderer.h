#ifndef CROSSDESK_GUI_RENDERING_D3D11_FLIP_VIDEO_RENDERER_H_
#define CROSSDESK_GUI_RENDERING_D3D11_FLIP_VIDEO_RENDERER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "platform/video_renderer.h"
#include "rendering/video_latency.h"

namespace crossdesk {

namespace d3d11_flip {

enum class InputPixelFormat : uint32_t {
  Nv12BiPlanar = 0,
  Ayuv444 = 1,
  BgraRgb = 2,
};

enum class FilterMode : uint32_t {
  Linear = 0,
  PointNearest = 1,
  CatmullRomCas = 2,
  Lanczos2Downscale = 3,
};

struct PresentationGeometry {
  int viewport_x = 0;
  int viewport_y = 0;
  int viewport_width = 0;
  int viewport_height = 0;
  bool full_cover = false;
  FilterMode filter_mode = FilterMode::Linear;
  float upscale_sharpness = 0.0f;
};

struct UvCropRect {
  float origin_u = 0.0f;
  float origin_v = 0.0f;
  float scale_u = 1.0f;
  float scale_v = 1.0f;
};

struct RgbFloat {
  float r = 0.0f;
  float g = 0.0f;
  float b = 0.0f;
};

struct YuvFloat {
  float y = 0.0f;
  float u = 0.0f;
  float v = 0.0f;
};

struct PresentSyncParams {
  uint32_t sync_interval = 1;
  uint32_t flags = 0;
};

constexpr uint32_t kDxgiPresentAllowTearingFlag = 0x00000200u;

struct StatsCardMetrics {
  float pad_x = 12.0f;
  float pad_y = 9.0f;
  float header_height = 18.0f;
  float header_gap = 7.0f;
  float row_height = 18.0f;
  float row_spacing = 2.0f;
  float column_gap = 14.0f;
  float min_width = 176.0f;
  float max_width = 280.0f;
  float max_height = 240.0f;
  float corner_radius = 10.0f;
  float dot_size = 7.0f;
  float dot_gap = 6.0f;
  float badge_pad_x = 5.0f;
  float badge_gap = 8.0f;
  float label_font_size = 11.5f;
  float value_font_size = 11.5f;
  float header_font_size = 12.0f;
  float badge_font_size = 10.0f;
};

struct StatsCardRect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

bool IsWindows10FlipBuild(uint32_t major, uint32_t minor, uint32_t build);

PresentationGeometry ComputePresentationGeometry(int source_width,
                                                 int source_height,
                                                 int target_width,
                                                 int target_height);

UvCropRect ComputeUvCropRect(uint32_t texture_width, uint32_t texture_height,
                             uint32_t crop_x, uint32_t crop_y,
                             uint32_t visible_width, uint32_t visible_height);

RgbFloat YuvToRgb(float y, float u, float v, bool full_range, bool bt709);

// Unpacks DXGI_FORMAT_AYUV sampled via DXGI_FORMAT_R8G8B8A8_UNORM:
// word 0xAAYYUUVV maps in little-endian to R=V (Cr), G=U (Cb), B=Y (Luma).
YuvFloat UnpackAyuv444(float r, float g, float b, float a);

void EvalCatmullRomWeights(float f, float out_weights[4]);

float CasSharpenLuma(float center, float top, float bottom, float left,
                     float right, float detail);

float EvalLanczos2(float x);

PresentSyncParams ComputePresentParams(bool low_latency_mode,
                                       bool tearing_supported,
                                       bool swapchain_allows_tearing,
                                       bool warmup_hidden_present);

StatsCardMetrics GetStatsCardMetrics(bool compact);

StatsCardRect ComputeStatsCardAnchorRect(int host_screen_left,
                                         int host_screen_top,
                                         int host_client_width,
                                         int host_client_height,
                                         int card_width, int card_height,
                                         float dpi_scale);

// Pure gating and recovery state machine for Windows DirectScanout Flip Model.
class DirectScanoutStateMachine {
 public:
  static constexpr int kMaxDeviceLostRetries = 3;

  void SetSupported(bool supported) noexcept;
  void SetAttached(bool attached) noexcept;
  void SetVisible(bool visible) noexcept;
  void SetHostForeground(bool foreground) noexcept;
  void SetAllowed(bool allowed) noexcept;
  void SetStatsOverlayState(bool visible, bool has_content) noexcept;

  // Marks that at least one frame has been rendered to the hidden child
  // swapchain so the child HWND can be revealed without a black flash.
  void OnFirstFramePresented() noexcept;

  // Records a DXGI_ERROR_DEVICE_REMOVED / DXGI_ERROR_DEVICE_RESET fault.
  // Immediately leaves active direct scanout for instant WGL fallback.
  // Returns true if automatic recovery retries remain.
  bool OnDeviceLost() noexcept;

  // Permanently disables DirectScanout for this renderer instance (e.g. Flip
  // Model swapchain creation unsupported on the current adapter/driver).
  void MarkPermanentlyDisabled() noexcept;

  bool IsSupported() const noexcept { return supported_; }
  bool IsAttached() const noexcept { return attached_; }
  bool IsVisible() const noexcept { return visible_; }
  bool IsAllowed() const noexcept { return allowed_; }
  bool IsHostForeground() const noexcept { return host_foreground_; }
  bool IsPermanentlyDisabled() const noexcept { return permanently_disabled_; }
  int DeviceLostCount() const noexcept { return device_lost_count_; }

  bool ShouldAcceptFrames() const noexcept;
  bool IsWarmingUp() const noexcept;
  bool IsActive() const noexcept;
  bool ShouldShowStatsOverlay() const noexcept;

 private:
  bool supported_ = false;
  bool attached_ = false;
  bool visible_ = false;
  bool host_foreground_ = false;
  bool allowed_ = false;
  bool first_frame_ready_ = false;
  bool permanently_disabled_ = false;
  bool stats_overlay_requested_ = false;
  bool stats_overlay_has_content_ = false;
  int device_lost_count_ = 0;
};

}  // namespace d3d11_flip

#if defined(_WIN32)

// Windows-native D3D11 Flip Model DirectScanout renderer (Route 1B).
//
// Mounts a hidden WS_CHILD window over the Slint stream host HWND and only
// activates during unoccluded fullscreen / game-mode DirectScanout. All mouse
// input passes through to the parent Slint window via WM_NCHITTEST ->
// HTTRANSPARENT, and any UI overlay, focus loss, or device-lost event
// immediately hides the child HWND for zero-flicker WGL OpenGL fallback.
class D3D11FlipVideoRenderer {
 public:
  D3D11FlipVideoRenderer();
  ~D3D11FlipVideoRenderer();

  D3D11FlipVideoRenderer(const D3D11FlipVideoRenderer&) = delete;
  D3D11FlipVideoRenderer& operator=(const D3D11FlipVideoRenderer&) = delete;

  static bool IsFlipModelSupported();

  // UI-thread lifecycle. |parent_hwnd| is a Win32 HWND kept opaque here.
  bool Attach(void* parent_hwnd, std::function<void()> dirty_callback);
  void Detach();
  bool IsAttached() const;

  bool SetSelectedStream(std::string remote_id);
  void DiscardStream(std::string_view remote_id);

  void SetLowLatencyMode(bool enabled);
  void SetDirectScanoutAllowed(bool allowed);
  bool IsDirectScanoutActive() const;
  // True while DirectScanout is warming up or actively presenting.
  bool ShouldAcceptFrames() const;

  void UpdateDirectScanoutStatsOverlay(
      const VideoRenderer::DirectScanoutStatsOverlay& overlay);

  // UI-thread synchronization for child HWND visibility/size, fullscreen
  // SetWindowRgn bypass, layered stats overlay, and device-lost fallback.
  // Returns true when this call transitioned out of an active/visible
  // DirectScanout state (including render-thread device-lost self-exit).
  bool SyncOnUiThread(bool window_visible);
  bool HasPendingUiUpdate() const;

  // Polls the latest committed outcome and drains unique frames presented on
  // the dedicated D3D11 render thread since the previous call.
  VideoRenderer::RenderOutcome PollOutcome(int* presented_frames);

  // Thread-safe frame submissions (called from MiniRTC decode callback thread
  // or UI cached-frame seeding).
  VideoRenderer::SubmitResult SubmitNv12(
      std::string_view remote_id, const uint8_t* data, size_t size, int width,
      int height, bool live, VideoRenderer::VideoColorSpace color,
      VideoLatencyFrame timing = {});
  VideoRenderer::SubmitResult SubmitNativeFrame(
      std::string_view remote_id, const MiniRtcNativeVideoFrame& frame,
      VideoLatencyFrame timing = {});

  // Seeds the mailbox from the fallback renderer's retained latest frame when
  // entering DirectScanout on a static remote desktop.
  bool SeedFromNv12(std::string_view remote_id, const uint8_t* data,
                    size_t size, int width, int height,
                    VideoRenderer::VideoColorSpace color,
                    VideoLatencyFrame timing = {});
  bool SeedFromNativeFrame(std::string_view remote_id,
                           const MiniRtcNativeVideoFrame& frame,
                           VideoLatencyFrame timing = {});

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

#endif  // defined(_WIN32)

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_RENDERING_D3D11_FLIP_VIDEO_RENDERER_H_
