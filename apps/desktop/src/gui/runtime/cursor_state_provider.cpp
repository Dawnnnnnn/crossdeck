#include "runtime/cursor_state_provider.h"

#include <remote_action.h>
#include <remote_app_protocol.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

#include "platform/window_drag.h"
#include "runtime/remote_app_runtime.h"

namespace crossdesk {
namespace {

struct RecordedHostCursorPoint {
  std::mutex mutex;
  double x = 0.0;
  double y = 0.0;
  bool valid = false;
  // Snapshot of the host cursor state sampled with desktop software-cursor
  // embedding ignored, so show_cursor == false channels (RemoteApp) never
  // inherit CursorRenderMode::embedded from the primary desktop capturer.
  bool has_non_embedded = false;
  bool non_embedded_visible = false;
  CursorRenderMode non_embedded_render_mode = CursorRenderMode::unknown;
  RemoteCursorShape non_embedded_shape = RemoteCursorShape::none;
  CursorHiddenReason non_embedded_hidden_reason =
      CursorHiddenReason::unspecified;
};

RecordedHostCursorPoint& HostCursorPointStore() {
  static RecordedHostCursorPoint store;
  return store;
}

#if defined(_WIN32)
void RecordHostNonEmbeddedCursorState(bool has_state,
                                      const CursorState& state) {
  auto& store = HostCursorPointStore();
  std::lock_guard lock(store.mutex);
  store.has_non_embedded = has_state;
  if (has_state) {
    store.non_embedded_visible = state.visible;
    store.non_embedded_render_mode = state.render_mode;
    store.non_embedded_shape = state.shape;
    store.non_embedded_hidden_reason = state.hidden_reason;
  } else {
    store.non_embedded_visible = false;
    store.non_embedded_render_mode = CursorRenderMode::unknown;
    store.non_embedded_shape = RemoteCursorShape::none;
    store.non_embedded_hidden_reason = CursorHiddenReason::unspecified;
  }
}
#endif

}  // namespace

void RecordHostCursorScreenPoint(double screen_x, double screen_y, bool valid) {
  auto& store = HostCursorPointStore();
  std::lock_guard lock(store.mutex);
  store.x = screen_x;
  store.y = screen_y;
  store.valid = valid && std::isfinite(screen_x) && std::isfinite(screen_y);
}

bool MapHostCursorStateToRemoteApp(
    const std::vector<DisplayInfo>& displays,
    const RemoteAppFrameGeometry& geometry, CursorState* state,
    std::optional<std::pair<double, double>> explicit_screen_point) {
  if (!state) return false;

  double screen_x = 0.0;
  double screen_y = 0.0;
  bool have_screen = false;
  double source_display_height = 0.0;

  if (explicit_screen_point) {
    screen_x = explicit_screen_point->first;
    screen_y = explicit_screen_point->second;
    have_screen = std::isfinite(screen_x) && std::isfinite(screen_y);
  } else {
    {
      auto& store = HostCursorPointStore();
      std::lock_guard lock(store.mutex);
      if (store.valid) {
        screen_x = store.x;
        screen_y = store.y;
        have_screen = true;
      }
    }
    if (state->position_valid && state->display_id >= 0 &&
        state->display_id < static_cast<int>(displays.size())) {
      const auto& d = displays[static_cast<std::size_t>(state->display_id)];
      if (d.width > 0 && d.height > 0) {
        source_display_height = static_cast<double>(d.height);
        if (!have_screen) {
          screen_x = static_cast<double>(d.left) +
                     static_cast<double>(state->x) * static_cast<double>(d.width);
          screen_y = static_cast<double>(d.top) +
                     static_cast<double>(state->y) * static_cast<double>(d.height);
          have_screen = std::isfinite(screen_x) && std::isfinite(screen_y);
        }
      }
    }
  }

  if (!have_screen) {
    state->position_valid = false;
    state->display_id = 0;
    state->visual_offset_x = 0.0f;
    state->visual_offset_y = 0.0f;
    return false;
  }

  RemoteAppCursorMapping mapping{};
  if (!MapScreenCursorToWindow(screen_x, screen_y, geometry, &mapping)) {
    state->position_valid = false;
    state->display_id = 0;
    state->visual_offset_x = 0.0f;
    state->visual_offset_y = 0.0f;
    return false;
  }

  double eff_left = 0.0;
  double eff_top = 0.0;
  double eff_width = 0.0;
  double eff_height = 0.0;
  if (ResolveRemoteAppEffectiveRect(geometry, &eff_left, &eff_top, &eff_width,
                                    &eff_height) &&
      eff_height > 0.0 && source_display_height > 0.0) {
    state->visual_offset_y = static_cast<float>(
        static_cast<double>(state->visual_offset_y) *
        (source_display_height / eff_height));
  } else {
    state->visual_offset_x = 0.0f;
    state->visual_offset_y = 0.0f;
  }

  state->display_id = 0;
  state->position_valid = mapping.inside;
  state->x = mapping.x;
  state->y = mapping.y;

  // RemoteApp window capture runs with show_cursor == false, so the host
  // cursor is never baked into its video frames. Ignore the primary desktop's
  // CursorRenderMode::embedded state so the native controller cursor does not
  // disappear when the primary desktop falls back to software-embedded cursor.
  if (state->render_mode == CursorRenderMode::embedded) {
    bool applied_snapshot = false;
    {
      auto& store = HostCursorPointStore();
      std::lock_guard lock(store.mutex);
      if (store.has_non_embedded &&
          store.non_embedded_render_mode != CursorRenderMode::embedded &&
          store.non_embedded_render_mode != CursorRenderMode::unknown) {
        state->render_mode = store.non_embedded_render_mode;
        state->visible = store.non_embedded_visible;
        state->shape = store.non_embedded_shape;
        state->hidden_reason = store.non_embedded_hidden_reason;
        applied_snapshot = true;
      }
    }
    if (!applied_snapshot) {
      state->render_mode = CursorRenderMode::separate;
      state->visible = true;
      if (state->shape == RemoteCursorShape::none) {
        state->shape = RemoteCursorShape::default_cursor;
      }
      state->hidden_reason = CursorHiddenReason::unspecified;
    }
  }
  return true;
}

}  // namespace crossdesk

