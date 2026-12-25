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
  P010BiPlanar = 3,
};

enum class ColorMatrix : uint32_t {
  Bt601 = 0,
  Bt709 = 1,
  Bt2020 = 2,
};

enum class ColorTransfer : uint32_t {
  Sdr = 0,
  PqSt2084 = 1,
  Hlg = 2,
};

enum class SwapChainColorMode : uint32_t {
  SdrBgra8 = 0,
  Hdr10Rgb10A2 = 1,
};

enum class MacEdrLayerMode : uint32_t {
  SdrBgra8 = 0,
  EdrRgba16Float = 1,
};

struct HdrToneMapParams {
  float content_peak_nits = 1000.0f;
  float target_peak_nits = 203.0f;
};

enum class FilterMode : uint32_t {
  Linear = 0,
  PointNearest = 1,
  CatmullRomCas = 2,
  Lanczos2Downscale = 3,
};

enum class PresentationMode : uint32_t {
  Disabled = 0,
  WindowedFlip = 1,
  FullscreenDirectScanout = 2,
};

enum class WindowedSurfaceBackend : uint32_t {
  None = 0,
  DirectComposition = 1,
  ChildHwndFlip = 2,
};

enum class DCompEnvPreference : uint32_t {
  Auto = 0,
  ForceDisable = 1,
  ForceEnable = 2,
};

struct WindowedSurfaceRect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  int corner_radius = 0;

  bool IsValid() const noexcept { return width >= 16 && height >= 16; }

  bool operator==(const WindowedSurfaceRect& other) const noexcept {
    return x == other.x && y == other.y && width == other.width &&
           height == other.height && corner_radius == other.corner_radius;
  }

  bool operator!=(const WindowedSurfaceRect& other) const noexcept {
    return !(*this == other);
  }
};

struct DCompProbeInput {
  bool os_supports_flip = false;
  bool windowed_enabled = true;
  bool dwm_composition_enabled = false;
  bool dcomp_dll_available = false;
  bool host_has_no_redirection_bitmap = false;
  bool host_is_layered = false;
  int wgl_alpha_bits = 0;
  bool dcomp_runtime_failed = false;
  DCompEnvPreference dcomp_preference = DCompEnvPreference::Auto;
};

struct DCompProbeDecision {
  WindowedSurfaceBackend backend = WindowedSurfaceBackend::None;
  bool host_transparent_composition_ready = false;
  const char* reason = "disabled";
};

struct WindowedControlHandleState {
  bool visible = false;
  int x = 0;
  int y = 0;
  int size = 0;
  bool docked_left = true;
  bool idle = false;
  float opacity = 1.0f;

  bool IsValid() const noexcept { return visible && size >= 8; }

  bool operator==(const WindowedControlHandleState& other) const noexcept {
    return visible == other.visible && x == other.x && y == other.y &&
           size == other.size && docked_left == other.docked_left &&
           idle == other.idle && opacity == other.opacity;
  }

  bool operator!=(const WindowedControlHandleState& other) const noexcept {
    return !(*this == other);
  }
};

struct ControlHandleOverlayRect {
  int screen_x = 0;
  int screen_y = 0;
  int width = 0;
  int height = 0;
  int circle_offset_x = 0;
  int circle_offset_y = 0;
  int circle_size = 0;
  uint8_t alpha = 255;

  bool IsValid() const noexcept {
    return width > 0 && height > 0 && circle_size >= 8;
  }

  bool operator==(const ControlHandleOverlayRect& other) const noexcept {
    return screen_x == other.screen_x && screen_y == other.screen_y &&
           width == other.width && height == other.height &&
           circle_offset_x == other.circle_offset_x &&
           circle_offset_y == other.circle_offset_y &&
           circle_size == other.circle_size && alpha == other.alpha;
  }

  bool operator!=(const ControlHandleOverlayRect& other) const noexcept {
    return !(*this == other);
  }
};

struct ScissorRect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;

  bool IsValid() const noexcept { return width > 0 && height > 0; }

  bool operator==(const ScissorRect& other) const noexcept {
    return x == other.x && y == other.y && width == other.width &&
           height == other.height;
  }

  bool operator!=(const ScissorRect& other) const noexcept {
    return !(*this == other);
  }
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

struct MpoOverlayDiagnostics {
  bool probed = false;
  bool supports_overlays = false;
  bool is_composition_swapchain = false;
  bool present1_active = false;
  uint32_t output_width = 0;
  uint32_t output_height = 0;
};

constexpr uint32_t kDxgiPresentAllowTearingFlag = 0x00000200u;

