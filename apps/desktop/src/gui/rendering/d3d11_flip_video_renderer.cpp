#include "rendering/d3d11_flip_video_renderer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace crossdesk {
namespace d3d11_flip {

bool IsWindows10FlipBuild(uint32_t major, uint32_t /*minor*/, uint32_t build) {
  // Windows 10 1607 (Anniversary Update, build 14393) and newer reliably
  // support DXGI_SWAP_EFFECT_FLIP_DISCARD, waitable swapchains, and
  // DXGI_FEATURE_PRESENT_ALLOW_TEARING.
  return major > 10u || (major == 10u && build >= 14393u);
}

PresentationGeometry ComputePresentationGeometry(
    int source_width, int source_height, int target_width, int target_height,
    RenderScaleMode scale_mode, RenderSharpnessMode sharpness_mode) {
  PresentationGeometry out{};
  const PhysicalVideoViewport vp = ComputePhysicalVideoViewport(
      source_width, source_height, target_width, target_height, scale_mode);
  if (vp.width <= 0 || vp.height <= 0) {
    return out;
  }

  out.viewport_x = vp.x;
  out.viewport_y = vp.y;
  out.viewport_width = vp.width;
  out.viewport_height = vp.height;
  out.full_cover = vp.full_cover;

  if (vp.point_sample) {
    out.filter_mode = FilterMode::PointNearest;
    out.upscale_sharpness = 0.0f;
  } else if (vp.enlargement > 1.001) {
    const float blend =
        static_cast<float>(std::clamp((vp.enlargement - 1.0) * 4.0, 0.0, 1.0));
    if (sharpness_mode == RenderSharpnessMode::Off) {
      out.filter_mode = FilterMode::Linear;
      out.upscale_sharpness = 0.0f;
    } else {
      out.filter_mode = FilterMode::CatmullRomCas;
      out.upscale_sharpness =
          (sharpness_mode == RenderSharpnessMode::TextEnhance)
              ? (blend * 1.4f)
              : blend;
    }
  } else if ((source_width > vp.width || source_height > vp.height) &&
             (std::max)(vp.width, vp.height) > 64) {
    out.filter_mode = FilterMode::Lanczos2Downscale;
    out.upscale_sharpness = 0.0f;
  } else {
    out.filter_mode = FilterMode::Linear;
    out.upscale_sharpness = 0.0f;
  }
  return out;
}

UvCropRect ComputeUvCropRect(uint32_t texture_width, uint32_t texture_height,
                             uint32_t crop_x, uint32_t crop_y,
                             uint32_t visible_width, uint32_t visible_height) {
  UvCropRect out{};
  if (texture_width == 0 || texture_height == 0 ||
      visible_width == 0 || visible_height == 0) {
    return out;
  }
  const uint32_t clamped_x = (std::min)(crop_x, texture_width - 1u);
  const uint32_t clamped_y = (std::min)(crop_y, texture_height - 1u);
  const uint32_t max_w = texture_width - clamped_x;
  const uint32_t max_h = texture_height - clamped_y;
  const uint32_t clamped_w = (std::min)(visible_width, max_w);
  const uint32_t clamped_h = (std::min)(visible_height, max_h);

  out.origin_u = static_cast<float>(clamped_x) / static_cast<float>(texture_width);
  out.origin_v = static_cast<float>(clamped_y) / static_cast<float>(texture_height);
  out.scale_u = static_cast<float>(clamped_w) / static_cast<float>(texture_width);
  out.scale_v = static_cast<float>(clamped_h) / static_cast<float>(texture_height);
  return out;
}

RgbFloat YuvToRgb(float y, float u, float v, bool full_range, bool bt709) {
  float cb = u - (128.0f / 255.0f);
  float cr = v - (128.0f / 255.0f);
  if (!full_range) {
    y = (y - (16.0f / 255.0f)) * (255.0f / 219.0f);
    cb *= (255.0f / 224.0f);
    cr *= (255.0f / 224.0f);
  }
  float r = 0.0f;
  float g = 0.0f;
  float b = 0.0f;
  if (bt709) {
    r = y + 1.5748f * cr;
    g = y - 0.187324f * cb - 0.468124f * cr;
    b = y + 1.8556f * cb;
  } else {
    r = y + 1.402f * cr;
    g = y - 0.344136f * cb - 0.714136f * cr;
    b = y + 1.772f * cb;
  }
  return {
      std::clamp(r, 0.0f, 1.0f),
      std::clamp(g, 0.0f, 1.0f),
      std::clamp(b, 0.0f, 1.0f),
  };
}

float EvalPqEotf(float pq) noexcept {
  constexpr float kM1 = 2610.0f / 16384.0f;
  constexpr float kM2 = (2523.0f / 4096.0f) * 128.0f;
  constexpr float kC1 = 3424.0f / 4096.0f;
  constexpr float kC2 = (2413.0f / 4096.0f) * 32.0f;
  constexpr float kC3 = (2392.0f / 4096.0f) * 32.0f;
  const float clamped = std::clamp(pq, 0.0f, 1.0f);
  if (clamped <= 0.0f) return 0.0f;
  const float n = std::pow(clamped, 1.0f / kM2);
  const float num = (std::max)(n - kC1, 0.0f);
  const float den = (std::max)(kC2 - kC3 * n, 1e-6f);
  return std::clamp(std::pow(num / den, 1.0f / kM1), 0.0f, 1.0f);
}

float EvalPqOetf(float linear_norm) noexcept {
  constexpr float kM1 = 2610.0f / 16384.0f;
  constexpr float kM2 = (2523.0f / 4096.0f) * 128.0f;
  constexpr float kC1 = 3424.0f / 4096.0f;
  constexpr float kC2 = (2413.0f / 4096.0f) * 32.0f;
  constexpr float kC3 = (2392.0f / 4096.0f) * 32.0f;
  const float clamped = std::clamp(linear_norm, 0.0f, 1.0f);
  if (clamped <= 0.0f) return 0.0f;
  const float y = std::pow(clamped, kM1);
  return std::clamp(std::pow((kC1 + kC2 * y) / (1.0f + kC3 * y), kM2), 0.0f,
                    1.0f);
}

float EvalBt2390Eetf(float pq_value, float src_peak_nits,
                     float dst_peak_nits) noexcept {
  const float safe_dst = std::clamp(dst_peak_nits, 80.0f, 10000.0f);
  const float safe_src = std::clamp(src_peak_nits, safe_dst, 10000.0f);
  const float pq = std::clamp(pq_value, 0.0f, 1.0f);
  if (safe_src <= safe_dst + 1.0f) {
    return pq;
  }
  const float e_src_max = (std::max)(EvalPqOetf(safe_src / 10000.0f), 1e-5f);
  const float e_dst_max = EvalPqOetf(safe_dst / 10000.0f);
  const float e1 = std::clamp(pq / e_src_max, 0.0f, 1.0f);
  const float max_lum = std::clamp(e_dst_max / e_src_max, 0.01f, 1.0f);
  const float ks = 1.5f * max_lum - 0.5f;
  float e2 = e1;
  if (e1 > ks && ks < 1.0f) {
    const float span = (std::max)(1.0f - ks, 1e-5f);
    const float b = std::clamp((e1 - ks) / span, 0.0f, 1.0f);
    const float b2 = b * b;
    const float b3 = b2 * b;
    const float h00 = 2.0f * b3 - 3.0f * b2 + 1.0f;
    const float h10 = b3 - 2.0f * b2 + b;
    const float h01 = -2.0f * b3 + 3.0f * b2;
    e2 = h00 * ks + h10 * span + h01 * max_lum;
  }
  return std::clamp(e2 * e_src_max, 0.0f, e_dst_max);
}

namespace {

float EvalHlgInvOetf(float e) noexcept {
  constexpr float kA = 0.17883277f;
  constexpr float kB = 0.28466892f;
  constexpr float kC = 0.55991073f;
  const float v = std::clamp(e, 0.0f, 1.0f);
  return (v <= 0.5f) ? (v * v) / 3.0f : (std::exp((v - kC) / kA) + kB) / 12.0f;
}

RgbFloat MapLinear2020NitsBt2390(RgbFloat rgb_nits, float src_peak,
                                 float dst_peak) noexcept {
  rgb_nits.r = (std::max)(rgb_nits.r, 0.0f);
  rgb_nits.g = (std::max)(rgb_nits.g, 0.0f);
  rgb_nits.b = (std::max)(rgb_nits.b, 0.0f);
  if (src_peak <= dst_peak + 1.0f) {
    return {(std::min)(rgb_nits.r, dst_peak),
            (std::min)(rgb_nits.g, dst_peak),
            (std::min)(rgb_nits.b, dst_peak)};
  }
  const float max_c =
      (std::max)(rgb_nits.r, (std::max)(rgb_nits.g, rgb_nits.b));
  if (max_c <= 1e-5f) {
    return {0.0f, 0.0f, 0.0f};
  }
  const float pq_max = EvalPqOetf(max_c / 10000.0f);
  const float pq_mapped = EvalBt2390Eetf(pq_max, src_peak, dst_peak);
  const float mapped_max_nits = EvalPqEotf(pq_mapped) * 10000.0f;
  const float scale = mapped_max_nits / max_c;
  return {(std::min)(rgb_nits.r * scale, dst_peak),
          (std::min)(rgb_nits.g * scale, dst_peak),
          (std::min)(rgb_nits.b * scale, dst_peak)};
}

RgbFloat ConvertLinear2020ToLinear709(RgbFloat c) noexcept {
  float r = 1.6604910f * c.r - 0.5876411f * c.g - 0.0728499f * c.b;
  float g = -0.1245505f * c.r + 1.1328999f * c.g - 0.0083494f * c.b;
  float b = -0.0181508f * c.r - 0.1005789f * c.g + 1.1187297f * c.b;
  const float lowest = (std::min)(r, (std::min)(g, b));
  if (lowest < 0.0f) {
    const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    if (lum <= 0.0f) {
      return {0.0f, 0.0f, 0.0f};
    }
    const float scale = lum / (lum - lowest);
    r = lum + (r - lum) * scale;
    g = lum + (g - lum) * scale;
    b = lum + (b - lum) * scale;
  }
  return {std::clamp(r, 0.0f, 1.0f), std::clamp(g, 0.0f, 1.0f),
          std::clamp(b, 0.0f, 1.0f)};
}

float LinearToSrgbChannel(float lin) noexcept {
  const float v = std::clamp(lin, 0.0f, 1.0f);
  if (v <= 0.0031308f) {
    return 12.92f * v;
  }
  return 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

}  // namespace

RgbFloat DecodeP010UnormToSdrRgb(float y_unorm16, float u_unorm16,
                                 float v_unorm16, bool full_range,
                                 ColorMatrix matrix, ColorTransfer transfer,
                                 HdrToneMapParams params) noexcept {
  float y = y_unorm16;
  float cb = u_unorm16 - (32768.0f / 65535.0f);
  float cr = v_unorm16 - (32768.0f / 65535.0f);
  if (!full_range) {
    y = (y - (4096.0f / 65535.0f)) * (65535.0f / 56064.0f);
    cb *= (65535.0f / 57344.0f);
    cr *= (65535.0f / 57344.0f);
  } else {
    y *= (65535.0f / 65472.0f);
    cb *= (65535.0f / 65472.0f);
    cr *= (65535.0f / 65472.0f);
  }

  float r = 0.0f;
  float g = 0.0f;
  float b = 0.0f;
  if (matrix == ColorMatrix::Bt2020) {
    r = y + 1.4746f * cr;
    g = y - 0.164553f * cb - 0.571353f * cr;
    b = y + 1.8814f * cb;
  } else if (matrix == ColorMatrix::Bt709) {
    r = y + 1.5748f * cr;
    g = y - 0.187324f * cb - 0.468124f * cr;
    b = y + 1.8556f * cb;
  } else {
    r = y + 1.402f * cr;
    g = y - 0.344136f * cb - 0.714136f * cr;
    b = y + 1.772f * cb;
  }
  r = std::clamp(r, 0.0f, 1.0f);
  g = std::clamp(g, 0.0f, 1.0f);
  b = std::clamp(b, 0.0f, 1.0f);

  if (transfer == ColorTransfer::Sdr) {
    return {r, g, b};
  }

  RgbFloat lin_nits{};
  if (transfer == ColorTransfer::PqSt2084) {
    lin_nits = {EvalPqEotf(r) * 10000.0f, EvalPqEotf(g) * 10000.0f,
                EvalPqEotf(b) * 10000.0f};
  } else {
    const float hr = EvalHlgInvOetf(r);
    const float hg = EvalHlgInvOetf(g);
    const float hb = EvalHlgInvOetf(b);
    const float ys = 0.2627f * hr + 0.6780f * hg + 0.0593f * hb;
    const float ootf = 1000.0f * std::pow((std::max)(ys, 1e-6f), 0.2f);
    lin_nits = {hr * ootf, hg * ootf, hb * ootf};
  }

  const float dst_peak = std::clamp(params.target_peak_nits, 80.0f, 10000.0f);
  const float src_peak =
      std::clamp(params.content_peak_nits, dst_peak, 10000.0f);
  const RgbFloat mapped = MapLinear2020NitsBt2390(lin_nits, src_peak, dst_peak);
  const RgbFloat norm2020{mapped.r / dst_peak, mapped.g / dst_peak,
                          mapped.b / dst_peak};
  const RgbFloat lin709 = ConvertLinear2020ToLinear709(norm2020);
  return {LinearToSrgbChannel(lin709.r), LinearToSrgbChannel(lin709.g),
          LinearToSrgbChannel(lin709.b)};
}

RgbFloat ToneMapPqToEdrLinear2020(RgbFloat rgb_pq, float content_peak_nits,
                                  float edr_headroom) noexcept {
  constexpr float kRefWhiteNits = 203.0f;
  const RgbFloat lin_nits{EvalPqEotf(rgb_pq.r) * 10000.0f,
                          EvalPqEotf(rgb_pq.g) * 10000.0f,
                          EvalPqEotf(rgb_pq.b) * 10000.0f};
  const float safe_headroom = (std::max)(1.0f, edr_headroom);
  const float dst_peak = safe_headroom * kRefWhiteNits;
  const float src_peak = std::clamp(content_peak_nits, kRefWhiteNits, 10000.0f);
  const RgbFloat mapped = MapLinear2020NitsBt2390(lin_nits, src_peak, dst_peak);
  return {mapped.r / kRefWhiteNits, mapped.g / kRefWhiteNits,
          mapped.b / kRefWhiteNits};
}

SwapChainColorMode SelectSwapChainColorMode(
    bool frame_is_hdr, bool display_is_hdr,
    bool hdr10_swapchain_supported) noexcept {
  if (frame_is_hdr && display_is_hdr && hdr10_swapchain_supported) {
    return SwapChainColorMode::Hdr10Rgb10A2;
  }
  return SwapChainColorMode::SdrBgra8;
}

MacEdrLayerMode SelectMacEdrLayerMode(bool frame_is_hdr,
                                      bool screen_edr_capable,
                                      bool hdr_pipeline_ready) noexcept {
  if (frame_is_hdr && screen_edr_capable && hdr_pipeline_ready) {
    return MacEdrLayerMode::EdrRgba16Float;
  }
  return MacEdrLayerMode::SdrBgra8;
}

void HdrSwapChainStateMachine::SetDisplayHdrCapable(bool capable) noexcept {
  display_hdr_capable_ = capable;
}

void HdrSwapChainStateMachine::SetFrameIsHdr(bool is_hdr) noexcept {
  frame_is_hdr_ = is_hdr;
}

void HdrSwapChainStateMachine::OnHdr10SwapChainFailed() noexcept {
  hdr10_failed_ = true;
}

void HdrSwapChainStateMachine::OnDisplayOrDeviceChanged() noexcept {
  hdr10_failed_ = false;
}

SwapChainColorMode HdrSwapChainStateMachine::DesiredSwapChainMode()
    const noexcept {
  return SelectSwapChainColorMode(frame_is_hdr_, display_hdr_capable_,
                                  !hdr10_failed_);
}

bool HdrSwapChainStateMachine::NeedsShaderToneMapToSdr() const noexcept {
  return frame_is_hdr_ &&
         DesiredSwapChainMode() == SwapChainColorMode::SdrBgra8;
}

bool HdrSwapChainStateMachine::IsNativeHdrOutputActive() const noexcept {
  return frame_is_hdr_ &&
         DesiredSwapChainMode() == SwapChainColorMode::Hdr10Rgb10A2;
}

YuvFloat UnpackAyuv444(float r, float g, float b, float /*a*/) {
  // DXGI_FORMAT_AYUV word 0xAAYYUUVV accessed as R8G8B8A8_UNORM on little-endian:
  // R = V (Cr), G = U (Cb), B = Y (Luma), A = Alpha.
  return {b, g, r};
}

void EvalCatmullRomWeights(float f, float out_weights[4]) {
  const float f2 = f * f;
  out_weights[0] = f * (-0.5f + f * (1.0f - 0.5f * f));
  out_weights[1] = 1.0f + f2 * (-2.5f + 1.5f * f);
  out_weights[2] = f * (0.5f + f * (2.0f - 1.5f * f));
  out_weights[3] = f2 * (-0.5f + 0.5f * f);
}

float CasSharpenLuma(float center, float top, float bottom, float left,
                     float right, float detail) {
  if (detail <= 0.0f) {
    return std::clamp(center, 0.0f, 1.0f);
  }
  const float min_luma =
      (std::min)(center, (std::min)((std::min)(top, bottom), (std::min)(left, right)));
  const float max_luma =
      (std::max)(center, (std::max)((std::max)(top, bottom), (std::max)(left, right)));
  const float ratio =
      (std::min)(min_luma, 1.0f - max_luma) / (std::max)(max_luma, 0.0001f);
  const float amp = std::sqrt(std::clamp(ratio, 0.0f, 1.0f));
  const float weight = amp * (-0.14f * detail);
  return std::clamp(
      (center + weight * (top + bottom + left + right)) / (1.0f + 4.0f * weight),
      0.0f, 1.0f);
}

float EvalLanczos2(float x) {
  x = std::abs(x);
  if (x < 0.0001f) return 1.0f;
  if (x >= 2.0f) return 0.0f;
  const float p = 3.14159265359f * x;
  return std::sin(p) * std::sin(p * 0.5f) / (p * p * 0.5f);
}

PresentSyncParams ComputePresentParams(bool low_latency_mode,
                                       bool tearing_supported,
                                       bool swapchain_allows_tearing,
                                       bool warmup_hidden_present) {
  return ComputePresentParams(low_latency_mode, tearing_supported,
                              swapchain_allows_tearing, warmup_hidden_present,
                              /*is_composition_swapchain=*/false);
}

PresentSyncParams ComputePresentParams(bool low_latency_mode,
                                       bool tearing_supported,
                                       bool swapchain_allows_tearing,
                                       bool warmup_hidden_present,
                                       bool is_composition_swapchain) {
  if (warmup_hidden_present) {
    // Hidden pre-show warm-up must complete immediately without blocking on
    // VSync or invoking ALLOW_TEARING before the surface is visible.
    return {0u, 0u};
  }
  if (is_composition_swapchain) {
    // DXGI forbids DXGI_PRESENT_ALLOW_TEARING on CreateSwapChainForComposition
    // (returns DXGI_ERROR_INVALID_CALL).
    return {low_latency_mode ? 0u : 1u, 0u};
  }
  if (low_latency_mode) {
    if (tearing_supported && swapchain_allows_tearing) {
      return {0u, kDxgiPresentAllowTearingFlag};
    }
    return {0u, 0u};
  }
  // Standard Flip Model / DirectScanout: smooth tear-free VSync with
  // MaximumFrameLatency(1) + waitable object + Hardware Independent Flip / MPO.
  return {1u, 0u};
}

bool CanUsePresent1DirtyRects(bool is_flip_discard, bool presented_once,
                              bool allow_tearing_flag) noexcept {
  return !is_flip_discard && presented_once && !allow_tearing_flag;
}

DCompProbeDecision EvaluateWindowedBackendProbe(
    const DCompProbeInput& input) noexcept {
  if (!input.os_supports_flip || !input.windowed_enabled) {
    return {WindowedSurfaceBackend::None, false, "windowed_disabled"};
  }

  const bool dcomp_caps_ok = input.dwm_composition_enabled &&
                             input.dcomp_dll_available &&
                             !input.host_is_layered &&
                             !input.dcomp_runtime_failed;
  // On Win32 DWM, CreateTargetForHwnd(hwnd, FALSE) sits above the host HWND's
  // own WGL redirection bitmap unless the host uses WS_EX_NOREDIRECTIONBITMAP.
  const bool host_transparent_ready =
      dcomp_caps_ok && input.host_has_no_redirection_bitmap &&
      input.wgl_alpha_bits >= 0;

  if (input.dcomp_preference == DCompEnvPreference::ForceDisable) {
    return {WindowedSurfaceBackend::ChildHwndFlip, false,
            "dcomp_disabled_by_env"};
  }
  if (input.dcomp_preference == DCompEnvPreference::ForceEnable) {
    if (dcomp_caps_ok) {
      return {WindowedSurfaceBackend::DirectComposition,
              host_transparent_ready, "dcomp_forced_by_env"};
    }
    return {WindowedSurfaceBackend::ChildHwndFlip, false,
            input.dcomp_runtime_failed ? "dcomp_runtime_failed_fallback_child"
                                       : "dcomp_unavailable_fallback_child"};
  }

  // Auto mode: prefer DirectComposition when host transparent composition is
  // verified ready; otherwise select cropped WS_CHILD Flip Model to avoid
  // WGL/DComp dual-swapchain flicker on standard WGL redirection HWNDs.
  if (host_transparent_ready) {
    return {WindowedSurfaceBackend::DirectComposition, true,
            "dcomp_transparent_host_ready"};
  }
  if (!dcomp_caps_ok) {
    return {WindowedSurfaceBackend::ChildHwndFlip, false,
            input.dcomp_runtime_failed ? "dcomp_runtime_failed_fallback_child"
                                       : "dcomp_caps_missing_fallback_child"};
  }
  return {WindowedSurfaceBackend::ChildHwndFlip, false,
          "wgl_redirection_surface_use_cropped_child"};
}

WindowedSurfaceRect ComputeWindowedSurfaceRect(
    int client_width, int client_height,
    const WindowedSurfaceRect& requested_rect, int fallback_top_inset_px,
    int fallback_corner_radius_px) noexcept {
  WindowedSurfaceRect out{};
  if (client_width < 16 || client_height < 16) {
    return out;
  }

  const int safe_top_inset = std::clamp(fallback_top_inset_px, 0, client_height);
  int x = 0;
  int y = safe_top_inset;
  int w = client_width;
  int h = client_height - safe_top_inset;
  int radius = fallback_corner_radius_px;

  if (requested_rect.width > 0 && requested_rect.height > 0) {
    x = std::clamp(requested_rect.x, 0, client_width);
    const int min_y = safe_top_inset;
    y = std::clamp(requested_rect.y, min_y, client_height);
    const int req_right =
        requested_rect.x > client_width - requested_rect.width
            ? client_width
            : requested_rect.x + requested_rect.width;
    const int req_bottom =
        requested_rect.y > client_height - requested_rect.height
            ? client_height
            : requested_rect.y + requested_rect.height;
    const int right = std::clamp(req_right, x, client_width);
    const int bottom = std::clamp(req_bottom, y, client_height);
    w = right - x;
    h = bottom - y;
    if (requested_rect.corner_radius > 0) {
      radius = requested_rect.corner_radius;
    }
  }

  if (w < 16 || h < 16) {
    return {};
  }
  out.x = x;
  out.y = y;
  out.width = w;
  out.height = h;
  out.corner_radius = std::clamp(radius, 0, (std::min)(w, h) / 2);
  return out;
}

ControlHandleOverlayRect ComputeControlHandleOverlayRect(
    int host_screen_left, int host_screen_top,
    const WindowedSurfaceRect& video_rect,
    const WindowedControlHandleState& handle) noexcept {
  ControlHandleOverlayRect out{};
  if (!video_rect.IsValid() || !handle.IsValid()) {
    return out;
  }
  const int v_left = video_rect.x;
  const int v_top = video_rect.y;
  const int v_right = video_rect.x + video_rect.width;
  const int v_bottom = video_rect.y + video_rect.height;

  const int h_left = handle.x;
  const int h_top = handle.y;
  const int h_right = handle.x + handle.size;
  const int h_bottom = handle.y + handle.size;

  const int clip_left = (std::max)(h_left, v_left);
  const int clip_top = (std::max)(h_top, v_top);
  const int clip_right = (std::min)(h_right, v_right);
  const int clip_bottom = (std::min)(h_bottom, v_bottom);
  const int clip_w = clip_right - clip_left;
  const int clip_h = clip_bottom - clip_top;
  if (clip_w <= 0 || clip_h <= 0) {
    return out;
  }

  const float clamped_opacity = std::clamp(handle.opacity, 0.0f, 1.0f);
  const int alpha_int =
      std::clamp(static_cast<int>(std::lround(clamped_opacity * 255.0f)), 0, 255);
  if (alpha_int <= 0) {
    return out;
  }

  out.screen_x = host_screen_left + clip_left;
  out.screen_y = host_screen_top + clip_top;
  out.width = clip_w;
  out.height = clip_h;
  out.circle_offset_x = h_left - clip_left;
  out.circle_offset_y = h_top - clip_top;
  out.circle_size = handle.size;
  out.alpha = static_cast<uint8_t>(alpha_int);
  return out;
}

ScissorRect ComputeOpenGlTopStripScissor(int target_width, int target_height,
                                         int top_inset_pixels) noexcept {
  ScissorRect out{};
  if (target_width <= 0 || target_height <= 0 || top_inset_pixels <= 0) {
    return out;
  }
  const int clamped_top = std::clamp(top_inset_pixels, 0, target_height);
  if (clamped_top <= 0) {
    return out;
  }
  // OpenGL window coordinates originate at the bottom-left corner.
  out.x = 0;
  out.y = target_height - clamped_top;
  out.width = target_width;
  out.height = clamped_top;
  return out;
}

StatsCardMetrics GetStatsCardMetrics(bool compact) {
  if (compact) {
    StatsCardMetrics m{};
    m.pad_x = 10.0f;
    m.pad_y = 8.0f;
    m.header_height = 17.0f;
    m.header_gap = 6.0f;
    m.row_height = 16.0f;
    m.row_spacing = 2.5f;
    m.column_gap = 10.0f;
    m.min_width = 156.0f;
    m.max_width = 236.0f;
    m.max_height = 190.0f;
    m.corner_radius = 10.0f;
    m.dot_size = 6.5f;
    m.dot_gap = 6.0f;
    m.badge_pad_x = 5.0f;
    m.badge_gap = 8.0f;
    m.label_font_size = 11.0f;
    m.value_font_size = 11.0f;
    m.header_font_size = 11.5f;
    m.badge_font_size = 9.5f;
    return m;
  }
  return StatsCardMetrics{};
}

StatsCardRect ComputeStatsCardAnchorRect(int host_screen_left,
                                         int host_screen_top,
                                         int host_client_width,
                                         int host_client_height,
                                         int card_width, int card_height,
                                         float dpi_scale) {
  const float safe_scale = (std::max)(1.0f, dpi_scale);
  const int margin = static_cast<int>(std::lround(16.0f * safe_scale));
  const int safe_card_w = (std::max)(1, card_width);
  const int safe_card_h = (std::max)(1, card_height);
  const int safe_host_w = (std::max)(1, host_client_width);
  const int safe_host_h = (std::max)(1, host_client_height);

  const int min_x = host_screen_left + margin;
  const int desired_x = host_screen_left + safe_host_w - safe_card_w - margin;
  const int x = (std::max)(min_x, desired_x);
  const int max_y = host_screen_top + (std::max)(margin, safe_host_h - safe_card_h - margin);
  const int y = (std::min)(host_screen_top + margin, max_y);
  return {x, y, safe_card_w, safe_card_h};
}

void DirectScanoutStateMachine::ReconcileWarmupState() noexcept {
  const PresentationMode desired = DesiredMode();
  if (desired == PresentationMode::Disabled || desired != warmed_mode_ ||
      (desired == PresentationMode::WindowedFlip &&
       windowed_backend_ != warmed_backend_)) {
    first_frame_ready_ = false;
    warmed_mode_ = PresentationMode::Disabled;
    warmed_backend_ = WindowedSurfaceBackend::None;
  }
}

void DirectScanoutStateMachine::SetSupported(bool supported) noexcept {
  supported_ = supported;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetWindowedSupported(bool supported) noexcept {
  windowed_supported_ = supported;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetAttached(bool attached) noexcept {
  attached_ = attached;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetVisible(bool visible) noexcept {
  visible_ = visible;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetHostForeground(bool foreground) noexcept {
  host_foreground_ = foreground;
}

void DirectScanoutStateMachine::SetAllowed(bool allowed) noexcept {
  allowed_ = allowed;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetWindowedAllowed(bool allowed) noexcept {
  windowed_allowed_ = allowed;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetWindowedRectValid(bool valid) noexcept {
  windowed_rect_valid_ = valid;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetWindowedControlHandleRequired(
    bool required) noexcept {
  windowed_handle_required_ = required;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetWindowedControlHandleReady(
    bool ready) noexcept {
  windowed_handle_ready_ = ready;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetControlHandleAvailable(
    bool available) noexcept {
  // Overlay availability never gates or resets fullscreen DirectScanout warmup.
  control_handle_available_ = available;
}

void DirectScanoutStateMachine::SetWindowMovingOrResizing(bool moving) noexcept {
  window_moving_or_resizing_ = moving;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetWindowedBackend(
    WindowedSurfaceBackend backend) noexcept {
  if (dcomp_failed_ && backend == WindowedSurfaceBackend::DirectComposition) {
    backend = WindowedSurfaceBackend::ChildHwndFlip;
  }
  windowed_backend_ = backend;
  ReconcileWarmupState();
}

void DirectScanoutStateMachine::SetStatsOverlayState(bool visible,
                                                     bool has_content) noexcept {
  stats_overlay_requested_ = visible;
  stats_overlay_has_content_ = has_content;
}

void DirectScanoutStateMachine::OnFirstFramePresented() noexcept {
  const PresentationMode desired = DesiredMode();
  OnFirstFramePresented(desired, desired == PresentationMode::WindowedFlip
                                     ? windowed_backend_
                                     : WindowedSurfaceBackend::ChildHwndFlip);
}

void DirectScanoutStateMachine::OnFirstFramePresented(
    PresentationMode presented_mode,
    WindowedSurfaceBackend presented_backend) noexcept {
  const PresentationMode desired = DesiredMode();
  if (desired == PresentationMode::Disabled || presented_mode != desired) {
    return;
  }
  if (desired == PresentationMode::WindowedFlip &&
      presented_backend != windowed_backend_) {
    return;
  }
  first_frame_ready_ = true;
  warmed_mode_ = desired;
  warmed_backend_ = desired == PresentationMode::WindowedFlip
                        ? windowed_backend_
                        : WindowedSurfaceBackend::ChildHwndFlip;
}

bool DirectScanoutStateMachine::OnDirectCompositionFailed() noexcept {
  dcomp_failed_ = true;
  if (windowed_backend_ == WindowedSurfaceBackend::DirectComposition) {
    windowed_backend_ = WindowedSurfaceBackend::ChildHwndFlip;
  }
  ReconcileWarmupState();
  return supported_ && windowed_supported_ && !permanently_disabled_;
}

bool DirectScanoutStateMachine::OnDeviceLost() noexcept {
  first_frame_ready_ = false;
  warmed_mode_ = PresentationMode::Disabled;
  warmed_backend_ = WindowedSurfaceBackend::None;
  ++device_lost_count_;
  if (device_lost_count_ >= kMaxDeviceLostRetries) {
    permanently_disabled_ = true;
    return false;
  }
  return true;
}

void DirectScanoutStateMachine::MarkPermanentlyDisabled() noexcept {
  first_frame_ready_ = false;
  warmed_mode_ = PresentationMode::Disabled;
  warmed_backend_ = WindowedSurfaceBackend::None;
  permanently_disabled_ = true;
}

PresentationMode DirectScanoutStateMachine::DesiredMode() const noexcept {
  if (!supported_ || !attached_ || !visible_ || permanently_disabled_) {
    return PresentationMode::Disabled;
  }
  if (allowed_) {
    return PresentationMode::FullscreenDirectScanout;
  }
  if (windowed_supported_ && windowed_allowed_ && windowed_rect_valid_ &&
      (!windowed_handle_required_ || windowed_handle_ready_) &&
      !window_moving_or_resizing_ &&
      windowed_backend_ != WindowedSurfaceBackend::None) {
    return PresentationMode::WindowedFlip;
  }
  return PresentationMode::Disabled;
}

PresentationMode DirectScanoutStateMachine::ActiveMode() const noexcept {
  const PresentationMode desired = DesiredMode();
  if (desired == PresentationMode::Disabled || !first_frame_ready_ ||
      warmed_mode_ != desired) {
    return PresentationMode::Disabled;
  }
  if (desired == PresentationMode::WindowedFlip &&
      warmed_backend_ != windowed_backend_) {
    return PresentationMode::Disabled;
  }
  return desired;
}

bool DirectScanoutStateMachine::ShouldAcceptFrames() const noexcept {
  return DesiredMode() != PresentationMode::Disabled;
}

bool DirectScanoutStateMachine::IsWarmingUp() const noexcept {
  return ShouldAcceptFrames() && ActiveMode() == PresentationMode::Disabled;
}

bool DirectScanoutStateMachine::IsActive() const noexcept {
  return ActiveMode() != PresentationMode::Disabled;
}

bool DirectScanoutStateMachine::IsFullscreenDirectScanoutActive() const noexcept {
  return ActiveMode() == PresentationMode::FullscreenDirectScanout;
}

bool DirectScanoutStateMachine::IsWindowedFlipActive() const noexcept {
  return ActiveMode() == PresentationMode::WindowedFlip;
}

bool DirectScanoutStateMachine::ShouldShowWindowedControlHandle() const noexcept {
  return IsWindowedFlipActive() && windowed_handle_required_ &&
         windowed_handle_ready_;
}

bool DirectScanoutStateMachine::ShouldShowControlHandle() const noexcept {
  if (IsWindowedFlipActive()) {
    return windowed_handle_required_ && windowed_handle_ready_;
  }
  if (IsFullscreenDirectScanoutActive()) {
    return host_foreground_ && control_handle_available_;
  }
  return false;
}

bool DirectScanoutStateMachine::ShouldShowStatsOverlay() const noexcept {
  return IsFullscreenDirectScanoutActive() && host_foreground_ &&
         stats_overlay_requested_ && stats_overlay_has_content_;
}

}  // namespace d3d11_flip
}  // namespace crossdesk

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d2d1.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

#if defined(USE_CUDA) && USE_CUDA
#include <cuda.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "platform/common/gui/native_video_frame_ref.h"
#include "platform/windows/gui/d3d11_opengl_video.h"
#include "platform/windows/gui/stream_fullscreen.h"
#include "rd_log.h"

namespace crossdesk {
namespace {

using Microsoft::WRL::ComPtr;
using d3d11_flip::ColorMatrix;
using d3d11_flip::ColorTransfer;
using d3d11_flip::ControlHandleOverlayRect;
using d3d11_flip::DCompEnvPreference;
using d3d11_flip::DCompProbeDecision;
using d3d11_flip::DCompProbeInput;
using d3d11_flip::DirectScanoutStateMachine;
using d3d11_flip::FilterMode;
using d3d11_flip::HdrSwapChainStateMachine;
using d3d11_flip::InputPixelFormat;
using d3d11_flip::MpoOverlayDiagnostics;
using d3d11_flip::PresentationGeometry;
using d3d11_flip::PresentationMode;
using d3d11_flip::StatsCardMetrics;
using d3d11_flip::StatsCardRect;
using d3d11_flip::SwapChainColorMode;
using d3d11_flip::UvCropRect;
using d3d11_flip::WindowedControlHandleState;
using d3d11_flip::WindowedSurfaceBackend;
using d3d11_flip::WindowedSurfaceRect;

constexpr wchar_t kFlipChildWindowClass[] = L"CrossDeckD3D11FlipChildWindow";
constexpr wchar_t kStatsOverlayWindowClass[] = L"CrossDeckD3D11StatsOverlayWindow";
constexpr wchar_t kControlHandleWindowClass[] =
    L"CrossDeckD3D11ControlHandleWindow";

struct RtlOsVersionInfoW {
  ULONG dwOSVersionInfoSize;
  ULONG dwMajorVersion;
  ULONG dwMinorVersion;
  ULONG dwBuildNumber;
  ULONG dwPlatformId;
  WCHAR szCSDVersion[128];
};

bool IsFlipEnvDisabled() {
  wchar_t buffer[32] = {};
  const DWORD len = GetEnvironmentVariableW(
      L"CROSSDESK_WINDOWS_D3D11_FLIP", buffer,
      static_cast<DWORD>(std::size(buffer)));
  if (len == 0 || len >= std::size(buffer)) return false;
  return _wcsicmp(buffer, L"0") == 0 ||
         _wcsicmp(buffer, L"false") == 0 ||
         _wcsicmp(buffer, L"off") == 0 ||
         _wcsicmp(buffer, L"disable") == 0;
}

bool IsWindowedFlipEnvDisabled() {
  wchar_t buffer[32] = {};
  const DWORD len = GetEnvironmentVariableW(
      L"CROSSDESK_WINDOWS_D3D11_WINDOWED", buffer,
      static_cast<DWORD>(std::size(buffer)));
  if (len == 0 || len >= std::size(buffer)) return false;
  return _wcsicmp(buffer, L"0") == 0 ||
         _wcsicmp(buffer, L"false") == 0 ||
         _wcsicmp(buffer, L"off") == 0 ||
         _wcsicmp(buffer, L"disable") == 0;
}

DCompEnvPreference QueryDCompEnvPreference() {
  wchar_t buffer[32] = {};
  const DWORD len = GetEnvironmentVariableW(
      L"CROSSDESK_WINDOWS_D3D11_DCOMP", buffer,
      static_cast<DWORD>(std::size(buffer)));
  if (len == 0 || len >= std::size(buffer)) {
    return DCompEnvPreference::Auto;
  }
  if (_wcsicmp(buffer, L"0") == 0 || _wcsicmp(buffer, L"false") == 0 ||
      _wcsicmp(buffer, L"off") == 0 || _wcsicmp(buffer, L"disable") == 0) {
    return DCompEnvPreference::ForceDisable;
  }
  if (_wcsicmp(buffer, L"1") == 0 || _wcsicmp(buffer, L"true") == 0 ||
      _wcsicmp(buffer, L"on") == 0 || _wcsicmp(buffer, L"enable") == 0 ||
      _wcsicmp(buffer, L"force") == 0) {
    return DCompEnvPreference::ForceEnable;
  }
  return DCompEnvPreference::Auto;
}

bool QueryWindows10FlipSupport() {
  if (IsFlipEnvDisabled()) {
    LOG_INFO("Windows D3D11 Flip Model disabled by CROSSDESK_WINDOWS_D3D11_FLIP");
    return false;
  }
  using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoW*);
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (!ntdll) return false;
  auto rtl_get_version = reinterpret_cast<RtlGetVersionFn>(
      GetProcAddress(ntdll, "RtlGetVersion"));
  if (!rtl_get_version) return false;
  RtlOsVersionInfoW info{};
  info.dwOSVersionInfoSize = sizeof(info);
  if (rtl_get_version(&info) != 0) return false;
  return d3d11_flip::IsWindows10FlipBuild(
      info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber);
}

bool QueryWindowsWindowedFlipSupport() {
  if (!QueryWindows10FlipSupport()) return false;
  if (IsWindowedFlipEnvDisabled()) {
    LOG_INFO(
        "Windows windowed D3D11 Flip Model disabled by "
        "CROSSDESK_WINDOWS_D3D11_WINDOWED");
    return false;
  }
  return true;
}

// Dynamically loads dcomp.dll and dwmapi.dll from System32 so zero import
// libraries or xmake changes are needed.
class DirectCompositionRuntime {
 public:
  static DirectCompositionRuntime& Get() {
    static DirectCompositionRuntime instance;
    return instance;
  }

  bool IsDCompAvailable() const { return create_device_ != nullptr; }

  bool IsDwmCompositionEnabled() const {
    if (!dwm_is_composition_enabled_) return false;
    BOOL enabled = FALSE;
    return SUCCEEDED(dwm_is_composition_enabled_(&enabled)) && enabled != FALSE;
  }

  HRESULT CreateDevice(IDXGIDevice* dxgi_device,
                       IDCompositionDevice** out_device) const {
    if (!create_device_ || !dxgi_device || !out_device) {
      return E_NOINTERFACE;
    }
    return create_device_(dxgi_device, __uuidof(IDCompositionDevice),
                          reinterpret_cast<void**>(out_device));
  }

 private:
  using DCompositionCreateDeviceFn = HRESULT(WINAPI*)(IDXGIDevice*, REFIID,
                                                      void**);
  using DwmIsCompositionEnabledFn = HRESULT(WINAPI*)(BOOL*);

  DirectCompositionRuntime() {
    dcomp_module_ =
        LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dcomp_module_) {
      create_device_ = reinterpret_cast<DCompositionCreateDeviceFn>(
          GetProcAddress(dcomp_module_, "DCompositionCreateDevice"));
    }
    dwmapi_module_ =
        LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dwmapi_module_) {
      dwm_is_composition_enabled_ = reinterpret_cast<DwmIsCompositionEnabledFn>(
          GetProcAddress(dwmapi_module_, "DwmIsCompositionEnabled"));
    }
  }

  // Keep loaded for process lifetime.
  HMODULE dcomp_module_ = nullptr;
  HMODULE dwmapi_module_ = nullptr;
  DCompositionCreateDeviceFn create_device_ = nullptr;
  DwmIsCompositionEnabledFn dwm_is_composition_enabled_ = nullptr;
};

// Thread-safe wrapper for DirectComposition target + visual tree bound to a
// host HWND with topmost = FALSE. Leaf lock only: never acquires Impl::mutex.
class DirectCompositionSurface {
 public:
  bool EnsureInitialized(ID3D11Device* d3d_device, HWND host_hwnd) {
    if (!d3d_device || !host_hwnd || !IsWindow(host_hwnd)) return false;
    auto& runtime = DirectCompositionRuntime::Get();
    if (!runtime.IsDCompAvailable() || !runtime.IsDwmCompositionEnabled()) {
      return false;
    }
    std::lock_guard lock(mutex_);
    if (bound_device_.Get() == d3d_device && bound_hwnd_ == host_hwnd &&
        dcomp_device_ && target_ && root_visual_ && video_visual_ && clip_) {
      return true;
    }
    ResetLocked();

    ComPtr<IDXGIDevice> dxgi_device;
    if (FAILED(d3d_device->QueryInterface(
            IID_PPV_ARGS(dxgi_device.GetAddressOf())))) {
      return false;
    }
    ComPtr<IDCompositionDevice> dev;
    HRESULT hr = runtime.CreateDevice(dxgi_device.Get(), dev.GetAddressOf());
    if (FAILED(hr) || !dev) {
      LOG_WARN("D3D11 Flip DCompositionCreateDevice failed (hr=0x{:08x})",
               static_cast<uint32_t>(hr));
      return false;
    }
    ComPtr<IDCompositionTarget> target;
    hr = dev->CreateTargetForHwnd(host_hwnd, FALSE, target.GetAddressOf());
    if (FAILED(hr) || !target) {
      LOG_WARN(
          "D3D11 Flip CreateTargetForHwnd(topmost=FALSE) failed (hr=0x{:08x})",
          static_cast<uint32_t>(hr));
      return false;
    }
    ComPtr<IDCompositionVisual> root;
    ComPtr<IDCompositionVisual> video;
    ComPtr<IDCompositionRectangleClip> clip;
    if (FAILED(dev->CreateVisual(root.GetAddressOf())) ||
        FAILED(dev->CreateVisual(video.GetAddressOf())) ||
        FAILED(dev->CreateRectangleClip(clip.GetAddressOf())) ||
        FAILED(root->AddVisual(video.Get(), FALSE, nullptr)) ||
        FAILED(video->SetContent(nullptr)) ||
        FAILED(target->SetRoot(nullptr)) || FAILED(dev->Commit())) {
      LOG_WARN("D3D11 Flip DirectComposition visual setup failed");
      return false;
    }

    bound_device_ = d3d_device;
    bound_hwnd_ = host_hwnd;
    dcomp_device_ = std::move(dev);
    target_ = std::move(target);
    root_visual_ = std::move(root);
    video_visual_ = std::move(video);
    clip_ = std::move(clip);
    revealed_ = false;
    last_rect_ = {};
    return true;
  }

  void SetSwapChainContent(IUnknown* content) {
    std::lock_guard lock(mutex_);
    swap_chain_content_ = content;
    if (revealed_ && dcomp_device_ && video_visual_ && target_) {
      video_visual_->SetContent(swap_chain_content_.Get());
      dcomp_device_->Commit();
    }
  }

  bool RevealOrUpdate(const WindowedSurfaceRect& rect) {
    if (!rect.IsValid()) return false;
    std::lock_guard lock(mutex_);
    if (!dcomp_device_ || !target_ || !root_visual_ || !video_visual_ ||
        !clip_ || !swap_chain_content_) {
      return false;
    }
    if (revealed_ && last_rect_ == rect) {
      return true;
    }

    const float offset_x = static_cast<float>(rect.x);
    const float offset_y = static_cast<float>(rect.y);
    const float width_f = static_cast<float>(rect.width);
    const float height_f = static_cast<float>(rect.height);
    const float bot_radius = static_cast<float>(rect.corner_radius);
    const float top_radius = (rect.y == 0) ? bot_radius : 0.0f;

    HRESULT hr = video_visual_->SetOffsetX(offset_x);
    if (SUCCEEDED(hr)) hr = video_visual_->SetOffsetY(offset_y);
    if (SUCCEEDED(hr)) hr = clip_->SetLeft(0.0f);
    if (SUCCEEDED(hr)) hr = clip_->SetTop(0.0f);
    if (SUCCEEDED(hr)) hr = clip_->SetRight(width_f);
    if (SUCCEEDED(hr)) hr = clip_->SetBottom(height_f);
    if (SUCCEEDED(hr)) hr = clip_->SetTopLeftRadiusX(top_radius);
    if (SUCCEEDED(hr)) hr = clip_->SetTopLeftRadiusY(top_radius);
    if (SUCCEEDED(hr)) hr = clip_->SetTopRightRadiusX(top_radius);
    if (SUCCEEDED(hr)) hr = clip_->SetTopRightRadiusY(top_radius);
    if (SUCCEEDED(hr)) hr = clip_->SetBottomLeftRadiusX(bot_radius);
    if (SUCCEEDED(hr)) hr = clip_->SetBottomLeftRadiusY(bot_radius);
    if (SUCCEEDED(hr)) hr = clip_->SetBottomRightRadiusX(bot_radius);
    if (SUCCEEDED(hr)) hr = clip_->SetBottomRightRadiusY(bot_radius);
    if (SUCCEEDED(hr)) {
      hr = video_visual_->SetClip(static_cast<IDCompositionClip*>(clip_.Get()));
    }
    if (SUCCEEDED(hr)) {
      hr = video_visual_->SetContent(swap_chain_content_.Get());
    }
    if (SUCCEEDED(hr)) {
      hr = target_->SetRoot(root_visual_.Get());
    }
    if (SUCCEEDED(hr)) {
      hr = dcomp_device_->Commit();
    }
    if (FAILED(hr)) {
      LOG_WARN("D3D11 Flip DirectComposition Commit failed (hr=0x{:08x})",
               static_cast<uint32_t>(hr));
      HideLocked();
      return false;
    }
    revealed_ = true;
    last_rect_ = rect;
    return true;
  }

  void Hide() {
    std::lock_guard lock(mutex_);
    HideLocked();
  }

  void ClearContentAndHide() {
    std::lock_guard lock(mutex_);
    HideLocked();
    swap_chain_content_.Reset();
  }

  void Reset() {
    std::lock_guard lock(mutex_);
    ResetLocked();
  }

 private:
  void HideLocked() {
    if (video_visual_) {
      video_visual_->SetContent(nullptr);
    }
    if (target_) {
      target_->SetRoot(nullptr);
    }
    if (dcomp_device_) {
      dcomp_device_->Commit();
    }
    revealed_ = false;
    last_rect_ = {};
  }

  void ResetLocked() {
    HideLocked();
    swap_chain_content_.Reset();
    clip_.Reset();
    video_visual_.Reset();
    root_visual_.Reset();
    target_.Reset();
    dcomp_device_.Reset();
    bound_device_.Reset();
    bound_hwnd_ = nullptr;
  }

  mutable std::mutex mutex_;
  ComPtr<ID3D11Device> bound_device_;
  HWND bound_hwnd_ = nullptr;
  ComPtr<IDCompositionDevice> dcomp_device_;
  ComPtr<IDCompositionTarget> target_;
  ComPtr<IDCompositionVisual> root_visual_;
  ComPtr<IDCompositionVisual> video_visual_;
  ComPtr<IDCompositionRectangleClip> clip_;
  ComPtr<IUnknown> swap_chain_content_;
  bool revealed_ = false;
  WindowedSurfaceRect last_rect_{};
};

UINT QueryWindowDpi(HWND hwnd) {
  using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
  static const auto get_dpi_for_window = []() -> GetDpiForWindowFn {
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return nullptr;
    return reinterpret_cast<GetDpiForWindowFn>(
        GetProcAddress(user32, "GetDpiForWindow"));
  }();
  if (get_dpi_for_window && hwnd) {
    const UINT dpi = get_dpi_for_window(hwnd);
    if (dpi >= 72u) return dpi;
  }
  return 96u;
}

bool IsDeviceLostHresult(HRESULT hr) {
  return hr == DXGI_ERROR_DEVICE_REMOVED ||
         hr == DXGI_ERROR_DEVICE_RESET ||
         hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

bool QueryMonitorHdrInfoUncached(HWND hwnd, bool* out_is_hdr,
                                 HMONITOR* out_monitor,
                                 float* out_max_luminance = nullptr,
                                 float* out_min_luminance = nullptr) {
  HMONITOR monitor = (hwnd && IsWindow(hwnd))
                         ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                         : MonitorFromPoint(POINT{0, 0},
                                            MONITOR_DEFAULTTOPRIMARY);
  if (out_monitor) *out_monitor = monitor;
  if (out_is_hdr) *out_is_hdr = false;
  if (out_max_luminance) *out_max_luminance = 0.0f;
  if (out_min_luminance) *out_min_luminance = 0.0f;
  if (!monitor) return false;

  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
    return false;
  }
  ComPtr<IDXGIAdapter1> adapter;
  for (UINT a = 0; SUCCEEDED(factory->EnumAdapters1(
                       a, adapter.ReleaseAndGetAddressOf()));
       ++a) {
    ComPtr<IDXGIOutput> output;
    for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(
                         o, output.ReleaseAndGetAddressOf()));
         ++o) {
      DXGI_OUTPUT_DESC desc{};
      if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop &&
          desc.Monitor == monitor) {
        ComPtr<IDXGIOutput6> output6;
        DXGI_OUTPUT_DESC1 desc1{};
        if (SUCCEEDED(output.As(&output6)) &&
            SUCCEEDED(output6->GetDesc1(&desc1))) {
          const bool hdr =
              desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
          if (out_is_hdr) *out_is_hdr = hdr;
          if (out_max_luminance) *out_max_luminance = desc1.MaxLuminance;
          if (out_min_luminance) *out_min_luminance = desc1.MinLuminance;
          return true;
        }
        return false;
      }
    }
  }
  return false;
}

bool QueryMonitorHdrCached(HWND hwnd, bool force_refresh = false) {
  static std::mutex cache_mutex;
  static HMONITOR cached_monitor = nullptr;
  static bool cached_hdr = false;
  static std::chrono::steady_clock::time_point cached_at{};

  const HMONITOR monitor =
      (hwnd && IsWindow(hwnd))
          ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
          : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(cache_mutex);
    if (!force_refresh && monitor == cached_monitor &&
        cached_at != std::chrono::steady_clock::time_point{} &&
        (now - cached_at) < std::chrono::milliseconds(500)) {
      return cached_hdr;
    }
  }
  bool hdr = false;
  HMONITOR queried_monitor = monitor;
  QueryMonitorHdrInfoUncached(hwnd, &hdr, &queried_monitor);
  {
    std::lock_guard lock(cache_mutex);
    cached_monitor = queried_monitor;
    cached_hdr = hdr;
    cached_at = now;
  }
  return hdr;
}

bool ProbeOutputMpoOverlaySupport(IDXGISwapChain1* swap_chain, HWND hwnd,
                                  bool is_composition_swapchain,
                                  bool present1_active,
                                  MpoOverlayDiagnostics* out_diag) {
  if (!out_diag) return false;
  *out_diag = {};
  out_diag->is_composition_swapchain = is_composition_swapchain;
  out_diag->present1_active = present1_active;

  ComPtr<IDXGIOutput> output;
  if (swap_chain) {
    swap_chain->GetContainingOutput(output.GetAddressOf());
  }
  if (!output) {
    const HMONITOR monitor =
        (hwnd && IsWindow(hwnd))
            ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
            : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (monitor) {
      ComPtr<IDXGIFactory1> factory;
      if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT a = 0; !output && SUCCEEDED(factory->EnumAdapters1(
                                        a, adapter.ReleaseAndGetAddressOf()));
             ++a) {
          ComPtr<IDXGIOutput> candidate;
          for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(
                               o, candidate.ReleaseAndGetAddressOf()));
               ++o) {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(candidate->GetDesc(&desc)) &&
                desc.AttachedToDesktop && desc.Monitor == monitor) {
              output = candidate;
              break;
            }
          }
        }
      }
    }
  }
  if (!output) return false;