#if defined(_WIN32)

#include <windows.h>

#include "platform/windows/input/windows_cursor_state.h"
#include "platform/windows/input/windows_cursor_image.h"
#include "platform/windows/screen_capturer/captured_cursor_state.h"
#include "platform/windows/screen_capturer/secure_desktop_cursor_state.h"
#include "runtime/cursor_position.h"

namespace crossdesk {

struct CursorStateProvider::Impl {
  WindowsCursorState cursor;
  HCURSOR last_handle = nullptr;
  std::shared_ptr<const CapturedCursorImage> bitmap;
};

CursorStateProvider::CursorStateProvider() : impl_(std::make_unique<Impl>()) {}
CursorStateProvider::~CursorStateProvider() = default;

bool CursorStateProvider::Sample(const std::vector<DisplayInfo>& displays,
                                 int preferred_display, CursorState* state,
                                 std::shared_ptr<const CapturedCursorImage>* bitmap) {
  if (bitmap) bitmap->reset();
  if (!state) return false;

  SecureDesktopCursorSnapshot secure_cursor{};
  if (SharedSecureDesktopCursorState().Get(&secure_cursor)) {
    RecordHostNonEmbeddedCursorState(false, {});
    if (!secure_cursor.valid) {
      state->hidden_reason = CursorHiddenReason::secure_desktop_pending;
      return false;
    }
    state->seq = 0;
    RecordHostCursorScreenPoint(secure_cursor.x, secure_cursor.y, true);
    NormalizeCursorPosition(secure_cursor.x, secure_cursor.y, displays,
                            preferred_display, state);
    state->visible = secure_cursor.visible != 0;
    state->render_mode = static_cast<CursorRenderMode>(secure_cursor.render_mode);
    state->hidden_reason =
        static_cast<CursorHiddenReason>(secure_cursor.hidden_reason);
    state->shape = state->visible
                       ? static_cast<RemoteCursorShape>(secure_cursor.shape)
                       : RemoteCursorShape::none;
    return true;
  }

  CURSORINFO info{};
  info.cbSize = sizeof(info);
  if (!GetCursorInfo(&info)) return false;

  state->seq = 0;
  RecordHostCursorScreenPoint(info.ptScreenPos.x, info.ptScreenPos.y, true);
  NormalizeCursorPosition(info.ptScreenPos.x, info.ptScreenPos.y, displays,
                          preferred_display, state);
  void* cursor_monitor = state->position_valid
                             ? displays[state->display_id].handle
                             : nullptr;
  // The controller sees the last delivered frame. A newer DXGI pointer update
  // can arrive before the desktop pixels reflecting it.
  const bool embedded = SharedCapturedCursorState().IsEmbedded(cursor_monitor);
  impl_->cursor.Sample(info, embedded, state);
  if (embedded) {
    CursorState non_embedded = *state;
    impl_->cursor.Sample(info, false, &non_embedded);
    RecordHostNonEmbeddedCursorState(true, non_embedded);
  } else {
    RecordHostNonEmbeddedCursorState(true, *state);
  }
  if (bitmap && state->visible && info.hCursor) {
    if (info.hCursor != impl_->last_handle) {
      impl_->last_handle = info.hCursor;
      impl_->bitmap = ReadWindowsCursorImage(info.hCursor);
    }
    *bitmap = impl_->bitmap;
  }
  return true;
}

}  // namespace crossdesk

