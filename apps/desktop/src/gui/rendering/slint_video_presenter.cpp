#include "rendering/slint_video_presenter.h"
#include "crossdesk_ui.h"

#include <libyuv.h>
#include <slint.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <type_traits>
#include <utility>

#include "nv12_scaler.h"
#include "platform/video_renderer.h"
#include "rd_log.h"

#if defined(__APPLE__)
#include "platform/macos/gui/metal_video_renderer.h"
#elif !defined(__OHOS__)
#if defined(_WIN32)
#include <windows.h>

#include "platform/windows/gui/stream_titlebar.h"
#endif
#include <GL/gl.h>

#include "platform/common/gui/opengl_video_renderer.h"
#endif

namespace crossdesk {
namespace {

#if !defined(__APPLE__) && !defined(__OHOS__)
constexpr GLint kGlClampToEdge = 0x812F;
constexpr float kStreamWindowCornerRadius = 12.0f;
#elif defined(__APPLE__)
constexpr int kMetalAttachmentAttemptLimit = 30;
#endif

struct VideoRenderSize {
  int width = 0;
  int height = 0;

  bool operator==(const VideoRenderSize&) const = default;
};

VideoRenderSize FitVideoToRenderArea(int source_width, int source_height,
                                     int area_width, int area_height) {
  if (source_width <= 0 || source_height <= 0 || area_width <= 0 ||
      area_height <= 0) {
    return {};
  }

  const double scale =
      std::min({1.0, static_cast<double>(area_width) / source_width,
                static_cast<double>(area_height) / source_height});
  int width = std::max(2, static_cast<int>(std::floor(source_width * scale)));
  int height = std::max(2, static_cast<int>(std::floor(source_height * scale)));

  width &= ~1;
  height &= ~1;
  return {std::min(width, source_width & ~1),
          std::min(height, source_height & ~1)};
}

void ClearReceiving(ui::StreamWindow& window) { window.set_receiving_text(""); }
void ClearReceiving(ui::DisplayWindow& window) { window.set_status(""); }

}  // namespace

template <typename Window>
struct SlintVideoPresenter<Window>::Impl : std::enable_shared_from_this<Impl> {
  Impl(std::shared_ptr<VideoRenderer> renderer, std::string remote_id)
      : renderer(std::move(renderer)), remote_id(std::move(remote_id)) {}

  std::shared_ptr<VideoRenderer> renderer;
  const std::string remote_id;
  slint::ComponentHandle<Window>* stream = nullptr;
  DirtyCallback dirty_callback;
  uint64_t displayed_frame_sequence = 0;
  uint64_t seeded_frame_sequence = 0;
  std::vector<uint8_t> scaled_video_frame;
  std::vector<uint8_t> scaled_video_frame_scratch;
  VideoRenderer::ControlHandleOverlay control_handle_overlay{};

#if defined(__APPLE__)
  int attachment_attempts = 0;
  bool skip_attachment_once = false;
#elif !defined(__OHOS__)
  std::mutex gl_mutex;
  std::vector<uint8_t> gl_conversion_frame;
  std::vector<uint8_t> gl_pending_frame;
  uint32_t gl_texture = 0;
  VideoRenderSize gl_texture_size;
  VideoRenderSize gl_image_size;
  VideoRenderSize gl_pending_size;
  uint64_t gl_pending_sequence = 0;
  VideoLatencyFrame gl_pending_timing;
  bool gl_use_pixel_buffers = false;
  VideoRenderer::RenderOutcome gl_last_outcome;
  uint64_t gl_requested_sequence = 0;
  bool gl_redraw_pending = false;
  bool gl_low_latency_mode = false;
  RenderSharpnessMode gl_sharpness_mode = RenderSharpnessMode::Standard;
  RenderScaleMode gl_scale_mode = RenderScaleMode::Fit;
  uint64_t gl_last_counted_sequence = 0;
  int gl_presented_since_sync = 0;
#if defined(_WIN32)
  static constexpr bool kRequiresWindowedControlHandle =
      std::is_same_v<Window, ui::StreamWindow>;
  bool d3d11_attached = false;
  bool d3d11_was_active = false;
  bool d3d11_windowed_allowed = false;
  WindowedVideoRect d3d11_windowed_rect_override{};

  bool EnsureWindowsDirectScanoutAttached() {
    if (!stream || d3d11_attached) return false;
    auto* opengl_renderer = dynamic_cast<OpenGlVideoRenderer*>(renderer.get());
    if (!opengl_renderer) return false;
    HWND hwnd = (*stream)->window().win32_hwnd();
    if (!hwnd) return false;
    d3d11_attached = true;
    opengl_renderer->SetWindowedControlHandleRequired(
        kRequiresWindowedControlHandle);
    opengl_renderer->SetControlHandleOverlay(control_handle_overlay);
    return opengl_renderer->AttachDirectScanoutHost(hwnd, dirty_callback);
  }