  DXGI_OUTPUT_DESC desc{};
  if (SUCCEEDED(output->GetDesc(&desc))) {
    const LONG w = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
    const LONG h = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
    if (w > 0 && h > 0) {
      out_diag->output_width = static_cast<uint32_t>(w);
      out_diag->output_height = static_cast<uint32_t>(h);
    }
  }

  ComPtr<IDXGIOutput2> output2;
  if (SUCCEEDED(output.As(&output2))) {
    out_diag->probed = true;
    out_diag->supports_overlays = (output2->SupportsOverlays() != FALSE);
    return true;
  }
  return false;
}

VideoRenderer::VideoColorSpace ResolveD3D11ColorSpace(
    const MiniRtcNativeVideoFrame* native,
    const VideoRenderer::VideoColorSpace& fallback) {
  if (!native) return fallback;
  return VideoRenderer::ColorSpaceFromMiniRtc(native);
}

bool IsValidD3D11NativeFrame(const MiniRtcNativeVideoFrame& frame) {
  if (frame.struct_size <
          static_cast<uint32_t>(offsetof(MiniRtcNativeVideoFrame, copy_to_nv12) +
                                sizeof(frame.copy_to_nv12)) ||
      !frame.owner || !frame.retain || !frame.release ||
      frame.width == 0 || frame.height == 0 ||
      (frame.width & 1u) != 0 || (frame.height & 1u) != 0 ||
      frame.width > static_cast<uint32_t>((std::numeric_limits<int>::max)()) ||
      frame.height > static_cast<uint32_t>((std::numeric_limits<int>::max)())) {
    return false;
  }
  switch (frame.type) {
    case MiniRtcNativeVideoFrameD3D11DecodedNv12:
      return frame.payload.d3d11_decoded_nv12.texture != nullptr;
    case MiniRtcNativeVideoFrameD3D11DecodedP010:
      return frame.payload.d3d11_decoded_p010.texture != nullptr;
    case MiniRtcNativeVideoFrameD3D11Ayuv444:
      return frame.payload.d3d11_ayuv444.texture != nullptr ||
             frame.payload.d3d11_ayuv444.shared_handle != nullptr;
    case MiniRtcNativeVideoFrameD3D11Nv12:
      return frame.payload.d3d11_nv12.texture != nullptr ||
             frame.payload.d3d11_nv12.shared_handle != nullptr;
    case MiniRtcNativeVideoFrameD3D11P010:
      return frame.payload.d3d11_p010.texture != nullptr ||
             frame.payload.d3d11_p010.shared_handle != nullptr;
    case MiniRtcNativeVideoFrameCudaNv12:
      return frame.payload.cuda_nv12.y_device_pointer != 0 &&
             frame.payload.cuda_nv12.uv_device_pointer != 0 &&
             frame.payload.cuda_nv12.y_stride >= frame.width &&
             frame.payload.cuda_nv12.uv_stride >= frame.width &&
             frame.payload.cuda_nv12.context != nullptr;
    case MiniRtcNativeVideoFrameCudaP010: {
      const uint64_t min_stride = static_cast<uint64_t>(frame.width) * 2ULL;
      return frame.payload.cuda_p010.y_device_pointer != 0 &&
             frame.payload.cuda_p010.uv_device_pointer != 0 &&
             static_cast<uint64_t>(frame.payload.cuda_p010.y_stride) >=
                 min_stride &&
             static_cast<uint64_t>(frame.payload.cuda_p010.uv_stride) >=
                 min_stride &&
             frame.payload.cuda_p010.context != nullptr;
    }
    case MiniRtcNativeVideoFrameCpuNv12:
      return frame.payload.cpu_nv12.y_plane != nullptr &&
             frame.payload.cpu_nv12.uv_plane != nullptr &&
             frame.payload.cpu_nv12.y_stride >= frame.width &&
             frame.payload.cpu_nv12.uv_stride >= frame.width;
    default:
      return false;
  }
}

struct VideoConstants {
  float uv_crop[4];
  float texture_size[2];
  float source_size[2];
  float target_size[2];
  float filter_direction[2];
  uint32_t pixel_format;
  uint32_t filter_mode;
  uint32_t full_range;
  uint32_t bt709;
  float upscale_sharpness;
  uint32_t output_yuv_passthrough;
  uint32_t input_is_packed_yuv;
  uint32_t color_matrix;     // 0=BT.601, 1=BT.709, 2=BT.2020
  uint32_t color_transfer;   // 0=SDR, 1=PQ ST.2084, 2=HLG
  uint32_t is_10bit;         // 0=8-bit, 1=10-bit P010 MSB-aligned
  uint32_t output_hdr10_pq;  // 0=SDR sRGB [0..1], 1=HDR10 BT.2020 PQ [0..1]
  float content_peak_nits;   // Mastering/CLL peak nits (default 1000.0)
};
static_assert(sizeof(VideoConstants) == 96,
              "VideoConstants must match HLSL cbuffer layout");
static_assert((sizeof(VideoConstants) % 16) == 0,
              "VideoConstants must be 16-byte aligned for D3D11");

constexpr char kVideoShaderSource[] = R"hlsl(
Texture2D<float4> tex_y  : register(t0);
Texture2D<float4> tex_uv : register(t1);
SamplerState linear_sampler : register(s0);
SamplerState point_sampler  : register(s1);

cbuffer VideoConstants : register(b0) {
  float4 uv_crop;
  float2 texture_size;
  float2 source_size;
  float2 target_size;
  float2 filter_direction;
  uint   pixel_format;
  uint   filter_mode;
  uint   full_range;
  uint   bt709;
  float  upscale_sharpness;
  uint   output_yuv_passthrough;
  uint   input_is_packed_yuv;
  uint   color_matrix;
  uint   color_transfer;
  uint   is_10bit;
  uint   output_hdr10_pq;
  float  content_peak_nits;
};

struct VSOut {
  float4 pos : SV_Position;
  float2 uv  : TEXCOORD0;
};

VSOut VideoVS(uint vid : SV_VertexID) {
  float2 positions[4] = {
    float2(-1.0,  1.0),
    float2( 1.0,  1.0),
    float2(-1.0, -1.0),
    float2( 1.0, -1.0)
  };
  float2 texcoords[4] = {
    float2(0.0, 0.0),
    float2(1.0, 0.0),
    float2(0.0, 1.0),
    float2(1.0, 1.0)
  };
  VSOut output;
  output.pos = float4(positions[vid], 0.0, 1.0);
  output.uv = texcoords[vid];
  return output;
}

float Lanczos2(float x) {
  x = abs(x);
  float p = 3.14159265359 * max(x, 0.0001);
  float weight = sin(p) * sin(p * 0.5) / (p * p * 0.5);
  return x < 0.0001 ? 1.0 : (x >= 2.0 ? 0.0 : weight);
}

float CasSharpenLuma(float c, float t, float b, float l, float r, float detail) {
  float min_luma = min(c, min(min(t, b), min(l, r)));
  float max_luma = max(c, max(max(t, b), max(l, r)));
  float amp = sqrt(clamp(
      min(min_luma, 1.0 - max_luma) / max(max_luma, 0.0001), 0.0, 1.0));
  float weight = amp * (-0.14 * detail);
  return saturate((c + weight * (t + b + l + r)) / (1.0 + 4.0 * weight));
}

float PqEotfScalar(float pq) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  float n = pow(max(saturate(pq), 0.0), 1.0 / m2);
  float num = max(n - c1, 0.0);
  float den = max(c2 - c3 * n, 1e-6);
  return pow(max(num / den, 0.0), 1.0 / m1);
}

float3 PqEotf(float3 pq) {
  return float3(PqEotfScalar(pq.r), PqEotfScalar(pq.g), PqEotfScalar(pq.b));
}

float PqOetfScalar(float lin) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  float y = pow(max(saturate(lin), 0.0), m1);
  return pow(max((c1 + c2 * y) / (1.0 + c3 * y), 0.0), m2);
}

float3 PqOetf(float3 lin) {
  return float3(PqOetfScalar(lin.r), PqOetfScalar(lin.g), PqOetfScalar(lin.b));
}

float HlgInvOetfScalar(float e) {
  const float a = 0.17883277;
  const float b = 0.28466892;
  const float c = 0.55991073;
  e = saturate(e);
  return (e <= 0.5) ? (e * e) / 3.0 : (exp((e - c) / a) + b) / 12.0;
}

float3 HlgToLinearNits(float3 hlg) {
  float3 lin = float3(HlgInvOetfScalar(hlg.r),
                      HlgInvOetfScalar(hlg.g),
                      HlgInvOetfScalar(hlg.b));
  float ys = dot(lin, float3(0.2627, 0.6780, 0.0593));
  float ootf = 1000.0 * pow(max(ys, 1e-6), 0.2);
  return lin * ootf;
}

float Bt2390Eetf(float e_pq, float src_peak, float dst_peak) {
  if (src_peak <= dst_peak + 1.0) return saturate(e_pq);
  float e_src_max = max(PqOetfScalar(src_peak / 10000.0), 1e-5);
  float e_dst_max = PqOetfScalar(dst_peak / 10000.0);
  float e1 = saturate(e_pq / e_src_max);
  float max_lum = clamp(e_dst_max / e_src_max, 0.01, 1.0);
  float ks = 1.5 * max_lum - 0.5;
  float e2 = e1;
  if (e1 > ks && ks < 1.0) {
    float span = max(1.0 - ks, 1e-5);
    float b = saturate((e1 - ks) / span);
    float b2 = b * b;
    float b3 = b2 * b;
    float h00 = 2.0 * b3 - 3.0 * b2 + 1.0;
    float h10 = b3 - 2.0 * b2 + b;
    float h01 = -2.0 * b3 + 3.0 * b2;
    e2 = h00 * ks + h10 * span + h01 * max_lum;
  }
  return clamp(e2 * e_src_max, 0.0, e_dst_max);
}

float3 Bt2020ToBt709(float3 c) {
  float3 rgb709 = float3(
      dot(c, float3( 1.6604910, -0.5876411, -0.0728499)),
      dot(c, float3(-0.1245505,  1.1328999, -0.0083494)),
      dot(c, float3(-0.0181508, -0.1005789,  1.1187297)));
  float lowest = min(rgb709.r, min(rgb709.g, rgb709.b));
  if (lowest < 0.0) {
    float lum = dot(rgb709, float3(0.2126, 0.7152, 0.0722));
    if (lum <= 0.0) {
      rgb709 = float3(0.0, 0.0, 0.0);
    } else {
      float scale = lum / (lum - lowest);
      rgb709 = lerp(float3(lum, lum, lum), rgb709, scale);
    }
  }
  return saturate(rgb709);
}

float3 Bt709ToBt2020(float3 c) {
  return max(float3(
      dot(c, float3(0.6274040, 0.3292820, 0.0433136)),
      dot(c, float3(0.0690970, 0.9195400, 0.0113612)),
      dot(c, float3(0.0163916, 0.0880132, 0.8955950))), float3(0.0, 0.0, 0.0));
}

float3 LinearToSrgb(float3 lin) {
  lin = saturate(lin);
  float3 lo = 12.92 * lin;
  float3 hi = 1.055 * pow(max(lin, float3(0.0031308, 0.0031308, 0.0031308)), 1.0 / 2.4) - 0.055;
  return lerp(lo, hi, step(0.0031308, lin));
}

float3 SrgbToLinear(float3 srgb) {
  srgb = saturate(srgb);
  float3 lo = srgb / 12.92;
  float3 hi = pow(max((srgb + 0.055) / 1.055, float3(0.0, 0.0, 0.0)), 2.4);
  return lerp(lo, hi, step(0.04045, srgb));
}

float3 MapLinear2020NitsToSdrSrgb(float3 rgb_nits, float src_peak) {
  const float dst_peak = 203.0;
  rgb_nits = max(rgb_nits, float3(0.0, 0.0, 0.0));
  float clamped_src = clamp(src_peak, dst_peak, 10000.0);
  float max_c = max(rgb_nits.r, max(rgb_nits.g, rgb_nits.b));
  float3 mapped_nits = rgb_nits;
  if (max_c > 1e-5 && clamped_src > dst_peak + 1.0) {
    float pq_max = PqOetfScalar(max_c / 10000.0);
    float pq_mapped = Bt2390Eetf(pq_max, clamped_src, dst_peak);
    float mapped_max_nits = PqEotfScalar(pq_mapped) * 10000.0;
    mapped_nits = min(rgb_nits * (mapped_max_nits / max_c), float3(dst_peak, dst_peak, dst_peak));
  } else {
    mapped_nits = min(rgb_nits, float3(dst_peak, dst_peak, dst_peak));
  }
  float3 lin709 = Bt2020ToBt709(mapped_nits / dst_peak);
  return LinearToSrgb(lin709);
}

