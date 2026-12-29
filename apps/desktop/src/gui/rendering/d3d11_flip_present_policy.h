#ifndef CROSSDESK_GUI_RENDERING_D3D11_FLIP_PRESENT_POLICY_H_
#define CROSSDESK_GUI_RENDERING_D3D11_FLIP_PRESENT_POLICY_H_

#include <cstdint>

namespace crossdesk {
namespace d3d11_flip {

struct PresentSyncParams {
  uint32_t sync_interval = 1;
  uint32_t flags = 0;
};

inline constexpr uint32_t kDxgiPresentAllowTearingFlag = 0x00000200u;
inline constexpr uint32_t kFrameLatencyWaitTimeoutMs = 16u;

inline PresentSyncParams ComputePresentParams(
    bool low_latency_mode, bool tearing_supported,
    bool swapchain_allows_tearing, bool warmup_hidden_present,
    bool is_composition_swapchain) noexcept {
  if (warmup_hidden_present) {
    // Hidden pre-show warm-up must complete immediately without blocking on
    // VSync or invoking ALLOW_TEARING before the surface is visible.
    return {0u, 0u};
  }
  if (is_composition_swapchain) {
    // CreateSwapChainForComposition + DXGI_SWAP_EFFECT_FLIP_DISCARD is always
    // composited tear-free by DWM on VSync. SyncInterval=0 lets newer frames
    // immediately replace an uncommitted backbuffer without a 1-VSync stall.
    // DXGI forbids DXGI_PRESENT_ALLOW_TEARING on composition swapchains
    // (returns DXGI_ERROR_INVALID_CALL), so flags must always stay 0.
    return {0u, 0u};
  }
  if (low_latency_mode) {
    if (tearing_supported && swapchain_allows_tearing) {
      return {0u, kDxgiPresentAllowTearingFlag};
    }
    return {0u, 0u};
  }
  // Standard non-DComp Flip Model / DirectScanout: smooth tear-free VSync with
  // MaximumFrameLatency(1) + waitable object + Hardware Independent Flip / MPO.
  return {1u, 0u};
}

inline PresentSyncParams ComputePresentParams(
    bool low_latency_mode, bool tearing_supported,
    bool swapchain_allows_tearing, bool warmup_hidden_present) noexcept {
  return ComputePresentParams(low_latency_mode, tearing_supported,
                              swapchain_allows_tearing, warmup_hidden_present,
                              /*is_composition_swapchain=*/false);
}

// Computes the WaitForSingleObjectEx timeout (ms) for DXGI's frame-latency
// waitable object before popping the newest mailbox frame. Returns 0
// (non-blocking drain) when hidden or when a newer pending frame is ready to
// replace an uncommitted backbuffer under immediate SyncInterval=0 presentation
// (DirectComposition FLIP_DISCARD or GameMode low-latency), avoiding a 16ms
// VSync stall.
inline uint32_t ComputeFrameLatencyWaitTimeoutMs(
    bool is_composition_swapchain, bool low_latency_mode,
    bool has_pending_frame, bool surface_is_visible) noexcept {
  if (!surface_is_visible) {
    return 0u;
  }
  if (has_pending_frame && (is_composition_swapchain || low_latency_mode)) {
    return 0u;
  }
  return kFrameLatencyWaitTimeoutMs;
}

// Evaluates whether non-empty DXGI_PRESENT_PARAMETERS dirty rectangles are
// legal for IDXGISwapChain1::Present1 (DXGI forbids partial dirty rects on
// FLIP_DISCARD, on the first present after creation/resize, or with
// DXGI_PRESENT_ALLOW_TEARING).
inline bool CanUsePresent1DirtyRects(bool is_flip_discard, bool presented_once,
                                     bool allow_tearing_flag) noexcept {
  return !is_flip_discard && presented_once && !allow_tearing_flag;
}

}  // namespace d3d11_flip
}  // namespace crossdesk

#endif  // CROSSDESK_GUI_RENDERING_D3D11_FLIP_PRESENT_POLICY_H_