  void ComputeWindowsVideoAreaRect(int* out_x, int* out_y, int* out_w,
                                   int* out_h, int* out_corner_radius,
                                   bool* out_moving_or_resizing) const {
    *out_x = 0;
    *out_y = 0;
    *out_w = 0;
    *out_h = 0;
    *out_corner_radius = 0;
    *out_moving_or_resizing = false;
    if (!stream) return;
    const auto move = PollWindowsStreamMove(*stream, /*consume_finished=*/false);
    *out_moving_or_resizing = (move == WindowsStreamMove::Active);
    const auto window_size = (*stream)->window().size();
    const int win_w = static_cast<int>(window_size.width);
    const int win_h = static_cast<int>(window_size.height);
    if (win_w <= 0 || win_h <= 0) return;
    const float scale_factor =
        (std::max)(1.0f, (*stream)->window().scale_factor());
    const int top_inset = std::clamp(
        static_cast<int>(
            std::lround((*stream)->get_video_area_top() * scale_factor)),
        0, win_h);
    int corner_radius = 0;
    if ((*stream)->get_custom_titlebar() &&
        !(*stream)->get_fullscreen_enabled() &&
        !(*stream)->window().is_maximized()) {
      corner_radius = static_cast<int>(
          std::lround(kStreamWindowCornerRadius * scale_factor));
    }
    *out_x = 0;
    *out_y = top_inset;
    *out_w = win_w;
    *out_h = win_h - top_inset;
    *out_corner_radius = corner_radius;
  }

  void SyncWindowsD3D11Ui(OpenGlVideoRenderer* opengl_renderer,
                          bool window_visible) {
    if (!opengl_renderer) return;
    opengl_renderer->SetWindowedControlHandleRequired(
        kRequiresWindowedControlHandle);
    opengl_renderer->SetControlHandleOverlay(control_handle_overlay);
    int vx = 0;
    int vy = 0;
    int vw = 0;
    int vh = 0;
    int corner_radius = 0;
    bool moving = false;
    ComputeWindowsVideoAreaRect(&vx, &vy, &vw, &vh, &corner_radius, &moving);
    const bool fullscreen =
        stream && ((*stream)->get_fullscreen_enabled() ||
                   (*stream)->window().is_fullscreen());
    const bool effective_windowed =
        d3d11_windowed_allowed && !fullscreen && !moving && window_visible;
    if (d3d11_windowed_rect_override.width > 0 &&
        d3d11_windowed_rect_override.height > 0) {
      opengl_renderer->SetWindowedD3D11Allowed(
          effective_windowed, d3d11_windowed_rect_override.x,
          d3d11_windowed_rect_override.y, d3d11_windowed_rect_override.width,
          d3d11_windowed_rect_override.height,
          d3d11_windowed_rect_override.corner_radius > 0
              ? d3d11_windowed_rect_override.corner_radius
              : corner_radius);
    } else {
      opengl_renderer->SetWindowedD3D11Allowed(effective_windowed, vx, vy, vw,
                                               vh, corner_radius);
    }
    opengl_renderer->SyncDirectScanoutUi(window_visible, vx, vy, vw, vh,
                                         corner_radius, moving);
  }
#endif
#endif

  void MarkDirty() const {
    if (dirty_callback) {
      dirty_callback();
    }
  }