float3 YuvToRgbAndMap(float3 yuv) {
  float y = yuv.x;
  float2 uv;
  if (is_10bit != 0u || pixel_format == 3u) {
    uv = yuv.yz - float2(32768.0 / 65535.0, 32768.0 / 65535.0);
    if (full_range == 0u) {
      y = (y - (4096.0 / 65535.0)) * (65535.0 / 56064.0);
      uv *= (65535.0 / 57344.0);
    } else {
      y *= (65535.0 / 65472.0);
      uv *= (65535.0 / 65472.0);
    }
  } else {
    uv = yuv.yz - float2(128.0 / 255.0, 128.0 / 255.0);
    if (full_range == 0u) {
      y = (y - 16.0 / 255.0) * (255.0 / 219.0);
      uv *= (255.0 / 224.0);
    }
  }

  float3 rgb;
  if (color_matrix == 2u) {
    rgb = saturate(float3(
        y + 1.4746 * uv.y,
        y - 0.164553 * uv.x - 0.571353 * uv.y,
        y + 1.8814 * uv.x));
  } else if (color_matrix == 1u || bt709 != 0u) {
    rgb = saturate(float3(
        y + 1.5748 * uv.y,
        y - 0.187324 * uv.x - 0.468124 * uv.y,
        y + 1.8556 * uv.x));
  } else {
    rgb = saturate(float3(
        y + 1.402 * uv.y,
        y - 0.344136 * uv.x - 0.714136 * uv.y,
        y + 1.772 * uv.x));
  }

  if (color_transfer != 0u) {
    if (output_hdr10_pq != 0u) {
      // Native HDR10 SwapChain (R10G10B10A2_UNORM + G2084_NONE_P2020):
      // ST.2084 PQ passes through bit-accurately; HLG converts to PQ.
      if (color_transfer == 1u) {
        return rgb;
      }
      float3 hlg_nits = HlgToLinearNits(rgb);
      return PqOetf(hlg_nits / 10000.0);
    }
    // SDR display: ST.2084 PQ / HLG -> BT.2390 Tone-Map -> BT.709 -> sRGB.
    float3 lin_nits = (color_transfer == 1u)
        ? (PqEotf(rgb) * 10000.0)
        : HlgToLinearNits(rgb);
    return MapLinear2020NitsToSdrSrgb(lin_nits, content_peak_nits);
  }

  if (output_hdr10_pq != 0u) {
    // Transient SDR frame rendered on HDR10 PQ swapchain.
    float3 lin = SrgbToLinear(rgb);
    float3 lin2020 = (color_matrix == 2u) ? lin : Bt709ToBt2020(lin);
    return PqOetf(lin2020 * (203.0 / 10000.0));
  }
  return rgb;
}

float2 ClampYCoord(float2 logical_uv) {
  float2 inv_tex = float2(1.0, 1.0) / max(texture_size, float2(1.0, 1.0));
  float2 min_tc = uv_crop.xy + inv_tex * 0.5;
  float2 max_tc = uv_crop.xy + uv_crop.zw - inv_tex * 0.5;
  return clamp(uv_crop.xy + logical_uv * uv_crop.zw, min_tc, max_tc);
}

float2 ClampUvCoord(float2 logical_uv) {
  float2 inv_uv_tex = float2(2.0, 2.0) / max(texture_size, float2(2.0, 2.0));
  float2 min_tc = uv_crop.xy + inv_uv_tex * 0.5;
  float2 max_tc = uv_crop.xy + uv_crop.zw - inv_uv_tex * 0.5;
  return clamp(uv_crop.xy + logical_uv * uv_crop.zw, min_tc, max_tc);
}

float3 SampleLogicalLinear(float2 logical_uv) {
  float2 tc_y = ClampYCoord(logical_uv);
  if (pixel_format == 0u || pixel_format == 3u) {
    float y = tex_y.SampleLevel(linear_sampler, tc_y, 0.0).r;
    float2 uv = tex_uv.SampleLevel(linear_sampler, ClampUvCoord(logical_uv), 0.0).rg;
    return float3(y, uv.x, uv.y);
  }
  float4 s = tex_y.SampleLevel(linear_sampler, tc_y, 0.0);
  if (pixel_format == 1u) {
    // AYUV444 sampled via R8G8B8A8_UNORM: R=V, G=U, B=Y
    return float3(s.b, s.g, s.r);
  }
  return s.rgb;
}

float3 SampleLanczos2(float2 logical_uv) {
  float2 safe_src = max(source_size, float2(1.0, 1.0));
  float2 safe_dst = max(target_size, float2(1.0, 1.0));
  float scale = max(1.0, dot(safe_src / safe_dst, filter_direction));
  float center = dot(logical_uv * safe_src - float2(0.5, 0.5), filter_direction);
  float first = floor(center - 2.0 * scale) + 1.0;

  float3 sum = float3(0.0, 0.0, 0.0);
  float weight_sum = 0.0;
  [loop]
  for (int tap = 0; tap < 16; ++tap) {
    float offset = first + float(tap) - center;
    if (offset >= 2.0 * scale) break;
    float w = Lanczos2(offset / scale);
    float2 step_uv = logical_uv + filter_direction * (offset / safe_src);
    sum += w * SampleLogicalLinear(step_uv);
    weight_sum += w;
  }
  return saturate(sum / max(weight_sum, 0.0001));
}

float3 SampleCatmullRomCas(float2 logical_uv) {
  float2 safe_src = max(source_size, float2(1.0, 1.0));
  float2 inv_src = float2(1.0, 1.0) / safe_src;
  float2 sample_pos = logical_uv * safe_src;
  float2 p1 = floor(sample_pos - float2(0.5, 0.5));
  float2 f = (sample_pos - float2(0.5, 0.5)) - p1;
  float2 f2 = f * f;

  float2 w0 = f * (float2(-0.5, -0.5) + f * (float2(1.0, 1.0) - 0.5 * f));
  float2 w1 = float2(1.0, 1.0) + f2 * (float2(-2.5, -2.5) + 1.5 * f);
  float2 w2 = f * (float2(0.5, 0.5) + f * (float2(2.0, 2.0) - 1.5 * f));
  float2 w3 = f2 * (float2(-0.5, -0.5) + 0.5 * f);

  float2 w12 = w1 + w2;
  float2 offset12 = w2 / w12;

  float2 tc0 = (p1 - float2(0.5, 0.5)) * inv_src;
  float2 tc12 = (p1 + float2(0.5, 0.5) + offset12) * inv_src;
  float2 tc3 = (p1 + float2(2.5, 2.5)) * inv_src;

  float wt = w12.x * w0.y;
  float wl = w0.x * w12.y;
  float wc = w12.x * w12.y;
  float wr = w3.x * w12.y;
  float wb = w12.x * w3.y;
  float inv_w = 1.0 / (wt + wl + wc + wr + wb);

  if (pixel_format == 0u || pixel_format == 3u) {
    // 5-tap Catmull-Rom Bicubic luma reusing cardinal taps for CAS + 1 UV fetch (6 fetches total).
    float y_t = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc12.x, tc0.y)), 0.0).r;
    float y_l = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc0.x, tc12.y)), 0.0).r;
    float y_c = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc12.x, tc12.y)), 0.0).r;
    float y_r = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc3.x, tc12.y)), 0.0).r;
    float y_b = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc12.x, tc3.y)), 0.0).r;
    float bicubic_y = saturate((y_t * wt + y_l * wl + y_c * wc + y_r * wr + y_b * wb) * inv_w);
    float sharp_y = CasSharpenLuma(bicubic_y, y_t, y_b, y_l, y_r, upscale_sharpness);
    float2 uv = tex_uv.SampleLevel(linear_sampler, ClampUvCoord(logical_uv), 0.0).rg;
    return float3(sharp_y, uv.x, uv.y);
  }

  float4 s_t = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc12.x, tc0.y)), 0.0);
  float4 s_l = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc0.x, tc12.y)), 0.0);
  float4 s_c = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc12.x, tc12.y)), 0.0);
  float4 s_r = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc3.x, tc12.y)), 0.0);
  float4 s_b = tex_y.SampleLevel(linear_sampler, ClampYCoord(float2(tc12.x, tc3.y)), 0.0);
  float3 bicubic = saturate((s_t.rgb * wt + s_l.rgb * wl + s_c.rgb * wc + s_r.rgb * wr + s_b.rgb * wb) * inv_w);

  if (pixel_format == 1u) {
    // AYUV444: B=Y, G=U, R=V
    float sharp_y = CasSharpenLuma(bicubic.b, s_t.b, s_b.b, s_l.b, s_r.b, upscale_sharpness);
    return float3(sharp_y, bicubic.g, bicubic.r);
  }

  // BGRA/RGB: sharpen Rec.709 luma while preserving chroma.
  const float3 luma_w = float3(0.2126, 0.7152, 0.0722);
  float lc = dot(bicubic, luma_w);
  float lt = dot(s_t.rgb, luma_w);
  float ll = dot(s_l.rgb, luma_w);
  float lr = dot(s_r.rgb, luma_w);
  float lb = dot(s_b.rgb, luma_w);
  float sharp_luma = CasSharpenLuma(lc, lt, lb, ll, lr, upscale_sharpness);
  return saturate(bicubic + float3(sharp_luma - lc, sharp_luma - lc, sharp_luma - lc));
}

float4 VideoPS(VSOut input) : SV_Target {
  float3 sample_color;
  if (filter_mode == 3u && (filter_direction.x + filter_direction.y) > 0.5) {
    sample_color = SampleLanczos2(input.uv);
  } else if (filter_mode == 2u && upscale_sharpness > 0.0) {
    sample_color = SampleCatmullRomCas(input.uv);
  } else if (filter_mode == 1u) {
    float2 tc_y = ClampYCoord(input.uv);
    if (pixel_format == 0u || pixel_format == 3u) {
      // Exact point-sampled luma + smooth linear 4:2:0 chroma.
      float y = tex_y.SampleLevel(point_sampler, tc_y, 0.0).r;
      float2 uv = tex_uv.SampleLevel(linear_sampler, ClampUvCoord(input.uv), 0.0).rg;
      sample_color = float3(y, uv.x, uv.y);
    } else if (pixel_format == 1u) {
      float4 s = tex_y.SampleLevel(point_sampler, tc_y, 0.0);
      sample_color = float3(s.b, s.g, s.r);
    } else {
      sample_color = tex_y.SampleLevel(point_sampler, tc_y, 0.0).rgb;
    }
  } else {
    sample_color = SampleLogicalLinear(input.uv);
  }

  if (output_yuv_passthrough != 0u) {
    return float4(sample_color, 1.0);
  }

  if (pixel_format == 2u && input_is_packed_yuv == 0u) {
    if (output_hdr10_pq != 0u) {
      return float4(PqOetf(Bt709ToBt2020(SrgbToLinear(sample_color)) * (203.0 / 10000.0)), 1.0);
    }
    return float4(saturate(sample_color), 1.0);
  }
  return float4(YuvToRgbAndMap(sample_color), 1.0);
}
)hlsl";

