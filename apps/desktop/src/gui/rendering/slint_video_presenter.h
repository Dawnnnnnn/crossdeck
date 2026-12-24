/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SLINT_VIDEO_PRESENTER_H_
#define _SLINT_VIDEO_PRESENTER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "platform/video_renderer.h"
#include "rendering/video_latency.h"

namespace slint {
template <typename T> class ComponentHandle;
}

namespace crossdesk::ui {
class StreamWindow;
class DisplayWindow;
}

namespace crossdesk {

// Owns the bridge between decoded NV12 frames, the selected native graphics
// backend and either Slint video window. Platform macros and graphics-API lifecycle
// details are intentionally contained in the implementation file.
template <typename Window = ui::StreamWindow>
class SlintVideoPresenter {
public:
  struct Frame {
    std::shared_ptr<std::vector<unsigned char>> nv12;
    int width = 0;
    int height = 0;
    uint64_t sequence = 0;
    VideoLatencyFrame timing;
    VideoRenderer::VideoColorSpace color;
  };

  struct PresentResult {
    int width = 0;
    int height = 0;
    int new_frames = 0;
  };

  // Physical-pixel video viewport rectangle inside the host window client area.
  // When width or height is <= 0, the presenter derives the exact video bounds
  // from window size, DPI scale factor, and video_area_top automatically.
  struct WindowedVideoRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int corner_radius = 0;

    bool operator==(const WindowedVideoRect& other) const noexcept {
      return x == other.x && y == other.y && width == other.width &&
             height == other.height && corner_radius == other.corner_radius;
    }

    bool operator!=(const WindowedVideoRect& other) const noexcept {
      return !(*this == other);
    }
  };

  // Physical-pixel geometry & visual state of the collapsed StreamWindow
  // floating control handle mirrored above windowed ChildHwndFlip so the
  // toolbar entry button stays visible and 100% hover/click-through.
  struct WindowedControlHandle {
    bool visible = false;
    int x = 0;
    int y = 0;
    int size = 0;
    bool docked_left = true;
    bool idle = false;
    float opacity = 1.0f;

    bool operator==(const WindowedControlHandle& other) const noexcept {
      return visible == other.visible && x == other.x && y == other.y &&
             size == other.size && docked_left == other.docked_left &&
             idle == other.idle && opacity == other.opacity;
    }

    bool operator!=(const WindowedControlHandle& other) const noexcept {
      return !(*this == other);
    }
  };

  using DirtyCallback = std::function<void()>;

  SlintVideoPresenter(std::shared_ptr<VideoRenderer> renderer, std::string remote_id);
  ~SlintVideoPresenter();

  SlintVideoPresenter(const SlintVideoPresenter&) = delete;
  SlintVideoPresenter& operator=(const SlintVideoPresenter&) = delete;

  // Called before the window is shown. OpenGL installs Slint's rendering
  // notifier here; macOS deliberately defers native view attachment until a
  // later UI pass, after AppKit has committed the ordinary window style.
  void PrepareWindow(slint::ComponentHandle<Window>& stream,
                     DirtyCallback dirty_callback);

  // Returns true only when a deferred native surface became attached during
  // this call, allowing the caller to seed it from a cached frame once.
  bool EnsureAttached();
  bool NeedsRedraw() const;
  void OnVisibilityChanged(bool visible);
  void SetLowLatencyMode(bool enabled);
  void SetRenderSharpnessMode(RenderSharpnessMode mode);
  void SetRenderScaleMode(RenderScaleMode mode);
  void SetDirectScanoutAllowed(bool allowed);
  bool IsDirectScanoutActive() const;
  // Allows or disallows Windows windowed D3D11 Flip Model presentation inside
  // the unoccluded video area. Safe no-op on non-Windows platforms.
  void SetWindowedD3D11Allowed(bool allowed, WindowedVideoRect video_rect = {});
  // Mirrors the collapsed floating control handle above active DirectScanout
  // (Windows & macOS) or Windows windowed Flip surfaces.
  void SetControlHandleOverlay(
      const VideoRenderer::ControlHandleOverlay& handle);
  // Backward-compatible wrapper forwarding to SetControlHandleOverlay().
  void SetWindowedControlHandle(const WindowedControlHandle& handle);
  bool IsWindowedD3D11Active() const;
  void UpdateDirectScanoutStatsOverlay(
      const VideoRenderer::DirectScanoutStatsOverlay& overlay);

  // Local display HDR capability and live HDR presentation status forwarded
  // from the underlying native video renderer.
  bool IsLocalDisplayHdrCapable() const;
  bool IsHdrOutputActive() const;
  bool IsReceivingHdrContent() const;

  PresentResult Present(const Frame& frame);
  void Detach();

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace crossdesk

#endif