  bool MarkPresented(uint64_t sequence) {
    if (sequence == 0 || displayed_frame_sequence == sequence) {
      return false;
    }
    displayed_frame_sequence = sequence;
    return true;
  }

#if !defined(__APPLE__) && !defined(__OHOS__)
  void ConfigureOpenGlNotifier() {
    if (!stream) {
      return;
    }

    const auto error = (*stream)->window().set_rendering_notifier(
        // The backend can deliver GL teardown after the component is hidden.
        [this, lifetime = this->shared_from_this()](slint::RenderingState state, slint::GraphicsAPI graphics_api) {
          if (graphics_api != slint::GraphicsAPI::NativeOpenGL) {
            return;
          }

          std::lock_guard lock(gl_mutex);
          auto* opengl_renderer =
              dynamic_cast<OpenGlVideoRenderer*>(renderer.get());
          if (state == slint::RenderingState::RenderingSetup && stream) {
            gl_use_pixel_buffers = false;
            gl_last_outcome = {};
            gl_requested_sequence = 0;
            gl_redraw_pending = false;
            gl_last_counted_sequence = 0;
            displayed_frame_sequence = 0;
            seeded_frame_sequence = 0;
            GLuint texture = 0;
            glGenTextures(1, &texture);
            if (texture == 0) {
              return;
            }
            GLint previous_texture = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kGlClampToEdge);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kGlClampToEdge);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
            gl_texture = texture;
            if (opengl_renderer && opengl_renderer->Setup()) {
              opengl_renderer->SetSelectedStream(remote_id);
              MarkDirty();
            }
            return;
          }

#if defined(_WIN32)
          if (state == slint::RenderingState::BeforeRendering && opengl_renderer) {
            // Leave the move completion for the work-area check on the UI tick.
            const auto move = stream ? PollWindowsStreamMove(*stream, /*consume_finished=*/false)
                                     : WindowsStreamMove::Idle;
            opengl_renderer->SetWindowMoving(move == WindowsStreamMove::Active);
          }
#endif

          // Slint can still repaint during minimize, independent of the
          // video scheduler. Keep both native and fallback uploads pending.
          if (state == slint::RenderingState::BeforeRendering &&
              (!stream || !(*stream)->window().is_visible() ||
               (*stream)->window().is_minimized())) {
            if (opengl_renderer) opengl_renderer->TrimIdleUploads();
            gl_requested_sequence = 0;
            gl_redraw_pending = true;
            return;
          }

          if (state == slint::RenderingState::BeforeRendering && stream &&
              opengl_renderer && opengl_renderer->IsReady() &&
              (*stream)->get_native_video_enabled()) {
            const auto window_size = (*stream)->window().size();
            const float scale_factor =
                (std::max)(1.0f, (*stream)->window().scale_factor());
            const int top_inset = static_cast<int>(std::lround(
                (*stream)->get_video_area_top() * scale_factor));
#if defined(_WIN32)
            if (opengl_renderer->IsDirectScanoutActive()) {
              // Fullscreen D3D11 Independent Flip owns the whole surface; skip
              // redundant WGL drawing and keep a redraw queued for zero-flash exit.
              gl_requested_sequence = 0;
              gl_redraw_pending = true;
              return;
            }
            if (opengl_renderer->IsWindowedD3D11Active()) {
              // Windowed D3D11 Flip owns the video rect while Slint still paints
              // the custom Windows titlebar above it. For ChildHwndFlip, scissor
              // strictly to the top titlebar strip so the underlying WGL video
              // frame stays preserved with zero 1-frame black flash on exit.
              opengl_renderer->ClearForExternalVideoUnderlay(
                  static_cast<int>(window_size.width),
                  static_cast<int>(window_size.height), top_inset);
              gl_requested_sequence = 0;
              gl_redraw_pending = true;
              return;
            }
#endif
            int corner_radius = 0;
            if ((*stream)->get_custom_titlebar() && !(*stream)->get_fullscreen_enabled() &&
                !(*stream)->window().is_maximized()) {
              corner_radius = static_cast<int>(std::lround(kStreamWindowCornerRadius * scale_factor));
            }
            const auto outcome = opengl_renderer->RenderLatest(
                remote_id, static_cast<int>(window_size.width),
                static_cast<int>(window_size.height), top_inset, corner_radius, (*stream)->get_windows_titlebar());
            if (outcome.result == VideoRenderer::RenderResult::idle) {
              // Keep redraws pending until the surface becomes non-empty.
              gl_requested_sequence = 0;
              gl_redraw_pending = true;
              return;
            }
            gl_redraw_pending = false;
            if (outcome.result == VideoRenderer::RenderResult::failed) {
              // RenderLatest stops native submissions. Apply the UI fallback
              // on the next UI tick, outside Slint's rendering callback.
              gl_use_pixel_buffers = true;
              LOG_WARN("Switching Slint video presentation to pixel buffers");
            }
            const bool changed = gl_last_outcome.result != outcome.result ||
                gl_last_outcome.sequence != outcome.sequence ||
                gl_last_outcome.width != outcome.width ||
                gl_last_outcome.height != outcome.height;
            // Several distinct frames can be drawn before Slint polls our last
            // outcome. Count them here, once per sequence, so a window repaint
            // of the same texture does not add a frame to the FPS reading.
            if (outcome.result == VideoRenderer::RenderResult::rendered &&
                outcome.sequence && gl_last_counted_sequence != outcome.sequence) {
              gl_last_counted_sequence = outcome.sequence;
              ++gl_presented_since_sync;
            }
            gl_last_outcome = outcome;
            if (changed) {
              MarkDirty();
            }
            return;
          }

          if (state == slint::RenderingState::BeforeRendering &&
              gl_texture != 0 && gl_pending_sequence != 0 &&
              !gl_pending_frame.empty()) {
            GLint previous_texture = 0;
            GLint previous_unpack_alignment = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
            glGetIntegerv(GL_UNPACK_ALIGNMENT, &previous_unpack_alignment);
            while (glGetError() != GL_NO_ERROR) {}
            glBindTexture(GL_TEXTURE_2D, gl_texture);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (gl_texture_size != gl_pending_size) {
              glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, gl_pending_size.width,
                           gl_pending_size.height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                           gl_pending_frame.data());
            } else {
              glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, gl_pending_size.width,
                              gl_pending_size.height, GL_RGBA, GL_UNSIGNED_BYTE,
                              gl_pending_frame.data());
            }
            const auto upload_error = glGetError();
            glPixelStorei(GL_UNPACK_ALIGNMENT, previous_unpack_alignment);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
            if (upload_error == GL_NO_ERROR) {
              gl_texture_size = gl_pending_size;
              gl_presented_since_sync += MarkPresented(gl_pending_sequence);
              gl_pending_timing.MarkSubmitted();
            } else {
              LOG_WARN("Slint video texture upload failed with GL error {}; using pixel buffers", upload_error);
              gl_use_pixel_buffers = true;
            }
            gl_pending_sequence = 0;
            MarkDirty();
            return;
          }

          if (state == slint::RenderingState::RenderingTeardown) {
            if (opengl_renderer) {
              opengl_renderer->Teardown();
            }
            if (gl_texture != 0) {
              const GLuint texture = gl_texture;
              glDeleteTextures(1, &texture);
            }
            gl_texture = 0;
            gl_texture_size = {};
            gl_image_size = {};
            gl_pending_size = {};
            gl_pending_sequence = 0;
            gl_pending_frame.clear();
            gl_last_outcome = {};
            gl_requested_sequence = 0;
            gl_redraw_pending = false;
          }
        });

    if (error.has_value()) {
      LOG_WARN("Slint OpenGL video renderer unavailable, using pixel buffers");
    }
  }
#endif
};

template <typename Window>
SlintVideoPresenter<Window>::SlintVideoPresenter(
    std::shared_ptr<VideoRenderer> renderer, std::string remote_id)
    : impl_(std::make_shared<Impl>(std::move(renderer), std::move(remote_id))) {}