// Evaluates whether non-empty DXGI_PRESENT_PARAMETERS dirty rectangles are
// legal for IDXGISwapChain1::Present1 (DXGI forbids partial dirty rects on
// FLIP_DISCARD, on the first present after creation/resize, or with
// DXGI_PRESENT_ALLOW_TEARING).
bool CanUsePresent1DirtyRects(bool is_flip_discard, bool presented_once,
                              bool allow_tearing_flag) noexcept;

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

PresentationGeometry ComputePresentationGeometry(
    int source_width, int source_height, int target_width, int target_height,
    RenderScaleMode scale_mode = RenderScaleMode::Fit,
    RenderSharpnessMode sharpness_mode = RenderSharpnessMode::Standard);

UvCropRect ComputeUvCropRect(uint32_t texture_width, uint32_t texture_height,
                             uint32_t crop_x, uint32_t crop_y,
                             uint32_t visible_width, uint32_t visible_height);

RgbFloat YuvToRgb(float y, float u, float v, bool full_range, bool bt709);

// ST.2084 PQ EOTF ([0..1] -> linear [0..1] where 1.0 == 10000 nits).
float EvalPqEotf(float pq) noexcept;
// ST.2084 PQ inverse EOTF / OETF (linear [0..1] -> PQ [0..1]).
float EvalPqOetf(float linear_norm) noexcept;
// ITU-R BT.2390 EETF soft-shoulder roll-off in PQ domain.
float EvalBt2390Eetf(float pq_value, float src_peak_nits,
                     float dst_peak_nits) noexcept;
// Reference 10-bit P010 (MSB-aligned R16_UNORM / RG16_UNORM) -> BT.2020/709/601
// -> PQ/HLG EOTF -> BT.2390 -> BT.709 -> sRGB [0..1] tone-mapping pipeline.
RgbFloat DecodeP010UnormToSdrRgb(float y_unorm16, float u_unorm16,
                                 float v_unorm16, bool full_range,
                                 ColorMatrix matrix, ColorTransfer transfer,
                                 HdrToneMapParams params = {}) noexcept;
// Reference BT.2020 PQ -> macOS Extended Linear BT.2020 EDR (1.0 == 203 nits).
RgbFloat ToneMapPqToEdrLinear2020(RgbFloat rgb_pq, float content_peak_nits,
                                  float edr_headroom) noexcept;
// Pure mode selection helpers for Windows HDR10 Flip SwapChain and macOS EDR.
SwapChainColorMode SelectSwapChainColorMode(
    bool frame_is_hdr, bool display_is_hdr,
    bool hdr10_swapchain_supported) noexcept;
MacEdrLayerMode SelectMacEdrLayerMode(bool frame_is_hdr,
                                      bool screen_edr_capable,
                                      bool hdr_pipeline_ready) noexcept;

// Pure state machine governing HDR10 SwapChain promotion, seamless fallback to
// SDR BGRA8 + shader BT.2390 tone-mapping, and monitor/device change recovery.
class HdrSwapChainStateMachine {
 public:
  void SetDisplayHdrCapable(bool capable) noexcept;
  void SetFrameIsHdr(bool is_hdr) noexcept;
  void OnHdr10SwapChainFailed() noexcept;
  void OnDisplayOrDeviceChanged() noexcept;

  bool IsDisplayHdrCapable() const noexcept { return display_hdr_capable_; }
  bool IsFrameHdr() const noexcept { return frame_is_hdr_; }
  bool IsHdr10SwapChainFailed() const noexcept { return hdr10_failed_; }

  SwapChainColorMode DesiredSwapChainMode() const noexcept;
  bool NeedsShaderToneMapToSdr() const noexcept;
  bool IsNativeHdrOutputActive() const noexcept;

 private:
  bool display_hdr_capable_ = false;
  bool frame_is_hdr_ = false;
  bool hdr10_failed_ = false;
};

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

PresentSyncParams ComputePresentParams(bool low_latency_mode,
                                       bool tearing_supported,
                                       bool swapchain_allows_tearing,
                                       bool warmup_hidden_present,
                                       bool is_composition_swapchain);

DCompProbeDecision EvaluateWindowedBackendProbe(
    const DCompProbeInput& input) noexcept;

WindowedSurfaceRect ComputeWindowedSurfaceRect(
    int client_width, int client_height,
    const WindowedSurfaceRect& requested_rect, int fallback_top_inset_px,
    int fallback_corner_radius_px) noexcept;

ControlHandleOverlayRect ComputeControlHandleOverlayRect(
    int host_screen_left, int host_screen_top,
    const WindowedSurfaceRect& video_rect,
    const WindowedControlHandleState& handle) noexcept;

// Computes the bottom-left-origin OpenGL glScissor box covering only the top
// titlebar band [0, top_inset_pixels] so ChildHwndFlip never erases the
// underlying WGL video frame.
ScissorRect ComputeOpenGlTopStripScissor(int target_width, int target_height,
                                         int top_inset_pixels) noexcept;