#elif (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#include <unistd.h>

#include <string>

#include "linux_cursor_shape.h"
#include "linux_pointer_presence.h"
#include "platform.h"
#include "shared_cursor_state.h"
#include "runtime/cursor_position.h"
#include "x11_error_trap.h"

namespace crossdesk {
namespace {

bool CursorHasVisiblePixel(const XFixesCursorImage& image) {
  const size_t pixel_count =
      static_cast<size_t>(image.width) * static_cast<size_t>(image.height);
  for (size_t index = 0; index < pixel_count; ++index) {
    if (((image.pixels[index] >> 24U) & 0xffU) != 0) return true;
  }
  return false;
}

}  // namespace

struct CursorStateProvider::Impl {
  const bool wayland = IsWaylandSession();
  Display* display = XOpenDisplay(nullptr);
  LinuxPointerPresence pointer_presence;
  unsigned long cursor_serial = 0;
  bool has_cursor_serial = false;
  std::shared_ptr<const CapturedCursorImage> bitmap;

  ~Impl() {
    if (display) XCloseDisplay(display);
  }
};

CursorStateProvider::CursorStateProvider() : impl_(std::make_unique<Impl>()) {}
CursorStateProvider::~CursorStateProvider() = default;

bool CursorStateProvider::Sample(const std::vector<DisplayInfo>& displays,
                                 int preferred_display, CursorState* state,
                                 std::shared_ptr<const CapturedCursorImage>* bitmap) {
  if (bitmap) bitmap->reset();
  if (!state || !impl_) return false;
  *state = {};
  ResetCursorPosition(state);

  SharedCursorState shared{};
  if (impl_->wayland && GetSharedCursorState(&shared)) {
    RecordHostCursorScreenPoint(0.0, 0.0, false);
    // XWayland only knows about X11 surfaces, not the captured Wayland
    // desktop. Missing native metadata must remain an unavailable sample.
    state->visible = shared.visible;
    state->shape = shared.shape;
    if (bitmap) *bitmap = shared.bitmap;
    state->render_mode = shared.render_mode;
    state->hidden_reason = shared.hidden_reason;
    // The portal's native stream can occupy a different slot after a
    // backend switch. Its coordinates are already local to that stream.
    if (shared.position.display_handle) {
      for (size_t i = 0; i < displays.size(); ++i) {
        const auto& display = displays[i];
        if (display.handle != shared.position.display_handle ||
            display.width <= 0 || display.height <= 0) {
          continue;
        }
        state->display_id = static_cast<int>(i);
        state->x = shared.position.x;
        state->y = shared.position.y;
        state->position_valid = true;
        break;
      }
    }
    if (state->render_mode == CursorRenderMode::hidden &&
        impl_->pointer_presence.NoPointingDevice(nullptr, true)) {
      state->hidden_reason = CursorHiddenReason::no_pointing_device;
    }
    return state->render_mode != CursorRenderMode::unknown;
  }

  // Linux may use X11 capture even in a Wayland session. Only an active
  // portal publishes shared state; preserve X11 sampling for that backend.
  if (!impl_->display) return false;

  XFixesCursorImage* image = XFixesGetCursorImage(impl_->display);
  if (!image) return false;

  const std::string name = image->name ? image->name : "";

  state->seq = 0;
  state->visible = CursorHasVisiblePixel(*image);
  state->shape = state->visible ? ShapeFromLinuxCursorName(name)
                                : RemoteCursorShape::none;
  state->render_mode = state->visible ? CursorRenderMode::separate
                                      : CursorRenderMode::hidden;
  state->hidden_reason = state->visible ? CursorHiddenReason::unspecified
      : impl_->pointer_presence.NoPointingDevice(impl_->display, false)
          ? CursorHiddenReason::no_pointing_device
          : CursorHiddenReason::system_hidden;
  RecordHostCursorScreenPoint(image->x, image->y, true);
  NormalizeCursorPosition(image->x, image->y, displays, preferred_display,
                          state);
  if (bitmap && state->visible) {
    if (!impl_->has_cursor_serial || image->cursor_serial != impl_->cursor_serial) {
      impl_->cursor_serial = image->cursor_serial;
      impl_->has_cursor_serial = true;
      impl_->bitmap.reset();
      if (image->width > 0 && image->height > 0 &&
          image->width <= kMaxCursorImageEdge && image->height <= kMaxCursorImageEdge) {
        auto captured = std::make_shared<CapturedCursorImage>();
        captured->width = image->width;
        captured->height = image->height;
        captured->hotspot_x = std::min(image->xhot, image->width);
        captured->hotspot_y = std::min(image->yhot, image->height);
        const size_t count = size_t(image->width) * image->height;
        captured->rgba.resize(count * 4);
        for (size_t i = 0; i < count; ++i)
          WriteStraightCursorPixel(captured->rgba.data() + i * 4, uint32_t(image->pixels[i]));
        impl_->bitmap = std::move(captured);
      }
    }
    *bitmap = impl_->bitmap;
  }
  XFree(image);
  return true;
}

namespace {

bool X11SupportsMoveResizeAtom(Display* display) {
  if (!display) return false;
  ScopedX11ErrorTrap trap(display);
  const Atom supported = XInternAtom(display, "_NET_SUPPORTED", True);
  const Atom move_resize = XInternAtom(display, "_NET_WM_MOVERESIZE", True);
  if (supported == None || move_resize == None) return false;

  Atom type = None;
  int format = 0;
  unsigned long count = 0;
  unsigned long remaining = 0;
  unsigned char* data = nullptr;
  const int result = XGetWindowProperty(
      display, DefaultRootWindow(display), supported, 0, 1024, False, XA_ATOM,
      &type, &format, &count, &remaining, &data);
  bool found = false;
  if (result == Success && type == XA_ATOM && format == 32 && data) {
    const auto* atoms = reinterpret_cast<const Atom*>(data);
    found = std::find(atoms, atoms + count, move_resize) != atoms + count;
  }
  if (data) XFree(data);
  return found && trap.FinishAfterReply() == 0;
}

bool X11WindowOwnedBySelf(Display* display, ::Window window) {
  if (!display || !window) return false;
  const Atom pid_atom = XInternAtom(display, "_NET_WM_PID", True);
  if (pid_atom == None) return false;
  Atom type = None;
  int format = 0;
  unsigned long count = 0;
  unsigned long remaining = 0;
  unsigned char* data = nullptr;
  const int status = XGetWindowProperty(display, window, pid_atom, 0, 1, False,
                                        XA_CARDINAL, &type, &format, &count,
                                        &remaining, &data);
  bool owned = false;
  if (status == Success && type == XA_CARDINAL && format == 32 && count == 1 &&
      data) {
    owned = (*reinterpret_cast<const unsigned long*>(data) ==
             static_cast<unsigned long>(getpid()));
  }
  if (data) XFree(data);
  return owned;
}

::Window ResolveX11ResizeWindow(Display* display, ::Window root, int root_x,
                                int root_y) {
  const Atom stacking_atom =
      XInternAtom(display, "_NET_CLIENT_LIST_STACKING", True);
  if (stacking_atom != None) {
    Atom type = None;
    int format = 0;
    unsigned long count = 0;
    unsigned long remaining = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(display, root, stacking_atom, 0, 4096, False,
                           XA_WINDOW, &type, &format, &count, &remaining,
                           &data) == Success &&
        type == XA_WINDOW && format == 32 && data) {
      const auto* windows = reinterpret_cast<const ::Window*>(data);
      for (unsigned long i = count; i > 0; --i) {
        const ::Window candidate = windows[i - 1];
        if (!X11WindowOwnedBySelf(display, candidate)) continue;
        XWindowAttributes attr{};
        if (!XGetWindowAttributes(display, candidate, &attr) ||
            attr.map_state != IsViewable) {
          continue;
        }
        int wx = 0;
        int wy = 0;
        ::Window child = None;
        if (!XTranslateCoordinates(display, candidate, root, 0, 0, &wx, &wy,
                                   &child)) {
          continue;
        }
        constexpr int kEdgeTolerance = 8;
        if (root_x >= wx - kEdgeTolerance &&
            root_x <= wx + attr.width + kEdgeTolerance &&
            root_y >= wy - kEdgeTolerance &&
            root_y <= wy + attr.height + kEdgeTolerance) {
          XFree(data);
          return candidate;
        }
      }
    }
    if (data) XFree(data);
  }