template <typename Window>
SlintVideoPresenter<Window>::~SlintVideoPresenter() = default;

template <typename Window>
void SlintVideoPresenter<Window>::PrepareWindow(
    slint::ComponentHandle<Window>& stream, DirtyCallback dirty_callback) {
  impl_->stream = &stream;
  impl_->renderer->SetSelectedStream(impl_->remote_id);
  impl_->dirty_callback = std::move(dirty_callback);
#if defined(__APPLE__)
  stream->set_native_video_enabled(false);
  impl_->attachment_attempts = kMetalAttachmentAttemptLimit;
  impl_->skip_attachment_once = true;
#elif !defined(__OHOS__)
  stream->set_native_video_enabled(false);
  impl_->ConfigureOpenGlNotifier();
#endif
}

template <typename Window>
bool SlintVideoPresenter<Window>::EnsureAttached() {
#if defined(__APPLE__)
  if (!impl_->stream || impl_->attachment_attempts <= 0) {
    return false;
  }
  if (impl_->skip_attachment_once) {
    impl_->skip_attachment_once = false;
    return false;
  }

  auto* metal_renderer =
      dynamic_cast<MacMetalVideoRenderer*>(impl_->renderer.get());
  if (!metal_renderer) {
    impl_->attachment_attempts = 0;
    (*impl_->stream)->set_native_video_enabled(false);
    return false;
  }
  if (!metal_renderer->IsReady()) {
    impl_->attachment_attempts = 0;
    (*impl_->stream)->set_native_video_enabled(false);
    return false;
  }
  if (metal_renderer->IsAttached()) {
    impl_->attachment_attempts = 0;
    return false;
  }

  if (void* view = (*impl_->stream)->window().appkit_view()) {
    if (metal_renderer->Attach(view, impl_->dirty_callback, std::is_same_v<Window, ui::StreamWindow>)) {
      (*impl_->stream)->set_native_video_enabled(true);
      impl_->attachment_attempts = 0;
      impl_->displayed_frame_sequence = 0;
      impl_->seeded_frame_sequence = 0;
      if (metal_renderer->SetSelectedStream(impl_->remote_id)) {
        impl_->MarkDirty();
      }
      return true;
    }
  }

  if (--impl_->attachment_attempts == 0) {
    LOG_WARN("No compatible Slint surface for Metal video, using CPU rendering "
             "with Slint pixel buffers");
  }
#elif defined(_WIN32)
  return impl_->EnsureWindowsDirectScanoutAttached();
#endif
  return false;
}

template <typename Window>
bool SlintVideoPresenter<Window>::NeedsRedraw() const {
#if defined(__APPLE__)
  const auto* metal_renderer =
      dynamic_cast<const MacMetalVideoRenderer*>(impl_->renderer.get());
  return metal_renderer && metal_renderer->IsActive() &&
         metal_renderer->NeedsSurfaceRedraw();
#elif !defined(__OHOS__)
  const auto* opengl_renderer =
      dynamic_cast<const OpenGlVideoRenderer*>(impl_->renderer.get());
  const bool native_gl_ready = opengl_renderer && opengl_renderer->IsReady();
#if defined(_WIN32)
  if (native_gl_ready) {
    if (opengl_renderer->HasDirectScanoutPendingUpdate()) {
      return true;
    }
    if (opengl_renderer->IsD3D11PresentationActive()) {
      return false;
    }
  }
#endif
  if (native_gl_ready && opengl_renderer->HasPendingFrame(impl_->remote_id)) {
    return true;
  }
  std::lock_guard lock(impl_->gl_mutex);
  return (native_gl_ready && impl_->gl_redraw_pending) ||
         impl_->gl_pending_sequence != 0;
#else
  return false;
#endif
}

template <typename Window>
void SlintVideoPresenter<Window>::OnVisibilityChanged([[maybe_unused]] bool visible) {
#if !defined(__APPLE__) && !defined(__OHOS__)
  auto* opengl_renderer = dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get());
#if defined(_WIN32)
  if (opengl_renderer) {
    impl_->SyncWindowsD3D11Ui(opengl_renderer, visible);
    impl_->d3d11_was_active = opengl_renderer->IsD3D11PresentationActive();
  }
#endif
  std::lock_guard lock(impl_->gl_mutex);
  if (opengl_renderer) opengl_renderer->SetSuspended(!visible);
  impl_->gl_requested_sequence = 0;
  impl_->gl_redraw_pending = visible && opengl_renderer && opengl_renderer->IsReady();
#endif
}

template <typename Window>
void SlintVideoPresenter<Window>::SetLowLatencyMode(bool enabled) {
  if (!impl_ || !impl_->renderer) return;
  impl_->renderer->SetLowLatencyMode(enabled);
#if !defined(__APPLE__) && !defined(__OHOS__)
  bool schedule_redraw = false;
  {
    std::lock_guard lock(impl_->gl_mutex);
    if (impl_->gl_low_latency_mode != enabled) {
      impl_->gl_low_latency_mode = enabled;
      auto* opengl_renderer =
          dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get());
      if (opengl_renderer && opengl_renderer->IsReady()) {
        impl_->gl_redraw_pending = true;
        schedule_redraw = true;
      }
    }
  }
  if (schedule_redraw) impl_->MarkDirty();
#endif
}