LRESULT CALLBACK FlipChildWndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                  LPARAM lparam) {
  switch (msg) {
    case WM_NCHITTEST:
      // Pass all mouse hits transparently through to the parent Slint HWND.
      return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      ValidateRect(hwnd, nullptr);
      return 0;
    default:
      return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
}

LRESULT CALLBACK StatsOverlayWndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                     LPARAM lparam) {
  switch (msg) {
    case WM_NCHITTEST:
      return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_ERASEBKGND:
      return 1;
    default:
      return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
}

bool EnsureWindowClassesRegistered() {
  static const bool registered = []() -> bool {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW child_wc{};
    child_wc.cbSize = sizeof(child_wc);
    child_wc.lpfnWndProc = FlipChildWndProc;
    child_wc.hInstance = instance;
    child_wc.lpszClassName = kFlipChildWindowClass;
    const ATOM child_atom = RegisterClassExW(&child_wc);
    if (!child_atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      return false;
    }

    WNDCLASSEXW overlay_wc{};
    overlay_wc.cbSize = sizeof(overlay_wc);
    overlay_wc.lpfnWndProc = StatsOverlayWndProc;
    overlay_wc.hInstance = instance;
    overlay_wc.lpszClassName = kStatsOverlayWindowClass;
    const ATOM overlay_atom = RegisterClassExW(&overlay_wc);
    if (!overlay_atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      return false;
    }

    WNDCLASSEXW handle_wc{};
    handle_wc.cbSize = sizeof(handle_wc);
    handle_wc.lpfnWndProc = StatsOverlayWndProc;
    handle_wc.hInstance = instance;
    handle_wc.lpszClassName = kControlHandleWindowClass;
    const ATOM handle_atom = RegisterClassExW(&handle_wc);
    if (!handle_atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      return false;
    }
    return true;
  }();
  return registered;
}

std::wstring Utf8SingleLineToWide(const std::string& text) {
  if (text.empty()) return {};
  std::string cleaned;
  cleaned.reserve(text.size());
  for (char ch : text) {
    cleaned.push_back((ch == '\n' || ch == '\r') ? ' ' : ch);
  }
  const int needed = MultiByteToWideChar(
      CP_UTF8, 0, cleaned.data(), static_cast<int>(cleaned.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring wide(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, cleaned.data(),
                      static_cast<int>(cleaned.size()), wide.data(), needed);
  return wide;
}

// Dynamically loads d2d1.dll and dwrite.dll from System32 so no extra import
// libraries or xmake changes are needed.
class Direct2DOverlayRuntime {
 public:
  static Direct2DOverlayRuntime& Get() {
    static Direct2DOverlayRuntime instance;
    return instance;
  }

  bool Available() const { return d2d_factory_ != nullptr && dwrite_factory_ != nullptr; }
  ID2D1Factory* D2DFactory() const { return d2d_factory_.Get(); }
  IDWriteFactory* DWriteFactory() const { return dwrite_factory_.Get(); }

 private:
  Direct2DOverlayRuntime() {
    d2d1_module_ = LoadLibraryExW(L"d2d1.dll", nullptr,
                                  LOAD_LIBRARY_SEARCH_SYSTEM32);
    dwrite_module_ = LoadLibraryExW(L"dwrite.dll", nullptr,
                                    LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d2d1_module_ || !dwrite_module_) return;

    using D2D1CreateFactoryFn = HRESULT(WINAPI*)(
        D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*, void**);
    using DWriteCreateFactoryFn = HRESULT(WINAPI*)(
        DWRITE_FACTORY_TYPE, REFIID, IUnknown**);

    auto create_d2d = reinterpret_cast<D2D1CreateFactoryFn>(
        GetProcAddress(d2d1_module_, "D2D1CreateFactory"));
    auto create_dwrite = reinterpret_cast<DWriteCreateFactoryFn>(
        GetProcAddress(dwrite_module_, "DWriteCreateFactory"));
    if (!create_d2d || !create_dwrite) return;

    ComPtr<ID2D1Factory> d2d;
    if (FAILED(create_d2d(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                          __uuidof(ID2D1Factory), nullptr,
                          reinterpret_cast<void**>(d2d.GetAddressOf())))) {
      return;
    }
    ComPtr<IUnknown> dwrite_unk;
    if (FAILED(create_dwrite(DWRITE_FACTORY_TYPE_SHARED,
                             __uuidof(IDWriteFactory),
                             dwrite_unk.GetAddressOf()))) {
      return;
    }
    ComPtr<IDWriteFactory> dwrite;
    if (FAILED(dwrite_unk.As(&dwrite))) return;

    d2d_factory_ = std::move(d2d);
    dwrite_factory_ = std::move(dwrite);
  }

  // Keep loaded for process lifetime like CudaDriver.
  HMODULE d2d1_module_ = nullptr;
  HMODULE dwrite_module_ = nullptr;
  ComPtr<ID2D1Factory> d2d_factory_;
  ComPtr<IDWriteFactory> dwrite_factory_;
};

D2D1_COLOR_F OverlayToneColor(
    VideoRenderer::DirectScanoutStatsOverlay::Tone tone, bool transparent) {
  using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
  switch (tone) {
    case Tone::Good:
      return D2D1_COLOR_F{0.35f, 0.90f, 0.55f, 1.0f};
    case Tone::Warning:
      return D2D1_COLOR_F{0.99f, 0.77f, 0.25f, 1.0f};
    case Tone::Danger:
      return D2D1_COLOR_F{0.98f, 0.45f, 0.45f, 1.0f};
    case Tone::Accent:
      return D2D1_COLOR_F{0.44f, 0.78f, 1.00f, 1.0f};
    case Tone::Neutral:
    default: {
      const float v = transparent ? 0.99f : 0.97f;
      return D2D1_COLOR_F{v, v, v, 1.0f};
    }
  }
}

COLORREF OverlayToneGdiColor(
    VideoRenderer::DirectScanoutStatsOverlay::Tone tone, bool transparent) {
  using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
  switch (tone) {
    case Tone::Good:
      return RGB(89, 230, 140);
    case Tone::Warning:
      return RGB(252, 196, 64);
    case Tone::Danger:
      return RGB(250, 115, 115);
    case Tone::Accent:
      return RGB(112, 199, 255);
    case Tone::Neutral:
    default:
      return transparent ? RGB(252, 252, 252) : RGB(247, 247, 247);
  }
}

// Lightweight top-level WS_EX_LAYERED stats card anchored to the stream window.
// Lives exclusively on the UI thread and never interferes with input or focus.
class LayeredStatsOverlay {
 public:
  LayeredStatsOverlay() = default;
  ~LayeredStatsOverlay() { Destroy(); }

  void Destroy() {
    Hide();
    dc_target_.Reset();
    if (overlay_hwnd_) {
      DestroyWindow(overlay_hwnd_);
      overlay_hwnd_ = nullptr;
    }
    owner_hwnd_ = nullptr;
    rendered_overlay_ = {};
    rendered_dpi_ = 0;
    card_width_ = 0;
    card_height_ = 0;
  }

  void Hide() {
    if (overlay_hwnd_ && visible_) {
      ShowWindow(overlay_hwnd_, SW_HIDE);
    }
    visible_ = false;
  }

  void Sync(HWND host_hwnd, bool should_show,
            const VideoRenderer::DirectScanoutStatsOverlay& overlay) {
    if (!should_show || !host_hwnd || !IsWindow(host_hwnd)) {
      Hide();
      return;
    }
    const bool has_content =
        !overlay.header_text.empty() || !overlay.rows.empty();
    if (!overlay.visible || !has_content) {
      Hide();
      return;
    }
    if (!EnsureWindow(host_hwnd)) {
      Hide();
      return;
    }

    const UINT dpi = QueryWindowDpi(host_hwnd);
    const float dpi_scale = static_cast<float>(dpi) / 96.0f;

    RECT client{};
    if (!GetClientRect(host_hwnd, &client)) {
      Hide();
      return;
    }
    const int client_w = client.right - client.left;
    const int client_h = client.bottom - client.top;
    if (client_w <= 0 || client_h <= 0) {
      Hide();
      return;
    }
    POINT origin{0, 0};
    if (!ClientToScreen(host_hwnd, &origin)) {
      Hide();
      return;
    }

    const bool content_dirty =
        !has_rendered_ || rendered_overlay_ != overlay || rendered_dpi_ != dpi;
    if (content_dirty) {
      if (!RenderOverlaySurface(overlay, dpi_scale, origin, client_w, client_h)) {
        Hide();
        return;
      }
      rendered_overlay_ = overlay;
      rendered_dpi_ = dpi;
      has_rendered_ = true;
    } else if (card_width_ > 0 && card_height_ > 0) {
      const StatsCardRect anchor = d3d11_flip::ComputeStatsCardAnchorRect(
          origin.x, origin.y, client_w, client_h, card_width_, card_height_,
          dpi_scale);
      if (anchor.x != last_anchor_x_ || anchor.y != last_anchor_y_) {
        SetWindowPos(overlay_hwnd_, HWND_TOP, anchor.x, anchor.y,
                     anchor.width, anchor.height,
                     SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER);
        last_anchor_x_ = anchor.x;
        last_anchor_y_ = anchor.y;
      }
    }

    if (!visible_) {
      SetWindowPos(overlay_hwnd_, HWND_TOP, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
      visible_ = true;
    }
  }

 private:
  bool EnsureWindow(HWND host_hwnd) {
    if (overlay_hwnd_ && owner_hwnd_ == host_hwnd && IsWindow(overlay_hwnd_)) {
      return true;
    }
    Destroy();
    if (!EnsureWindowClassesRegistered()) return false;
    const DWORD ex_style = WS_EX_LAYERED | WS_EX_TRANSPARENT |
                           WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    overlay_hwnd_ = CreateWindowExW(
        ex_style, kStatsOverlayWindowClass, L"", WS_POPUP, 0, 0, 1, 1,
        host_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!overlay_hwnd_) return false;
    owner_hwnd_ = host_hwnd;
    has_rendered_ = false;
    return true;
  }

  bool RenderOverlaySurface(
      const VideoRenderer::DirectScanoutStatsOverlay& overlay,
      float dpi_scale, POINT host_origin, int client_w, int client_h) {
    auto& d2d = Direct2DOverlayRuntime::Get();
    if (d2d.Available() &&
        RenderWithDirect2D(overlay, dpi_scale, host_origin, client_w, client_h)) {
      return true;
    }
    return RenderWithGdiFallback(overlay, dpi_scale, host_origin, client_w,
                                 client_h);
  }

  bool RenderWithDirect2D(
      const VideoRenderer::DirectScanoutStatsOverlay& overlay,
      float dpi_scale, POINT host_origin, int client_w, int client_h) {
    auto& d2d = Direct2DOverlayRuntime::Get();
    ID2D1Factory* factory = d2d.D2DFactory();
    IDWriteFactory* dwrite = d2d.DWriteFactory();
    if (!factory || !dwrite) return false;

    using Style = VideoRenderer::DirectScanoutStatsOverlay::Style;
    using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
    const bool transparent = (overlay.style == Style::Transparent);
    const StatsCardMetrics m = d3d11_flip::GetStatsCardMetrics(overlay.compact);
    const float s = (std::max)(1.0f, dpi_scale);

    const auto make_format = [&](float size_pt, DWRITE_FONT_WEIGHT weight,
                                 DWRITE_TEXT_ALIGNMENT align) -> ComPtr<IDWriteTextFormat> {
      ComPtr<IDWriteTextFormat> fmt;
      if (FAILED(dwrite->CreateTextFormat(
              L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
              DWRITE_FONT_STRETCH_NORMAL, size_pt * s, L"", fmt.GetAddressOf()))) {
        return nullptr;
      }
      fmt->SetTextAlignment(align);
      fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
      DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
      fmt->SetTrimming(&trimming, nullptr);
      return fmt;
    };

    const auto label_fmt =
        make_format(m.label_font_size, DWRITE_FONT_WEIGHT_REGULAR,
                    DWRITE_TEXT_ALIGNMENT_LEADING);
    const auto value_fmt =
        make_format(m.value_font_size, DWRITE_FONT_WEIGHT_MEDIUM,
                    DWRITE_TEXT_ALIGNMENT_TRAILING);
    const auto solo_fmt =
        make_format(m.value_font_size, DWRITE_FONT_WEIGHT_MEDIUM,
                    DWRITE_TEXT_ALIGNMENT_LEADING);
    const auto header_fmt =
        make_format(m.header_font_size, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                    DWRITE_TEXT_ALIGNMENT_LEADING);
    const auto badge_fmt =
        make_format(m.badge_font_size, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                    transparent ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                : DWRITE_TEXT_ALIGNMENT_CENTER);
    if (!label_fmt || !value_fmt || !solo_fmt || !header_fmt || !badge_fmt) {
      return false;
    }

    const auto measure_width = [&](const std::wstring& text,
                                   IDWriteTextFormat* fmt) -> float {
      if (text.empty()) return 0.0f;
      ComPtr<IDWriteTextLayout> layout;
      if (FAILED(dwrite->CreateTextLayout(
              text.c_str(), static_cast<UINT32>(text.size()), fmt, 2000.0f,
              100.0f, layout.GetAddressOf()))) {
        return 0.0f;
      }
      DWRITE_TEXT_METRICS metrics{};
      if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
      return metrics.widthIncludingTrailingWhitespace;
    };

    const std::wstring header_w = Utf8SingleLineToWide(overlay.header_text);
    const std::wstring badge_w = Utf8SingleLineToWide(overlay.header_badge);
    const bool has_header = !header_w.empty();

    std::vector<std::pair<std::wstring, std::wstring>> rows_w;
    rows_w.reserve(overlay.rows.size());
    for (const auto& [k, v] : overlay.rows) {
      rows_w.emplace_back(Utf8SingleLineToWide(k), Utf8SingleLineToWide(v));
    }

    const float pad_x = m.pad_x * s;
    const float pad_y = m.pad_y * s;
    const float header_h = m.header_height * s;
    const float header_gap = m.header_gap * s;
    const float row_h = m.row_height * s;
    const float row_spacing = m.row_spacing * s;
    const float col_gap = m.column_gap * s;
    const float dot_size = m.dot_size * s;
    const float dot_gap = m.dot_gap * s;
    const float badge_pad_x = m.badge_pad_x * s;
    const float badge_gap = m.badge_gap * s;
    const float stroke_pad = transparent ? (3.0f * s) : 0.0f;

    float max_row_w = 0.0f;
    float badge_text_w = 0.0f;
    if (has_header) {
      float w = dot_size + dot_gap + measure_width(header_w, header_fmt.Get()) +
                stroke_pad;
      if (!badge_w.empty()) {
        badge_text_w = measure_width(badge_w, badge_fmt.Get());
        w += badge_gap + badge_text_w +
             (transparent ? stroke_pad : badge_pad_x * 2.0f);
      }
      max_row_w = (std::max)(max_row_w, w);
    }
    for (const auto& [lbl, val] : rows_w) {
      const float val_w = measure_width(val, value_fmt.Get());
      if (lbl.empty()) {
        max_row_w = (std::max)(max_row_w, val_w + stroke_pad);
      } else {
        const float lbl_w = measure_width(lbl, label_fmt.Get());
        max_row_w = (std::max)(max_row_w, lbl_w + col_gap + val_w + stroke_pad);
      }
    }

    const float raw_w = std::ceil(max_row_w + pad_x * 2.0f + 2.0f * s);
    const int width = static_cast<int>(
        std::clamp(raw_w, m.min_width * s, m.max_width * s));

    float content_h = 0.0f;
    if (has_header) {
      content_h += header_h;
      if (!rows_w.empty()) content_h += header_gap;
    }
    if (!rows_w.empty()) {
      const float count = static_cast<float>(rows_w.size());
      content_h += count * row_h + (std::max)(0.0f, count - 1.0f) * row_spacing;
    }
    const float min_h = (has_header ? header_h : row_h) + pad_y * 2.0f;
    const float raw_h =
        std::ceil(content_h + pad_y * 2.0f + (transparent ? 2.0f * s : 0.0f));
    const int height = static_cast<int>(
        std::clamp(raw_h, min_h, m.max_height * s));
    if (width <= 0 || height <= 0) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;  // Top-down premultiplied BGRA DIB.
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return false;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    void* bits = nullptr;
    HBITMAP dib =
        mem_dc ? CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0)
               : nullptr;
    if (!mem_dc || !dib || !bits) {
      if (dib) DeleteObject(dib);
      if (mem_dc) DeleteDC(mem_dc);
      ReleaseDC(nullptr, screen_dc);
      return false;
    }
    std::memset(bits, 0, static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    HGDIOBJ old_bitmap = SelectObject(mem_dc, dib);

    if (!dc_target_) {
      D2D1_RENDER_TARGET_PROPERTIES props{};
      props.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
      props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
      props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
      props.dpiX = 96.0f;
      props.dpiY = 96.0f;
      props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
      props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;
      if (FAILED(factory->CreateDCRenderTarget(&props, dc_target_.GetAddressOf()))) {
        SelectObject(mem_dc, old_bitmap);
        DeleteObject(dib);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, screen_dc);
        return false;
      }
      dc_target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    }

    RECT bind_rc{0, 0, width, height};
    HRESULT hr = dc_target_->BindDC(mem_dc, &bind_rc);
    if (SUCCEEDED(hr)) {
      dc_target_->BeginDraw();
      const D2D1_COLOR_F clear_color{0.0f, 0.0f, 0.0f, 0.0f};
      dc_target_->Clear(&clear_color);

      const D2D1_COLOR_F white_color{1.0f, 1.0f, 1.0f, 1.0f};
      const D2D1_COLOR_F shadow_color{0.0f, 0.0f, 0.0f, 0.85f};
      ComPtr<ID2D1SolidColorBrush> brush;
      dc_target_->CreateSolidColorBrush(&white_color, nullptr,
                                        brush.GetAddressOf());
      ComPtr<ID2D1SolidColorBrush> shadow_brush;
      dc_target_->CreateSolidColorBrush(&shadow_color, nullptr,
                                        shadow_brush.GetAddressOf());

      const auto draw_text = [&](const std::wstring& text, IDWriteTextFormat* fmt,
                                 const D2D1_RECT_F& rect, D2D1_COLOR_F color) {
        if (text.empty() || !brush) return;
        const float box_w = (std::max)(1.0f, rect.right - rect.left);
        const float box_h = (std::max)(1.0f, rect.bottom - rect.top);
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwrite->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), fmt, box_w,
                box_h, layout.GetAddressOf()))) {
          return;
        }
        if (transparent && shadow_brush) {
          const float off = (std::max)(1.0f, 0.9f * s);
          const D2D1_POINT_2F offsets[4] = {
              {-off, 0.0f}, {off, 0.0f}, {0.0f, -off}, {0.0f, off}};
          for (const auto& d : offsets) {
            const D2D1_POINT_2F pt{rect.left + d.x, rect.top + d.y};
            dc_target_->DrawTextLayout(pt, layout.Get(), shadow_brush.Get(),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
          }
        }
        brush->SetColor(&color);
        const D2D1_POINT_2F origin{rect.left, rect.top};
        dc_target_->DrawTextLayout(origin, layout.Get(), brush.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
      };

      if (brush && !transparent) {
        const float radius = m.corner_radius * s;
        const D2D1_ROUNDED_RECT card{
            D2D1_RECT_F{0.5f, 0.5f, static_cast<float>(width) - 0.5f,
                        static_cast<float>(height) - 0.5f},
            radius, radius};
        const D2D1_COLOR_F card_bg{0.055f, 0.071f, 0.094f, 0.72f};
        brush->SetColor(&card_bg);
        dc_target_->FillRoundedRectangle(&card, brush.Get());
        const D2D1_COLOR_F card_border{1.0f, 1.0f, 1.0f, 0.14f};
        brush->SetColor(&card_border);
        dc_target_->DrawRoundedRectangle(&card, brush.Get(), (std::max)(1.0f, s),
                                         nullptr);
      }

      const float content_w = (std::max)(1.0f, static_cast<float>(width) - pad_x * 2.0f);
      const float max_bottom = static_cast<float>(height) - pad_y;
      float y = pad_y;

      if (brush && has_header && y + header_h <= max_bottom + 2.0f * s) {
        const D2D1_COLOR_F dot_color = overlay.header_tone == Tone::Neutral
            ? D2D1_COLOR_F{transparent ? 0.85f : 0.68f,
                           transparent ? 0.85f : 0.68f,
                           transparent ? 0.85f : 0.68f, 1.0f}
            : OverlayToneColor(overlay.header_tone, transparent);
        const float dot_r = dot_size * 0.5f;
        const D2D1_ELLIPSE dot{
            D2D1_POINT_2F{pad_x + dot_r, y + header_h * 0.5f}, dot_r, dot_r};
        if (transparent && shadow_brush) {
          dc_target_->DrawEllipse(&dot, shadow_brush.Get(), 1.4f * s, nullptr);
        }
        brush->SetColor(&dot_color);
        dc_target_->FillEllipse(&dot, brush.Get());

        float reserved_right = 0.0f;
        if (!badge_w.empty()) {
          const float badge_box_w = (std::min)(
              content_w * 0.45f,
              std::ceil(badge_text_w) + 2.0f * s +
                  (transparent ? 2.0f * s : badge_pad_x * 2.0f));
          const float badge_box_h = (std::min)(
              header_h, (m.badge_font_size + (transparent ? 3.0f : 5.0f)) * s);
          const float badge_x = pad_x + content_w - badge_box_w;
          const float badge_y = y + (header_h - badge_box_h) * 0.5f;
          const D2D1_COLOR_F accent = OverlayToneColor(Tone::Accent, transparent);
          if (!transparent) {
            const D2D1_ROUNDED_RECT pill{
                D2D1_RECT_F{badge_x, badge_y, badge_x + badge_box_w,
                            badge_y + badge_box_h},
                4.0f * s, 4.0f * s};
            const D2D1_COLOR_F pill_fill{accent.r, accent.g, accent.b, 0.18f};
            brush->SetColor(&pill_fill);
            dc_target_->FillRoundedRectangle(&pill, brush.Get());
            const D2D1_COLOR_F pill_stroke{accent.r, accent.g, accent.b, 0.35f};
            brush->SetColor(&pill_stroke);
            dc_target_->DrawRoundedRectangle(&pill, brush.Get(), 0.75f * s,
                                             nullptr);
          }
          draw_text(badge_w, badge_fmt.Get(),
                    D2D1_RECT_F{badge_x, badge_y, badge_x + badge_box_w,
                                badge_y + badge_box_h},
                    accent);
          reserved_right = badge_box_w + badge_gap;
        }

        const float title_x = pad_x + dot_size + dot_gap;
        const float title_w =
            (std::max)(0.0f, content_w - (dot_size + dot_gap) - reserved_right);
        if (title_w >= 4.0f) {
          draw_text(header_w, header_fmt.Get(),
                    D2D1_RECT_F{title_x, y, title_x + title_w, y + header_h},
                    OverlayToneColor(Tone::Neutral, transparent));
        }

        y += header_h;
        if (!rows_w.empty()) {
          if (!transparent) {
            const float div_y = std::floor(y + header_gap * 0.5f) + 0.5f;
            const D2D1_COLOR_F div_color{1.0f, 1.0f, 1.0f, 0.10f};
            brush->SetColor(&div_color);
            dc_target_->DrawLine(D2D1_POINT_2F{pad_x, div_y},
                                 D2D1_POINT_2F{pad_x + content_w, div_y},
                                 brush.Get(), (std::max)(1.0f, s * 0.75f),
                                 nullptr);
          }
          y += header_gap;
        }
      }

      const D2D1_COLOR_F label_color = transparent
          ? D2D1_COLOR_F{0.92f, 0.92f, 0.92f, 0.96f}
          : D2D1_COLOR_F{0.76f, 0.76f, 0.76f, 1.0f};
      for (size_t i = 0; i < rows_w.size(); ++i) {
        if (y + row_h > max_bottom + 2.0f * s) break;
        const auto& [lbl, val] = rows_w[i];
        const Tone tone = i < overlay.row_tones.size() ? overlay.row_tones[i]
                                                       : Tone::Neutral;
        const D2D1_COLOR_F val_color = OverlayToneColor(tone, transparent);
        if (lbl.empty()) {
          draw_text(val, solo_fmt.Get(),
                    D2D1_RECT_F{pad_x, y, pad_x + content_w, y + row_h},
                    val_color);
        } else {
          const float desired_val_w =
              std::ceil(measure_width(val, value_fmt.Get())) +
              (transparent ? 4.0f * s : 2.0f * s);
          const float min_label_reserve = (overlay.compact ? 36.0f : 44.0f) * s;
          const float max_val_w = (std::min)(
              content_w,
              (std::max)(56.0f * s, content_w - col_gap - min_label_reserve));
          const float val_w = std::clamp(desired_val_w, 0.0f, max_val_w);
          const float lbl_w = (std::max)(0.0f, content_w - val_w - col_gap);
          if (lbl_w >= 4.0f) {
            draw_text(lbl, label_fmt.Get(),
                      D2D1_RECT_F{pad_x, y, pad_x + lbl_w, y + row_h},
                      label_color);
          }
          if (val_w >= 4.0f) {
            draw_text(val, value_fmt.Get(),
                      D2D1_RECT_F{pad_x + content_w - val_w, y,
                                  pad_x + content_w, y + row_h},
                      val_color);
          }
        }
        y += row_h + row_spacing;
      }

      hr = dc_target_->EndDraw();
      if (hr == D2DERR_RECREATE_TARGET) {
        dc_target_.Reset();
      }
    }

    const bool ok = SUCCEEDED(hr) &&
                    CommitLayeredDib(screen_dc, mem_dc, host_origin, client_w,
                                     client_h, width, height, dpi_scale);
    SelectObject(mem_dc, old_bitmap);
    DeleteObject(dib);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    return ok;
  }

  bool RenderWithGdiFallback(
      const VideoRenderer::DirectScanoutStatsOverlay& overlay,
      float dpi_scale, POINT host_origin, int client_w, int client_h) {
    using Style = VideoRenderer::DirectScanoutStatsOverlay::Style;
    using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
    const bool transparent = (overlay.style == Style::Transparent);
    const StatsCardMetrics m = d3d11_flip::GetStatsCardMetrics(overlay.compact);
    const float s = (std::max)(1.0f, dpi_scale);

    const int width = static_cast<int>(std::lround((overlay.compact ? 210.0f : 250.0f) * s));
    const int row_h = static_cast<int>(std::lround(m.row_height * s));
    const int pad_x = static_cast<int>(std::lround(m.pad_x * s));
    const int pad_y = static_cast<int>(std::lround(m.pad_y * s));
    const int total_lines =
        (!overlay.header_text.empty() ? 1 : 0) + static_cast<int>(overlay.rows.size());
    const int height = std::clamp(
        pad_y * 2 + (std::max)(1, total_lines) * (row_h + 2),
        row_h + pad_y * 2, static_cast<int>(std::lround(m.max_height * s)));

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return false;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    void* bits = nullptr;
    HBITMAP dib =
        mem_dc ? CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0)
               : nullptr;
    if (!mem_dc || !dib || !bits) {
      if (dib) DeleteObject(dib);
      if (mem_dc) DeleteDC(mem_dc);
      ReleaseDC(nullptr, screen_dc);
      return false;
    }

    auto* pixels = static_cast<uint32_t*>(bits);
    const size_t pixel_count =
        static_cast<size_t>(width) * static_cast<size_t>(height);
    const uint32_t bg_pixel = transparent ? 0x00000000u : 0xB8111318u;
    std::fill(pixels, pixels + pixel_count, bg_pixel);

    HGDIOBJ old_bitmap = SelectObject(mem_dc, dib);
    HFONT font = CreateFontW(
        -static_cast<int>(std::lround(m.value_font_size * s)), 0, 0, 0,
        FW_MEDIUM, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS,
        L"Segoe UI");
    HGDIOBJ old_font = font ? SelectObject(mem_dc, font) : nullptr;
    SetBkMode(mem_dc, TRANSPARENT);

    int y = pad_y;
    if (!overlay.header_text.empty()) {
      std::wstring header = Utf8SingleLineToWide(overlay.header_text);
      if (!overlay.header_badge.empty()) {
        header += L"  [";
        header += Utf8SingleLineToWide(overlay.header_badge);
        header += L"]";
      }
      RECT rc{pad_x, y, width - pad_x, y + row_h};
      SetTextColor(mem_dc, OverlayToneGdiColor(overlay.header_tone, transparent));
      DrawTextW(mem_dc, header.c_str(), static_cast<int>(header.size()), &rc,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
      y += row_h + 4;
    }
    for (size_t i = 0; i < overlay.rows.size(); ++i) {
      if (y + row_h > height - pad_y + 2) break;
      const std::wstring lbl = Utf8SingleLineToWide(overlay.rows[i].first);
      const std::wstring val = Utf8SingleLineToWide(overlay.rows[i].second);
      const Tone tone = i < overlay.row_tones.size() ? overlay.row_tones[i]
                                                     : Tone::Neutral;
      RECT rc{pad_x, y, width - pad_x, y + row_h};
      if (!lbl.empty()) {
        SetTextColor(mem_dc, RGB(194, 194, 194));
        DrawTextW(mem_dc, lbl.c_str(), static_cast<int>(lbl.size()), &rc,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
      }
      SetTextColor(mem_dc, OverlayToneGdiColor(tone, transparent));
      DrawTextW(mem_dc, val.c_str(), static_cast<int>(val.size()), &rc,
                (lbl.empty() ? DT_LEFT : DT_RIGHT) | DT_VCENTER |
                    DT_SINGLELINE | DT_END_ELLIPSIS);
      y += row_h + 2;
    }

    // GDI text rendering clears alpha byte on drawn pixels; restore premultiplied alpha.
    for (size_t i = 0; i < pixel_count; ++i) {
      if (pixels[i] != bg_pixel) {
        pixels[i] = (pixels[i] & 0x00FFFFFFu) | 0xFF000000u;
      }
    }

    if (old_font) SelectObject(mem_dc, old_font);
    if (font) DeleteObject(font);
    const bool ok = CommitLayeredDib(screen_dc, mem_dc, host_origin, client_w,
                                     client_h, width, height, dpi_scale);
    SelectObject(mem_dc, old_bitmap);
    DeleteObject(dib);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    return ok;
  }

  bool CommitLayeredDib(HDC screen_dc, HDC mem_dc, POINT host_origin,
                        int client_w, int client_h, int width, int height,
                        float dpi_scale) {
    const StatsCardRect anchor = d3d11_flip::ComputeStatsCardAnchorRect(
        host_origin.x, host_origin.y, client_w, client_h, width, height,
        dpi_scale);
    POINT pt_dst{anchor.x, anchor.y};
    POINT pt_src{0, 0};
    SIZE sz{width, height};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    if (!UpdateLayeredWindow(overlay_hwnd_, screen_dc, &pt_dst, &sz, mem_dc,
                             &pt_src, 0, &blend, ULW_ALPHA)) {
      return false;
    }
    card_width_ = width;
    card_height_ = height;
    last_anchor_x_ = anchor.x;
    last_anchor_y_ = anchor.y;
    return true;
  }

  HWND overlay_hwnd_ = nullptr;
  HWND owner_hwnd_ = nullptr;
  ComPtr<ID2D1DCRenderTarget> dc_target_;
  VideoRenderer::DirectScanoutStatsOverlay rendered_overlay_;
  UINT rendered_dpi_ = 0;
  int card_width_ = 0;
  int card_height_ = 0;
  int last_anchor_x_ = 0;
  int last_anchor_y_ = 0;
  bool visible_ = false;
  bool has_rendered_ = false;
};

// Lightweight click-through WS_EX_LAYERED mirror of the collapsed StreamWindow
// floating control handle while windowed ChildHwndFlip covers the video rect.
// Owned by host_hwnd (non-topmost) so it stays directly over the stream window
// and behind other foreground apps, and passes 100% of hover/click events to
// Slint's logo-button to trigger instant WGL expansion.
class LayeredControlHandleOverlay {
 public:
  LayeredControlHandleOverlay() = default;
  ~LayeredControlHandleOverlay() { Destroy(); }

  void Destroy() {
    Hide();
    if (hwnd_) {
      DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
    owner_hwnd_ = nullptr;
    rendered_placement_ = {};
    has_rendered_ = false;
  }

  void Hide() {
    if (hwnd_ && visible_) {
      ShowWindow(hwnd_, SW_HIDE);
    }
    visible_ = false;
  }

  // Returns false when the overlay cannot be created or updated; callers treat
  // false as a fuse to fall back safely to WGL so the control handle is never
  // hidden from the user.
  bool Sync(HWND host_hwnd, bool should_show,
            const WindowedSurfaceRect& video_rect,
            const WindowedControlHandleState& handle) {
    if (!should_show) {
      Hide();
      return true;
    }
    if (!host_hwnd || !IsWindow(host_hwnd) || !video_rect.IsValid() ||
        !handle.IsValid()) {
      Hide();
      return false;
    }

    POINT origin{0, 0};
    if (!ClientToScreen(host_hwnd, &origin)) {
      Hide();
      return false;
    }
    const ControlHandleOverlayRect placement =
        d3d11_flip::ComputeControlHandleOverlayRect(
            static_cast<int>(origin.x), static_cast<int>(origin.y), video_rect,
            handle);
    if (!placement.IsValid()) {
      Hide();
      return false;
    }
    if (!EnsureWindow(host_hwnd)) {
      Hide();
      return false;
    }

    const bool surface_dirty =
        !has_rendered_ ||
        rendered_placement_.width != placement.width ||
        rendered_placement_.height != placement.height ||
        rendered_placement_.circle_offset_x != placement.circle_offset_x ||
        rendered_placement_.circle_offset_y != placement.circle_offset_y ||
        rendered_placement_.circle_size != placement.circle_size ||
        rendered_placement_.alpha != placement.alpha;
    if (surface_dirty) {
      if (!RenderAndCommit(placement)) {
        Hide();
        return false;
      }
      rendered_placement_ = placement;
      has_rendered_ = true;
    } else if (rendered_placement_.screen_x != placement.screen_x ||
               rendered_placement_.screen_y != placement.screen_y) {
      SetWindowPos(hwnd_, HWND_TOP, placement.screen_x, placement.screen_y,
                   placement.width, placement.height,
                   SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER);
      rendered_placement_.screen_x = placement.screen_x;
      rendered_placement_.screen_y = placement.screen_y;
    }

    if (!visible_) {
      SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
      visible_ = true;
    }
    return true;
  }

 private:
  static HICON LoadAppHandleIcon(int icon_px) {
    const HINSTANCE module = GetModuleHandleW(nullptr);
    if (!module || icon_px <= 0) return nullptr;
    HICON icon = static_cast<HICON>(LoadImageW(
        module, L"IDI_ICON1", IMAGE_ICON, icon_px, icon_px, 0));
    if (!icon) {
      icon = static_cast<HICON>(LoadImageW(
          module, L"IDI_CROSSDESK_LOGO", IMAGE_ICON, icon_px, icon_px, 0));
    }
    return icon;
  }

  bool EnsureWindow(HWND host_hwnd) {
    if (hwnd_ && owner_hwnd_ == host_hwnd && IsWindow(hwnd_)) {
      return true;
    }
    Destroy();
    if (!EnsureWindowClassesRegistered()) return false;
    const DWORD ex_style = WS_EX_LAYERED | WS_EX_TRANSPARENT |
                           WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    hwnd_ = CreateWindowExW(ex_style, kControlHandleWindowClass, L"", WS_POPUP,
                            0, 0, 1, 1, host_hwnd, nullptr,
                            GetModuleHandleW(nullptr), nullptr);
    if (!hwnd_) return false;
    owner_hwnd_ = host_hwnd;
    has_rendered_ = false;
    return true;
  }

  bool RenderAndCommit(const ControlHandleOverlayRect& placement) {
    const int width = placement.width;
    const int height = placement.height;
    if (width <= 0 || height <= 0) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;  // Top-down premultiplied BGRA DIB.
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return false;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    void* bits = nullptr;
    HBITMAP dib =
        mem_dc ? CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0)
               : nullptr;
    if (!mem_dc || !dib || !bits) {
      if (dib) DeleteObject(dib);
      if (mem_dc) DeleteDC(mem_dc);
      ReleaseDC(nullptr, screen_dc);
      return false;
    }

    auto* dst_pixels = static_cast<uint32_t*>(bits);
    const size_t pixel_count =
        static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<uint8_t> plate_alpha(pixel_count, 0u);

    const float cx = static_cast<float>(placement.circle_offset_x) +
                     static_cast<float>(placement.circle_size) * 0.5f;
    const float cy = static_cast<float>(placement.circle_offset_y) +
                     static_cast<float>(placement.circle_size) * 0.5f;
    const float outer_r =
        (std::max)(3.0f, static_cast<float>(placement.circle_size) * 0.5f - 1.0f);
    const float rim_inner_r = (std::max)(1.0f, outer_r - 1.0f);

    for (int py = 0; py < height; ++py) {
      const float dy = (static_cast<float>(py) + 0.5f) - cy;
      for (int px = 0; px < width; ++px) {
        const float dx = (static_cast<float>(px) + 0.5f) - cx;
        const float dist = std::sqrt(dx * dx + dy * dy);
        const float cov = std::clamp(outer_r + 0.5f - dist, 0.0f, 1.0f);
        const size_t idx =
            static_cast<size_t>(py) * static_cast<size_t>(width) +
            static_cast<size_t>(px);
        if (cov <= 0.0f) {
          dst_pixels[idx] = 0u;
          continue;
        }
        // Subtle light-gray 1px rim around the crisp white circular plate.
        const float rim_t = std::clamp(dist - rim_inner_r, 0.0f, 1.0f);
        const float r_val = 255.0f - rim_t * 32.0f;
        const float g_val = 255.0f - rim_t * 28.0f;
        const float b_val = 255.0f - rim_t * 22.0f;
        const uint8_t a = static_cast<uint8_t>(std::lround(cov * 255.0f));
        const uint8_t r = static_cast<uint8_t>(std::lround(r_val * cov));
        const uint8_t g = static_cast<uint8_t>(std::lround(g_val * cov));
        const uint8_t b = static_cast<uint8_t>(std::lround(b_val * cov));
        plate_alpha[idx] = a;
        dst_pixels[idx] = (static_cast<uint32_t>(a) << 24) |
                          (static_cast<uint32_t>(r) << 16) |
                          (static_cast<uint32_t>(g) << 8) |
                          static_cast<uint32_t>(b);
      }
    }

    // Composite the embedded CrossDeck app icon centered inside the circular
    // plate while preserving exact circular premultiplied alpha.
    const int icon_px = std::clamp(
        static_cast<int>(
            std::lround(static_cast<float>(placement.circle_size) * 24.0f / 38.0f)),
        12, (std::max)(12, placement.circle_size - 6));
    const int icon_left =
        placement.circle_offset_x + (placement.circle_size - icon_px) / 2;
    const int icon_top =
        placement.circle_offset_y + (placement.circle_size - icon_px) / 2;

    bool drew_icon = false;
    if (HICON icon = LoadAppHandleIcon(icon_px)) {
      BITMAPINFO icon_bmi{};
      icon_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      icon_bmi.bmiHeader.biWidth = icon_px;
      icon_bmi.bmiHeader.biHeight = -icon_px;
      icon_bmi.bmiHeader.biPlanes = 1;
      icon_bmi.bmiHeader.biBitCount = 32;
      icon_bmi.bmiHeader.biCompression = BI_RGB;
      HDC icon_dc = CreateCompatibleDC(screen_dc);
      void* icon_bits = nullptr;
      HBITMAP icon_dib =
          icon_dc ? CreateDIBSection(screen_dc, &icon_bmi, DIB_RGB_COLORS,
                                     &icon_bits, nullptr, 0)
                  : nullptr;
      if (icon_dc && icon_dib && icon_bits) {
        auto* icon_pixels = static_cast<uint32_t*>(icon_bits);
        std::fill(icon_pixels,
                  icon_pixels +
                      static_cast<size_t>(icon_px) * static_cast<size_t>(icon_px),
                  0xFFFFFFFFu);
        HGDIOBJ old_icon_bmp = SelectObject(icon_dc, icon_dib);
        if (DrawIconEx(icon_dc, 0, 0, icon, icon_px, icon_px, 0, nullptr,
                       DI_NORMAL)) {
          drew_icon = true;
          for (int iy = 0; iy < icon_px; ++iy) {
            const int dy_px = icon_top + iy;
            if (dy_px < 0 || dy_px >= height) continue;
            for (int ix = 0; ix < icon_px; ++ix) {
              const int dx_px = icon_left + ix;
              if (dx_px < 0 || dx_px >= width) continue;
              const size_t dst_idx =
                  static_cast<size_t>(dy_px) * static_cast<size_t>(width) +
                  static_cast<size_t>(dx_px);
              const uint8_t a = plate_alpha[dst_idx];
              if (a == 0u) continue;
              const uint32_t src =
                  icon_pixels[static_cast<size_t>(iy) * static_cast<size_t>(icon_px) +
                              static_cast<size_t>(ix)];
              const uint32_t sr = (src >> 16) & 0xFFu;
              const uint32_t sg = (src >> 8) & 0xFFu;
              const uint32_t sb = src & 0xFFu;
              const uint32_t pr = (sr * a + 127u) / 255u;
              const uint32_t pg = (sg * a + 127u) / 255u;
              const uint32_t pb = (sb * a + 127u) / 255u;
              dst_pixels[dst_idx] = (static_cast<uint32_t>(a) << 24) |
                                    (pr << 16) | (pg << 8) | pb;
            }
          }
        }
        SelectObject(icon_dc, old_icon_bmp);
      }
      if (icon_dib) DeleteObject(icon_dib);
      if (icon_dc) DeleteDC(icon_dc);
      DestroyIcon(icon);
    }

    if (!drew_icon) {
      // Clean geometric CrossDeck brand mark fallback if executable has no
      // embedded icon resource.
      const float mark_r = (std::max)(3.0f, outer_r * 0.45f);
      const float stroke = (std::max)(1.6f, outer_r * 0.14f);
      for (int py = 0; py < height; ++py) {
        const float dy = (static_cast<float>(py) + 0.5f) - cy;
        for (int px = 0; px < width; ++px) {
          const float dx = (static_cast<float>(px) + 0.5f) - cx;
          const size_t idx =
              static_cast<size_t>(py) * static_cast<size_t>(width) +
              static_cast<size_t>(px);
          const uint8_t a = plate_alpha[idx];
          if (a == 0u) continue;
          const float ring = std::abs(std::sqrt(dx * dx + dy * dy) - mark_r);
          if (ring <= stroke) {
            const uint32_t pr = (37u * a + 127u) / 255u;
            const uint32_t pg = (99u * a + 127u) / 255u;
            const uint32_t pb = (235u * a + 127u) / 255u;
            dst_pixels[idx] = (static_cast<uint32_t>(a) << 24) |
                              (pr << 16) | (pg << 8) | pb;
          }
        }
      }
    }

    HGDIOBJ old_bitmap = SelectObject(mem_dc, dib);
    POINT pt_dst{placement.screen_x, placement.screen_y};
    POINT pt_src{0, 0};
    SIZE sz{width, height};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = placement.alpha;
    blend.AlphaFormat = AC_SRC_ALPHA;
    const bool ok =
        UpdateLayeredWindow(hwnd_, screen_dc, &pt_dst, &sz, mem_dc, &pt_src, 0,
                            &blend, ULW_ALPHA) != FALSE;
    SelectObject(mem_dc, old_bitmap);
    DeleteObject(dib);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    return ok;
  }

  HWND hwnd_ = nullptr;
  HWND owner_hwnd_ = nullptr;
  ControlHandleOverlayRect rendered_placement_{};
  bool visible_ = false;
  bool has_rendered_ = false;
};

#if defined(USE_CUDA) && USE_CUDA
// Dynamic CUDA->D3D11 zero-copy uploader (loads nvcuda.dll from System32).
class CudaD3D11Uploader {
 public:
  ~CudaD3D11Uploader() { Reset(); }

  void Reset() {
    if (context_ && api_.loaded) {
      CUcontext popped = nullptr;
      const bool pushed = (api_.ctx_push(context_) == CUDA_SUCCESS);
      if (pushed) {
        if (stream_) api_.stream_sync(stream_);
        if (res_y_) api_.unregister_resource(res_y_);
        if (res_uv_) api_.unregister_resource(res_uv_);
        if (stream_) api_.stream_destroy(stream_);
        api_.ctx_pop(&popped);
      }
    }
    res_y_ = nullptr;
    res_uv_ = nullptr;
    stream_ = nullptr;
    context_ = nullptr;
    y_tex_.Reset();
    uv_tex_.Reset();
    y_srv_.Reset();
    uv_srv_.Reset();
    device_.Reset();
    width_ = 0;
    height_ = 0;
    is_p010_ = false;
  }

  bool Upload(ID3D11Device* device, const MiniRtcNativeVideoFrame& frame,
              ID3D11ShaderResourceView** out_y_srv,
              ID3D11ShaderResourceView** out_uv_srv) {
    const bool is_nv12 = (frame.type == MiniRtcNativeVideoFrameCudaNv12);
    const bool is_p010 = (frame.type == MiniRtcNativeVideoFrameCudaP010);
    if (disabled_ || !device || (!is_nv12 && !is_p010)) {
      return false;
    }
    if (!EnsureApiLoaded()) {
      disabled_ = true;
      return false;
    }
    auto target_ctx = static_cast<CUcontext>(
        is_p010 ? frame.payload.cuda_p010.context
                : frame.payload.cuda_nv12.context);
    if (!target_ctx || frame.width == 0 || frame.height == 0) return false;

    const UINT w = frame.width;
    const UINT h = frame.height;
    if (device_.Get() != device || context_ != target_ctx ||
        width_ != w || height_ != h || is_p010_ != is_p010 ||
        !res_y_ || !res_uv_) {
      Reset();
      if (!InitializeForDevice(device, target_ctx, w, h, is_p010)) {
        Reset();
        disabled_ = true;
        return false;
      }
    }

    if (api_.ctx_push(context_) != CUDA_SUCCESS) {
      Reset();
      disabled_ = true;
      return false;
    }
    const CUdeviceptr y_ptr = static_cast<CUdeviceptr>(
        is_p010 ? frame.payload.cuda_p010.y_device_pointer
                : frame.payload.cuda_nv12.y_device_pointer);
    const CUdeviceptr uv_ptr = static_cast<CUdeviceptr>(
        is_p010 ? frame.payload.cuda_p010.uv_device_pointer
                : frame.payload.cuda_nv12.uv_device_pointer);
    const size_t y_pitch = is_p010 ? frame.payload.cuda_p010.y_stride
                                   : frame.payload.cuda_nv12.y_stride;
    const size_t uv_pitch = is_p010 ? frame.payload.cuda_p010.uv_stride
                                    : frame.payload.cuda_nv12.uv_stride;
    const size_t row_bytes = is_p010 ? static_cast<size_t>(w) * 2u
                                     : static_cast<size_t>(w);

    CUgraphicsResource resources[2] = {res_y_, res_uv_};
    CUresult res = api_.map_resources(2, resources, stream_);
    bool mapped = (res == CUDA_SUCCESS);
    CUarray y_array = nullptr;
    CUarray uv_array = nullptr;
    if (res == CUDA_SUCCESS) {
      res = api_.get_mapped_array(&y_array, res_y_, 0, 0);
    }
    if (res == CUDA_SUCCESS) {
      res = api_.get_mapped_array(&uv_array, res_uv_, 0, 0);
    }
    if (res == CUDA_SUCCESS) {
      CUDA_MEMCPY2D copy_y{};
      copy_y.srcMemoryType = CU_MEMORYTYPE_DEVICE;
      copy_y.srcDevice = y_ptr;
      copy_y.srcPitch = y_pitch;
      copy_y.dstMemoryType = CU_MEMORYTYPE_ARRAY;
      copy_y.dstArray = y_array;
      copy_y.WidthInBytes = row_bytes;
      copy_y.Height = h;
      res = api_.memcpy_2d_async(&copy_y, stream_);
    }
    if (res == CUDA_SUCCESS) {
      CUDA_MEMCPY2D copy_uv{};
      copy_uv.srcMemoryType = CU_MEMORYTYPE_DEVICE;
      copy_uv.srcDevice = uv_ptr;
      copy_uv.srcPitch = uv_pitch;
      copy_uv.dstMemoryType = CU_MEMORYTYPE_ARRAY;
      copy_uv.dstArray = uv_array;
      copy_uv.WidthInBytes = row_bytes;
      copy_uv.Height = h / 2u;
      res = api_.memcpy_2d_async(&copy_uv, stream_);
    }
    if (mapped) {
      const CUresult unmap_res = api_.unmap_resources(2, resources, stream_);
      if (res == CUDA_SUCCESS) res = unmap_res;
    }
    if (res == CUDA_SUCCESS) {
      res = api_.stream_sync(stream_);
    }
    CUcontext popped = nullptr;
    api_.ctx_pop(&popped);

    if (res != CUDA_SUCCESS) {
      LOG_WARN("D3D11 Flip CUDA interop upload failed (code={}); falling back to CPU upload",
               static_cast<int>(res));
      Reset();
      disabled_ = true;
      return false;
    }
    if (!logged_success_ || logged_p010_ != is_p010) {
      logged_success_ = true;
      logged_p010_ = is_p010;
      LOG_INFO("D3D11 Flip: zero-copy CUDA->D3D11 {} upload enabled ({}x{})",
               is_p010 ? "P010 10-bit" : "NV12", w, h);
    }
    *out_y_srv = y_srv_.Get();
    *out_uv_srv = uv_srv_.Get();
    return true;
  }

  void ClearDisabledOnNewDevice() { disabled_ = false; }

 private:
  struct Api {
    bool tried = false;
    bool loaded = false;
    HMODULE mod = nullptr;
    decltype(&cuCtxPushCurrent_v2) ctx_push = nullptr;
    decltype(&cuCtxPopCurrent_v2) ctx_pop = nullptr;
    decltype(&cuStreamCreate) stream_create = nullptr;
    decltype(&cuStreamDestroy_v2) stream_destroy = nullptr;
    decltype(&cuStreamSynchronize) stream_sync = nullptr;
    CUresult(CUDAAPI* register_d3d11)(CUgraphicsResource*, ID3D11Resource*,
                                      unsigned int) = nullptr;
    decltype(&cuGraphicsUnregisterResource) unregister_resource = nullptr;
    decltype(&cuGraphicsMapResources) map_resources = nullptr;
    decltype(&cuGraphicsUnmapResources) unmap_resources = nullptr;
    decltype(&cuGraphicsSubResourceGetMappedArray) get_mapped_array = nullptr;
    decltype(&cuMemcpy2DAsync_v2) memcpy_2d_async = nullptr;
  };

  bool EnsureApiLoaded() {
    if (api_.tried) return api_.loaded;
    api_.tried = true;
    api_.mod = LoadLibraryExW(L"nvcuda.dll", nullptr,
                              LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!api_.mod) return false;
    const auto load = [this](auto& fn, const char* name) {
      fn = reinterpret_cast<std::decay_t<decltype(fn)>>(
          GetProcAddress(api_.mod, name));
      return fn != nullptr;
    };
    api_.loaded =
        load(api_.ctx_push, "cuCtxPushCurrent_v2") &&
        load(api_.ctx_pop, "cuCtxPopCurrent_v2") &&
        load(api_.stream_create, "cuStreamCreate") &&
        load(api_.stream_destroy, "cuStreamDestroy_v2") &&
        load(api_.stream_sync, "cuStreamSynchronize") &&
        load(api_.register_d3d11, "cuGraphicsD3D11RegisterResource") &&
        load(api_.unregister_resource, "cuGraphicsUnregisterResource") &&
        load(api_.map_resources, "cuGraphicsMapResources") &&
        load(api_.unmap_resources, "cuGraphicsUnmapResources") &&
        load(api_.get_mapped_array, "cuGraphicsSubResourceGetMappedArray") &&
        load(api_.memcpy_2d_async, "cuMemcpy2DAsync_v2");
    return api_.loaded;
  }

  bool InitializeForDevice(ID3D11Device* device, CUcontext ctx, UINT w, UINT h,
                           bool is_p010) {
    D3D11_TEXTURE2D_DESC y_desc{};
    y_desc.Width = w;
    y_desc.Height = h;
    y_desc.MipLevels = 1;
    y_desc.ArraySize = 1;
    y_desc.Format = is_p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    y_desc.SampleDesc.Count = 1;
    y_desc.Usage = D3D11_USAGE_DEFAULT;
    y_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_TEXTURE2D_DESC uv_desc = y_desc;
    uv_desc.Width = w / 2u;
    uv_desc.Height = h / 2u;
    uv_desc.Format = is_p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;

    if (FAILED(device->CreateTexture2D(&y_desc, nullptr, y_tex_.GetAddressOf())) ||
        FAILED(device->CreateTexture2D(&uv_desc, nullptr, uv_tex_.GetAddressOf())) ||
        FAILED(device->CreateShaderResourceView(y_tex_.Get(), nullptr,
                                                y_srv_.GetAddressOf())) ||
        FAILED(device->CreateShaderResourceView(uv_tex_.Get(), nullptr,
                                                uv_srv_.GetAddressOf()))) {
      return false;
    }

    if (api_.ctx_push(ctx) != CUDA_SUCCESS) return false;
    CUresult res = api_.stream_create(&stream_, CU_STREAM_NON_BLOCKING);
    if (res == CUDA_SUCCESS) {
      res = api_.register_d3d11(&res_y_, y_tex_.Get(),
                                CU_GRAPHICS_REGISTER_FLAGS_NONE);
    }
    if (res == CUDA_SUCCESS) {
      res = api_.register_d3d11(&res_uv_, uv_tex_.Get(),
                                CU_GRAPHICS_REGISTER_FLAGS_NONE);
    }
    CUcontext popped = nullptr;
    api_.ctx_pop(&popped);
    if (res != CUDA_SUCCESS) {
      LOG_WARN("D3D11 Flip cuGraphicsD3D11RegisterResource failed (code={}); "
               "using CPU upload fallback",
               static_cast<int>(res));
      return false;
    }
    device_ = device;
    context_ = ctx;
    width_ = w;
    height_ = h;
    is_p010_ = is_p010;
    return true;
  }

  Api api_;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11Texture2D> y_tex_;
  ComPtr<ID3D11Texture2D> uv_tex_;
  ComPtr<ID3D11ShaderResourceView> y_srv_;
  ComPtr<ID3D11ShaderResourceView> uv_srv_;
  CUcontext context_ = nullptr;
  CUstream stream_ = nullptr;
  CUgraphicsResource res_y_ = nullptr;
  CUgraphicsResource res_uv_ = nullptr;
  UINT width_ = 0;
  UINT height_ = 0;
  bool is_p010_ = false;
  bool disabled_ = false;
  bool logged_success_ = false;
  bool logged_p010_ = false;
};
#endif  // defined(USE_CUDA) && USE_CUDA

// Same-device D3D11 VideoProcessorBlt converter used only when a decoder
// texture lacks D3D11_BIND_SHADER_RESOURCE (still 100% GPU, zero CPU readback).
class SameDeviceVideoProcessor {
 public:
  void Reset() {
    video_device_.Reset();
    video_context_.Reset();
    enumerator_.Reset();
    processor_.Reset();
    output_tex_.Reset();
    output_view_.Reset();
    output_srv_.Reset();
    device_.Reset();
    src_w_ = src_h_ = dst_w_ = dst_h_ = 0;
    state_init_ = false;
    last_crop_x_ = last_crop_y_ = 0;
    last_bt709_ = last_full_range_ = false;
  }

  ID3D11ShaderResourceView* Convert(ID3D11Device* device,
                                    ID3D11DeviceContext* context,
                                    ID3D11Texture2D* input, UINT src_w,
                                    UINT src_h, UINT dst_w, UINT dst_h,
                                    UINT crop_x, UINT crop_y, bool full_range,
                                    bool bt709) {
    if (!device || !context || !input || dst_w == 0 || dst_h == 0) {
      return nullptr;
    }
    ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
        device);
    if (device_.Get() != device || src_w_ != src_w || src_h_ != src_h ||
        dst_w_ != dst_w || dst_h_ != dst_h || !processor_) {
      Reset();
      if (!Initialize(device, context, src_w, src_h, dst_w, dst_h)) {
        Reset();
        return nullptr;
      }
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv_desc{};
    iv_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> in_view;
    if (FAILED(video_device_->CreateVideoProcessorInputView(
            input, enumerator_.Get(), &iv_desc, in_view.GetAddressOf()))) {
      return nullptr;
    }
    if (!state_init_ || last_crop_x_ != crop_x || last_crop_y_ != crop_y) {
      const RECT src_rc{static_cast<LONG>(crop_x), static_cast<LONG>(crop_y),
                        static_cast<LONG>(crop_x + dst_w),
                        static_cast<LONG>(crop_y + dst_h)};
      video_context_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0,
                                                        TRUE, &src_rc);
      last_crop_x_ = crop_x;
      last_crop_y_ = crop_y;
    }
    if (!state_init_ || last_bt709_ != bt709 ||
        last_full_range_ != full_range) {
      D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
      cs.YCbCr_Matrix = bt709 ? 1u : 0u;
      cs.Nominal_Range = full_range
                             ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                             : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
      video_context_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0,
                                                        &cs);
      last_bt709_ = bt709;
      last_full_range_ = full_range;
    }
    state_init_ = true;

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = in_view.Get();
    if (FAILED(video_context_->VideoProcessorBlt(
            processor_.Get(), output_view_.Get(), 0, 1, &stream))) {
      return nullptr;
    }
    return output_srv_.Get();
  }

 private:
  bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                  UINT src_w, UINT src_h, UINT dst_w, UINT dst_h) {
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(video_device_.GetAddressOf()))) ||
        FAILED(context->QueryInterface(IID_PPV_ARGS(video_context_.GetAddressOf())))) {
      return false;
    }
    const auto create_enum = [&](D3D11_VIDEO_USAGE usage) -> bool {
      enumerator_.Reset();
      D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
      desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
      desc.InputWidth = src_w;
      desc.InputHeight = src_h;
      desc.OutputWidth = dst_w;
      desc.OutputHeight = dst_h;
      desc.InputFrameRate = desc.OutputFrameRate = {60u, 1u};
      desc.Usage = usage;
      return SUCCEEDED(video_device_->CreateVideoProcessorEnumerator(
          &desc, enumerator_.GetAddressOf()));
    };
    if ((!create_enum(D3D11_VIDEO_USAGE_OPTIMAL_SPEED) &&
         !create_enum(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL)) ||
        FAILED(video_device_->CreateVideoProcessor(
            enumerator_.Get(), 0, processor_.GetAddressOf()))) {
      return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = dst_w;
    td.Height = dst_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&td, nullptr, output_tex_.GetAddressOf())) ||
        FAILED(device->CreateShaderResourceView(output_tex_.Get(), nullptr,
                                                output_srv_.GetAddressOf()))) {
      return false;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(video_device_->CreateVideoProcessorOutputView(
            output_tex_.Get(), enumerator_.Get(), &ov,
            output_view_.GetAddressOf()))) {
      return false;
    }

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{};
    rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    video_context_->VideoProcessorSetOutputColorSpace(processor_.Get(), &rgb);
    video_context_->VideoProcessorSetStreamFrameFormat(
        processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    video_context_->VideoProcessorSetStreamAutoProcessingMode(
        processor_.Get(), 0, FALSE);
    const RECT dest{0, 0, static_cast<LONG>(dst_w), static_cast<LONG>(dst_h)};
    video_context_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE,
                                                    &dest);
    video_context_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE,
                                                      &dest);
    device_ = device;
    src_w_ = src_w;
    src_h_ = src_h;
    dst_w_ = dst_w;
    dst_h_ = dst_h;
    state_init_ = false;
    return true;
  }

  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11VideoDevice> video_device_;
  ComPtr<ID3D11VideoContext> video_context_;
  ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
  ComPtr<ID3D11VideoProcessor> processor_;
  ComPtr<ID3D11Texture2D> output_tex_;
  ComPtr<ID3D11VideoProcessorOutputView> output_view_;
  ComPtr<ID3D11ShaderResourceView> output_srv_;
  UINT src_w_ = 0;
  UINT src_h_ = 0;
  UINT dst_w_ = 0;
  UINT dst_h_ = 0;
  bool state_init_ = false;
  UINT last_crop_x_ = 0;
  UINT last_crop_y_ = 0;
  bool last_bt709_ = false;
  bool last_full_range_ = false;
};