  const Atom active_atom = XInternAtom(display, "_NET_ACTIVE_WINDOW", True);
  if (active_atom != None) {
    Atom type = None;
    int format = 0;
    unsigned long count = 0;
    unsigned long remaining = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(display, root, active_atom, 0, 1, False, XA_WINDOW,
                           &type, &format, &count, &remaining,
                           &data) == Success &&
        type == XA_WINDOW && format == 32 && count == 1 && data) {
      const ::Window active = *reinterpret_cast<const ::Window*>(data);
      XFree(data);
      if (active && X11WindowOwnedBySelf(display, active)) return active;
    } else if (data) {
      XFree(data);
    }
  }
  return 0;
}

}  // namespace

bool SupportsX11WindowResize(void* opaque_x11_display) {
  Display* display = static_cast<Display*>(opaque_x11_display);
  Display* owned_display = nullptr;
  if (!display) {
    owned_display = XOpenDisplay(nullptr);
    display = owned_display;
  }
  if (!display) return false;
  const bool supported = X11SupportsMoveResizeAtom(display);
  if (owned_display) XCloseDisplay(owned_display);
  return supported;
}

bool StartX11WindowResize(int direction, void* opaque_x11_display,
                          std::uint64_t x11_window) {
  if (!IsValidX11ResizeDirection(direction)) return false;

  Display* display = static_cast<Display*>(opaque_x11_display);
  Display* owned_display = nullptr;
  if (!display) {
    owned_display = XOpenDisplay(nullptr);
    display = owned_display;
  }
  if (!display) return false;

  auto close_owned = [&] {
    if (owned_display) {
      XCloseDisplay(owned_display);
      owned_display = nullptr;
    }
  };

  if (!X11SupportsMoveResizeAtom(display)) {
    close_owned();
    return false;
  }

  ScopedX11ErrorTrap trap(display);
  const ::Window root = DefaultRootWindow(display);
  const Atom move_resize_atom =
      XInternAtom(display, "_NET_WM_MOVERESIZE", True);
  if (move_resize_atom == None) {
    close_owned();
    return false;
  }

  ::Window ret_root = None;
  ::Window ret_child = None;
  int root_x = 0;
  int root_y = 0;
  int win_x = 0;
  int win_y = 0;
  unsigned int mask = 0;
  if (!XQueryPointer(display, root, &ret_root, &ret_child, &root_x, &root_y,
                     &win_x, &win_y, &mask)) {
    close_owned();
    return false;
  }

  const ::Window target =
      x11_window != 0 ? static_cast<::Window>(x11_window)
                      : ResolveX11ResizeWindow(display, root, root_x, root_y);
  if (!target) {
    close_owned();
    return false;
  }

  // Release any implicit passive pointer grab before handing resize to the WM.
  XUngrabPointer(display, CurrentTime);

  XEvent event{};
  event.xclient.type = ClientMessage;
  event.xclient.window = target;
  event.xclient.message_type = move_resize_atom;
  event.xclient.format = 32;
  event.xclient.data.l[0] = root_x;
  event.xclient.data.l[1] = root_y;
  event.xclient.data.l[2] = direction;
  event.xclient.data.l[3] = Button1;
  event.xclient.data.l[4] = 1;  // Source indication: normal application.

  const Status sent = XSendEvent(
      display, root, False,
      SubstructureRedirectMask | SubstructureNotifyMask, &event);
  XFlush(display);
  const bool ok = (sent != 0) && (trap.SyncAndGetError() == 0);
  close_owned();
  return ok;
}

}  // namespace crossdesk

#endif