template <typename Window>
void SlintVideoPresenter<Window>::SetRenderSharpnessMode(
    RenderSharpnessMode mode) {
  if (!impl_ || !impl_->renderer) return;
  impl_->renderer->SetRenderSharpnessMode(mode);
#if !defined(__APPLE__) && !defined(__OHOS__)
  bool schedule_redraw = false;
  {
    std::lock_guard lock(impl_->gl_mutex);
    if (impl_->gl_sharpness_mode != mode) {
      impl_->gl_sharpness_mode = mode;
      auto* opengl_renderer =
          dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get());
      if (opengl_renderer && opengl_renderer->IsReady()) {
        impl_->gl_redraw_pending = true;
        schedule_redraw = true;
      }
    }
  }
  if (schedule_redraw) impl_->MarkDirty();
#endif
}

template <typename Window>
void SlintVideoPresenter<Window>::SetRenderScaleMode(RenderScaleMode mode) {
  if (!impl_ || !impl_->renderer) return;
  impl_->renderer->SetRenderScaleMode(mode);
#if !defined(__APPLE__) && !defined(__OHOS__)
  bool schedule_redraw = false;
  {
    std::lock_guard lock(impl_->gl_mutex);
    if (impl_->gl_scale_mode != mode) {
      impl_->gl_scale_mode = mode;
      auto* opengl_renderer =
          dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get());
      if (opengl_renderer && opengl_renderer->IsReady()) {
        impl_->gl_redraw_pending = true;
        schedule_redraw = true;
      }
    }
  }
  if (schedule_redraw) impl_->MarkDirty();
#endif
}

template <typename Window>
void SlintVideoPresenter<Window>::SetDirectScanoutAllowed(bool allowed) {
  if (!impl_ || !impl_->renderer) return;
#if defined(_WIN32)
  if (allowed) {
    impl_->EnsureWindowsDirectScanoutAttached();
  }
  auto* opengl_renderer =
      dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get());
  const bool was_active =
      impl_->d3d11_was_active ||
      (opengl_renderer ? opengl_renderer->IsD3D11PresentationActive()
                       : impl_->renderer->IsDirectScanoutActive());
  if (!allowed && was_active) {
    std::lock_guard lock(impl_->gl_mutex);
    impl_->gl_requested_sequence = 0;
    impl_->gl_redraw_pending = true;
  }
  impl_->renderer->SetDirectScanoutAllowed(allowed);
  if (opengl_renderer && impl_->stream) {
    const bool visible = (*impl_->stream)->window().is_visible() &&
                         !(*impl_->stream)->window().is_minimized();
    impl_->SyncWindowsD3D11Ui(opengl_renderer, visible);
  }
  const bool active_now =
      opengl_renderer ? opengl_renderer->IsD3D11PresentationActive()
                      : impl_->renderer->IsDirectScanoutActive();
  impl_->d3d11_was_active = active_now;
  if (was_active && !active_now && impl_->stream) {
    {
      std::lock_guard lock(impl_->gl_mutex);
      impl_->gl_requested_sequence = 0;
      impl_->gl_redraw_pending = true;
    }
    (*impl_->stream)->window().request_redraw_now();
    impl_->MarkDirty();
  }
#else
  impl_->renderer->SetDirectScanoutAllowed(allowed);
#endif
}

template <typename Window>
bool SlintVideoPresenter<Window>::IsDirectScanoutActive() const {
  if (!impl_ || !impl_->renderer) return false;
  return impl_->renderer->IsDirectScanoutActive();
}

template <typename Window>
void SlintVideoPresenter<Window>::SetWindowedD3D11Allowed(
    [[maybe_unused]] bool allowed,
    [[maybe_unused]] WindowedVideoRect video_rect) {
#if defined(_WIN32)
  if (!impl_ || !impl_->renderer) return;
  if (allowed) {
    impl_->EnsureWindowsDirectScanoutAttached();
  }
  auto* opengl_renderer =
      dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get());
  if (!opengl_renderer) return;
  const bool was_active =
      impl_->d3d11_was_active || opengl_renderer->IsD3D11PresentationActive();
  if (!allowed && was_active) {
    std::lock_guard lock(impl_->gl_mutex);
    impl_->gl_requested_sequence = 0;
    impl_->gl_redraw_pending = true;
  }
  impl_->d3d11_windowed_allowed = allowed;
  impl_->d3d11_windowed_rect_override = video_rect;
  if (impl_->stream) {
    const bool visible = (*impl_->stream)->window().is_visible() &&
                         !(*impl_->stream)->window().is_minimized();
    impl_->SyncWindowsD3D11Ui(opengl_renderer, visible);
  } else {
    opengl_renderer->SetWindowedD3D11Allowed(
        allowed, video_rect.x, video_rect.y, video_rect.width,
        video_rect.height, video_rect.corner_radius);
  }
  const bool active_now = opengl_renderer->IsD3D11PresentationActive();
  impl_->d3d11_was_active = active_now;
  if (was_active && !active_now && impl_->stream) {
    {
      std::lock_guard lock(impl_->gl_mutex);
      impl_->gl_requested_sequence = 0;
      impl_->gl_redraw_pending = true;
    }
    (*impl_->stream)->window().request_redraw_now();
    impl_->MarkDirty();
  }
#endif
}