StatsCardMetrics GetStatsCardMetrics(bool compact);

StatsCardRect ComputeStatsCardAnchorRect(int host_screen_left,
                                         int host_screen_top,
                                         int host_client_width,
                                         int host_client_height,
                                         int card_width, int card_height,
                                         float dpi_scale);

// Pure 3-state gating and recovery state machine for Windows D3D11 Flip Model:
//   - Disabled (WGL OpenGL fallback)
//   - WindowedFlip (Channel 1: DComp composition or cropped WS_CHILD Flip Model)
//   - FullscreenDirectScanout (Channel 2: WS_CHILD Independent Flip + iFlip)
// Any mode or backend transition resets hidden warmup readiness so a frame at
// the new geometry/backend is always presented before revealing.
class DirectScanoutStateMachine {
 public:
  static constexpr int kMaxDeviceLostRetries = 3;

  void SetSupported(bool supported) noexcept;
  void SetWindowedSupported(bool supported) noexcept;
  void SetAttached(bool attached) noexcept;
  void SetVisible(bool visible) noexcept;
  void SetHostForeground(bool foreground) noexcept;
  void SetAllowed(bool allowed) noexcept;
  void SetWindowedAllowed(bool allowed) noexcept;
  void SetWindowedRectValid(bool valid) noexcept;
  void SetWindowedControlHandleRequired(bool required) noexcept;
  void SetWindowedControlHandleReady(bool ready) noexcept;
  void SetControlHandleAvailable(bool available) noexcept;
  void SetWindowMovingOrResizing(bool moving) noexcept;
  void SetWindowedBackend(WindowedSurfaceBackend backend) noexcept;
  void SetStatsOverlayState(bool visible, bool has_content) noexcept;

  // Marks that at least one frame has been rendered to the hidden surface so
  // it can be revealed without a black flash.
  void OnFirstFramePresented() noexcept;
  void OnFirstFramePresented(PresentationMode presented_mode,
                             WindowedSurfaceBackend presented_backend) noexcept;

  // Records a runtime DirectComposition failure (e.g. CreateTargetForHwnd,
  // CreateSwapChainForComposition, or Commit error). Latches permanent DComp
  // disable for this instance and degrades windowed mode to ChildHwndFlip.
  // Returns true if ChildHwndFlip windowed fallback remains available.
  bool OnDirectCompositionFailed() noexcept;

  // Records a DXGI_ERROR_DEVICE_REMOVED / DXGI_ERROR_DEVICE_RESET fault.
  // Immediately leaves active presentation for instant WGL fallback.
  // Returns true if automatic recovery retries remain.
  bool OnDeviceLost() noexcept;

  // Permanently disables D3D11 Flip presentation for this renderer instance.
  void MarkPermanentlyDisabled() noexcept;

  bool IsSupported() const noexcept { return supported_; }
  bool IsWindowedSupported() const noexcept { return windowed_supported_; }
  bool IsAttached() const noexcept { return attached_; }
  bool IsVisible() const noexcept { return visible_; }
  bool IsAllowed() const noexcept { return allowed_; }
  bool IsWindowedAllowed() const noexcept { return windowed_allowed_; }
  bool IsWindowedRectValid() const noexcept { return windowed_rect_valid_; }
  bool IsWindowedControlHandleRequired() const noexcept {
    return windowed_handle_required_;
  }
  bool IsWindowedControlHandleReady() const noexcept {
    return windowed_handle_ready_;
  }
  bool IsControlHandleAvailable() const noexcept {
    return control_handle_available_;
  }
  bool IsWindowMovingOrResizing() const noexcept {
    return window_moving_or_resizing_;
  }
  bool IsHostForeground() const noexcept { return host_foreground_; }
  bool IsPermanentlyDisabled() const noexcept { return permanently_disabled_; }
  bool IsDirectCompositionFailed() const noexcept { return dcomp_failed_; }
  int DeviceLostCount() const noexcept { return device_lost_count_; }
  WindowedSurfaceBackend WindowedBackend() const noexcept {
    return windowed_backend_;
  }

  PresentationMode DesiredMode() const noexcept;
  PresentationMode ActiveMode() const noexcept;

  bool ShouldAcceptFrames() const noexcept;
  bool IsWarmingUp() const noexcept;
  bool IsActive() const noexcept;
  bool IsFullscreenDirectScanoutActive() const noexcept;
  bool IsWindowedFlipActive() const noexcept;
  bool ShouldShowWindowedControlHandle() const noexcept;
  bool ShouldShowControlHandle() const noexcept;
  bool ShouldShowStatsOverlay() const noexcept;

 private:
  void ReconcileWarmupState() noexcept;