// Same-device GPU P010 copy texture used only if a decoder P010 texture lacks
// D3D11_BIND_SHADER_RESOURCE, preserving full 10-bit HDR without CPU readback.
class SameDeviceP010Copy {
 public:
  void Reset() {
    uv_srv_.Reset();
    y_srv_.Reset();
    tex_.Reset();
    device_.Reset();
    width_ = 0;
    height_ = 0;
  }

  bool Copy(ID3D11Device* device, ID3D11DeviceContext* context,
            ID3D11Texture2D* input, UINT tex_w, UINT tex_h,
            ID3D11ShaderResourceView** out_y_srv,
            ID3D11ShaderResourceView** out_uv_srv) {
    if (!device || !context || !input || tex_w == 0 || tex_h == 0) {
      return false;
    }
    if (device_.Get() != device || width_ != tex_w || height_ != tex_h ||
        !tex_ || !y_srv_ || !uv_srv_) {
      Reset();
      D3D11_TEXTURE2D_DESC td{};
      td.Width = tex_w;
      td.Height = tex_h;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_P010;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

      D3D11_SHADER_RESOURCE_VIEW_DESC y_desc{};
      y_desc.Format = DXGI_FORMAT_R16_UNORM;
      y_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      y_desc.Texture2D.MipLevels = 1;
      D3D11_SHADER_RESOURCE_VIEW_DESC uv_desc{};
      uv_desc.Format = DXGI_FORMAT_R16G16_UNORM;
      uv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      uv_desc.Texture2D.MipLevels = 1;

      if (FAILED(device->CreateTexture2D(&td, nullptr, tex_.GetAddressOf())) ||
          FAILED(device->CreateShaderResourceView(tex_.Get(), &y_desc,
                                                  y_srv_.GetAddressOf())) ||
          FAILED(device->CreateShaderResourceView(tex_.Get(), &uv_desc,
                                                  uv_srv_.GetAddressOf()))) {
        Reset();
        return false;
      }
      device_ = device;
      width_ = tex_w;
      height_ = tex_h;
    }
    {
      ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
          device);
      context->CopySubresourceRegion(tex_.Get(), 0, 0, 0, 0, input, 0, nullptr);
    }
    *out_y_srv = y_srv_.Get();
    *out_uv_srv = uv_srv_.Get();
    return true;
  }

 private:
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11Texture2D> tex_;
  ComPtr<ID3D11ShaderResourceView> y_srv_;
  ComPtr<ID3D11ShaderResourceView> uv_srv_;
  UINT width_ = 0;
  UINT height_ = 0;
};

struct QueuedFrame {
  std::vector<uint8_t> cpu_nv12;
  NativeVideoFrameRef native_frame;
  VideoRenderer::VideoColorSpace color{};
  int width = 0;
  int height = 0;
  std::string remote_id;
  uint64_t sequence = 0;
  VideoLatencyFrame timing;
  bool is_seeded = false;
  bool valid = false;

  void Reset() {
    cpu_nv12.clear();
    cpu_nv12.shrink_to_fit();
    native_frame.Reset();
    color = {};
    width = 0;
    height = 0;
    remote_id.clear();
    remote_id.shrink_to_fit();
    sequence = 0;
    timing = {};
    is_seeded = false;
    valid = false;
  }
};

struct ScaleTarget {
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11RenderTargetView> rtv;
  ComPtr<ID3D11ShaderResourceView> srv;
  UINT width = 0;
  UINT height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

  void Reset() {
    srv.Reset();
    rtv.Reset();
    texture.Reset();
    width = 0;
    height = 0;
    format = DXGI_FORMAT_UNKNOWN;
  }
};

struct CpuUploadSlot {
  ComPtr<ID3D11Texture2D> y_tex;
  ComPtr<ID3D11Texture2D> uv_tex;
  ComPtr<ID3D11ShaderResourceView> y_srv;
  ComPtr<ID3D11ShaderResourceView> uv_srv;
  UINT width = 0;
  UINT height = 0;

  void Reset() {
    uv_srv.Reset();
    y_srv.Reset();
    uv_tex.Reset();
    y_tex.Reset();
    width = 0;
    height = 0;
  }
};

}  // namespace

struct D3D11FlipVideoRenderer::Impl {
  // Shared state guarded by |mutex|.
  mutable std::mutex mutex;
  DirectScanoutStateMachine state_machine;
  std::string selected_stream;
  uint64_t next_sequence = 1;
  QueuedFrame pending_frame;
  QueuedFrame latest_frame;
  bool cached_redraw_requested = false;
  bool stop_requested = false;
  bool release_resources_requested = false;
  bool low_latency_mode = false;
  RenderSharpnessMode render_sharpness_mode = RenderSharpnessMode::Standard;
  RenderScaleMode render_scale_mode = RenderScaleMode::Fit;
  WindowedSurfaceRect requested_windowed_rect{};
  WindowedSurfaceRect target_rect{};
  WindowedControlHandleState control_handle_state{};
  bool control_handle_create_failed = false;
  bool host_transparent_dcomp_ready = false;
  HWND host_hwnd = nullptr;
  HWND child_hwnd = nullptr;
  bool child_visible = false;
  bool dcomp_visible = false;
  PresentationMode visible_mode = PresentationMode::Disabled;
  bool fullscreen_bypass_active = false;
  int wgl_alpha_bits = 0;
  bool windowed_env_supported = false;
  DCompEnvPreference dcomp_preference = DCompEnvPreference::Auto;
  bool probed_backend_logged = false;
  std::function<void()> dirty_callback;

  // Outcome & stats reported back to UI thread.
  VideoRenderer::RenderOutcome latest_outcome{};
  std::string latest_outcome_stream;
  uint64_t last_counted_sequence = 0;
  int presented_since_sync = 0;
  VideoRenderer::DirectScanoutStatsOverlay stats_overlay;

  // Fast atomic mirrors for lock-free hot checks.
  std::atomic<bool> supported_atomic{false};
  std::atomic<bool> attached_atomic{false};
  std::atomic<bool> should_accept_atomic{false};
  std::atomic<bool> active_atomic{false};
  std::atomic<bool> fullscreen_active_atomic{false};
  std::atomic<bool> windowed_active_atomic{false};
  std::atomic<uint32_t> active_mode_atomic{
      static_cast<uint32_t>(PresentationMode::Disabled)};
  std::atomic<uint32_t> active_windowed_backend_atomic{
      static_cast<uint32_t>(WindowedSurfaceBackend::None)};
  std::atomic<bool> ui_update_pending{false};
  std::atomic<bool> local_display_hdr_capable_atomic{false};
  std::atomic<bool> hdr_output_active_atomic{false};
  std::atomic<bool> receiving_hdr_atomic{false};

  // Render-thread synchronization & lifetime.
  HANDLE wake_event = nullptr;
  std::thread render_thread;

  // UI-thread-only layered overlays (stats card in fullscreen Channel 2;
  // collapsed floating control handle mirror in windowed StreamWindow).
  LayeredStatsOverlay stats_window;
  LayeredControlHandleOverlay control_handle_window;

  // Leaf-locked DirectComposition surface (Channel 1A when probe passes).
  DirectCompositionSurface dcomp_surface;

  // Render-thread-only D3D11/DXGI resources (never touched on UI thread).
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain1> swap_chain;
  ComPtr<ID3D11RenderTargetView> back_buffer_rtv;
  ComPtr<ID3D11VertexShader> vertex_shader;
  ComPtr<ID3D11PixelShader> pixel_shader;
  ComPtr<ID3D11Buffer> constants_buffer;
  ComPtr<ID3D11SamplerState> linear_sampler;
  ComPtr<ID3D11SamplerState> point_sampler;
  ComPtr<ID3D11RasterizerState> rasterizer_state;
  ComPtr<ID3D11BlendState> blend_state;
  std::array<CpuUploadSlot, 2> cpu_slots{};
  size_t next_cpu_slot = 0;
  std::array<ScaleTarget, 2> scale_targets{};
  SameDeviceVideoProcessor video_processor;
  SameDeviceP010Copy p010_copy;
#if defined(USE_CUDA) && USE_CUDA
  CudaD3D11Uploader cuda_uploader;
#endif
  HANDLE frame_latency_waitable = nullptr;
  UINT swap_chain_width = 0;
  UINT swap_chain_height = 0;
  UINT swap_chain_flags = 0;
  HWND swap_chain_hwnd = nullptr;
  bool swap_chain_is_composition = false;
  SwapChainColorMode swap_chain_color_mode = SwapChainColorMode::SdrBgra8;
  HdrSwapChainStateMachine hdr_state_machine;
  HMONITOR last_hdr_monitor = nullptr;
  std::chrono::steady_clock::time_point last_hdr_probe_at{};
  bool hdr_metadata_applied = false;
  uint16_t applied_max_cll = 0;
  uint16_t applied_max_fall = 0;
  uint32_t applied_max_mastering = 0;
  uint32_t applied_min_mastering = 0;
  bool tearing_supported = false;
  bool swapchain_allows_tearing = false;
  bool presented_once_on_swapchain = false;
  bool present1_fallback_to_present = false;
  MpoOverlayDiagnostics mpo_diagnostics{};
  bool nv12_direct_srv_failed = false;
  bool logged_nv12_srv_path = false;
  bool logged_p010_srv_path = false;
  bool logged_vp_blt_path = false;
  bool logged_ayuv_path = false;
  bool logged_cpu_path = false;
  bool logged_swapchain_config = false;
  bool logged_dcomp_swapchain_config = false;
  std::vector<uint8_t> readback_scratch;

  Impl() {
    const bool supported = QueryWindows10FlipSupport();
    windowed_env_supported = QueryWindowsWindowedFlipSupport();
    dcomp_preference = QueryDCompEnvPreference();
    supported_atomic.store(supported, std::memory_order_release);
    state_machine.SetSupported(supported);
    state_machine.SetWindowedSupported(windowed_env_supported);
    wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  }

  ~Impl() {
    DetachOnUiThread();
    if (wake_event) {
      CloseHandle(wake_event);
      wake_event = nullptr;
    }
  }

  void UpdateAtomicsLocked() {
    attached_atomic.store(state_machine.IsAttached(), std::memory_order_release);
    should_accept_atomic.store(state_machine.ShouldAcceptFrames(),
                               std::memory_order_release);
    const PresentationMode machine_mode = state_machine.ActiveMode();
    const bool fs_active =
        machine_mode == PresentationMode::FullscreenDirectScanout &&
        visible_mode == PresentationMode::FullscreenDirectScanout &&
        child_visible;
    const bool win_active =
        machine_mode == PresentationMode::WindowedFlip &&
        visible_mode == PresentationMode::WindowedFlip &&
        (dcomp_visible || child_visible);
    fullscreen_active_atomic.store(fs_active, std::memory_order_release);
    windowed_active_atomic.store(win_active, std::memory_order_release);
    active_atomic.store(fs_active || win_active, std::memory_order_release);
    active_mode_atomic.store(
        static_cast<uint32_t>(fs_active
                                  ? PresentationMode::FullscreenDirectScanout
                                  : (win_active ? PresentationMode::WindowedFlip
                                                : PresentationMode::Disabled)),
        std::memory_order_release);
    active_windowed_backend_atomic.store(
        static_cast<uint32_t>(
            win_active ? state_machine.WindowedBackend()
                       : WindowedSurfaceBackend::None),
        std::memory_order_release);
  }

  void WakeRenderThread() const {
    if (wake_event) SetEvent(wake_event);
  }

  void NotifyUi(const std::function<void()>& cb) {
    ui_update_pending.store(true, std::memory_order_release);
    if (cb) cb();
  }

  // Computes the expected physical target rect for the child HWND. When the
  // host window currently carries the 1px WGL anti-stall expansion above the
  // monitor top edge, target the exact monitor size so Frame 0 matches 1:1
  // once SetWindowRgn is cleared.
  static bool ComputeTargetClientSize(HWND host, int* out_w, int* out_h) {
    if (!host || !IsWindow(host) || IsIconic(host)) return false;
    RECT client{};
    if (!GetClientRect(host, &client)) return false;
    int w = client.right - client.left;
    int h = client.bottom - client.top;
    if (w < 16 || h < 16) return false;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT win_rc{};
    if (GetMonitorInfoW(MonitorFromWindow(host, MONITOR_DEFAULTTONEAREST), &mi) &&
        GetWindowRect(host, &win_rc)) {
      RECT clipped_target = mi.rcMonitor;
      --clipped_target.top;
      if (EqualRect(&win_rc, &clipped_target)) {
        const int mon_w = mi.rcMonitor.right - mi.rcMonitor.left;
        const int mon_h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        if (mon_w >= 16 && mon_h >= 16) {
          w = mon_w;
          h = mon_h;
        }
      }
    }
    *out_w = w;
    *out_h = h;
    return true;
  }

  bool EnsureChildWindowOnUiThread(HWND host, const WindowedSurfaceRect& rect) {
    if (child_hwnd && IsWindow(child_hwnd) && GetParent(child_hwnd) == host) {
      return true;
    }
    if (!EnsureWindowClassesRegistered()) return false;
    const DWORD style = WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
    const DWORD ex_style = WS_EX_NOPARENTNOTIFY;
    HWND child = CreateWindowExW(
        ex_style, kFlipChildWindowClass, L"", style, rect.x, rect.y,
        (std::max)(1, rect.width), (std::max)(1, rect.height), host, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    if (!child) {
      LOG_WARN("D3D11 Flip child window creation failed (err={})",
               GetLastError());
      return false;
    }
    child_hwnd = child;
    child_visible = false;
    return true;
  }

  void EnsureRenderThreadStartedLocked() {
    if (render_thread.joinable()) return;
    stop_requested = false;
    render_thread = std::thread([this]() { RenderThreadMain(); });
  }

  // Joins the render thread while pumping inter-thread SendMessage traffic so
  // DXGI/driver teardown on the worker thread can never deadlock against the
  // UI thread owning |child_hwnd|.
  void JoinRenderThreadOnUiThread() {
    if (!render_thread.joinable()) return;
    {
      std::lock_guard lock(mutex);
      stop_requested = true;
      release_resources_requested = true;
    }
    WakeRenderThread();
    HANDLE thread_handle = reinterpret_cast<HANDLE>(render_thread.native_handle());
    if (thread_handle) {
      for (;;) {
        const DWORD wait = MsgWaitForMultipleObjects(
            1, &thread_handle, FALSE, 50, QS_SENDMESSAGE);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) {
          break;
        }
        if (wait == WAIT_OBJECT_0 + 1) {
          MSG msg{};
          PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
        }
      }
    }
    render_thread.join();
  }

  void HideActiveSurfaceAndRestoreFullscreenOnUiThread() {
    stats_window.Hide();
    control_handle_window.Hide();
    dcomp_surface.Hide();
    HWND host_copy = nullptr;
    HWND child_copy = nullptr;
    bool was_bypass = false;
    {
      std::lock_guard lock(mutex);
      host_copy = host_hwnd;
      child_copy = child_hwnd;
      was_bypass = std::exchange(fullscreen_bypass_active, false);
      child_visible = false;
      dcomp_visible = false;
      visible_mode = PresentationMode::Disabled;
      hdr_output_active_atomic.store(false, std::memory_order_release);
      UpdateAtomicsLocked();
    }
    if (child_copy && IsWindow(child_copy) && IsWindowVisible(child_copy)) {
      ShowWindow(child_copy, SW_HIDE);
    }
    if (was_bypass && host_copy) {
      WindowsStreamFullscreen::SyncFullscreenRegionForDirectScanout(
          host_copy, false);
    }
  }

  void DetachOnUiThread() {
    HideActiveSurfaceAndRestoreFullscreenOnUiThread();
    stats_window.Destroy();
    control_handle_window.Destroy();
    HWND host_to_clear = nullptr;
    HWND child_to_destroy = nullptr;
    {
      std::lock_guard lock(mutex);
      host_to_clear = host_hwnd;
      child_to_destroy = child_hwnd;
      state_machine.SetAttached(false);
      state_machine.SetAllowed(false);
      state_machine.SetWindowedAllowed(false);
      state_machine.SetWindowedRectValid(false);
      state_machine.SetWindowedControlHandleReady(true);
      state_machine.SetControlHandleAvailable(false);
      state_machine.SetWindowMovingOrResizing(false);
      state_machine.SetVisible(false);
      state_machine.SetHostForeground(false);
      pending_frame.Reset();
      latest_frame.Reset();
      dirty_callback = {};
      latest_outcome = {};
      latest_outcome_stream.clear();
      last_counted_sequence = 0;
      presented_since_sync = 0;
      requested_windowed_rect = {};
      target_rect = {};
      control_handle_state = {};
      control_handle_create_failed = false;
      host_transparent_dcomp_ready = false;
      hdr_output_active_atomic.store(false, std::memory_order_release);
      receiving_hdr_atomic.store(false, std::memory_order_release);
      UpdateAtomicsLocked();
    }
    JoinRenderThreadOnUiThread();
    dcomp_surface.Reset();
    {
      std::lock_guard lock(mutex);
      child_hwnd = nullptr;
      host_hwnd = nullptr;
      target_rect = {};
      UpdateAtomicsLocked();
    }
    if (child_to_destroy && IsWindow(child_to_destroy)) {
      DestroyWindow(child_to_destroy);
    }
    if (host_to_clear) {
      WindowsStreamFullscreen::SetDirectScanoutBypass(host_to_clear, false);
    }
  }