template <typename Window>
void SlintVideoPresenter<Window>::SetControlHandleOverlay(
    const VideoRenderer::ControlHandleOverlay& handle) {
  if (!impl_ || !impl_->renderer) return;
  VideoRenderer::ControlHandleOverlay normalized = handle;
  if (normalized.visible && normalized.scale_factor <= 0.0f && impl_->stream) {
    normalized.scale_factor =
        (std::max)(1.0f, (*impl_->stream)->window().scale_factor());
  }
  if (impl_->control_handle_overlay == normalized) return;
  impl_->control_handle_overlay = normalized;
#if defined(_WIN32)
  auto* opengl_renderer =
      dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get());
  if (!opengl_renderer) {
    impl_->renderer->SetControlHandleOverlay(normalized);
    return;
  }
  const bool was_active =
      impl_->d3d11_was_active || opengl_renderer->IsD3D11PresentationActive();
  const bool was_windowed = opengl_renderer->IsWindowedD3D11Active();
  if (!normalized.IsValid() && Impl::kRequiresWindowedControlHandle &&
      was_windowed) {
    std::lock_guard lock(impl_->gl_mutex);
    impl_->gl_requested_sequence = 0;
    impl_->gl_redraw_pending = true;
  }
  opengl_renderer->SetWindowedControlHandleRequired(
      Impl::kRequiresWindowedControlHandle);
  opengl_renderer->SetControlHandleOverlay(normalized);
  if (impl_->stream) {
    const bool visible = (*impl_->stream)->window().is_visible() &&
                         !(*impl_->stream)->window().is_minimized();
    impl_->SyncWindowsD3D11Ui(opengl_renderer, visible);
  }
  const bool active_now = opengl_renderer->IsD3D11PresentationActive();
  impl_->d3d11_was_active = active_now;
  if (was_active && !active_now && impl_->stream) {
    {
      std::lock_guard lock(impl_->gl_mutex);
      impl_->gl_requested_sequence = 0;
      impl_->gl_redraw_pending = true;
    }
    (*impl_->stream)->window().request_redraw_now();
    impl_->MarkDirty();
  }
#else
  impl_->renderer->SetControlHandleOverlay(normalized);
#endif
}

template <typename Window>
void SlintVideoPresenter<Window>::SetWindowedControlHandle(
    const WindowedControlHandle& handle) {
  VideoRenderer::ControlHandleOverlay overlay{};
  overlay.visible = handle.visible;
  overlay.x = handle.x;
  overlay.y = handle.y;
  overlay.size = handle.size;
  overlay.docked_left = handle.docked_left;
  overlay.idle = handle.idle;
  overlay.opacity = handle.opacity;
  SetControlHandleOverlay(overlay);
}

template <typename Window>
bool SlintVideoPresenter<Window>::IsWindowedD3D11Active() const {
#if defined(_WIN32)
  if (!impl_ || !impl_->renderer) return false;
  const auto* opengl_renderer =
      dynamic_cast<const OpenGlVideoRenderer*>(impl_->renderer.get());
  return opengl_renderer && opengl_renderer->IsWindowedD3D11Active();
#else
  return false;
#endif
}

template <typename Window>
void SlintVideoPresenter<Window>::UpdateDirectScanoutStatsOverlay(
    const VideoRenderer::DirectScanoutStatsOverlay& overlay) {
  if (!impl_ || !impl_->renderer) return;
  impl_->renderer->UpdateDirectScanoutStatsOverlay(overlay);
}

template <typename Window>
bool SlintVideoPresenter<Window>::IsLocalDisplayHdrCapable() const {
  if (!impl_ || !impl_->renderer) return false;
  return impl_->renderer->IsLocalDisplayHdrCapable();
}

template <typename Window>
bool SlintVideoPresenter<Window>::IsHdrOutputActive() const {
  if (!impl_ || !impl_->renderer) return false;
  return impl_->renderer->IsHdrOutputActive();
}

template <typename Window>
bool SlintVideoPresenter<Window>::IsReceivingHdrContent() const {
  if (!impl_ || !impl_->renderer) return false;
  return impl_->renderer->IsReceivingHdrContent();
}