  bool supported_ = false;
  bool windowed_supported_ = true;
  bool attached_ = false;
  bool visible_ = false;
  bool host_foreground_ = false;
  bool allowed_ = false;
  bool windowed_allowed_ = false;
  bool windowed_rect_valid_ = false;
  bool windowed_handle_required_ = false;
  bool windowed_handle_ready_ = true;
  bool control_handle_available_ = false;
  bool window_moving_or_resizing_ = false;
  bool dcomp_failed_ = false;
  WindowedSurfaceBackend windowed_backend_ =
      WindowedSurfaceBackend::ChildHwndFlip;
  bool first_frame_ready_ = false;
  PresentationMode warmed_mode_ = PresentationMode::Disabled;
  WindowedSurfaceBackend warmed_backend_ = WindowedSurfaceBackend::None;
  bool permanently_disabled_ = false;
  bool stats_overlay_requested_ = false;
  bool stats_overlay_has_content_ = false;
  int device_lost_count_ = 0;
};

}  // namespace d3d11_flip

#if defined(_WIN32)

// Windows-native D3D11 Flip Model renderer supporting dual-channel windowed
// presentation (DirectComposition visual when host transparency probe passes,
// or cropped WS_CHILD Flip Model) and fullscreen Independent Flip DirectScanout.
//
// Any UI overlay, titlebar hover, menu/popup, live resize drag, focus loss
// (fullscreen), or device-lost event immediately hides the native surface and
// triggers zero-flash WGL OpenGL fallback.
class D3D11FlipVideoRenderer {
 public:
  D3D11FlipVideoRenderer();
  ~D3D11FlipVideoRenderer();

  D3D11FlipVideoRenderer(const D3D11FlipVideoRenderer&) = delete;
  D3D11FlipVideoRenderer& operator=(const D3D11FlipVideoRenderer&) = delete;

  static bool IsFlipModelSupported();
  static bool IsWindowedFlipSupported();
  // Queries whether the monitor hosting |hwnd_or_null| (or the primary display
  // when null) currently has Windows HDR (G2084_NONE_P2020) active.
  static bool QueryLocalDisplayHdrCapable(void* hwnd_or_null);

  // UI-thread lifecycle. |parent_hwnd| is a Win32 HWND kept opaque here.
  bool Attach(void* parent_hwnd, std::function<void()> dirty_callback);
  void Detach();
  bool IsAttached() const;

  // Reports the host WGL framebuffer alpha bit depth observed during OpenGL
  // setup so the DirectComposition transparency probe can evaluate safely.
  void SetHostWglAlphaBits(int alpha_bits);

  bool SetSelectedStream(std::string remote_id);
  void DiscardStream(std::string_view remote_id);

  void SetLowLatencyMode(bool enabled);
  void SetRenderSharpnessMode(RenderSharpnessMode mode);
  void SetRenderScaleMode(RenderScaleMode mode);
  void SetDirectScanoutAllowed(bool allowed);
  void SetWindowedFlipAllowed(
      bool allowed, const d3d11_flip::WindowedSurfaceRect& video_rect = {});
  void SetWindowedControlHandleRequired(bool required);
  void SetWindowedControlHandle(
      const d3d11_flip::WindowedControlHandleState& handle);
  void SetWindowMovingOrResizing(bool moving);

  // True only while fullscreen Channel 2 DirectScanout is active.
  bool IsDirectScanoutActive() const;
  // True only while windowed Channel 1 D3D11 Flip presentation is active.
  bool IsWindowedFlipActive() const;
  // True while either windowed or fullscreen D3D11 Flip presentation is active.
  bool IsD3D11PresentationActive() const;
  d3d11_flip::PresentationMode ActivePresentationMode() const;
  d3d11_flip::WindowedSurfaceBackend ActiveWindowedBackend() const;
  // True while any D3D11 Flip mode is warming up or actively presenting.
  bool ShouldAcceptFrames() const;
  // Local display HDR capability and active HDR10 swapchain telemetry.
  bool IsLocalDisplayHdrCapable() const;
  bool IsHdrOutputActive() const;
  bool IsReceivingHdrContent() const;
  d3d11_flip::MpoOverlayDiagnostics QueryMpoDiagnostics() const;

  void UpdateDirectScanoutStatsOverlay(
      const VideoRenderer::DirectScanoutStatsOverlay& overlay);

  // UI-thread synchronization for DComp visual / child HWND visibility &
  // geometry, fullscreen SetWindowRgn bypass, layered stats overlay, and
  // device-lost fallback. Returns true when this call transitioned out of an
  // active/visible D3D11 surface state (including render-thread self-exit).
  bool SyncOnUiThread(bool window_visible);
  bool SyncOnUiThread(
      bool window_visible,
      const d3d11_flip::WindowedSurfaceRect& fallback_video_rect,
      bool window_moving_or_resizing);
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