  bool SyncOnUiThread(bool window_visible,
                      const WindowedSurfaceRect& fallback_video_rect,
                      bool window_moving_or_resizing) {
    HWND host_copy = nullptr;
    bool had_visible_or_bypass = false;
    int wgl_alpha_copy = 0;
    bool dcomp_failed_copy = false;
    DCompEnvPreference dcomp_pref_copy = DCompEnvPreference::Auto;
    bool windowed_supported_copy = false;
    bool fs_allowed_copy = false;
    bool win_allowed_copy = false;
    bool handle_required_copy = false;
    bool handle_failed_copy = false;
    WindowedSurfaceRect req_rect_copy{};
    WindowedControlHandleState handle_state_copy{};
    {
      std::lock_guard lock(mutex);
      host_copy = host_hwnd;
      had_visible_or_bypass =
          child_visible || dcomp_visible || fullscreen_bypass_active;
      wgl_alpha_copy = wgl_alpha_bits;
      dcomp_failed_copy = state_machine.IsDirectCompositionFailed();
      dcomp_pref_copy = dcomp_preference;
      windowed_supported_copy = windowed_env_supported;
      fs_allowed_copy = state_machine.IsAllowed();
      win_allowed_copy = state_machine.IsWindowedAllowed();
      handle_required_copy = state_machine.IsWindowedControlHandleRequired();
      handle_failed_copy = control_handle_create_failed;
      req_rect_copy = requested_windowed_rect;
      handle_state_copy = control_handle_state;
    }
    if (!host_copy || !IsWindow(host_copy)) {
      HideActiveSurfaceAndRestoreFullscreenOnUiThread();
      return had_visible_or_bypass;
    }

    const bool hwnd_visible =
        window_visible && IsWindowVisible(host_copy) && !IsIconic(host_copy);
    const bool foreground = (GetForegroundWindow() == host_copy);
    local_display_hdr_capable_atomic.store(QueryMonitorHdrCached(host_copy),
                                           std::memory_order_release);

    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    const bool native_move_size =
        GetGUIThreadInfo(GetCurrentThreadId(), &gti) != FALSE &&
        gti.hwndMoveSize == host_copy;
    const bool moving_now = window_moving_or_resizing || native_move_size;

    const LONG_PTR ex_style = GetWindowLongPtrW(host_copy, GWL_EXSTYLE);
    DCompProbeInput probe_input{};
    probe_input.os_supports_flip =
        supported_atomic.load(std::memory_order_acquire);
    probe_input.windowed_enabled = windowed_supported_copy;
    probe_input.dwm_composition_enabled =
        DirectCompositionRuntime::Get().IsDwmCompositionEnabled();
    probe_input.dcomp_dll_available =
        DirectCompositionRuntime::Get().IsDCompAvailable();
    probe_input.host_has_no_redirection_bitmap =
        (ex_style & WS_EX_NOREDIRECTIONBITMAP) != 0;
    probe_input.host_is_layered = (ex_style & WS_EX_LAYERED) != 0;
    probe_input.wgl_alpha_bits = wgl_alpha_copy;
    probe_input.dcomp_runtime_failed = dcomp_failed_copy;
    probe_input.dcomp_preference = dcomp_pref_copy;
    const DCompProbeDecision probe_decision =
        d3d11_flip::EvaluateWindowedBackendProbe(probe_input);

    WindowedSurfaceRect desired_rect{};
    bool has_valid_size = false;
    if (hwnd_visible) {
      if (fs_allowed_copy) {
        int fw = 0;
        int fh = 0;
        if (ComputeTargetClientSize(host_copy, &fw, &fh)) {
          desired_rect = {0, 0, fw, fh, 0};
          has_valid_size = true;
        }
      } else if (win_allowed_copy && !moving_now) {
        RECT client{};
        if (GetClientRect(host_copy, &client)) {
          const int cw = static_cast<int>(client.right - client.left);
          const int ch = static_cast<int>(client.bottom - client.top);
          const WindowedSurfaceRect effective_req =
              req_rect_copy.IsValid() ? req_rect_copy : fallback_video_rect;
          const int top_floor =
              fallback_video_rect.y > 0 ? fallback_video_rect.y : 0;
          desired_rect = d3d11_flip::ComputeWindowedSurfaceRect(
              cw, ch, effective_req, top_floor,
              fallback_video_rect.corner_radius);
          has_valid_size = desired_rect.IsValid();
        }
      }
    }

    const bool needs_handle_overlay =
        handle_required_copy && !probe_decision.host_transparent_composition_ready;
    const bool handle_available_now =
        !handle_failed_copy && has_valid_size && handle_state_copy.IsValid() &&
        d3d11_flip::ComputeControlHandleOverlayRect(
            0, 0, desired_rect, handle_state_copy)
            .IsValid();
    const bool handle_placement_ok =
        !needs_handle_overlay || handle_available_now;

    enum class UiAction {
      None,
      HideAll,
      RevealFullscreen,
      RepositionFullscreen,
      RevealOrUpdateDComp,
      RevealWindowedChild,
      RepositionWindowedChild,
    };
    UiAction action = UiAction::None;
    bool need_wake = false;
    bool show_stats = false;
    HWND child_copy = nullptr;
    VideoRenderer::DirectScanoutStatsOverlay overlay_copy;
    std::function<void()> notify_cb;

    {
      std::lock_guard lock(mutex);
      const bool prev_active = active_atomic.load(std::memory_order_acquire);
      if (win_allowed_copy && !probed_backend_logged) {
        probed_backend_logged = true;
        LOG_INFO(
            "Windows windowed D3D11 probe: backend={}, transparent_ready={}, "
            "reason={}, wgl_alpha_bits={}, no_redirection_bitmap={}",
            probe_decision.backend == WindowedSurfaceBackend::DirectComposition
                ? "DirectComposition"
                : (probe_decision.backend == WindowedSurfaceBackend::ChildHwndFlip
                       ? "ChildHwndFlip"
                       : "None"),
            probe_decision.host_transparent_composition_ready,
            probe_decision.reason, wgl_alpha_copy,
            probe_input.host_has_no_redirection_bitmap);
      }

      state_machine.SetWindowedBackend(probe_decision.backend);
      host_transparent_dcomp_ready =
          probe_decision.host_transparent_composition_ready;
      state_machine.SetWindowMovingOrResizing(moving_now);
      state_machine.SetWindowedRectValid(!fs_allowed_copy && has_valid_size);
      state_machine.SetWindowedControlHandleReady(handle_placement_ok);
      state_machine.SetControlHandleAvailable(handle_available_now);
      state_machine.SetVisible(hwnd_visible && has_valid_size);
      state_machine.SetHostForeground(foreground);

      const PresentationMode desired_mode = state_machine.DesiredMode();
      const WindowedSurfaceBackend desired_backend =
          state_machine.WindowedBackend();
      bool rect_changed = false;

      if (desired_mode != PresentationMode::Disabled) {
        const bool needs_child =
            desired_mode == PresentationMode::FullscreenDirectScanout ||
            desired_backend == WindowedSurfaceBackend::ChildHwndFlip;
        if (needs_child && !EnsureChildWindowOnUiThread(host_copy, desired_rect)) {
          state_machine.MarkPermanentlyDisabled();
        } else {
          EnsureRenderThreadStartedLocked();
          if (target_rect != desired_rect) {
            target_rect = desired_rect;
            cached_redraw_requested = true;
            rect_changed = true;
            need_wake = true;
          }
          if (state_machine.IsWarmingUp() && latest_frame.valid &&
              !pending_frame.valid) {
            cached_redraw_requested = true;
            need_wake = true;
          }
        }
      }

      const PresentationMode active_mode = state_machine.ActiveMode();
      if (active_mode == PresentationMode::Disabled) {
        if (child_visible || dcomp_visible || fullscreen_bypass_active) {
          action = UiAction::HideAll;
        }
      } else if (active_mode == PresentationMode::FullscreenDirectScanout) {
        if (!child_hwnd) {
          action = UiAction::HideAll;
        } else if (!child_visible ||
                   visible_mode != PresentationMode::FullscreenDirectScanout) {
          action = UiAction::RevealFullscreen;
        } else if (rect_changed) {
          action = UiAction::RepositionFullscreen;
        }
      } else if (active_mode == PresentationMode::WindowedFlip) {
        if (desired_backend == WindowedSurfaceBackend::DirectComposition) {
          if (!dcomp_visible ||
              visible_mode != PresentationMode::WindowedFlip || rect_changed) {
            action = UiAction::RevealOrUpdateDComp;
          }
        } else {
          if (!child_hwnd) {
            action = UiAction::HideAll;
          } else if (!child_visible ||
                     visible_mode != PresentationMode::WindowedFlip) {
            action = UiAction::RevealWindowedChild;
          } else if (rect_changed) {
            action = UiAction::RepositionWindowedChild;
          }
        }
      }

      child_copy = child_hwnd;
      show_stats = state_machine.ShouldShowStatsOverlay();
      overlay_copy = stats_overlay;
      if (action == UiAction::HideAll || (prev_active && active_mode == PresentationMode::Disabled)) {
        notify_cb = dirty_callback;
      }
      UpdateAtomicsLocked();
    }

    if (action == UiAction::HideAll) {
      HideActiveSurfaceAndRestoreFullscreenOnUiThread();
      if (need_wake) WakeRenderThread();
      if (notify_cb) NotifyUi(notify_cb);
      return true;
    }

    WindowedSurfaceRect effective_overlay_rect = desired_rect;
    if (action == UiAction::RevealFullscreen && child_copy && IsWindow(child_copy)) {
      dcomp_surface.Hide();
      // Remove 1px SetWindowRgn and snap parent to exact monitor bounds BEFORE
      // showing the child HWND so DWM promotes straight to Hardware Independent Flip.
      WindowsStreamFullscreen::SyncFullscreenRegionForDirectScanout(
          host_copy, true);
      RECT client{};
      if (GetClientRect(host_copy, &client)) {
        const int cw =
            (std::max)(1, static_cast<int>(client.right - client.left));
        const int ch =
            (std::max)(1, static_cast<int>(client.bottom - client.top));
        SetWindowPos(child_copy, HWND_TOP, 0, 0, cw, ch,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        const WindowedSurfaceRect actual_rect{0, 0, cw, ch, 0};
        effective_overlay_rect = actual_rect;
        std::lock_guard lock(mutex);
        fullscreen_bypass_active = true;
        child_visible = true;
        dcomp_visible = false;
        visible_mode = PresentationMode::FullscreenDirectScanout;
        const bool handle_ok_actual =
            !control_handle_create_failed && handle_state_copy.IsValid() &&
            d3d11_flip::ComputeControlHandleOverlayRect(
                0, 0, actual_rect, handle_state_copy)
                .IsValid();
        state_machine.SetControlHandleAvailable(handle_ok_actual);
        if (target_rect != actual_rect) {
          target_rect = actual_rect;
          cached_redraw_requested = true;
          need_wake = true;
        }
        UpdateAtomicsLocked();
        notify_cb = dirty_callback;
      }
      LOG_INFO("Windows D3D11 Flip Model DirectScanout activated ({}x{})",
               effective_overlay_rect.width, effective_overlay_rect.height);
    } else if (action == UiAction::RepositionFullscreen && child_copy &&
               IsWindow(child_copy)) {
      SetWindowPos(child_copy, HWND_TOP, 0, 0, desired_rect.width,
                   desired_rect.height, SWP_NOACTIVATE | SWP_NOZORDER);
    } else if (action == UiAction::RevealOrUpdateDComp) {
      stats_window.Hide();
      bool was_bypass = false;
      {
        std::lock_guard lock(mutex);
        was_bypass = std::exchange(fullscreen_bypass_active, false);
        child_visible = false;
      }
      if (child_copy && IsWindow(child_copy) && IsWindowVisible(child_copy)) {
        ShowWindow(child_copy, SW_HIDE);
      }
      if (was_bypass) {
        WindowsStreamFullscreen::SyncFullscreenRegionForDirectScanout(
            host_copy, false);
      }
      if (needs_handle_overlay &&
          !control_handle_window.Sync(host_copy, true, desired_rect,
                                      handle_state_copy)) {
        LOG_WARN(
            "Windows windowed control handle overlay creation failed; falling "
            "back to WGL so the floating toolbar button stays visible");
        std::function<void()> fail_cb;
        {
          std::lock_guard lock(mutex);
          control_handle_create_failed = true;
          state_machine.SetWindowedControlHandleReady(false);
          UpdateAtomicsLocked();
          fail_cb = dirty_callback;
        }
        HideActiveSurfaceAndRestoreFullscreenOnUiThread();
        if (fail_cb) NotifyUi(fail_cb);
        return true;
      }
      if (dcomp_surface.RevealOrUpdate(desired_rect)) {
        bool newly_revealed = false;
        {
          std::lock_guard lock(mutex);
          newly_revealed =
              !dcomp_visible || visible_mode != PresentationMode::WindowedFlip;
          dcomp_visible = true;
          visible_mode = PresentationMode::WindowedFlip;
          UpdateAtomicsLocked();
          if (newly_revealed) notify_cb = dirty_callback;
        }
        if (newly_revealed) {
          LOG_INFO(
              "Windows windowed D3D11 Flip activated via DirectComposition "
              "({}x{} at {},{})",
              desired_rect.width, desired_rect.height, desired_rect.x,
              desired_rect.y);
        }
      } else {
        // DirectComposition Commit/bind failed at runtime: atomically degrade
        // to cropped WS_CHILD Flip Model while letting WGL bridge warmup.
        LOG_WARN(
            "Windows DirectComposition reveal failed; degrading windowed D3D11 "
            "to cropped WS_CHILD Flip Model");
        dcomp_surface.Hide();
        std::function<void()> fail_cb;
        {
          std::lock_guard lock(mutex);
          dcomp_visible = false;
          visible_mode = PresentationMode::Disabled;
          if (state_machine.OnDirectCompositionFailed() &&
              EnsureChildWindowOnUiThread(host_copy, desired_rect)) {
            cached_redraw_requested = true;
            need_wake = true;
          }
          UpdateAtomicsLocked();
          fail_cb = dirty_callback;
        }
        if (need_wake) WakeRenderThread();
        if (fail_cb) NotifyUi(fail_cb);
        return true;
      }
    } else if (action == UiAction::RevealWindowedChild && child_copy &&
               IsWindow(child_copy)) {
      stats_window.Hide();
      dcomp_surface.Hide();
      bool was_bypass = false;
      {
        std::lock_guard lock(mutex);
        was_bypass = std::exchange(fullscreen_bypass_active, false);
        dcomp_visible = false;
      }
      if (was_bypass) {
        WindowsStreamFullscreen::SyncFullscreenRegionForDirectScanout(
            host_copy, false);
      }
      if (needs_handle_overlay &&
          !control_handle_window.Sync(host_copy, true, desired_rect,
                                      handle_state_copy)) {
        LOG_WARN(
            "Windows windowed control handle overlay creation failed; falling "
            "back to WGL so the floating toolbar button stays visible");
        std::function<void()> fail_cb;
        {
          std::lock_guard lock(mutex);
          control_handle_create_failed = true;
          state_machine.SetWindowedControlHandleReady(false);
          UpdateAtomicsLocked();
          fail_cb = dirty_callback;
        }
        HideActiveSurfaceAndRestoreFullscreenOnUiThread();
        if (fail_cb) NotifyUi(fail_cb);
        return true;
      }
      SetWindowPos(child_copy, HWND_TOP, desired_rect.x, desired_rect.y,
                   desired_rect.width, desired_rect.height,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);
      {
        std::lock_guard lock(mutex);
        child_visible = true;
        visible_mode = PresentationMode::WindowedFlip;
        UpdateAtomicsLocked();
        notify_cb = dirty_callback;
      }
      LOG_INFO(
          "Windows windowed D3D11 Flip activated via cropped WS_CHILD "
          "({}x{} at {},{})",
          desired_rect.width, desired_rect.height, desired_rect.x,
          desired_rect.y);
    } else if (action == UiAction::RepositionWindowedChild && child_copy &&
               IsWindow(child_copy)) {
      SetWindowPos(child_copy, HWND_TOP, desired_rect.x, desired_rect.y,
                   desired_rect.width, desired_rect.height,
                   SWP_NOACTIVATE | SWP_NOZORDER);
    }

    bool stats_visible_now = false;
    bool show_handle_now = false;
    bool is_windowed_active_now = false;
    {
      std::lock_guard lock(mutex);
      const bool fs_active_now =
          fullscreen_active_atomic.load(std::memory_order_acquire);
      is_windowed_active_now =
          windowed_active_atomic.load(std::memory_order_acquire);
      stats_visible_now =
          fs_active_now && state_machine.ShouldShowStatsOverlay();
      show_handle_now =
          (fs_active_now || (is_windowed_active_now && needs_handle_overlay)) &&
          state_machine.ShouldShowControlHandle();
      show_stats = stats_visible_now;
    }
    stats_window.Sync(host_copy, show_stats, overlay_copy);
    if (!control_handle_window.Sync(host_copy, show_handle_now,
                                    effective_overlay_rect,
                                    handle_state_copy)) {
      if (is_windowed_active_now) {
        LOG_WARN(
            "Windows windowed control handle overlay update failed; falling back "
            "to WGL");
        std::function<void()> fail_cb;
        {
          std::lock_guard lock(mutex);
          control_handle_create_failed = true;
          state_machine.SetWindowedControlHandleReady(false);
          state_machine.SetControlHandleAvailable(false);
          UpdateAtomicsLocked();
          fail_cb = dirty_callback;
        }
        HideActiveSurfaceAndRestoreFullscreenOnUiThread();
        if (fail_cb) NotifyUi(fail_cb);
        return true;
      }
      LOG_WARN(
          "Windows fullscreen control handle overlay update failed; keeping "
          "DirectScanout active");
      std::lock_guard lock(mutex);
      control_handle_create_failed = true;
      state_machine.SetControlHandleAvailable(false);
      UpdateAtomicsLocked();
    }

    if (need_wake) {
      WakeRenderThread();
    }
    if (notify_cb) {
      NotifyUi(notify_cb);
    }
    return false;
  }

  // ---- Render-thread-only helpers ----

  void ReleaseSwapChainOnRenderThread() {
    if (swap_chain_is_composition) {
      dcomp_surface.ClearContentAndHide();
    }
    back_buffer_rtv.Reset();
    if (context) {
      ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
          device.Get());
      context->ClearState();
      context->Flush();
    }
    if (frame_latency_waitable) {
      CloseHandle(frame_latency_waitable);
      frame_latency_waitable = nullptr;
    }
    swap_chain.Reset();
    if (context) {
      ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
          device.Get());
      context->Flush();
    }
    swap_chain_width = 0;
    swap_chain_height = 0;
    swap_chain_flags = 0;
    swap_chain_hwnd = nullptr;
    swap_chain_is_composition = false;
    swap_chain_color_mode = SwapChainColorMode::SdrBgra8;
    hdr_metadata_applied = false;
    applied_max_cll = 0;
    applied_max_fall = 0;
    applied_max_mastering = 0;
    applied_min_mastering = 0;
    swapchain_allows_tearing = false;
    presented_once_on_swapchain = false;
    present1_fallback_to_present = false;
    {
      std::lock_guard lock(mutex);
      mpo_diagnostics = {};
    }
  }

  void ReleaseDeviceResourcesOnRenderThread() {
    ReleaseSwapChainOnRenderThread();
    dcomp_surface.Reset();
    for (auto& st : scale_targets) st.Reset();
    for (auto& cs : cpu_slots) cs.Reset();
    next_cpu_slot = 0;
    video_processor.Reset();
    p010_copy.Reset();
    hdr_state_machine.OnDisplayOrDeviceChanged();
    last_hdr_monitor = nullptr;
    last_hdr_probe_at = {};
#if defined(USE_CUDA) && USE_CUDA
    cuda_uploader.Reset();
#endif
    blend_state.Reset();
    rasterizer_state.Reset();
    point_sampler.Reset();
    linear_sampler.Reset();
    constants_buffer.Reset();
    pixel_shader.Reset();
    vertex_shader.Reset();
    context.Reset();
    device.Reset();
    nv12_direct_srv_failed = false;
    readback_scratch.clear();
    readback_scratch.shrink_to_fit();
  }

  bool CreatePipelineOnRenderThread() {
    if (vertex_shader && pixel_shader && constants_buffer &&
        linear_sampler && point_sampler && rasterizer_state && blend_state) {
      return true;
    }
    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_blob;
    ComPtr<ID3DBlob> err_blob;
    HRESULT hr = D3DCompile(
        kVideoShaderSource, sizeof(kVideoShaderSource) - 1,
        "d3d11_flip_video.hlsl", nullptr, nullptr, "VideoVS", "vs_4_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, vs_blob.GetAddressOf(),
        err_blob.GetAddressOf());
    if (FAILED(hr)) {
      LOG_ERROR("D3D11 Flip VS compile failed (hr=0x{:08x}): {}",
                static_cast<uint32_t>(hr),
                err_blob ? static_cast<const char*>(err_blob->GetBufferPointer())
                         : "");
      return false;
    }
    err_blob.Reset();
    hr = D3DCompile(
        kVideoShaderSource, sizeof(kVideoShaderSource) - 1,
        "d3d11_flip_video.hlsl", nullptr, nullptr, "VideoPS", "ps_4_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, ps_blob.GetAddressOf(),
        err_blob.GetAddressOf());
    if (FAILED(hr)) {
      LOG_ERROR("D3D11 Flip PS compile failed (hr=0x{:08x}): {}",
                static_cast<uint32_t>(hr),
                err_blob ? static_cast<const char*>(err_blob->GetBufferPointer())
                         : "");
      return false;
    }

    if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vertex_shader.GetAddressOf())) ||
        FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         pixel_shader.GetAddressOf()))) {
      return false;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(VideoConstants);
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cb_desc, nullptr,
                                    constants_buffer.GetAddressOf()))) {
      return false;
    }

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&samp, linear_sampler.GetAddressOf()))) {
      return false;
    }
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(device->CreateSamplerState(&samp, point_sampler.GetAddressOf()))) {
      return false;
    }

    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rs,
                                             rasterizer_state.GetAddressOf()))) {
      return false;
    }

    D3D11_BLEND_DESC bs{};
    bs.RenderTarget[0].BlendEnable = FALSE;
    bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bs, blend_state.GetAddressOf()))) {
      return false;
    }
    return true;
  }

  bool EnsureDeviceOnRenderThread(ID3D11Device* preferred_device) {
    if (preferred_device != nullptr) {
      if (device.Get() == preferred_device && context != nullptr) {
        return CreatePipelineOnRenderThread();
      }
      ReleaseDeviceResourcesOnRenderThread();
      device = preferred_device;
      device->GetImmediateContext(context.GetAddressOf());
      ComPtr<ID3D11Multithread> mt;
      if (SUCCEEDED(device.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
      }
#if defined(USE_CUDA) && USE_CUDA
      cuda_uploader.ClearDisabledOnNewDevice();
#endif
      return context != nullptr && CreatePipelineOnRenderThread();
    }

    if (device && context) {
      return CreatePipelineOnRenderThread();
    }

    constexpr D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    const UINT flags_attempts[2] = {
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
    };
    HRESULT hr = E_FAIL;
    D3D_FEATURE_LEVEL selected_level = D3D_FEATURE_LEVEL_11_0;
    for (UINT flags : flags_attempts) {
      hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                             kLevels, static_cast<UINT>(std::size(kLevels)),
                             D3D11_SDK_VERSION, device.GetAddressOf(),
                             &selected_level, context.GetAddressOf());
      if (SUCCEEDED(hr)) break;
    }
    if (FAILED(hr) || !device || !context) {
      LOG_WARN("D3D11 Flip device creation failed (hr=0x{:08x})",
               static_cast<uint32_t>(hr));
      return false;
    }
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(device.As(&mt))) {
      mt->SetMultithreadProtected(TRUE);
    }
    return CreatePipelineOnRenderThread();
  }

  bool RefreshBackBufferRtvOnRenderThread() {
    back_buffer_rtv.Reset();
    if (!swap_chain || !device) return false;
    ComPtr<ID3D11Texture2D> back_buffer;
    HRESULT hr = swap_chain->GetBuffer(0, IID_PPV_ARGS(back_buffer.GetAddressOf()));
    if (FAILED(hr)) return false;
    hr = device->CreateRenderTargetView(back_buffer.Get(), nullptr,
                                        back_buffer_rtv.GetAddressOf());
    return SUCCEEDED(hr);
  }

  bool ConfigureSwapChainColorSpaceOnRenderThread(SwapChainColorMode mode) {
    if (!swap_chain) return false;
    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(swap_chain.As(&sc3))) {
      return mode == SwapChainColorMode::SdrBgra8;
    }
    if (mode == SwapChainColorMode::Hdr10Rgb10A2) {
      UINT support = 0;
      const HRESULT check_hr = sc3->CheckColorSpaceSupport(
          DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support);
      if (FAILED(check_hr) ||
          (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == 0u) {
        LOG_WARN("D3D11 Flip: HDR10 color space G2084_NONE_P2020 not supported "
                 "(hr=0x{:08x}, support=0x{:x}); falling back to SDR BT.2390",
                 static_cast<uint32_t>(check_hr), support);
        return false;
      }
      const HRESULT set_hr =
          sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
      if (FAILED(set_hr)) {
        LOG_WARN("D3D11 Flip: SetColorSpace1(G2084_NONE_P2020) failed "
                 "(hr=0x{:08x}); falling back to SDR BT.2390",
                 static_cast<uint32_t>(set_hr));
        return false;
      }
      return true;
    }
    // Restore standard SDR color space and clear any prior HDR10 static metadata.
    sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    ComPtr<IDXGISwapChain4> sc4;
    if (SUCCEEDED(swap_chain.As(&sc4))) {
      sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
    }
    return true;
  }

  void ApplyHdr10MetadataOnRenderThread(
      const VideoRenderer::VideoColorSpace& color) {
    if (!swap_chain || swap_chain_color_mode != SwapChainColorMode::Hdr10Rgb10A2) {
      return;
    }
    const uint32_t max_mastering =
        color.max_mastering_luminance_nits > 0.0f
            ? static_cast<uint32_t>(std::clamp(
                  std::lround(color.max_mastering_luminance_nits), 100L,
                  10000L))
            : 1000u;
    const uint32_t min_mastering =
        color.min_mastering_luminance_nits > 0.0f
            ? static_cast<uint32_t>(std::clamp(
                  std::lround(color.min_mastering_luminance_nits * 10000.0f),
                  1L, 100000L))
            : 50u;
    const uint16_t max_cll =
        color.max_cll_nits > 0.0f
            ? static_cast<uint16_t>(
                  std::clamp(std::lround(color.max_cll_nits), 100L, 10000L))
            : static_cast<uint16_t>(max_mastering);
    const uint16_t max_fall =
        color.max_fall_nits > 0.0f
            ? static_cast<uint16_t>(std::clamp(
                  std::lround(color.max_fall_nits), 1L,
                  static_cast<long>(max_cll)))
            : static_cast<uint16_t>((std::min)(400u, max_mastering));

    if (hdr_metadata_applied && applied_max_cll == max_cll &&
        applied_max_fall == max_fall &&
        applied_max_mastering == max_mastering &&
        applied_min_mastering == min_mastering) {
      return;
    }
    ComPtr<IDXGISwapChain4> sc4;
    if (FAILED(swap_chain.As(&sc4))) {
      return;
    }
    DXGI_HDR_METADATA_HDR10 meta{};
    // ITU-R BT.2020 chromaticity primaries and D65 white point (units: 0.00002).
    meta.RedPrimary[0] = 35400u;
    meta.RedPrimary[1] = 14600u;
    meta.GreenPrimary[0] = 8500u;
    meta.GreenPrimary[1] = 39850u;
    meta.BluePrimary[0] = 6550u;
    meta.BluePrimary[1] = 2300u;
    meta.WhitePoint[0] = 15635u;
    meta.WhitePoint[1] = 16450u;
    meta.MaxMasteringLuminance = max_mastering;
    meta.MinMasteringLuminance = min_mastering;
    meta.MaxContentLightLevel = max_cll;
    meta.MaxFrameAverageLightLevel = max_fall;
    if (SUCCEEDED(sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10,
                                      sizeof(meta), &meta))) {
      hdr_metadata_applied = true;
      applied_max_cll = max_cll;
      applied_max_fall = max_fall;
      applied_max_mastering = max_mastering;
      applied_min_mastering = min_mastering;
    }
  }

  bool EnsureSwapChainOnRenderThread(PresentationMode mode,
                                     WindowedSurfaceBackend backend, HWND host,
                                     HWND child, UINT width, UINT height,
                                     SwapChainColorMode desired_color_mode,
                                     bool* out_device_lost,
                                     bool* out_dcomp_failed) {
    *out_device_lost = false;
    *out_dcomp_failed = false;
    if (!device || width == 0 || height == 0) return false;

    const bool use_composition =
        (mode == PresentationMode::WindowedFlip &&
         backend == WindowedSurfaceBackend::DirectComposition);
    HWND target_hwnd = use_composition ? host : child;
    if (!target_hwnd) return false;

    if (swap_chain && swap_chain_is_composition == use_composition &&
        swap_chain_hwnd == target_hwnd &&
        swap_chain_color_mode == desired_color_mode) {
      if (swap_chain_width == width && swap_chain_height == height &&
          back_buffer_rtv) {
        return true;
      }
      back_buffer_rtv.Reset();
      if (context) {
        ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
            device.Get());
        ID3D11RenderTargetView* null_rtv = nullptr;
        context->OMSetRenderTargets(1, &null_rtv, nullptr);
      }
      const HRESULT hr = swap_chain->ResizeBuffers(
          0, width, height, DXGI_FORMAT_UNKNOWN, swap_chain_flags);
      if (FAILED(hr)) {
        if (IsDeviceLostHresult(hr)) {
          *out_device_lost = true;
          return false;
        }
        LOG_WARN(
            "D3D11 Flip ResizeBuffers({}x{}, composition={}) failed "
            "(hr=0x{:08x}); recreating swapchain",
            width, height, use_composition, static_cast<uint32_t>(hr));
        ReleaseSwapChainOnRenderThread();
      } else {
        swap_chain_width = width;
        swap_chain_height = height;
        return RefreshBackBufferRtvOnRenderThread();
      }
    }

    ReleaseSwapChainOnRenderThread();
    if (!use_composition) {
      dcomp_surface.Reset();
    }

    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory2;
    if (FAILED(device.As(&dxgi_device)) ||
        FAILED(dxgi_device->GetAdapter(adapter.GetAddressOf())) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(factory2.GetAddressOf())))) {
      return false;
    }

    const DXGI_FORMAT desired_format =
        (desired_color_mode == SwapChainColorMode::Hdr10Rgb10A2)
            ? DXGI_FORMAT_R10G10B10A2_UNORM
            : DXGI_FORMAT_B8G8R8A8_UNORM;

    if (use_composition) {
      if (!dcomp_surface.EnsureInitialized(device.Get(), host)) {
        *out_dcomp_failed = true;
        return false;
      }
      struct CompAttempt {
        UINT buffer_count;
        UINT flags;
        bool has_waitable;
      };
      const UINT waitable_flag =
          DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
      const std::array<CompAttempt, 3> comp_attempts = {{
          {2u, waitable_flag, true},
          {3u, waitable_flag, true},
          {2u, 0u, false},
      }};
      HRESULT hr = E_FAIL;
      CompAttempt chosen{};
      for (const auto& attempt : comp_attempts) {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = desired_format;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = attempt.buffer_count;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        desc.Flags = attempt.flags;
        hr = factory2->CreateSwapChainForComposition(
            device.Get(), &desc, nullptr,
            swap_chain.ReleaseAndGetAddressOf());
        if (SUCCEEDED(hr)) {
          chosen = attempt;
          break;
        }
        if (IsDeviceLostHresult(hr)) {
          *out_device_lost = true;
          return false;
        }
      }
      if (FAILED(hr) || !swap_chain) {
        if (desired_color_mode == SwapChainColorMode::Hdr10Rgb10A2) {
          LOG_WARN("D3D11 DComp HDR10 R10G10B10A2 swapchain failed (hr=0x{:08x}); "
                   "retrying SDR BGRA8 with BT.2390 tone-mapping",
                   static_cast<uint32_t>(hr));
          hdr_state_machine.OnHdr10SwapChainFailed();
          return EnsureSwapChainOnRenderThread(
              mode, backend, host, child, width, height,
              SwapChainColorMode::SdrBgra8, out_device_lost, out_dcomp_failed);
        }
        LOG_WARN(
            "D3D11 Flip CreateSwapChainForComposition failed (hr=0x{:08x}); "
            "falling back to cropped WS_CHILD Flip Model",
            static_cast<uint32_t>(hr));
        dcomp_surface.Reset();
        *out_dcomp_failed = true;
        return false;
      }

      if (!ConfigureSwapChainColorSpaceOnRenderThread(desired_color_mode)) {
        ReleaseSwapChainOnRenderThread();
        hdr_state_machine.OnHdr10SwapChainFailed();
        return EnsureSwapChainOnRenderThread(
            mode, backend, host, child, width, height,
            SwapChainColorMode::SdrBgra8, out_device_lost, out_dcomp_failed);
      }

      swap_chain_width = width;
      swap_chain_height = height;
      swap_chain_flags = chosen.flags;
      swap_chain_hwnd = host;
      swap_chain_is_composition = true;
      swap_chain_color_mode = desired_color_mode;
      tearing_supported = false;
      swapchain_allows_tearing = false;
      presented_once_on_swapchain = false;
      present1_fallback_to_present = false;

      if (chosen.has_waitable) {
        ComPtr<IDXGISwapChain2> swap_chain2;
        if (SUCCEEDED(swap_chain.As(&swap_chain2))) {
          swap_chain2->SetMaximumFrameLatency(1);
          frame_latency_waitable = swap_chain2->GetFrameLatencyWaitableObject();
        }
      }

      if (!RefreshBackBufferRtvOnRenderThread()) {
        ReleaseSwapChainOnRenderThread();
        dcomp_surface.Reset();
        *out_dcomp_failed = true;
        return false;
      }

      MpoOverlayDiagnostics probed_mpo{};
      ProbeOutputMpoOverlaySupport(
          swap_chain.Get(), host, /*is_composition_swapchain=*/true,
          /*present1_active=*/!present1_fallback_to_present, &probed_mpo);

      dcomp_surface.SetSwapChainContent(swap_chain.Get());
      {
        std::lock_guard lock(mutex);
        mpo_diagnostics = probed_mpo;
        dcomp_visible = false;
        if (visible_mode == PresentationMode::WindowedFlip) {
          visible_mode = PresentationMode::Disabled;
        }
        UpdateAtomicsLocked();
      }
      if (!logged_dcomp_swapchain_config ||
          desired_color_mode == SwapChainColorMode::Hdr10Rgb10A2) {
        logged_dcomp_swapchain_config = true;
        LOG_INFO(
            "D3D11 DirectComposition SwapChain ready: {}x{}, format={}, "
            "buffers={}, waitable={}, present1={}, mpo_probed={}, "
            "mpo_overlays={}, output={}x{}",
            width, height,
            desired_color_mode == SwapChainColorMode::Hdr10Rgb10A2
                ? "R10G10B10A2_HDR10"
                : "BGRA8_SDR",
            chosen.buffer_count, frame_latency_waitable != nullptr,
            probed_mpo.present1_active, probed_mpo.probed,
            probed_mpo.supports_overlays, probed_mpo.output_width,
            probed_mpo.output_height);
      }
      return true;
    }

    BOOL allow_tearing = FALSE;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory2.As(&factory5))) {
      if (FAILED(factory5->CheckFeatureSupport(
              DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow_tearing,
              sizeof(allow_tearing)))) {
        allow_tearing = FALSE;
      }
    }
    tearing_supported = (allow_tearing != FALSE);

    struct Attempt {
      UINT buffer_count;
      UINT flags;
      bool has_waitable;
      bool has_tearing;
    };
    const UINT waitable_flag = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    const UINT tearing_flag = tearing_supported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
    const std::array<Attempt, 4> attempts = {{
        {2u, waitable_flag | tearing_flag, true, tearing_supported},
        {2u, waitable_flag, true, false},
        {3u, waitable_flag | tearing_flag, true, tearing_supported},
        {2u, tearing_flag, false, tearing_supported},
    }};

    HRESULT hr = E_FAIL;
    Attempt chosen{};
    for (const auto& attempt : attempts) {
      DXGI_SWAP_CHAIN_DESC1 desc{};
      desc.Width = width;
      desc.Height = height;
      desc.Format = desired_format;
      desc.SampleDesc.Count = 1;
      desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      desc.BufferCount = attempt.buffer_count;
      desc.Scaling = DXGI_SCALING_STRETCH;
      desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
      desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
      desc.Flags = attempt.flags;
      hr = factory2->CreateSwapChainForHwnd(
          device.Get(), child, &desc, nullptr, nullptr,
          swap_chain.ReleaseAndGetAddressOf());
      if (SUCCEEDED(hr)) {
        chosen = attempt;
        break;
      }
      if (IsDeviceLostHresult(hr)) {
        *out_device_lost = true;
        return false;
      }
    }
    if (FAILED(hr) || !swap_chain) {
      if (desired_color_mode == SwapChainColorMode::Hdr10Rgb10A2) {
        LOG_WARN("D3D11 Flip HDR10 R10G10B10A2 swapchain failed (hr=0x{:08x}); "
                 "retrying SDR BGRA8 with BT.2390 tone-mapping",
                 static_cast<uint32_t>(hr));
        hdr_state_machine.OnHdr10SwapChainFailed();
        return EnsureSwapChainOnRenderThread(
            mode, backend, host, child, width, height,
            SwapChainColorMode::SdrBgra8, out_device_lost, out_dcomp_failed);
      }
      LOG_WARN("D3D11 Flip CreateSwapChainForHwnd failed (hr=0x{:08x}); "
               "disabling DirectScanout",
               static_cast<uint32_t>(hr));
      return false;
    }

    if (!ConfigureSwapChainColorSpaceOnRenderThread(desired_color_mode)) {
      ReleaseSwapChainOnRenderThread();
      hdr_state_machine.OnHdr10SwapChainFailed();
      return EnsureSwapChainOnRenderThread(
          mode, backend, host, child, width, height,
          SwapChainColorMode::SdrBgra8, out_device_lost, out_dcomp_failed);
    }

    factory2->MakeWindowAssociation(
        child, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER |
                   DXGI_MWA_NO_PRINT_SCREEN);

    swap_chain_width = width;
    swap_chain_height = height;
    swap_chain_flags = chosen.flags;
    swap_chain_hwnd = child;
    swap_chain_is_composition = false;
    swap_chain_color_mode = desired_color_mode;
    swapchain_allows_tearing = chosen.has_tearing;
    presented_once_on_swapchain = false;
    present1_fallback_to_present = false;

    if (chosen.has_waitable) {
      ComPtr<IDXGISwapChain2> swap_chain2;
      if (SUCCEEDED(swap_chain.As(&swap_chain2))) {
        swap_chain2->SetMaximumFrameLatency(1);
        frame_latency_waitable = swap_chain2->GetFrameLatencyWaitableObject();
      }
    }

    if (!RefreshBackBufferRtvOnRenderThread()) {
      ReleaseSwapChainOnRenderThread();
      return false;
    }

    MpoOverlayDiagnostics probed_mpo{};
    ProbeOutputMpoOverlaySupport(
        swap_chain.Get(), child, /*is_composition_swapchain=*/false,
        /*present1_active=*/!present1_fallback_to_present, &probed_mpo);
    {
      std::lock_guard lock(mutex);
      mpo_diagnostics = probed_mpo;
    }

    if (!logged_swapchain_config ||
        desired_color_mode == SwapChainColorMode::Hdr10Rgb10A2) {
      logged_swapchain_config = true;
      LOG_INFO("D3D11 Flip SwapChain ready: {}x{}, format={}, buffers={}, "
               "waitable={}, allow_tearing={}, present1={}, mpo_probed={}, "
               "mpo_overlays={}, output={}x{}",
               width, height,
               desired_color_mode == SwapChainColorMode::Hdr10Rgb10A2
                   ? "R10G10B10A2_HDR10"
                   : "BGRA8_SDR",
               chosen.buffer_count, frame_latency_waitable != nullptr,
               swapchain_allows_tearing, probed_mpo.present1_active,
               probed_mpo.probed, probed_mpo.supports_overlays,
               probed_mpo.output_width, probed_mpo.output_height);
    }
    return true;
  }

  bool UploadCpuNv12OnRenderThread(const uint8_t* y_src, uint32_t y_stride,
                                   const uint8_t* uv_src, uint32_t uv_stride,
                                   UINT width, UINT height,
                                   ID3D11ShaderResourceView** out_y_srv,
                                   ID3D11ShaderResourceView** out_uv_srv) {
    if (!device || !context || !y_src || !uv_src || width == 0 || height == 0) {
      return false;
    }
    auto& slot = cpu_slots[next_cpu_slot];
    next_cpu_slot = (next_cpu_slot + 1u) % cpu_slots.size();

    if (slot.width != width || slot.height != height || !slot.y_tex || !slot.uv_tex) {
      slot.Reset();
      D3D11_TEXTURE2D_DESC yd{};
      yd.Width = width;
      yd.Height = height;
      yd.MipLevels = 1;
      yd.ArraySize = 1;
      yd.Format = DXGI_FORMAT_R8_UNORM;
      yd.SampleDesc.Count = 1;
      yd.Usage = D3D11_USAGE_DYNAMIC;
      yd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      yd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

      D3D11_TEXTURE2D_DESC uvd = yd;
      uvd.Width = width / 2u;
      uvd.Height = height / 2u;
      uvd.Format = DXGI_FORMAT_R8G8_UNORM;

      if (FAILED(device->CreateTexture2D(&yd, nullptr, slot.y_tex.GetAddressOf())) ||
          FAILED(device->CreateTexture2D(&uvd, nullptr, slot.uv_tex.GetAddressOf())) ||
          FAILED(device->CreateShaderResourceView(slot.y_tex.Get(), nullptr,
                                                  slot.y_srv.GetAddressOf())) ||
          FAILED(device->CreateShaderResourceView(slot.uv_tex.Get(), nullptr,
                                                  slot.uv_srv.GetAddressOf()))) {
        slot.Reset();
        return false;
      }
      slot.width = width;
      slot.height = height;
    }

    {
      ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
          device.Get());
      D3D11_MAPPED_SUBRESOURCE mapped{};
      if (FAILED(context->Map(slot.y_tex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                              &mapped))) {
        return false;
      }
      auto* dst = static_cast<uint8_t*>(mapped.pData);
      if (mapped.RowPitch == width && y_stride == width) {
        std::memcpy(dst, y_src, static_cast<size_t>(width) * height);
      } else {
        for (UINT row = 0; row < height; ++row) {
          std::memcpy(dst + static_cast<size_t>(row) * mapped.RowPitch,
                      y_src + static_cast<size_t>(row) * y_stride, width);
        }
      }
      context->Unmap(slot.y_tex.Get(), 0);

      if (FAILED(context->Map(slot.uv_tex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                              &mapped))) {
        return false;
      }
      dst = static_cast<uint8_t*>(mapped.pData);
      const UINT uv_rows = height / 2u;
      if (mapped.RowPitch == width && uv_stride == width) {
        std::memcpy(dst, uv_src, static_cast<size_t>(width) * uv_rows);
      } else {
        for (UINT row = 0; row < uv_rows; ++row) {
          std::memcpy(dst + static_cast<size_t>(row) * mapped.RowPitch,
                      uv_src + static_cast<size_t>(row) * uv_stride, width);
        }
      }
      context->Unmap(slot.uv_tex.Get(), 0);
    }

    if (!logged_cpu_path) {
      logged_cpu_path = true;
      LOG_INFO("D3D11 Flip: dynamic double-buffered CPU NV12 upload active ({}x{})",
               width, height);
    }
    *out_y_srv = slot.y_srv.Get();
    *out_uv_srv = slot.uv_srv.Get();
    return true;
  }

  bool EnsureScaleTargetOnRenderThread(size_t index, UINT width, UINT height,
                                       bool high_precision = false) {
    const DXGI_FORMAT desired_fmt = high_precision
                                        ? DXGI_FORMAT_R16G16B16A16_UNORM
                                        : DXGI_FORMAT_R8G8B8A8_UNORM;
    auto& st = scale_targets[index];
    if (st.texture && st.width == width && st.height == height &&
        st.format == desired_fmt) {
      return true;
    }
    st.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = desired_fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&td, nullptr, st.texture.GetAddressOf())) ||
        FAILED(device->CreateRenderTargetView(st.texture.Get(), nullptr,
                                              st.rtv.GetAddressOf())) ||
        FAILED(device->CreateShaderResourceView(st.texture.Get(), nullptr,
                                                st.srv.GetAddressOf()))) {
      st.Reset();
      return false;
    }
    st.width = width;
    st.height = height;
    st.format = desired_fmt;
    return true;
  }

  bool DrawPassOnRenderThread(ID3D11RenderTargetView* target_rtv,
                              const D3D11_VIEWPORT& viewport,
                              ID3D11ShaderResourceView* srv_y,
                              ID3D11ShaderResourceView* srv_uv,
                              const VideoConstants& cb_data) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(constants_buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD,
                            0, &mapped))) {
      return false;
    }
    std::memcpy(mapped.pData, &cb_data, sizeof(cb_data));
    context->Unmap(constants_buffer.Get(), 0);

    ID3D11ShaderResourceView* srvs[2] = {srv_y, srv_uv};
    ID3D11SamplerState* samplers[2] = {linear_sampler.Get(), point_sampler.Get()};
    ID3D11Buffer* cbs[1] = {constants_buffer.Get()};
    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    context->OMSetRenderTargets(1, &target_rtv, nullptr);
    context->OMSetBlendState(blend_state.Get(), blend_factor, 0xFFFFFFFFu);
    context->RSSetState(rasterizer_state.Get());
    context->RSSetViewports(1, &viewport);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vertex_shader.Get(), nullptr, 0);
    context->PSSetShader(pixel_shader.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, cbs);
    context->PSSetSamplers(0, 2, samplers);
    context->PSSetShaderResources(0, 2, srvs);
    context->Draw(4, 0);

    ID3D11ShaderResourceView* null_srvs[2] = {nullptr, nullptr};
    context->PSSetShaderResources(0, 2, null_srvs);
    return true;
  }

  void RenderSingleFrameOnRenderThread(const QueuedFrame& frame,
                                       PresentationMode mode,
                                       WindowedSurfaceBackend backend,
                                       HWND host, HWND child, int dst_w,
                                       int dst_h, bool low_latency,
                                       RenderScaleMode scale_mode,
                                       RenderSharpnessMode sharpness_mode,
                                       bool surface_is_visible,
                                       double waitable_wait_ms) {
    const bool use_composition =
        (mode == PresentationMode::WindowedFlip &&
         backend == WindowedSurfaceBackend::DirectComposition);
    if (!frame.valid || frame.width <= 0 || frame.height <= 0 ||
        dst_w <= 0 || dst_h <= 0 ||
        (use_composition ? (host == nullptr) : (child == nullptr))) {
      return;
    }

    ID3D11Device* preferred_device = nullptr;
    ComPtr<ID3D11Device> retained_decoder_device;
    if (const MiniRtcNativeVideoFrame* native = frame.native_frame.Get()) {
      if (native->type == MiniRtcNativeVideoFrameD3D11DecodedNv12 &&
          native->payload.d3d11_decoded_nv12.texture) {
        auto* tex = static_cast<ID3D11Texture2D*>(
            native->payload.d3d11_decoded_nv12.texture);
        tex->GetDevice(retained_decoder_device.GetAddressOf());
        preferred_device = retained_decoder_device.Get();
      } else if (native->type == MiniRtcNativeVideoFrameD3D11DecodedP010 &&
                 native->payload.d3d11_decoded_p010.texture) {
        auto* tex = static_cast<ID3D11Texture2D*>(
            native->payload.d3d11_decoded_p010.texture);
        tex->GetDevice(retained_decoder_device.GetAddressOf());
        preferred_device = retained_decoder_device.Get();
      }
    }

    if (!EnsureDeviceOnRenderThread(preferred_device)) {
      HandleRenderFailureOnRenderThread(/*device_lost=*/false,
                                        /*disable_permanently=*/true);
      return;
    }

    VideoRenderer::VideoColorSpace color_space =
        ResolveD3D11ColorSpace(frame.native_frame.Get(), frame.color);
    const bool incoming_is_hdr = color_space.IsHdr();

    // Real-time monitor HDR probe via IDXGIOutput6::GetDesc1() (re-probed
    // immediately on monitor move, otherwise every 500ms).
    HWND probe_hwnd = host ? host : child;
    const HMONITOR current_monitor =
        (probe_hwnd && IsWindow(probe_hwnd))
            ? MonitorFromWindow(probe_hwnd, MONITOR_DEFAULTTONEAREST)
            : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const auto now_probe = std::chrono::steady_clock::now();
    if (current_monitor != last_hdr_monitor ||
        last_hdr_probe_at == std::chrono::steady_clock::time_point{} ||
        (now_probe - last_hdr_probe_at) >= std::chrono::milliseconds(500)) {
      if (current_monitor != last_hdr_monitor) {
        hdr_state_machine.OnDisplayOrDeviceChanged();
      }
      bool display_hdr = false;
      HMONITOR queried_mon = current_monitor;
      QueryMonitorHdrInfoUncached(probe_hwnd, &display_hdr, &queried_mon);
      last_hdr_monitor = queried_mon;
      last_hdr_probe_at = now_probe;
      hdr_state_machine.SetDisplayHdrCapable(display_hdr);
      local_display_hdr_capable_atomic.store(display_hdr,
                                             std::memory_order_release);
    }
    hdr_state_machine.SetFrameIsHdr(incoming_is_hdr);
    const SwapChainColorMode desired_sc_mode =
        hdr_state_machine.DesiredSwapChainMode();

    bool device_lost = false;
    bool dcomp_failed = false;
    if (!EnsureSwapChainOnRenderThread(
            mode, backend, host, child, static_cast<UINT>(dst_w),
            static_cast<UINT>(dst_h), desired_sc_mode, &device_lost,
            &dcomp_failed)) {
      if (dcomp_failed) {
        HandleDirectCompositionFailureOnRenderThread();
      } else {
        HandleRenderFailureOnRenderThread(device_lost, !device_lost);
      }
      return;
    }
    if (swap_chain_color_mode == SwapChainColorMode::Hdr10Rgb10A2) {
      ApplyHdr10MetadataOnRenderThread(color_space);
    }

    // Prepare SRVs for the active frame format.
    ComPtr<ID3D11ShaderResourceView> owned_y_srv;
    ComPtr<ID3D11ShaderResourceView> owned_uv_srv;
    ComPtr<IDXGIKeyedMutex> acquired_mutex;
    ID3D11ShaderResourceView* srv_y = nullptr;
    ID3D11ShaderResourceView* srv_uv = nullptr;
    InputPixelFormat pixel_fmt = InputPixelFormat::Nv12BiPlanar;
    uint32_t tex_w = static_cast<uint32_t>(frame.width);
    uint32_t tex_h = static_cast<uint32_t>(frame.height);
    uint32_t crop_x = 0;
    uint32_t crop_y = 0;
    bool prepared = false;

    struct ScopedKeyedMutexRelease {
      ComPtr<IDXGIKeyedMutex>& km;
      ~ScopedKeyedMutexRelease() {
        if (km) km->ReleaseSync(0);
      }
    } keyed_mutex_guard{acquired_mutex};

    if (const MiniRtcNativeVideoFrame* native = frame.native_frame.Get()) {
      const bool full_range = color_space.full_range;
      const bool bt709 = color_space.bt709;

      if (native->type == MiniRtcNativeVideoFrameD3D11DecodedNv12 &&
          native->payload.d3d11_decoded_nv12.texture) {
        auto* input_tex = static_cast<ID3D11Texture2D*>(
            native->payload.d3d11_decoded_nv12.texture);
        D3D11_TEXTURE2D_DESC td{};
        input_tex->GetDesc(&td);
        const auto& src = native->payload.d3d11_decoded_nv12;
        if (td.Format == DXGI_FORMAT_NV12 &&
            native->width <= td.Width && native->height <= td.Height &&
            src.crop_x <= td.Width - native->width &&
            src.crop_y <= td.Height - native->height) {
          if ((td.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
              !nv12_direct_srv_failed) {
            D3D11_SHADER_RESOURCE_VIEW_DESC y_srv_desc{};
            y_srv_desc.Format = DXGI_FORMAT_R8_UNORM;
            y_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            y_srv_desc.Texture2D.MipLevels = 1;
            D3D11_SHADER_RESOURCE_VIEW_DESC uv_srv_desc{};
            uv_srv_desc.Format = DXGI_FORMAT_R8G8_UNORM;
            uv_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            uv_srv_desc.Texture2D.MipLevels = 1;
            if (SUCCEEDED(device->CreateShaderResourceView(
                    input_tex, &y_srv_desc, owned_y_srv.GetAddressOf())) &&
                SUCCEEDED(device->CreateShaderResourceView(
                    input_tex, &uv_srv_desc, owned_uv_srv.GetAddressOf()))) {
              srv_y = owned_y_srv.Get();
              srv_uv = owned_uv_srv.Get();
              pixel_fmt = InputPixelFormat::Nv12BiPlanar;
              tex_w = td.Width;
              tex_h = td.Height;
              crop_x = src.crop_x;
              crop_y = src.crop_y;
              prepared = true;
              if (!logged_nv12_srv_path) {
                logged_nv12_srv_path = true;
                LOG_INFO("D3D11 Flip: direct zero-copy NV12 SRV sampling enabled "
                         "(tex={}x{}, visible={}x{}, bt709={}, full_range={})",
                         td.Width, td.Height, native->width, native->height,
                         bt709, full_range);
              }
            } else {
              owned_y_srv.Reset();
              owned_uv_srv.Reset();
              nv12_direct_srv_failed = true;
            }
          }
          if (!prepared) {
            // Same-device VideoProcessorBlt fallback (still 100% GPU, zero CPU readback).
            ID3D11ShaderResourceView* vp_srv = video_processor.Convert(
                device.Get(), context.Get(), input_tex, td.Width, td.Height,
                native->width, native->height, src.crop_x, src.crop_y,
                full_range, bt709);
            if (vp_srv) {
              srv_y = vp_srv;
              srv_uv = nullptr;
              pixel_fmt = InputPixelFormat::BgraRgb;
              tex_w = native->width;
              tex_h = native->height;
              crop_x = 0;
              crop_y = 0;
              prepared = true;
              if (!logged_vp_blt_path) {
                logged_vp_blt_path = true;
                LOG_INFO("D3D11 Flip: same-device VideoProcessorBlt NV12->BGRA "
                         "zero-readback path enabled ({}x{})",
                         native->width, native->height);
              }
            }
          }
        }
      } else if (native->type == MiniRtcNativeVideoFrameD3D11DecodedP010 &&
                 native->payload.d3d11_decoded_p010.texture) {
        auto* input_tex = static_cast<ID3D11Texture2D*>(
            native->payload.d3d11_decoded_p010.texture);
        D3D11_TEXTURE2D_DESC td{};
        input_tex->GetDesc(&td);
        const auto& src = native->payload.d3d11_decoded_p010;
        if (td.Format == DXGI_FORMAT_P010 &&
            native->width <= td.Width && native->height <= td.Height &&
            src.crop_x <= td.Width - native->width &&
            src.crop_y <= td.Height - native->height) {
          if ((td.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
            D3D11_SHADER_RESOURCE_VIEW_DESC y_srv_desc{};
            y_srv_desc.Format = DXGI_FORMAT_R16_UNORM;
            y_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            y_srv_desc.Texture2D.MipLevels = 1;
            D3D11_SHADER_RESOURCE_VIEW_DESC uv_srv_desc{};
            uv_srv_desc.Format = DXGI_FORMAT_R16G16_UNORM;
            uv_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            uv_srv_desc.Texture2D.MipLevels = 1;
            if (SUCCEEDED(device->CreateShaderResourceView(
                    input_tex, &y_srv_desc, owned_y_srv.GetAddressOf())) &&
                SUCCEEDED(device->CreateShaderResourceView(
                    input_tex, &uv_srv_desc, owned_uv_srv.GetAddressOf()))) {
              srv_y = owned_y_srv.Get();
              srv_uv = owned_uv_srv.Get();
              pixel_fmt = InputPixelFormat::P010BiPlanar;
              tex_w = td.Width;
              tex_h = td.Height;
              crop_x = src.crop_x;
              crop_y = src.crop_y;
              prepared = true;
              if (!logged_p010_srv_path) {
                logged_p010_srv_path = true;
                LOG_INFO("D3D11 Flip: direct zero-copy P010 10-bit SRV enabled "
                         "(tex={}x{}, visible={}x{}, hdr_swapchain={})",
                         td.Width, td.Height, native->width, native->height,
                         swap_chain_color_mode == SwapChainColorMode::Hdr10Rgb10A2);
              }
            } else {
              owned_y_srv.Reset();
              owned_uv_srv.Reset();
            }
          }
          if (!prepared &&
              p010_copy.Copy(device.Get(), context.Get(), input_tex, td.Width,
                             td.Height, &srv_y, &srv_uv)) {
            pixel_fmt = InputPixelFormat::P010BiPlanar;
            tex_w = td.Width;
            tex_h = td.Height;
            crop_x = src.crop_x;
            crop_y = src.crop_y;
            prepared = true;
          }
        }
      } else if (native->type == MiniRtcNativeVideoFrameD3D11P010) {
        ComPtr<ID3D11Texture2D> shared_p010;
        if (native->payload.d3d11_p010.shared_handle) {
          device->OpenSharedResource(
              native->payload.d3d11_p010.shared_handle,
              IID_PPV_ARGS(shared_p010.GetAddressOf()));
        } else if (native->payload.d3d11_p010.texture) {
          auto* raw = static_cast<ID3D11Texture2D*>(
              native->payload.d3d11_p010.texture);
          ComPtr<ID3D11Device> raw_dev;
          raw->GetDevice(raw_dev.GetAddressOf());
          if (raw_dev.Get() == device.Get()) shared_p010 = raw;
        }
        if (shared_p010) {
          ComPtr<IDXGIKeyedMutex> km;
          bool locked = true;
          if (SUCCEEDED(shared_p010.As(&km))) {
            locked = (km->AcquireSync(0, 16) == S_OK);
            if (locked) acquired_mutex = km;
          }
          if (locked) {
            D3D11_TEXTURE2D_DESC td{};
            shared_p010->GetDesc(&td);
            if (td.Format == DXGI_FORMAT_P010) {
              if ((td.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
                D3D11_SHADER_RESOURCE_VIEW_DESC yd{};
                yd.Format = DXGI_FORMAT_R16_UNORM;
                yd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                yd.Texture2D.MipLevels = 1;
                D3D11_SHADER_RESOURCE_VIEW_DESC uvd{};
                uvd.Format = DXGI_FORMAT_R16G16_UNORM;
                uvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                uvd.Texture2D.MipLevels = 1;
                if (SUCCEEDED(device->CreateShaderResourceView(
                        shared_p010.Get(), &yd, owned_y_srv.GetAddressOf())) &&
                    SUCCEEDED(device->CreateShaderResourceView(
                        shared_p010.Get(), &uvd,
                        owned_uv_srv.GetAddressOf()))) {
                  srv_y = owned_y_srv.Get();
                  srv_uv = owned_uv_srv.Get();
                  pixel_fmt = InputPixelFormat::P010BiPlanar;
                  tex_w = td.Width;
                  tex_h = td.Height;
                  prepared = true;
                }
              }
              if (!prepared &&
                  p010_copy.Copy(device.Get(), context.Get(), shared_p010.Get(),
                                 td.Width, td.Height, &srv_y, &srv_uv)) {
                pixel_fmt = InputPixelFormat::P010BiPlanar;
                tex_w = td.Width;
                tex_h = td.Height;
                prepared = true;
              }
            }
          }
        }
      } else if (native->type == MiniRtcNativeVideoFrameD3D11Ayuv444) {
        ComPtr<ID3D11Texture2D> ayuv_tex;
        if (native->payload.d3d11_ayuv444.shared_handle) {
          device->OpenSharedResource(
              native->payload.d3d11_ayuv444.shared_handle,
              IID_PPV_ARGS(ayuv_tex.GetAddressOf()));
        } else if (native->payload.d3d11_ayuv444.texture) {
          auto* raw = static_cast<ID3D11Texture2D*>(
              native->payload.d3d11_ayuv444.texture);
          ComPtr<ID3D11Device> raw_dev;
          raw->GetDevice(raw_dev.GetAddressOf());
          if (raw_dev.Get() == device.Get()) ayuv_tex = raw;
        }
        if (ayuv_tex) {
          ComPtr<IDXGIKeyedMutex> km;
          bool locked = true;
          if (SUCCEEDED(ayuv_tex.As(&km))) {
            locked = (km->AcquireSync(0, 16) == S_OK);
            if (locked) acquired_mutex = km;
          }
          if (locked) {
            D3D11_TEXTURE2D_DESC td{};
            ayuv_tex->GetDesc(&td);
            if ((td.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
              D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
              srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
              srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
              srv_desc.Texture2D.MipLevels = 1;
              if (SUCCEEDED(device->CreateShaderResourceView(
                      ayuv_tex.Get(), &srv_desc, owned_y_srv.GetAddressOf()))) {
                srv_y = owned_y_srv.Get();
                srv_uv = nullptr;
                pixel_fmt = InputPixelFormat::Ayuv444;
                tex_w = td.Width;
                tex_h = td.Height;
                prepared = true;
                if (!logged_ayuv_path) {
                  logged_ayuv_path = true;
                  LOG_INFO("D3D11 Flip: direct zero-copy AYUV 4:4:4 SRV enabled ({}x{})",
                           native->width, native->height);
                }
              }
            }
            if (!prepared) {
              ID3D11ShaderResourceView* vp_srv = video_processor.Convert(
                  device.Get(), context.Get(), ayuv_tex.Get(), td.Width,
                  td.Height, native->width, native->height, 0, 0, full_range,
                  bt709);
              if (vp_srv) {
                srv_y = vp_srv;
                srv_uv = nullptr;
                pixel_fmt = InputPixelFormat::BgraRgb;
                tex_w = native->width;
                tex_h = native->height;
                prepared = true;
              }
            }
          }
        }
      } else if (native->type == MiniRtcNativeVideoFrameD3D11Nv12) {
        ComPtr<ID3D11Texture2D> shared_nv12;
        if (native->payload.d3d11_nv12.shared_handle) {
          device->OpenSharedResource(
              native->payload.d3d11_nv12.shared_handle,
              IID_PPV_ARGS(shared_nv12.GetAddressOf()));
        } else if (native->payload.d3d11_nv12.texture) {
          auto* raw = static_cast<ID3D11Texture2D*>(
              native->payload.d3d11_nv12.texture);
          ComPtr<ID3D11Device> raw_dev;
          raw->GetDevice(raw_dev.GetAddressOf());
          if (raw_dev.Get() == device.Get()) shared_nv12 = raw;
        }
        if (shared_nv12) {
          ComPtr<IDXGIKeyedMutex> km;
          bool locked = true;
          if (SUCCEEDED(shared_nv12.As(&km))) {
            locked = (km->AcquireSync(0, 16) == S_OK);
            if (locked) acquired_mutex = km;
          }
          if (locked) {
            D3D11_TEXTURE2D_DESC td{};
            shared_nv12->GetDesc(&td);
            if ((td.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
                !nv12_direct_srv_failed) {
              D3D11_SHADER_RESOURCE_VIEW_DESC yd{};
              yd.Format = DXGI_FORMAT_R8_UNORM;
              yd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
              yd.Texture2D.MipLevels = 1;
              D3D11_SHADER_RESOURCE_VIEW_DESC uvd{};
              uvd.Format = DXGI_FORMAT_R8G8_UNORM;
              uvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
              uvd.Texture2D.MipLevels = 1;
              if (SUCCEEDED(device->CreateShaderResourceView(
                      shared_nv12.Get(), &yd, owned_y_srv.GetAddressOf())) &&
                  SUCCEEDED(device->CreateShaderResourceView(
                      shared_nv12.Get(), &uvd, owned_uv_srv.GetAddressOf()))) {
                srv_y = owned_y_srv.Get();
                srv_uv = owned_uv_srv.Get();
                pixel_fmt = InputPixelFormat::Nv12BiPlanar;
                tex_w = td.Width;
                tex_h = td.Height;
                prepared = true;
              }
            }
            if (!prepared) {
              ID3D11ShaderResourceView* vp_srv = video_processor.Convert(
                  device.Get(), context.Get(), shared_nv12.Get(), td.Width,
                  td.Height, native->width, native->height, 0, 0, full_range,
                  bt709);
              if (vp_srv) {
                srv_y = vp_srv;
                srv_uv = nullptr;
                pixel_fmt = InputPixelFormat::BgraRgb;
                tex_w = native->width;
                tex_h = native->height;
                prepared = true;
              }
            }
          }
        }
      } else if (native->type == MiniRtcNativeVideoFrameCudaNv12 ||
                 native->type == MiniRtcNativeVideoFrameCudaP010) {
#if defined(USE_CUDA) && USE_CUDA
        if (cuda_uploader.Upload(device.Get(), *native, &srv_y, &srv_uv)) {
          pixel_fmt = (native->type == MiniRtcNativeVideoFrameCudaP010)
                          ? InputPixelFormat::P010BiPlanar
                          : InputPixelFormat::Nv12BiPlanar;
          tex_w = native->width;
          tex_h = native->height;
          prepared = true;
        }
#endif
      } else if (native->type == MiniRtcNativeVideoFrameCpuNv12) {
        if (UploadCpuNv12OnRenderThread(
                native->payload.cpu_nv12.y_plane,
                native->payload.cpu_nv12.y_stride,
                native->payload.cpu_nv12.uv_plane,
                native->payload.cpu_nv12.uv_stride, native->width,
                native->height, &srv_y, &srv_uv)) {
          pixel_fmt = InputPixelFormat::Nv12BiPlanar;
          tex_w = native->width;
          tex_h = native->height;
          prepared = true;
        }
      }

      // Universal fallback if any native GPU path was unavailable.
      if (!prepared && native->copy_to_nv12) {
        const size_t y_size =
            static_cast<size_t>(native->width) * static_cast<size_t>(native->height);
        const size_t total = y_size + y_size / 2u;
        readback_scratch.resize(total);
        if (native->copy_to_nv12(native->owner, readback_scratch.data(),
                                 readback_scratch.size()) == 0) {
          // copy_to_nv12 always normalizes/tone-maps to 8-bit SDR BT.601 limited.
          color_space = {};
          if (UploadCpuNv12OnRenderThread(
                  readback_scratch.data(), native->width,
                  readback_scratch.data() + y_size, native->width,
                  native->width, native->height, &srv_y, &srv_uv)) {
            pixel_fmt = InputPixelFormat::Nv12BiPlanar;
            tex_w = native->width;
            tex_h = native->height;
            prepared = true;
          }
        }
      }
    } else if (!frame.cpu_nv12.empty()) {
      const size_t y_size =
          static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height);
      if (frame.cpu_nv12.size() >= y_size + y_size / 2u) {
        if (UploadCpuNv12OnRenderThread(
                frame.cpu_nv12.data(), static_cast<uint32_t>(frame.width),
                frame.cpu_nv12.data() + y_size, static_cast<uint32_t>(frame.width),
                static_cast<uint32_t>(frame.width),
                static_cast<uint32_t>(frame.height), &srv_y, &srv_uv)) {
          pixel_fmt = InputPixelFormat::Nv12BiPlanar;
          tex_w = static_cast<uint32_t>(frame.width);
          tex_h = static_cast<uint32_t>(frame.height);
          prepared = true;
        }
      }
    }

    if (!prepared || !srv_y) {
      return;
    }

    const uint32_t cb_full_range = color_space.full_range ? 1u : 0u;
    const uint32_t cb_bt709 = color_space.bt709 ? 1u : 0u;
    const uint32_t cb_color_matrix =
        color_space.bt2020 ? 2u : (color_space.bt709 ? 1u : 0u);
    const uint32_t cb_color_transfer =
        color_space.pq_st2084 ? 1u : (color_space.hlg ? 2u : 0u);
    const uint32_t cb_is_10bit =
        (pixel_fmt == InputPixelFormat::P010BiPlanar ||
         color_space.bit_depth_10)
            ? 1u
            : 0u;
    const uint32_t cb_output_hdr10_pq =
        (swap_chain_color_mode == SwapChainColorMode::Hdr10Rgb10A2) ? 1u : 0u;
    float content_peak = 1000.0f;
    if (color_space.max_cll_nits > 0.0f) {
      content_peak = color_space.max_cll_nits;
    } else if (color_space.max_mastering_luminance_nits > 0.0f) {
      content_peak = color_space.max_mastering_luminance_nits;
    }
    const float cb_content_peak = std::clamp(content_peak, 203.0f, 10000.0f);
    const bool high_precision_scale = (cb_is_10bit != 0u || cb_color_transfer != 0u);

    const PresentationGeometry geom = d3d11_flip::ComputePresentationGeometry(
        frame.width, frame.height, dst_w, dst_h, scale_mode, sharpness_mode);
    const UvCropRect crop = d3d11_flip::ComputeUvCropRect(
        tex_w, tex_h, crop_x, crop_y, static_cast<uint32_t>(frame.width),
        static_cast<uint32_t>(frame.height));

    const D3D11_VIEWPORT final_vp{
        static_cast<float>(geom.viewport_x),
        static_cast<float>(geom.viewport_y),
        static_cast<float>(geom.viewport_width),
        static_cast<float>(geom.viewport_height),
        0.0f,
        1.0f};

    bool drawn = false;
    {
      // Serialize the entire multi-pass pipeline sequence against concurrent
      // WGL interop threads sharing the same hardware decoder ID3D11Device.
      ScopedD3D11DeviceContextLock<ID3D11Device, ID3D11Multithread> ctx_lock(
          device.Get());

      if (!geom.full_cover) {
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context->ClearRenderTargetView(back_buffer_rtv.Get(), black);
      }

      if (geom.filter_mode == FilterMode::Lanczos2Downscale) {
        int cur_w = frame.width;
        int cur_h = frame.height;
        ID3D11ShaderResourceView* cur_y = srv_y;
        ID3D11ShaderResourceView* cur_uv = srv_uv;
        InputPixelFormat cur_fmt = pixel_fmt;
        UvCropRect cur_crop = crop;
        uint32_t cur_tex_w = tex_w;
        uint32_t cur_tex_h = tex_h;
        const uint32_t packed_yuv_flag =
            (pixel_fmt != InputPixelFormat::BgraRgb) ? 1u : 0u;
        bool lanczos_ok = true;

        while (lanczos_ok &&
               (cur_w != geom.viewport_width || cur_h != geom.viewport_height)) {
          const int next_w = (std::max)(geom.viewport_width, (cur_w + 3) / 4);
          const int next_h = (std::max)(geom.viewport_height, (cur_h + 3) / 4);
          const bool is_final_step =
              (next_w == geom.viewport_width && next_h == geom.viewport_height);

          if (!EnsureScaleTargetOnRenderThread(0, static_cast<UINT>(next_w),
                                               static_cast<UINT>(cur_h),
                                               high_precision_scale)) {
            lanczos_ok = false;
            break;
          }
          // Horizontal Lanczos-2 pass preserving source color space.
          VideoConstants cb_h{};
          cb_h.uv_crop[0] = cur_crop.origin_u;
          cb_h.uv_crop[1] = cur_crop.origin_v;
          cb_h.uv_crop[2] = cur_crop.scale_u;
          cb_h.uv_crop[3] = cur_crop.scale_v;
          cb_h.texture_size[0] = static_cast<float>(cur_tex_w);
          cb_h.texture_size[1] = static_cast<float>(cur_tex_h);
          cb_h.source_size[0] = static_cast<float>(cur_w);
          cb_h.source_size[1] = static_cast<float>(cur_h);
          cb_h.target_size[0] = static_cast<float>(next_w);
          cb_h.target_size[1] = static_cast<float>(cur_h);
          cb_h.filter_direction[0] = 1.0f;
          cb_h.filter_direction[1] = 0.0f;
          cb_h.pixel_format = static_cast<uint32_t>(cur_fmt);
          cb_h.filter_mode = static_cast<uint32_t>(FilterMode::Lanczos2Downscale);
          cb_h.full_range = cb_full_range;
          cb_h.bt709 = cb_bt709;
          cb_h.output_yuv_passthrough = 1u;
          cb_h.input_is_packed_yuv =
              (cur_fmt == InputPixelFormat::BgraRgb && packed_yuv_flag) ? 1u : 0u;
          cb_h.color_matrix = cb_color_matrix;
          cb_h.color_transfer = cb_color_transfer;
          cb_h.is_10bit = cb_is_10bit;
          cb_h.output_hdr10_pq = cb_output_hdr10_pq;
          cb_h.content_peak_nits = cb_content_peak;
          const D3D11_VIEWPORT vp_h{
              0.0f, 0.0f, static_cast<float>(next_w), static_cast<float>(cur_h),
              0.0f, 1.0f};
          if (!DrawPassOnRenderThread(scale_targets[0].rtv.Get(), vp_h, cur_y,
                                      cur_uv, cb_h)) {
            lanczos_ok = false;
            break;
          }

          // Vertical Lanczos-2 pass (renders straight to backbuffer on final step).
          ID3D11RenderTargetView* v_rtv = back_buffer_rtv.Get();
          D3D11_VIEWPORT vp_v = final_vp;
          if (!is_final_step) {
            if (!EnsureScaleTargetOnRenderThread(1, static_cast<UINT>(next_w),
                                                 static_cast<UINT>(next_h),
                                                 high_precision_scale)) {
              lanczos_ok = false;
              break;
            }
            v_rtv = scale_targets[1].rtv.Get();
            vp_v = {0.0f, 0.0f, static_cast<float>(next_w),
                    static_cast<float>(next_h), 0.0f, 1.0f};
          }

          VideoConstants cb_v{};
          cb_v.uv_crop[0] = 0.0f;
          cb_v.uv_crop[1] = 0.0f;
          cb_v.uv_crop[2] = 1.0f;
          cb_v.uv_crop[3] = 1.0f;
          cb_v.texture_size[0] = static_cast<float>(next_w);
          cb_v.texture_size[1] = static_cast<float>(cur_h);
          cb_v.source_size[0] = static_cast<float>(next_w);
          cb_v.source_size[1] = static_cast<float>(cur_h);
          cb_v.target_size[0] = static_cast<float>(next_w);
          cb_v.target_size[1] = static_cast<float>(next_h);
          cb_v.filter_direction[0] = 0.0f;
          cb_v.filter_direction[1] = 1.0f;
          cb_v.pixel_format = static_cast<uint32_t>(InputPixelFormat::BgraRgb);
          cb_v.filter_mode = static_cast<uint32_t>(FilterMode::Lanczos2Downscale);
          cb_v.full_range = cb_full_range;
          cb_v.bt709 = cb_bt709;
          cb_v.output_yuv_passthrough = is_final_step ? 0u : 1u;
          cb_v.input_is_packed_yuv = packed_yuv_flag;
          cb_v.color_matrix = cb_color_matrix;
          cb_v.color_transfer = cb_color_transfer;
          cb_v.is_10bit = cb_is_10bit;
          cb_v.output_hdr10_pq = cb_output_hdr10_pq;
          cb_v.content_peak_nits = cb_content_peak;
          if (!DrawPassOnRenderThread(v_rtv, vp_v, scale_targets[0].srv.Get(),
                                      nullptr, cb_v)) {
            lanczos_ok = false;
            break;
          }

          cur_w = next_w;
          cur_h = next_h;
          cur_y = scale_targets[1].srv.Get();
          cur_uv = nullptr;
          cur_fmt = InputPixelFormat::BgraRgb;
          cur_crop = {0.0f, 0.0f, 1.0f, 1.0f};
          cur_tex_w = static_cast<uint32_t>(next_w);
          cur_tex_h = static_cast<uint32_t>(next_h);
        }
        drawn = lanczos_ok;
      }

      if (!drawn) {
        VideoConstants cb{};
        cb.uv_crop[0] = crop.origin_u;
        cb.uv_crop[1] = crop.origin_v;
        cb.uv_crop[2] = crop.scale_u;
        cb.uv_crop[3] = crop.scale_v;
        cb.texture_size[0] = static_cast<float>(tex_w);
        cb.texture_size[1] = static_cast<float>(tex_h);
        cb.source_size[0] = static_cast<float>(frame.width);
        cb.source_size[1] = static_cast<float>(frame.height);
        cb.target_size[0] = static_cast<float>(geom.viewport_width);
        cb.target_size[1] = static_cast<float>(geom.viewport_height);
        cb.filter_direction[0] = 0.0f;
        cb.filter_direction[1] = 0.0f;
        cb.pixel_format = static_cast<uint32_t>(pixel_fmt);
        cb.filter_mode = static_cast<uint32_t>(
            geom.filter_mode == FilterMode::Lanczos2Downscale
                ? FilterMode::Linear
                : geom.filter_mode);
        cb.full_range = cb_full_range;
        cb.bt709 = cb_bt709;
        cb.upscale_sharpness = geom.upscale_sharpness;
        cb.output_yuv_passthrough = 0u;
        cb.input_is_packed_yuv = 0u;
        cb.color_matrix = cb_color_matrix;
        cb.color_transfer = cb_color_transfer;
        cb.is_10bit = cb_is_10bit;
        cb.output_hdr10_pq = cb_output_hdr10_pq;
        cb.content_peak_nits = cb_content_peak;
        drawn = DrawPassOnRenderThread(back_buffer_rtv.Get(), final_vp, srv_y,
                                       srv_uv, cb);
      }

      ID3D11RenderTargetView* null_rtv = nullptr;
      context->OMSetRenderTargets(1, &null_rtv, nullptr);
    }

    if (!drawn) return;

    const auto present_params = d3d11_flip::ComputePresentParams(
        low_latency, tearing_supported, swapchain_allows_tearing,
        /*warmup_hidden_present=*/!surface_is_visible,
        /*is_composition_swapchain=*/swap_chain_is_composition);
    const bool allow_tearing_flag =
        (present_params.flags & DXGI_PRESENT_ALLOW_TEARING) != 0u;
    const bool use_dirty_rects = d3d11_flip::CanUsePresent1DirtyRects(
        /*is_flip_discard=*/true, presented_once_on_swapchain,
        allow_tearing_flag);
    DXGI_PRESENT_PARAMETERS dxgi_present_params{};
    // FLIP_DISCARD requires DirtyRectsCount == 0 and pDirtyRects == nullptr;
    // keep the Present1 parameters struct wired for future FLIP_SEQUENTIAL use
    // while maintaining strict DXGI spec compliance.
    (void)use_dirty_rects;
    const auto commit_now = VideoLatencyFrame::Clock::now();
    HRESULT hr = S_OK;
    if (!present1_fallback_to_present) {
      hr = swap_chain->Present1(present_params.sync_interval,
                                present_params.flags, &dxgi_present_params);
      if (hr == DXGI_ERROR_INVALID_CALL || hr == E_NOTIMPL) {
        LOG_WARN(
            "D3D11 Flip Present1 returned 0x{:08x}; falling back to "
            "IDXGISwapChain::Present",
            static_cast<uint32_t>(hr));
        present1_fallback_to_present = true;
        {
          std::lock_guard lock(mutex);
          mpo_diagnostics.present1_active = false;
        }
        hr = swap_chain->Present(present_params.sync_interval,
                                 present_params.flags);
      }
    } else {
      hr = swap_chain->Present(present_params.sync_interval,
                               present_params.flags);
    }

    if (IsDeviceLostHresult(hr)) {
      const HRESULT reason =
          device ? device->GetDeviceRemovedReason() : hr;
      LOG_WARN("D3D11 Flip Present device lost (hr=0x{:08x}, reason=0x{:08x}); "
               "falling back to WGL",
               static_cast<uint32_t>(hr), static_cast<uint32_t>(reason));
      HandleRenderFailureOnRenderThread(/*device_lost=*/true,
                                        /*disable_permanently=*/false);
      return;
    }
    if (FAILED(hr) && hr != DXGI_STATUS_OCCLUDED) {
      if (swap_chain_is_composition) {
        LOG_WARN(
            "D3D11 DirectComposition Present failed (hr=0x{:08x}); degrading "
            "windowed D3D11 to cropped WS_CHILD Flip Model",
            static_cast<uint32_t>(hr));
        HandleDirectCompositionFailureOnRenderThread();
        return;
      }
      LOG_WARN("D3D11 Flip Present failed (hr=0x{:08x}); falling back to WGL",
               static_cast<uint32_t>(hr));
      HandleRenderFailureOnRenderThread(/*device_lost=*/false,
                                        /*disable_permanently=*/true);
      return;
    }

    presented_once_on_swapchain = true;
    const bool hdr_now =
        (swap_chain_color_mode == SwapChainColorMode::Hdr10Rgb10A2) &&
        incoming_is_hdr;
    const bool prev_receiving_hdr =
        receiving_hdr_atomic.exchange(incoming_is_hdr,
                                      std::memory_order_acq_rel);
    const bool prev_hdr_active =
        hdr_output_active_atomic.exchange(hdr_now, std::memory_order_acq_rel);
    const bool hdr_state_changed =
        (prev_receiving_hdr != incoming_is_hdr) || (prev_hdr_active != hdr_now);
    const auto present_now = VideoLatencyFrame::Clock::now();
    frame.timing.MarkStage(VideoFrameStage::committed, commit_now,
                           waitable_wait_ms);
    frame.timing.MarkSubmitted(present_now);

    std::function<void()> notify_cb;
    {
      std::lock_guard lock(mutex);
      const bool was_warming = state_machine.IsWarmingUp();
      state_machine.OnFirstFramePresented(mode, backend);
      const VideoRenderer::RenderOutcome outcome{
          VideoRenderer::RenderResult::rendered, frame.width, frame.height,
          frame.sequence};
      const bool outcome_changed =
          latest_outcome.result != outcome.result ||
          latest_outcome.width != outcome.width ||
          latest_outcome.height != outcome.height ||
          latest_outcome_stream != frame.remote_id;
      latest_outcome = outcome;
      latest_outcome_stream = frame.remote_id;
      if (!frame.is_seeded && frame.sequence != 0 &&
          last_counted_sequence != frame.sequence) {
        last_counted_sequence = frame.sequence;
        ++presented_since_sync;
      }
      UpdateAtomicsLocked();
      const bool need_dcomp_rebind =
          swap_chain_is_composition && !dcomp_visible &&
          state_machine.IsWindowedFlipActive();
      if (was_warming || outcome_changed || need_dcomp_rebind ||
          hdr_state_changed) {
        notify_cb = dirty_callback;
      }
    }
    if (notify_cb) NotifyUi(notify_cb);
  }

  void HandleDirectCompositionFailureOnRenderThread() {
    ReleaseSwapChainOnRenderThread();
    dcomp_surface.Reset();
    std::function<void()> notify_cb;
    {
      std::lock_guard lock(mutex);
      state_machine.OnDirectCompositionFailed();
      if (latest_frame.valid) {
        cached_redraw_requested = true;
      }
      UpdateAtomicsLocked();
      notify_cb = dirty_callback;
    }
    if (notify_cb) NotifyUi(notify_cb);
  }

  void HandleRenderFailureOnRenderThread(bool device_lost,
                                         bool disable_permanently) {
    ReleaseDeviceResourcesOnRenderThread();
    std::function<void()> notify_cb;
    {
      std::lock_guard lock(mutex);
      if (disable_permanently) {
        state_machine.MarkPermanentlyDisabled();
      } else if (device_lost) {
        state_machine.OnDeviceLost();
      }
      UpdateAtomicsLocked();
      notify_cb = dirty_callback;
    }
    if (notify_cb) NotifyUi(notify_cb);
  }

  void RenderThreadMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;) {
      bool should_stop = false;
      bool release_now = false;
      bool accept_frames = false;
      bool has_work = false;
      bool surface_is_visible = false;
      {
        std::lock_guard lock(mutex);
        should_stop = stop_requested;
        release_now = std::exchange(release_resources_requested, false);
        const PresentationMode desired_mode = state_machine.DesiredMode();
        const WindowedSurfaceBackend desired_backend =
            state_machine.WindowedBackend();
        const bool use_composition =
            (desired_mode == PresentationMode::WindowedFlip &&
             desired_backend == WindowedSurfaceBackend::DirectComposition);
        const bool has_surface =
            use_composition ? (host_hwnd != nullptr) : (child_hwnd != nullptr);
        accept_frames = desired_mode != PresentationMode::Disabled &&
                        has_surface && target_rect.IsValid();
        surface_is_visible =
            (visible_mode == desired_mode) &&
            (use_composition ? dcomp_visible : child_visible);
        has_work = accept_frames &&
                   (pending_frame.valid ||
                    (cached_redraw_requested && latest_frame.valid));
      }
      if (should_stop) {
        ReleaseDeviceResourcesOnRenderThread();
        return;
      }
      if (release_now) {
        ReleaseDeviceResourcesOnRenderThread();
      }
      if (!has_work) {
        WaitForSingleObject(wake_event, INFINITE);
        continue;
      }

      // Wait for swapchain latency slot BEFORE popping the newest mailbox
      // frame so any frames arriving during VBlank supersede older ones.
      double wait_ms = 0.0;
      if (frame_latency_waitable && presented_once_on_swapchain &&
          surface_is_visible) {
        const auto t0 = VideoLatencyFrame::Clock::now();
        WaitForSingleObjectEx(frame_latency_waitable, 16, TRUE);
        wait_ms = std::chrono::duration<double, std::milli>(
                      VideoLatencyFrame::Clock::now() - t0)
                      .count();
      }

      QueuedFrame work_frame;
      PresentationMode mode = PresentationMode::Disabled;
      WindowedSurfaceBackend backend = WindowedSurfaceBackend::None;
      HWND host = nullptr;
      HWND child = nullptr;
      int dst_w = 0;
      int dst_h = 0;
      bool low_latency = false;
      RenderScaleMode scale_mode = RenderScaleMode::Fit;
      RenderSharpnessMode sharpness_mode = RenderSharpnessMode::Standard;
      bool visible_now = false;
      {
        std::lock_guard lock(mutex);
        if (stop_requested) {
          ReleaseDeviceResourcesOnRenderThread();
          return;
        }
        mode = state_machine.DesiredMode();
        backend = state_machine.WindowedBackend();
        const bool use_composition =
            (mode == PresentationMode::WindowedFlip &&
             backend == WindowedSurfaceBackend::DirectComposition);
        if (mode == PresentationMode::Disabled ||
            (use_composition ? (host_hwnd == nullptr)
                             : (child_hwnd == nullptr)) ||
            !target_rect.IsValid()) {
          continue;
        }
        host = host_hwnd;
        child = child_hwnd;
        dst_w = target_rect.width;
        dst_h = target_rect.height;
        low_latency = low_latency_mode;
        scale_mode = render_scale_mode;
        sharpness_mode = render_sharpness_mode;
        visible_now = (visible_mode == mode) &&
                      (use_composition ? dcomp_visible : child_visible);

        if (pending_frame.valid &&
            pending_frame.remote_id == selected_stream) {
          work_frame = std::move(pending_frame);
          pending_frame.Reset();
          cached_redraw_requested = false;
        } else if (cached_redraw_requested && latest_frame.valid &&
                   latest_frame.remote_id == selected_stream) {
          work_frame = latest_frame;
          cached_redraw_requested = false;
        }
      }

      if (work_frame.valid) {
        RenderSingleFrameOnRenderThread(work_frame, mode, backend, host, child,
                                        dst_w, dst_h, low_latency, scale_mode,
                                        sharpness_mode, visible_now, wait_ms);
      }
    }
  }
};

D3D11FlipVideoRenderer::D3D11FlipVideoRenderer()
    : impl_(std::make_unique<Impl>()) {}

D3D11FlipVideoRenderer::~D3D11FlipVideoRenderer() = default;

bool D3D11FlipVideoRenderer::IsFlipModelSupported() {
  static const bool supported = QueryWindows10FlipSupport();
  return supported;
}

bool D3D11FlipVideoRenderer::IsWindowedFlipSupported() {
  static const bool supported = QueryWindowsWindowedFlipSupport();
  return supported;
}

bool D3D11FlipVideoRenderer::QueryLocalDisplayHdrCapable(void* hwnd_or_null) {
  return QueryMonitorHdrCached(static_cast<HWND>(hwnd_or_null));
}

bool D3D11FlipVideoRenderer::Attach(void* parent_hwnd,
                                    std::function<void()> dirty_callback) {
  HWND hwnd = static_cast<HWND>(parent_hwnd);
  if (!hwnd || !IsWindow(hwnd) || !impl_->supported_atomic.load(std::memory_order_acquire)) {
    return false;
  }
  std::lock_guard lock(impl_->mutex);
  if (impl_->host_hwnd == hwnd && impl_->state_machine.IsAttached()) {
    impl_->dirty_callback = std::move(dirty_callback);
    return false;
  }
  impl_->host_hwnd = hwnd;
  impl_->dirty_callback = std::move(dirty_callback);
  impl_->state_machine.SetAttached(true);
  impl_->UpdateAtomicsLocked();
  return true;
}

void D3D11FlipVideoRenderer::Detach() { impl_->DetachOnUiThread(); }

bool D3D11FlipVideoRenderer::IsAttached() const {
  return impl_->attached_atomic.load(std::memory_order_acquire);
}

void D3D11FlipVideoRenderer::SetHostWglAlphaBits(int alpha_bits) {
  std::lock_guard lock(impl_->mutex);
  impl_->wgl_alpha_bits = (std::max)(0, alpha_bits);
}

bool D3D11FlipVideoRenderer::SetSelectedStream(std::string remote_id) {
  std::lock_guard lock(impl_->mutex);
  if (impl_->selected_stream == remote_id) return false;
  impl_->selected_stream = std::move(remote_id);
  impl_->pending_frame.Reset();
  impl_->latest_frame.Reset();
  impl_->latest_outcome = {};
  impl_->latest_outcome_stream.clear();
  impl_->last_counted_sequence = 0;
  impl_->cached_redraw_requested = true;
  return true;
}

void D3D11FlipVideoRenderer::DiscardStream(std::string_view remote_id) {
  std::lock_guard lock(impl_->mutex);
  if (impl_->pending_frame.remote_id == remote_id) impl_->pending_frame.Reset();
  if (impl_->latest_frame.remote_id == remote_id) impl_->latest_frame.Reset();
  if (impl_->selected_stream == remote_id) {
    impl_->selected_stream.clear();
    impl_->latest_outcome = {};
    impl_->latest_outcome_stream.clear();
  }
}

void D3D11FlipVideoRenderer::SetLowLatencyMode(bool enabled) {
  std::lock_guard lock(impl_->mutex);
  impl_->low_latency_mode = enabled;
}

void D3D11FlipVideoRenderer::SetRenderSharpnessMode(RenderSharpnessMode mode) {
  bool wake = false;
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->render_sharpness_mode == mode) return;
    impl_->render_sharpness_mode = mode;
    if (impl_->latest_frame.valid) {
      impl_->cached_redraw_requested = true;
      wake = true;
    }
  }
  if (wake) impl_->WakeRenderThread();
}