template <typename Window>
typename SlintVideoPresenter<Window>::PresentResult SlintVideoPresenter<Window>::Present(
    const Frame& incoming_frame) {
#if !defined(__APPLE__) && !defined(__OHOS__)
  Frame frame = incoming_frame;
#else
  const Frame& frame = incoming_frame;
#endif
  PresentResult result;
  if (!impl_->stream) {
    return result;
  }

  if (impl_->renderer->IsActive() && frame.nv12 && frame.width > 0 &&
      frame.height > 0 && frame.sequence > 0 &&
      impl_->seeded_frame_sequence != frame.sequence) {
    const bool has_custom_color = frame.color.full_range || frame.color.bt709 ||
                                  frame.color.bt2020 || frame.color.IsHdr() ||
                                  frame.color.bit_depth_10;
    const auto submit_result =
        has_custom_color
            ? impl_->renderer->SubmitCachedNv12WithColor(
                  impl_->remote_id, frame.nv12->data(), frame.nv12->size(),
                  frame.width, frame.height, frame.color, frame.timing)
            : impl_->renderer->SubmitCachedNv12(
                  impl_->remote_id, frame.nv12->data(), frame.nv12->size(),
                  frame.width, frame.height, frame.timing);
    if (submit_result == VideoRenderer::SubmitResult::submitted ||
        submit_result == VideoRenderer::SubmitResult::dropped) {
      impl_->seeded_frame_sequence = frame.sequence;
    }
  }

#if defined(__APPLE__)
  auto* metal_renderer =
      dynamic_cast<MacMetalVideoRenderer*>(impl_->renderer.get());
  if (metal_renderer && metal_renderer->IsActive()) {
    const double top_inset = (*impl_->stream)->get_video_area_top();
    const auto outcome = metal_renderer->RenderLatest(impl_->remote_id, top_inset);
    const int presented_frames = metal_renderer->TakePresentedFrameCount();
    if (outcome.result == VideoRenderer::RenderResult::rendered) {
      (*impl_->stream)->set_has_frame(true);
      ClearReceiving(**impl_->stream);
      result.width = outcome.width;
      result.height = outcome.height;
      impl_->MarkPresented(outcome.sequence);
      result.new_frames = presented_frames;
    } else if (outcome.result == VideoRenderer::RenderResult::empty) {
      (*impl_->stream)->set_has_frame(false);
    }
    return result;
  }
#elif !defined(__OHOS__)
  auto* opengl_renderer =
      dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get());
  VideoRenderer::RenderOutcome outcome;
  bool pending_gl_upload = false;
  {
    std::lock_guard lock(impl_->gl_mutex);
    outcome = impl_->gl_last_outcome;
    result.new_frames = std::exchange(impl_->gl_presented_since_sync, 0);
    pending_gl_upload = impl_->gl_pending_sequence &&
                        impl_->gl_pending_sequence == frame.sequence;
  }
  if (pending_gl_upload) {
    (*impl_->stream)->window().request_redraw_now();
    return result;
  }
  if (opengl_renderer && opengl_renderer->IsReady()) {
#if defined(_WIN32)
    impl_->EnsureWindowsDirectScanoutAttached();
    const bool win_visible = (*impl_->stream)->window().is_visible() &&
                             !(*impl_->stream)->window().is_minimized();
    impl_->SyncWindowsD3D11Ui(opengl_renderer, win_visible);
    const bool d3d_active = opengl_renderer->IsD3D11PresentationActive();
    const bool exited_d3d = impl_->d3d11_was_active && !d3d_active;
    impl_->d3d11_was_active = d3d_active;
    if (exited_d3d) {
      std::lock_guard lock(impl_->gl_mutex);
      impl_->gl_requested_sequence = 0;
      impl_->gl_redraw_pending = true;
    }
    if (d3d_active) {
      if (!(*impl_->stream)->get_native_video_enabled()) {
        (*impl_->stream)->set_native_video_enabled(true);
      }
      int d3d_presented = 0;
      const auto d3d_outcome =
          opengl_renderer->PollDirectScanoutOutcome(&d3d_presented);
      result.new_frames += d3d_presented;
      if (d3d_outcome.result == VideoRenderer::RenderResult::rendered) {
        (*impl_->stream)->set_has_frame(true);
        ClearReceiving(**impl_->stream);
        result.width = d3d_outcome.width;
        result.height = d3d_outcome.height;
      }
      return result;
    }
#endif
    bool needs_redraw = opengl_renderer->SetSelectedStream(impl_->remote_id);
    if (!(*impl_->stream)->get_native_video_enabled()) {
      (*impl_->stream)->set_native_video_enabled(true);
      needs_redraw = true;
    }

    const bool has_frame =
        outcome.result == VideoRenderer::RenderResult::rendered;
    (*impl_->stream)->set_has_frame(has_frame);
    if (has_frame) {
      ClearReceiving(**impl_->stream);
      result.width = outcome.width;
      result.height = outcome.height;
    }
    // A rendering acknowledgement also schedules Present(). Do not draw the
    // same video again solely to acknowledge it, especially for low-FPS peers,
    // unless an unconsumed frame or deferred/invalidated redraw is still pending.
    bool should_redraw =
        needs_redraw || opengl_renderer->HasPendingFrame(impl_->remote_id);
    {
      std::lock_guard lock(impl_->gl_mutex);
      if (should_redraw || impl_->gl_redraw_pending ||
          impl_->gl_requested_sequence != frame.sequence) {
        impl_->gl_requested_sequence = frame.sequence;
        should_redraw = true;
      }
    }
    if (should_redraw) {
      (*impl_->stream)->window().request_redraw_now();
    }
    return result;
  }
  if ((*impl_->stream)->get_native_video_enabled()) {
    (*impl_->stream)->set_native_video_enabled(false);
    (*impl_->stream)->set_has_frame(false);
    (*impl_->stream)->set_frame(slint::Image{});
    impl_->displayed_frame_sequence = 0;
    impl_->seeded_frame_sequence = 0;
    std::lock_guard lock(impl_->gl_mutex);
    impl_->gl_redraw_pending = false;
  }
  if (!frame.nv12 && impl_->gl_use_pixel_buffers) {
    // Native submissions intentionally release the session's CPU buffers.
    // Recover the retained frame so even a static remote desktop can switch
    // immediately; subsequent decode callbacks will supply CPU frames.
    auto pixels = std::make_shared<std::vector<unsigned char>>();
    if (impl_->renderer->CopyLatestNv12(impl_->remote_id, pixels.get(),
                                      &frame.width, &frame.height)) {
      frame.nv12 = std::move(pixels);
    }
  }