void D3D11FlipVideoRenderer::SetRenderScaleMode(RenderScaleMode mode) {
  bool wake = false;
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->render_scale_mode == mode) return;
    impl_->render_scale_mode = mode;
    if (impl_->latest_frame.valid) {
      impl_->cached_redraw_requested = true;
      wake = true;
    }
  }
  if (wake) impl_->WakeRenderThread();
}

void D3D11FlipVideoRenderer::SetDirectScanoutAllowed(bool allowed) {
  bool need_hide = false;
  bool need_wake = false;
  {
    std::lock_guard lock(impl_->mutex);
    const bool prev_allowed = impl_->state_machine.IsAllowed();
    impl_->state_machine.SetAllowed(allowed);
    const PresentationMode desired = impl_->state_machine.DesiredMode();
    if (!allowed) {
      need_hide = impl_->visible_mode == PresentationMode::FullscreenDirectScanout ||
                  impl_->fullscreen_bypass_active ||
                  (desired == PresentationMode::Disabled &&
                   (impl_->child_visible || impl_->dcomp_visible));
      if (desired == PresentationMode::Disabled) {
        impl_->pending_frame.Reset();
        impl_->latest_frame.Reset();
      } else if (impl_->latest_frame.valid) {
        impl_->cached_redraw_requested = true;
        need_wake = true;
      }
    } else if (!prev_allowed) {
      if (impl_->visible_mode == PresentationMode::WindowedFlip &&
          (impl_->child_visible || impl_->dcomp_visible)) {
        need_hide = true;
      }
      if (impl_->latest_frame.valid) {
        impl_->cached_redraw_requested = true;
        need_wake = true;
      }
    }
    impl_->UpdateAtomicsLocked();
  }
  if (need_hide) {
    impl_->HideActiveSurfaceAndRestoreFullscreenOnUiThread();
  }
  if (allowed) {
    impl_->SyncOnUiThread(/*window_visible=*/true, {},
                          /*window_moving_or_resizing=*/false);
  }
  if (need_wake) {
    impl_->WakeRenderThread();
  }
}

void D3D11FlipVideoRenderer::SetWindowedFlipAllowed(
    bool allowed, const WindowedSurfaceRect& video_rect) {
  bool need_hide = false;
  bool need_wake = false;
  {
    std::lock_guard lock(impl_->mutex);
    const bool prev_allowed = impl_->state_machine.IsWindowedAllowed();
    const bool rect_changed = (impl_->requested_windowed_rect != video_rect);
    impl_->requested_windowed_rect = video_rect;
    impl_->state_machine.SetWindowedAllowed(allowed);
    if (allowed && video_rect.IsValid()) {
      impl_->state_machine.SetWindowedRectValid(true);
    } else if (!allowed) {
      impl_->state_machine.SetWindowedRectValid(false);
    }
    const PresentationMode desired = impl_->state_machine.DesiredMode();
    if (!allowed) {
      need_hide = (impl_->visible_mode == PresentationMode::WindowedFlip) &&
                  (impl_->child_visible || impl_->dcomp_visible);
      if (desired == PresentationMode::Disabled) {
        impl_->pending_frame.Reset();
        impl_->latest_frame.Reset();
      }
    } else if ((!prev_allowed || rect_changed) && impl_->latest_frame.valid) {
      impl_->cached_redraw_requested = true;
      need_wake = true;
    }
    impl_->UpdateAtomicsLocked();
  }
  if (need_hide) {
    impl_->HideActiveSurfaceAndRestoreFullscreenOnUiThread();
  }
  if (need_wake) {
    impl_->WakeRenderThread();
  }
}

void D3D11FlipVideoRenderer::SetWindowedControlHandleRequired(bool required) {
  bool need_hide = false;
  {
    std::lock_guard lock(impl_->mutex);
    impl_->state_machine.SetWindowedControlHandleRequired(required);
    if (required &&
        (impl_->control_handle_create_failed ||
         !impl_->control_handle_state.IsValid())) {
      impl_->state_machine.SetWindowedControlHandleReady(false);
      need_hide = (impl_->visible_mode == PresentationMode::WindowedFlip) &&
                  (impl_->child_visible || impl_->dcomp_visible);
    } else if (!required) {
      impl_->state_machine.SetWindowedControlHandleReady(true);
    }
    impl_->UpdateAtomicsLocked();
  }
  if (need_hide) {
    impl_->HideActiveSurfaceAndRestoreFullscreenOnUiThread();
  }
}

void D3D11FlipVideoRenderer::SetWindowedControlHandle(
    const WindowedControlHandleState& handle) {
  bool need_hide = false;
  HWND host_copy = nullptr;
  WindowedSurfaceRect rect_copy{};
  bool sync_handle_now = false;
  bool show_handle_now = false;
  bool is_windowed_now = false;
  std::function<void()> notify_cb;
  {
    std::lock_guard lock(impl_->mutex);
    impl_->control_handle_state = handle;
    const bool rect_valid = impl_->target_rect.IsValid();
    const bool available =
        !impl_->control_handle_create_failed && handle.IsValid() &&
        (!rect_valid ||
         d3d11_flip::ComputeControlHandleOverlayRect(
             0, 0, impl_->target_rect, handle)
             .IsValid());
    impl_->state_machine.SetControlHandleAvailable(available);
    if (impl_->state_machine.IsWindowedControlHandleRequired() &&
        !impl_->host_transparent_dcomp_ready) {
      const bool ready = !impl_->control_handle_create_failed && handle.IsValid();
      impl_->state_machine.SetWindowedControlHandleReady(ready);
      if (!ready && impl_->visible_mode == PresentationMode::WindowedFlip &&
          (impl_->child_visible || impl_->dcomp_visible)) {
        need_hide = true;
        notify_cb = impl_->dirty_callback;
      }
    }
    host_copy = impl_->host_hwnd;
    rect_copy = impl_->target_rect;
    const bool fs_active =
        impl_->fullscreen_active_atomic.load(std::memory_order_acquire);
    const bool win_active =
        impl_->windowed_active_atomic.load(std::memory_order_acquire);
    is_windowed_now = win_active;
    if (!need_hide &&
        (fs_active || (win_active && !impl_->host_transparent_dcomp_ready))) {
      sync_handle_now = true;
      show_handle_now =
          rect_valid && impl_->state_machine.ShouldShowControlHandle();
    }
    impl_->UpdateAtomicsLocked();
  }
  if (need_hide) {
    impl_->HideActiveSurfaceAndRestoreFullscreenOnUiThread();
    if (notify_cb) impl_->NotifyUi(notify_cb);
  } else if (sync_handle_now && host_copy) {
    if (!impl_->control_handle_window.Sync(host_copy, show_handle_now,
                                           rect_copy, handle)) {
      if (is_windowed_now) {
        std::function<void()> fail_cb;
        {
          std::lock_guard lock(impl_->mutex);
          impl_->control_handle_create_failed = true;
          impl_->state_machine.SetWindowedControlHandleReady(false);
          impl_->state_machine.SetControlHandleAvailable(false);
          impl_->UpdateAtomicsLocked();
          fail_cb = impl_->dirty_callback;
        }
        impl_->HideActiveSurfaceAndRestoreFullscreenOnUiThread();
        if (fail_cb) impl_->NotifyUi(fail_cb);
      } else {
        std::lock_guard lock(impl_->mutex);
        impl_->control_handle_create_failed = true;
        impl_->state_machine.SetControlHandleAvailable(false);
        impl_->UpdateAtomicsLocked();
      }
    }
  }
}

void D3D11FlipVideoRenderer::SetWindowMovingOrResizing(bool moving) {
  bool need_hide = false;
  std::function<void()> notify_cb;
  {
    std::lock_guard lock(impl_->mutex);
    impl_->state_machine.SetWindowMovingOrResizing(moving);
    if (moving && impl_->visible_mode == PresentationMode::WindowedFlip &&
        (impl_->child_visible || impl_->dcomp_visible)) {
      need_hide = true;
      notify_cb = impl_->dirty_callback;
    }
    impl_->UpdateAtomicsLocked();
  }
  if (need_hide) {
    impl_->HideActiveSurfaceAndRestoreFullscreenOnUiThread();
    if (notify_cb) impl_->NotifyUi(notify_cb);
  }
}

bool D3D11FlipVideoRenderer::IsDirectScanoutActive() const {
  return impl_->fullscreen_active_atomic.load(std::memory_order_acquire);
}

bool D3D11FlipVideoRenderer::IsWindowedFlipActive() const {
  return impl_->windowed_active_atomic.load(std::memory_order_acquire);
}

bool D3D11FlipVideoRenderer::IsD3D11PresentationActive() const {
  return impl_->active_atomic.load(std::memory_order_acquire);
}

PresentationMode D3D11FlipVideoRenderer::ActivePresentationMode() const {
  return static_cast<PresentationMode>(
      impl_->active_mode_atomic.load(std::memory_order_acquire));
}

WindowedSurfaceBackend D3D11FlipVideoRenderer::ActiveWindowedBackend() const {
  return static_cast<WindowedSurfaceBackend>(
      impl_->active_windowed_backend_atomic.load(std::memory_order_acquire));
}

bool D3D11FlipVideoRenderer::ShouldAcceptFrames() const {
  return impl_->should_accept_atomic.load(std::memory_order_acquire);
}

bool D3D11FlipVideoRenderer::IsLocalDisplayHdrCapable() const {
  if (impl_->attached_atomic.load(std::memory_order_acquire)) {
    return impl_->local_display_hdr_capable_atomic.load(
        std::memory_order_acquire);
  }
  return QueryMonitorHdrCached(nullptr);
}

bool D3D11FlipVideoRenderer::IsHdrOutputActive() const {
  return impl_->active_atomic.load(std::memory_order_acquire) &&
         impl_->hdr_output_active_atomic.load(std::memory_order_acquire);
}

bool D3D11FlipVideoRenderer::IsReceivingHdrContent() const {
  return impl_->receiving_hdr_atomic.load(std::memory_order_acquire);
}

d3d11_flip::MpoOverlayDiagnostics D3D11FlipVideoRenderer::QueryMpoDiagnostics() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->mpo_diagnostics;
}

void D3D11FlipVideoRenderer::UpdateDirectScanoutStatsOverlay(
    const VideoRenderer::DirectScanoutStatsOverlay& overlay) {
  HWND host_copy = nullptr;
  bool show_stats = false;
  {
    std::lock_guard lock(impl_->mutex);
    const bool has_content =
        !overlay.header_text.empty() || !overlay.rows.empty();
    impl_->stats_overlay = overlay;
    impl_->state_machine.SetStatsOverlayState(overlay.visible, has_content);
    host_copy = impl_->host_hwnd;
    show_stats =
        impl_->fullscreen_active_atomic.load(std::memory_order_acquire) &&
        impl_->state_machine.ShouldShowStatsOverlay();
  }
  impl_->stats_window.Sync(host_copy, show_stats, overlay);
}

bool D3D11FlipVideoRenderer::SyncOnUiThread(bool window_visible) {
  return impl_->SyncOnUiThread(window_visible, {},
                               /*window_moving_or_resizing=*/false);
}

bool D3D11FlipVideoRenderer::SyncOnUiThread(
    bool window_visible, const WindowedSurfaceRect& fallback_video_rect,
    bool window_moving_or_resizing) {
  return impl_->SyncOnUiThread(window_visible, fallback_video_rect,
                               window_moving_or_resizing);
}

bool D3D11FlipVideoRenderer::HasPendingUiUpdate() const {
  return impl_->ui_update_pending.load(std::memory_order_acquire);
}

VideoRenderer::RenderOutcome D3D11FlipVideoRenderer::PollOutcome(
    int* presented_frames) {
  impl_->ui_update_pending.store(false, std::memory_order_release);
  std::lock_guard lock(impl_->mutex);
  if (presented_frames) {
    *presented_frames = std::exchange(impl_->presented_since_sync, 0);
  }
  return impl_->latest_outcome;
}

VideoRenderer::SubmitResult D3D11FlipVideoRenderer::SubmitNv12(
    std::string_view remote_id, const uint8_t* data, size_t size, int width,
    int height, bool live, VideoRenderer::VideoColorSpace color,
    VideoLatencyFrame timing) {
  if (!ShouldAcceptFrames()) {
    return VideoRenderer::SubmitResult::failed;
  }
  if (!data || width <= 0 || height <= 0 || (width & 1) != 0 || (height & 1) != 0) {
    return VideoRenderer::SubmitResult::failed;
  }
  const size_t y_size = static_cast<size_t>(width) * static_cast<size_t>(height);
  const size_t required = y_size + y_size / 2u;
  if (size < required) {
    return VideoRenderer::SubmitResult::failed;
  }

  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->state_machine.ShouldAcceptFrames()) {
      return VideoRenderer::SubmitResult::failed;
    }
    if (impl_->selected_stream != remote_id) {
      return VideoRenderer::SubmitResult::not_selected;
    }
    if (!live && impl_->latest_frame.valid &&
        impl_->latest_frame.remote_id == remote_id) {
      return VideoRenderer::SubmitResult::dropped;
    }
    if (impl_->pending_frame.valid) {
      impl_->pending_frame.timing.MarkStage(VideoFrameStage::replaced);
    }
    QueuedFrame q;
    q.cpu_nv12.assign(data, data + required);
    q.color = color;
    q.width = width;
    q.height = height;
    q.remote_id.assign(remote_id);
    q.sequence = impl_->next_sequence++;
    q.timing = timing;
    q.valid = true;
    timing.MarkStage(VideoFrameStage::accepted);
    impl_->latest_frame = q;
    impl_->pending_frame = std::move(q);
  }
  impl_->WakeRenderThread();
  return VideoRenderer::SubmitResult::submitted;
}

VideoRenderer::SubmitResult D3D11FlipVideoRenderer::SubmitNativeFrame(
    std::string_view remote_id, const MiniRtcNativeVideoFrame& frame,
    VideoLatencyFrame timing) {
  if (!ShouldAcceptFrames() || !IsValidD3D11NativeFrame(frame)) {
    return VideoRenderer::SubmitResult::failed;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->state_machine.ShouldAcceptFrames()) {
      return VideoRenderer::SubmitResult::failed;
    }
    if (impl_->selected_stream != remote_id) {
      return VideoRenderer::SubmitResult::not_selected;
    }
    if (impl_->pending_frame.valid) {
      impl_->pending_frame.timing.MarkStage(VideoFrameStage::replaced);
      impl_->pending_frame.native_frame.Reset();
    }
    QueuedFrame q;
    q.native_frame = NativeVideoFrameRef(&frame);
    if (!q.native_frame) {
      return VideoRenderer::SubmitResult::failed;
    }
    q.width = static_cast<int>(frame.width);
    q.height = static_cast<int>(frame.height);
    q.remote_id.assign(remote_id);
    q.sequence = impl_->next_sequence++;
    q.timing = timing;
    q.valid = true;
    timing.MarkStage(VideoFrameStage::accepted);
    impl_->latest_frame = q;
    impl_->pending_frame = std::move(q);
  }
  impl_->WakeRenderThread();
  return VideoRenderer::SubmitResult::submitted;
}

bool D3D11FlipVideoRenderer::SeedFromNv12(
    std::string_view remote_id, const uint8_t* data, size_t size, int width,
    int height, VideoRenderer::VideoColorSpace color, VideoLatencyFrame timing) {
  if (!data || width <= 0 || height <= 0 || (width & 1) != 0 || (height & 1) != 0) {
    return false;
  }
  const size_t required =
      static_cast<size_t>(width) * static_cast<size_t>(height) * 3u / 2u;
  if (size < required) return false;
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->selected_stream != remote_id) return false;
    QueuedFrame q;
    q.cpu_nv12.assign(data, data + required);
    q.color = color;
    q.width = width;
    q.height = height;
    q.remote_id.assign(remote_id);
    q.sequence = impl_->next_sequence++;
    q.timing = timing;
    q.is_seeded = true;
    q.valid = true;
    impl_->latest_frame = q;
    if (!impl_->pending_frame.valid) {
      impl_->pending_frame = std::move(q);
    }
    impl_->cached_redraw_requested = true;
  }
  impl_->WakeRenderThread();
  return true;
}

bool D3D11FlipVideoRenderer::SeedFromNativeFrame(
    std::string_view remote_id, const MiniRtcNativeVideoFrame& frame,
    VideoLatencyFrame timing) {
  if (!IsValidD3D11NativeFrame(frame)) return false;
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->selected_stream != remote_id) return false;
    QueuedFrame q;
    q.native_frame = NativeVideoFrameRef(&frame);
    if (!q.native_frame) return false;
    q.width = static_cast<int>(frame.width);
    q.height = static_cast<int>(frame.height);
    q.remote_id.assign(remote_id);
    q.sequence = impl_->next_sequence++;
    q.timing = timing;
    q.is_seeded = true;
    q.valid = true;
    impl_->latest_frame = q;
    if (!impl_->pending_frame.valid) {
      impl_->pending_frame = std::move(q);
    }
    impl_->cached_redraw_requested = true;
  }
  impl_->WakeRenderThread();
  return true;
}

}  // namespace crossdesk

#endif  // defined(_WIN32)