#endif

  const size_t nv12_size =
      static_cast<size_t>(frame.width) * frame.height * 3 / 2;
  if (!frame.nv12 || frame.width <= 0 || frame.height <= 0 ||
      frame.nv12->size() < nv12_size) {
    (*impl_->stream)->set_has_frame(false);
    return result;
  }
  if (impl_->displayed_frame_sequence == frame.sequence) {
    return result;
  }

  const auto window_size = (*impl_->stream)->window().size();
  const VideoRenderSize render_size = FitVideoToRenderArea(
      frame.width, frame.height, static_cast<int>(window_size.width),
      static_cast<int>(window_size.height));
  const uint8_t* y_plane = frame.nv12->data();
  const uint8_t* uv_plane =
      frame.nv12->data() + static_cast<size_t>(frame.width) * frame.height;
  int output_width = frame.width;
  int output_height = frame.height;

  if (render_size.width > 0 && render_size.height > 0 &&
      (render_size.width != frame.width ||
       render_size.height != frame.height)) {
    const size_t scaled_nv12_size =
        static_cast<size_t>(render_size.width) * render_size.height * 3 / 2;
    impl_->scaled_video_frame.resize(scaled_nv12_size);
    uint8_t* scaled_y = impl_->scaled_video_frame.data();
    uint8_t* scaled_uv =
        scaled_y + static_cast<size_t>(render_size.width) * render_size.height;
    if (ScaleNv12ViaI420(y_plane, frame.width, uv_plane, frame.width,
                         frame.width, frame.height, scaled_y, render_size.width,
                         scaled_uv, render_size.width, render_size.width,
                         render_size.height, libyuv::kFilterBox,
                         &impl_->scaled_video_frame_scratch) == 0) {
      y_plane = scaled_y;
      uv_plane = scaled_uv;
      output_width = render_size.width;
      output_height = render_size.height;
    }
  }

#if !defined(__APPLE__) && !defined(__OHOS__)
  uint32_t texture_id = 0;
  {
    std::lock_guard lock(impl_->gl_mutex);
    texture_id = impl_->gl_use_pixel_buffers ? 0 : impl_->gl_texture;
  }
  if (texture_id != 0) {
    impl_->gl_conversion_frame.resize(static_cast<size_t>(output_width) *
                                      output_height * 4);
    if (libyuv::NV12ToABGR(y_plane, output_width, uv_plane, output_width,
                           impl_->gl_conversion_frame.data(), output_width * 4,
                           output_width, output_height) != 0) {
      return result;
    }
    {
      std::lock_guard lock(impl_->gl_mutex);
      if (impl_->gl_texture == 0) {
        return result;
      }
      texture_id = impl_->gl_texture;
      impl_->gl_pending_frame.swap(impl_->gl_conversion_frame);
      impl_->gl_pending_size = {output_width, output_height};
      // BeforeRendering can consume only the latest queued upload.
      impl_->gl_pending_sequence = frame.sequence;
      impl_->gl_pending_timing = frame.timing;
    }
    const VideoRenderSize output_size{output_width, output_height};
    if (impl_->gl_image_size != output_size) {
      (*impl_->stream)
          ->set_frame(slint::Image::create_from_borrowed_gl_2d_rgba_texture(
              texture_id,
              slint::Size<uint32_t>{static_cast<uint32_t>(output_width),
                                    static_cast<uint32_t>(output_height)}));
      impl_->gl_image_size = output_size;
    }
    (*impl_->stream)->set_has_frame(true);
    ClearReceiving(**impl_->stream);
    (*impl_->stream)->window().request_redraw_now();
    result.width = frame.width;
    result.height = frame.height;
    return result;
  }
#endif

  slint::SharedPixelBuffer<slint::Rgb8Pixel> pixels(output_width,
                                                    output_height);
  if (libyuv::NV12ToRAW(y_plane, output_width, uv_plane, output_width,
                        reinterpret_cast<uint8_t*>(pixels.begin()),
                        output_width * 3, output_width, output_height) != 0) {
    return result;
  }

  (*impl_->stream)->set_frame(slint::Image(std::move(pixels)));
#if defined(_WIN32) || (defined(__linux__) && !defined(__OHOS__))
  (*impl_->stream)->window().request_redraw_now();
#endif
  frame.timing.MarkSubmitted();
  (*impl_->stream)->set_has_frame(true);
  ClearReceiving(**impl_->stream);
  result.width = frame.width;
  result.height = frame.height;
  result.new_frames += impl_->MarkPresented(frame.sequence);
  return result;
}

template <typename Window>
void SlintVideoPresenter<Window>::Detach() {
  impl_->control_handle_overlay = {};
  impl_->renderer->SetControlHandleOverlay({});
  impl_->renderer->SetSelectedStream({});
#if defined(__APPLE__)
  if (auto* metal_renderer =
          dynamic_cast<MacMetalVideoRenderer*>(impl_->renderer.get())) {
    metal_renderer->Detach();
  }
  impl_->attachment_attempts = 0;
  impl_->skip_attachment_once = false;
#elif defined(_WIN32)
  if (auto* opengl_renderer =
          dynamic_cast<OpenGlVideoRenderer*>(impl_->renderer.get())) {
    opengl_renderer->DetachDirectScanoutHost();
  }
  impl_->d3d11_attached = false;
  impl_->d3d11_was_active = false;
  impl_->d3d11_windowed_allowed = false;
  impl_->d3d11_windowed_rect_override = {};
#endif
  impl_->stream = nullptr;
  impl_->dirty_callback = {};
}

template class SlintVideoPresenter<ui::StreamWindow>;
template class SlintVideoPresenter<ui::DisplayWindow>;

}  // namespace crossdesk
