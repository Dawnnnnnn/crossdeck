#include "screen_capturer_x11.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/shm.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <thread>

#include <display_stream_id.h>
#include "libyuv.h"
#include "platform.h"
#include "rd_log.h"
#include "x11_error_trap.h"

namespace crossdesk {

struct X11EwmhAtoms {
  Atom net_client_list_stacking = None;
  Atom net_client_list = None;
  Atom net_active_window = None;
  Atom net_wm_name = None;
  Atom utf8_string = None;
  Atom net_wm_pid = None;
  Atom net_wm_state = None;
  Atom net_wm_state_hidden = None;
  Atom net_wm_state_maximized_horz = None;
  Atom net_wm_state_maximized_vert = None;
  Atom net_wm_state_above = None;
  Atom net_wm_state_skip_taskbar = None;
  Atom net_wm_window_type = None;
  Atom net_wm_window_type_desktop = None;
  Atom net_wm_window_type_dock = None;
  Atom net_wm_window_type_toolbar = None;
  Atom net_wm_window_type_menu = None;
  Atom net_wm_window_type_splash = None;
  Atom net_wm_window_type_notification = None;
  Atom net_wm_window_type_tooltip = None;
  Atom net_wm_window_type_popup_menu = None;
  Atom net_wm_window_type_dropdown_menu = None;
  Atom net_close_window = None;

  explicit X11EwmhAtoms(Display* dpy) {
    if (!dpy) return;
    net_client_list_stacking =
        XInternAtom(dpy, "_NET_CLIENT_LIST_STACKING", False);
    net_client_list = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
    net_active_window = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    net_wm_name = XInternAtom(dpy, "_NET_WM_NAME", False);
    utf8_string = XInternAtom(dpy, "UTF8_STRING", False);
    net_wm_pid = XInternAtom(dpy, "_NET_WM_PID", False);
    net_wm_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    net_wm_state_hidden = XInternAtom(dpy, "_NET_WM_STATE_HIDDEN", False);
    net_wm_state_maximized_horz =
        XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    net_wm_state_maximized_vert =
        XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    net_wm_state_above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
    net_wm_state_skip_taskbar =
        XInternAtom(dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
    net_wm_window_type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    net_wm_window_type_desktop =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    net_wm_window_type_dock =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    net_wm_window_type_toolbar =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_TOOLBAR", False);
    net_wm_window_type_menu =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_MENU", False);
    net_wm_window_type_splash =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_SPLASH", False);
    net_wm_window_type_notification =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_NOTIFICATION", False);
    net_wm_window_type_tooltip =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_TOOLTIP", False);
    net_wm_window_type_popup_menu =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
    net_wm_window_type_dropdown_menu =
        XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", False);
    net_close_window = XInternAtom(dpy, "_NET_CLOSE_WINDOW", False);
  }
};

namespace {

void MarkOutputUnavailable(DisplayInfo& output) {
  output.width = output.height = 0;
  output.right = output.left;
  output.bottom = output.top;
}

int ClampX11Coord(int value) {
  return std::clamp(value, kMinRemoteAppCoord, kMaxRemoteAppCoord);
}

int ClampX11Dimension(int value) {
  return std::clamp(value, 0, kMaxRemoteAppDimension);
}

struct ScopedX11Display {
  Display* display = nullptr;
  Window root = 0;

  ScopedX11Display() {
    if (IsWaylandSession()) return;
    display = XOpenDisplay(nullptr);
    if (display) root = DefaultRootWindow(display);
  }
  ~ScopedX11Display() {
    if (display) XCloseDisplay(display);
  }
  ScopedX11Display(const ScopedX11Display&) = delete;
  ScopedX11Display& operator=(const ScopedX11Display&) = delete;
};

std::vector<Atom> ReadAtomListProperty(Display* dpy, Window win, Atom prop) {
  std::vector<Atom> atoms;
  if (!dpy || win == None || prop == None) return atoms;
  Atom actual_type = None;
  int actual_format = 0;
  unsigned long count = 0;
  unsigned long bytes_after = 0;
  unsigned char* data = nullptr;
  if (XGetWindowProperty(dpy, win, prop, 0, 64, False, XA_ATOM, &actual_type,
                         &actual_format, &count, &bytes_after,
                         &data) == Success &&
      data) {
    if (actual_type == XA_ATOM && actual_format == 32) {
      const auto* raw = reinterpret_cast<const unsigned long*>(data);
      atoms.reserve(count);
      for (unsigned long i = 0; i < count; ++i) {
        atoms.push_back(static_cast<Atom>(raw[i]));
      }
    }
    XFree(data);
  }
  return atoms;
}

bool HasAtom(const std::vector<Atom>& atoms, Atom target) {
  return target != None &&
         std::find(atoms.begin(), atoms.end(), target) != atoms.end();
}

bool IsX11WindowMaximized(const std::vector<Atom>& states,
                          const X11EwmhAtoms& atoms) {
  return HasAtom(states, atoms.net_wm_state_maximized_horz) &&
         HasAtom(states, atoms.net_wm_state_maximized_vert);
}

std::vector<Window> ReadWindowListProperty(Display* dpy, Window win,
                                           Atom prop) {
  std::vector<Window> windows;
  if (!dpy || win == None || prop == None) return windows;
  Atom actual_type = None;
  int actual_format = 0;
  unsigned long count = 0;
  unsigned long bytes_after = 0;
  unsigned char* data = nullptr;
  if (XGetWindowProperty(dpy, win, prop, 0, 1024, False, XA_WINDOW,
                         &actual_type, &actual_format, &count, &bytes_after,
                         &data) == Success &&
      data) {
    if (actual_type == XA_WINDOW && actual_format == 32) {
      const auto* raw = reinterpret_cast<const unsigned long*>(data);
      windows.reserve(count);
      for (unsigned long i = 0; i < count; ++i) {
        if (raw[i] != None) windows.push_back(static_cast<Window>(raw[i]));
      }
    }
    XFree(data);
  }
  return windows;
}

Window ReadActiveWindow(Display* dpy, Window root, const X11EwmhAtoms& atoms) {
  const auto list = ReadWindowListProperty(dpy, root, atoms.net_active_window);
  return list.empty() ? None : list[0];
}

uint32_t ReadWindowPid(Display* dpy, Window win, const X11EwmhAtoms& atoms) {
  if (!dpy || win == None || atoms.net_wm_pid == None) return 0;
  Atom actual_type = None;
  int actual_format = 0;
  unsigned long count = 0;
  unsigned long bytes_after = 0;
  unsigned char* data = nullptr;
  uint32_t pid = 0;
  if (XGetWindowProperty(dpy, win, atoms.net_wm_pid, 0, 1, False, XA_CARDINAL,
                         &actual_type, &actual_format, &count, &bytes_after,
                         &data) == Success &&
      data) {
    if (actual_type == XA_CARDINAL && actual_format == 32 && count >= 1) {
      const unsigned long raw_pid =
          *reinterpret_cast<const unsigned long*>(data);
      if (raw_pid <= static_cast<unsigned long>(
                         (std::numeric_limits<uint32_t>::max)())) {
        pid = static_cast<uint32_t>(raw_pid);
      }
    }
    XFree(data);
  }
  return pid;
}

std::string ReadStringProperty(Display* dpy, Window win, Atom prop,
                               Atom req_type, std::size_t max_bytes) {
  if (!dpy || win == None || prop == None) return {};
  Atom actual_type = None;
  int actual_format = 0;
  unsigned long count = 0;
  unsigned long bytes_after = 0;
  unsigned char* data = nullptr;
  std::string out;
  if (XGetWindowProperty(dpy, win, prop, 0, 256, False, req_type, &actual_type,
                         &actual_format, &count, &bytes_after,
                         &data) == Success &&
      data) {
    if (actual_format == 8 && count > 0) {
      out = SanitizeRemoteAppText(
          std::string_view(reinterpret_cast<const char*>(data),
                           static_cast<std::size_t>(count)),
          max_bytes);
    }
    XFree(data);
  }
  return out;
}

std::string ReadWindowTitle(Display* dpy, Window win,
                            const X11EwmhAtoms& atoms) {
  std::string title = ReadStringProperty(
      dpy, win, atoms.net_wm_name, atoms.utf8_string, kMaxRemoteAppTitleBytes);
  if (title.empty()) {
    title = ReadStringProperty(dpy, win, XA_WM_NAME, AnyPropertyType,
                               kMaxRemoteAppTitleBytes);
  }
  return title;
}

std::string ReadWindowAppName(Display* dpy, Window win) {
  if (!dpy || win == None) return {};
  Atom actual_type = None;
  int actual_format = 0;
  unsigned long count = 0;
  unsigned long bytes_after = 0;
  unsigned char* data = nullptr;
  std::string app_name;
  if (XGetWindowProperty(dpy, win, XA_WM_CLASS, 0, 128, False, XA_STRING,
                         &actual_type, &actual_format, &count, &bytes_after,
                         &data) == Success &&
      data) {
    if (actual_format == 8 && count > 0) {
      const char* raw = reinterpret_cast<const char*>(data);
      const std::size_t total = static_cast<std::size_t>(count);
      const void* sep = std::memchr(raw, '\0', total);
      std::string_view chosen;
      if (sep) {
        const auto first_len =
            static_cast<std::size_t>(static_cast<const char*>(sep) - raw);
        if (first_len + 1 < total) {
          const char* second = raw + first_len + 1;
          const std::size_t rem = total - first_len - 1;
          const void* sep2 = std::memchr(second, '\0', rem);
          const std::size_t second_len =
              sep2 ? static_cast<std::size_t>(static_cast<const char*>(sep2) -
                                              second)
                   : rem;
          if (second_len > 0) chosen = std::string_view(second, second_len);
        }
        if (chosen.empty() && first_len > 0) {
          chosen = std::string_view(raw, first_len);
        }
      } else {
        chosen = std::string_view(raw, total);
      }
      app_name = SanitizeRemoteAppText(chosen, kMaxRemoteAppNameBytes);
    }
    XFree(data);
  }
  return app_name;
}

bool IsExcludedX11WindowType(Display* dpy, Window win,
                             const X11EwmhAtoms& atoms) {
  const auto types = ReadAtomListProperty(dpy, win, atoms.net_wm_window_type);
  if (HasAtom(types, atoms.net_wm_window_type_desktop) ||
      HasAtom(types, atoms.net_wm_window_type_dock) ||
      HasAtom(types, atoms.net_wm_window_type_toolbar) ||
      HasAtom(types, atoms.net_wm_window_type_menu) ||
      HasAtom(types, atoms.net_wm_window_type_splash) ||
      HasAtom(types, atoms.net_wm_window_type_notification) ||
      HasAtom(types, atoms.net_wm_window_type_tooltip) ||
      HasAtom(types, atoms.net_wm_window_type_popup_menu) ||
      HasAtom(types, atoms.net_wm_window_type_dropdown_menu)) {
    return true;
  }
  const auto states = ReadAtomListProperty(dpy, win, atoms.net_wm_state);
  return HasAtom(states, atoms.net_wm_state_skip_taskbar);
}

bool SendRootClientMessage(Display* dpy, Window root, Window target,
                           Atom message_type, long d0, long d1, long d2,
                           long d3, long d4) {
  if (!dpy || root == None || target == None || message_type == None) {
    return false;
  }
  XEvent ev{};
  ev.xclient.type = ClientMessage;
  ev.xclient.serial = 0;
  ev.xclient.send_event = True;
  ev.xclient.display = dpy;
  ev.xclient.window = target;
  ev.xclient.message_type = message_type;
  ev.xclient.format = 32;
  ev.xclient.data.l[0] = d0;
  ev.xclient.data.l[1] = d1;
  ev.xclient.data.l[2] = d2;
  ev.xclient.data.l[3] = d3;
  ev.xclient.data.l[4] = d4;
  return XSendEvent(dpy, root, False,
                    SubstructureRedirectMask | SubstructureNotifyMask,
                    &ev) != 0;
}

bool QueryX11WindowEntry(Display* dpy, Window root, Window win,
                         Window active_win, const X11EwmhAtoms& atoms,
                         const XWindowAttributes& root_attr,
                         RemoteAppWindowInfo* out_info) {
  if (!dpy || win == None || !out_info) return false;
  XWindowAttributes attr{};
  int rx = 0;
  int ry = 0;
  Window child = None;
  int err = 0;
  {
    ScopedX11ErrorTrap trap(dpy);
    const Status got_attr = XGetWindowAttributes(dpy, win, &attr);
    const Bool translated =
        got_attr ? XTranslateCoordinates(dpy, win, root, 0, 0, &rx, &ry, &child)
                 : False;
    err = trap.SyncAndGetError();
    if (!got_attr || !translated || err != 0) return false;
  }
  if (attr.c_class == InputOnly || attr.override_redirect) return false;

  const auto states = ReadAtomListProperty(dpy, win, atoms.net_wm_state);
  const bool hidden = HasAtom(states, atoms.net_wm_state_hidden) ||
                      attr.map_state != IsViewable;
  const bool maximized = !hidden && IsX11WindowMaximized(states, atoms);
  const bool topmost = HasAtom(states, atoms.net_wm_state_above);

  int left = rx;
  int top = ry;
  int width = attr.width;
  int height = attr.height;
  if (!hidden) {
    const int cl = std::max(0, rx);
    const int ct = std::max(0, ry);
    const int cr = std::min(root_attr.width, rx + attr.width);
    const int cb = std::min(root_attr.height, ry + attr.height);
    left = cl;
    top = ct;
    width = std::max(0, cr - cl);
    height = std::max(0, cb - ct);
    if (width < 2 || height < 2) return false;
  }

  std::string title = ReadWindowTitle(dpy, win, atoms);
  std::string app_name = ReadWindowAppName(dpy, win);
  if (title.empty() && app_name.empty()) return false;
  if (title.empty()) title = app_name;

  RemoteAppWindowInfo info{};
  info.window_id = static_cast<uint64_t>(win);
  info.title = std::move(title);
  info.app_name = std::move(app_name);
  info.pid = ReadWindowPid(dpy, win, atoms);
  info.left = ClampX11Coord(left);
  info.top = ClampX11Coord(top);
  info.width = ClampX11Dimension(width);
  info.height = ClampX11Dimension(height);
  info.minimized = hidden;
  info.active = (!hidden && active_win != None && win == active_win);
  info.topmost = topmost;
  info.maximized = maximized;
  if (!ValidateRemoteAppWindowInfo(info)) return false;
  *out_info = std::move(info);
  return true;
}
}  // namespace

struct ScreenCapturerX11::SharedImage {
  Display* display;
  XShmSegmentInfo segment{};
  XImage* image = nullptr;
  bool attached = false;

  explicit SharedImage(Display* display) : display(display) {}
  ~SharedImage() {
    if (attached) XShmDetach(display, &segment);
    if (image) {
      image->data = nullptr;
      XDestroyImage(image);
    }
    if (segment.shmaddr) shmdt(segment.shmaddr);
  }

  bool Create(int width, int height) {
    const int screen = DefaultScreen(display);
    image = XShmCreateImage(display, DefaultVisual(display, screen),
                            DefaultDepth(display, screen), ZPixmap, nullptr,
                            &segment, width, height);
    if (!image || image->bytes_per_line <= 0 ||
        size_t(image->bytes_per_line) > std::numeric_limits<size_t>::max() / height)
      return false;
    segment.shmid = shmget(IPC_PRIVATE, size_t(image->bytes_per_line) * height,
                           IPC_CREAT | 0600);
    if (segment.shmid < 0) return false;
    void* address = shmat(segment.shmid, nullptr, 0);
    if (address != reinterpret_cast<void*>(-1)) {
      image->data = segment.shmaddr = static_cast<char*>(address);
      segment.readOnly = False;
      ScopedX11ErrorTrap trap(display);
      attached = XShmAttach(display, &segment) && trap.SyncAndGetError() == 0;
    }
    // The kernel frees the segment after both client and server detach.
    shmctl(segment.shmid, IPC_RMID, nullptr);
    return attached;
  }
};

ScreenCapturerX11::ScreenCapturerX11()
    : wake_fd_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

ScreenCapturerX11::~ScreenCapturerX11() {
  Destroy();
  if (wake_fd_ >= 0) close(wake_fd_);
}

int ScreenCapturerX11::Init(const int fps, cb_desktop_data cb) {
  Destroy();
  if (!cb) return -1;
  if (wake_fd_ < 0) {
    LOG_ERROR("Cannot create X11 capture wake event");
    return -1;
  }

  if (!allow_xwayland_) {
    const char* force_backend = std::getenv("CROSSDESK_SCREEN_BACKEND");
    const bool forced_x11 = force_backend && std::strcmp(force_backend, "x11") == 0;
    if (!forced_x11 && IsWaylandSession()) {
      LOG_WARN(
          "Skipping X11 screen capturer in Wayland session without explicit "
          "fallback");
      return -4;
    }
  }

  display_ = XOpenDisplay(nullptr);
  if (!display_) {
    LOG_ERROR("Cannot connect to X server");
    return -1;
  }

  if (!allow_xwayland_) {
    const char* force_backend = std::getenv("CROSSDESK_SCREEN_BACKEND");
    const bool forced_x11 = force_backend && std::strcmp(force_backend, "x11") == 0;
    int opcode = 0, xw_event = 0, xw_error = 0;
    if (!forced_x11 &&
        XQueryExtension(display_, "XWAYLAND", &opcode, &xw_event, &xw_error)) {
      LOG_WARN(
          "Refusing XWayland display for primary X11 screen capture without "
          "explicit fallback");
      Destroy();
      return -4;
    }
  }

  root_ = DefaultRootWindow(display_);
  ewmh_atoms_ = std::make_unique<X11EwmhAtoms>(display_);
  shm_available_ = XShmQueryExtension(display_);
  XWindowAttributes attr{};
  if (!XGetWindowAttributes(display_, root_, &attr)) {
    LOG_ERROR("Failed to get X11 root window geometry");
    Destroy();
    return -1;
  }
  width_ = attr.width & ~1;
  height_ = attr.height & ~1;
  if (width_ <= 1 || height_ <= 1) {
    LOG_ERROR("Invalid capture size after alignment: {}x{}", width_, height_);
    Destroy();
    return -2;
  }

  int event_base = 0, error_base = 0;
  if (XRRQueryExtension(display_, &event_base, &error_base)) {
    randr_event_base_ = event_base;
    XRRSelectInput(display_, root_, RRScreenChangeNotifyMask |
                      RRCrtcChangeNotifyMask | RROutputChangeNotifyMask);
  }
  RefreshDisplays();

  fps_ = std::max(1, fps);
  callback_ = cb;

  if (!ProbeCapture()) {
    LOG_ERROR("X11 backend probe failed, XGetImage is not usable");
    Destroy();
    return -3;
  }

  return 0;
}

int ScreenCapturerX11::Destroy() {
  Stop();

  nv12_.clear();
  {
    std::lock_guard lock(display_info_mutex_);
    display_info_list_.clear();
  }
  monitor_index_ = initial_monitor_index_ = 0;
  root_ = 0;
  callback_ = nullptr;

  randr_event_base_ = -1;
  displays_need_refresh_ = root_fallback_ = false;
  next_display_refresh_ = {};

  if (display_) {
    ewmh_atoms_.reset();
    shared_image_.reset();
    XCloseDisplay(display_);
    display_ = nullptr;
  }
  return 0;
}

int ScreenCapturerX11::Start(bool show_cursor) {
  if (running_) return 0;
  if (!display_ || display_info_list_.empty() || !callback_) return -1;
  show_cursor_ = show_cursor;
  running_ = true;
  paused_ = false;
  capture_error_count_ = 0;
  next_capture_error_log_ = {};
  displays_need_refresh_ = true;
  next_display_refresh_ = {};
  next_recovery_probe_ = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  video_wanted_ = true;
  thread_ = std::thread([this] { CaptureLoop(); });
  return 0;
}

void ScreenCapturerX11::Wake() {
  // A pending event also covers later changes. Retain it until the worker
  // observes it, including when the change arrives just before poll().
  while (eventfd_write(wake_fd_, 1) < 0 && errno == EINTR) {}
}

void ScreenCapturerX11::CaptureLoop() {
  using Clock = std::chrono::steady_clock;
  using namespace std::chrono;
  auto next_frame = Clock::now();
  pollfd fds[] = {{wake_fd_, POLLIN, 0}, {ConnectionNumber(display_), POLLIN, 0}};

  while (running_) {
    if (HandleDisplayEvents()) next_frame = Clock::now();
    const auto now = Clock::now();
    const bool capture = !paused_ && video_wanted_;
    if (capture && now >= next_frame) {
      OnFrame();
      if (capture_error_count_ > 0) {
        const int shift = std::min(capture_error_count_ - 1, 4);
        next_frame = Clock::now() + milliseconds(std::min(1000, 100 << shift));
      } else {
        const auto interval = nanoseconds(1'000'000'000 / fps_.load());
        next_frame = std::max(next_frame + interval, now + interval / 2);
      }
    }

    auto deadline = capture ? next_frame : Clock::time_point::max();
    if (displays_need_refresh_ || capture_error_count_ > 0)
      deadline = std::min(deadline, next_display_refresh_);
    // A synchronous X request may already have pulled a RandR event into
    // Xlib's queue, in which case the connection fd need not be readable.
    if (XEventsQueued(display_, QueuedAlready)) continue;
    int timeout = -1;
    if (deadline != Clock::time_point::max())
      timeout = static_cast<int>(std::max(milliseconds::zero(),
          ceil<milliseconds>(deadline - Clock::now())).count());
    if (poll(fds, 2, timeout) < 0) {
      if (errno == EINTR) continue;
      LOG_ERROR("X11 capture poll failed: errno={}", errno);
      if (running_ && callback_) {
        callback_(nullptr, ScreenCapturer::kBackendReset, 0, 0, "", nullptr);
      }
      break;
    }
    if (fds[0].revents & POLLIN) {
      eventfd_t value;
      while (eventfd_read(wake_fd_, &value) < 0 && errno == EINTR) {}
      next_frame = Clock::now();
    }
    if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
      LOG_ERROR("X11 capture connection closed");
      if (running_ && callback_) {
        callback_(nullptr, ScreenCapturer::kBackendReset, 0, 0, "", nullptr);
      }
      break;
    }
  }
}

void ScreenCapturerX11::SetCaptureFrameRate(int fps) {
  if (fps > 0 && fps_.exchange(fps) != fps && running_) Wake();
}

void ScreenCapturerX11::SetVideoWanted(bool wanted) {
  if (video_wanted_.exchange(wanted) != wanted) {
    LOG_INFO("X11 capture video demand: {}", wanted);
    Wake();
  }
}

int ScreenCapturerX11::SetTargetWindow(uint64_t window_id) {
  if (window_id != 0 && IsWaylandSession()) {
    return -1;
  }
  {
    std::lock_guard lock(window_mutex_);
    target_window_id_.store(window_id, std::memory_order_release);
    window_state_ = {};
    window_state_.window_id = window_id;
    window_closed_notified_ = false;
    next_window_meta_poll_ = {};
  }
  if (running_) Wake();
  return 0;
}

bool ScreenCapturerX11::GetWindowState(X11WindowState* out_state) const {
  if (!out_state) return false;
  std::lock_guard lock(window_mutex_);
  if (target_window_id_.load(std::memory_order_acquire) == 0) return false;
  *out_state = window_state_;
  return true;
}

std::vector<RemoteAppWindowInfo> ScreenCapturerX11::EnumerateWindows(
    bool exclude_current_process) {
  std::vector<RemoteAppWindowInfo> result;
  ScopedX11Display conn;
  if (!conn.display) return result;

  XWindowAttributes root_attr{};
  {
    ScopedX11ErrorTrap trap(conn.display);
    if (!XGetWindowAttributes(conn.display, conn.root, &root_attr) ||
        trap.SyncAndGetError() != 0) {
      return result;
    }
  }

  const X11EwmhAtoms atoms(conn.display);
  auto windows = ReadWindowListProperty(conn.display, conn.root,
                                        atoms.net_client_list_stacking);
  if (windows.empty()) {
    windows =
        ReadWindowListProperty(conn.display, conn.root, atoms.net_client_list);
  }
  if (windows.empty()) return result;

  const Window active_win = ReadActiveWindow(conn.display, conn.root, atoms);
  const uint32_t self_pid = static_cast<uint32_t>(getpid());

  // Stacking order is bottom-to-top; iterate in reverse so topmost appears first.
  for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
    if (result.size() >= kMaxRemoteAppWindows) break;
    const Window win = *it;
    if (IsExcludedX11WindowType(conn.display, win, atoms)) continue;
    RemoteAppWindowInfo info{};
    if (!QueryX11WindowEntry(conn.display, conn.root, win, active_win, atoms,
                             root_attr, &info)) {
      continue;
    }
    if (exclude_current_process && info.pid != 0 && info.pid == self_pid) {
      continue;
    }
    result.push_back(std::move(info));
  }
  return result;
}

bool ScreenCapturerX11::QueryWindowInfo(uint64_t window_id,
                                        RemoteAppWindowInfo* out_info) {
  if (window_id == 0 || !out_info) return false;
  ScopedX11Display conn;
  if (!conn.display) return false;

  XWindowAttributes root_attr{};
  {
    ScopedX11ErrorTrap trap(conn.display);
    if (!XGetWindowAttributes(conn.display, conn.root, &root_attr) ||
        trap.SyncAndGetError() != 0) {
      return false;
    }
  }
  const X11EwmhAtoms atoms(conn.display);
  const Window active_win = ReadActiveWindow(conn.display, conn.root, atoms);
  return QueryX11WindowEntry(conn.display, conn.root,
                             static_cast<Window>(window_id), active_win, atoms,
                             root_attr, out_info);
}

bool ScreenCapturerX11::ActivateWindow(uint64_t window_id) {
  if (window_id == 0) return false;
  ScopedX11Display conn;
  if (!conn.display) return false;

  const X11EwmhAtoms atoms(conn.display);
  const Window target = static_cast<Window>(window_id);
  ScopedX11ErrorTrap trap(conn.display);
  // Remove _NET_WM_STATE_HIDDEN (0 = _NET_WM_STATE_REMOVE) in case minimized.
  if (atoms.net_wm_state != None && atoms.net_wm_state_hidden != None) {
    SendRootClientMessage(conn.display, conn.root, target, atoms.net_wm_state,
                          0, static_cast<long>(atoms.net_wm_state_hidden), 0, 2,
                          0);
  }
  XMapRaised(conn.display, target);
  if (atoms.net_active_window != None) {
    SendRootClientMessage(conn.display, conn.root, target,
                          atoms.net_active_window, 2, CurrentTime, 0, 0, 0);
  }
  XFlush(conn.display);
  return trap.SyncAndGetError() == 0;
}

bool ScreenCapturerX11::RestoreWindow(uint64_t window_id) {
  if (window_id == 0) return false;
  ScopedX11Display conn;
  if (!conn.display) return false;

  const X11EwmhAtoms atoms(conn.display);
  const Window target = static_cast<Window>(window_id);
  ScopedX11ErrorTrap trap(conn.display);
  if (atoms.net_wm_state != None &&
      (atoms.net_wm_state_maximized_horz != None ||
       atoms.net_wm_state_maximized_vert != None)) {
    SendRootClientMessage(
        conn.display, conn.root, target, atoms.net_wm_state, 0,
        static_cast<long>(atoms.net_wm_state_maximized_horz),
        static_cast<long>(atoms.net_wm_state_maximized_vert), 2, 0);
    XFlush(conn.display);
  }
  (void)trap.SyncAndGetError();
  return ActivateWindow(window_id);
}

bool ScreenCapturerX11::MaximizeWindow(uint64_t window_id) {
  if (window_id == 0) return false;
  ScopedX11Display conn;
  if (!conn.display) return false;

  const X11EwmhAtoms atoms(conn.display);
  if (atoms.net_wm_state == None ||
      atoms.net_wm_state_maximized_horz == None ||
      atoms.net_wm_state_maximized_vert == None) {
    return false;
  }
  const Window target = static_cast<Window>(window_id);
  ScopedX11ErrorTrap trap(conn.display);
  if (atoms.net_wm_state_hidden != None) {
    SendRootClientMessage(conn.display, conn.root, target, atoms.net_wm_state,
                          0, static_cast<long>(atoms.net_wm_state_hidden), 0, 2,
                          0);
  }
  const bool sent = SendRootClientMessage(
      conn.display, conn.root, target, atoms.net_wm_state, 1,
      static_cast<long>(atoms.net_wm_state_maximized_horz),
      static_cast<long>(atoms.net_wm_state_maximized_vert), 2, 0);
  XFlush(conn.display);
  return sent && trap.SyncAndGetError() == 0;
}

bool ScreenCapturerX11::CloseWindow(uint64_t window_id) {
  if (window_id == 0) return false;
  ScopedX11Display conn;
  if (!conn.display) return false;

  const X11EwmhAtoms atoms(conn.display);
  if (atoms.net_close_window == None) return false;
  ScopedX11ErrorTrap trap(conn.display);
  const bool sent =
      SendRootClientMessage(conn.display, conn.root,
                            static_cast<Window>(window_id),
                            atoms.net_close_window, CurrentTime, 2, 0, 0, 0);
  XFlush(conn.display);
  return sent && trap.SyncAndGetError() == 0;
}

bool ScreenCapturerX11::UpdateTargetWindowRect(uint64_t target_id) {
  const Window target_win = static_cast<Window>(target_id);
  XWindowAttributes win_attr{};
  XWindowAttributes root_attr{};
  int rx = 0;
  int ry = 0;
  Window child = None;
  int x11_err = 0;
  bool queried = false;
  {
    ScopedX11ErrorTrap trap(display_);
    const Status got_root = XGetWindowAttributes(display_, root_, &root_attr);
    const Status got_win =
        got_root ? XGetWindowAttributes(display_, target_win, &win_attr) : 0;
    const Bool translated =
        got_win ? XTranslateCoordinates(display_, target_win, root_, 0, 0, &rx,
                                        &ry, &child)
                : False;
    x11_err = trap.SyncAndGetError();
    queried = (got_root && got_win && translated && x11_err == 0);
  }

  if (!queried || x11_err == BadWindow || x11_err == BadDrawable) {
    bool notify_reset = false;
    {
      std::lock_guard lock(window_mutex_);
      if (target_window_id_.load(std::memory_order_acquire) == target_id) {
        window_state_.window_id = target_id;
        window_state_.closed = true;
        window_state_.minimized = false;
        window_state_.active = false;
        window_state_.maximized = false;
        window_state_.frame_width = 0;
        window_state_.frame_height = 0;
        if (!window_closed_notified_) {
          window_closed_notified_ = true;
          notify_reset = true;
        }
      }
    }
    if (notify_reset && callback_) {
      callback_(nullptr, ScreenCapturer::kBackendReset, 0, 0, "", nullptr);
    }
    return false;
  }

  if (!ewmh_atoms_) {
    ewmh_atoms_ = std::make_unique<X11EwmhAtoms>(display_);
  }
  const X11EwmhAtoms& atoms = *ewmh_atoms_;
  bool hidden = (win_attr.map_state != IsViewable);
  bool maximized = false;
  if (!hidden) {
    ScopedX11ErrorTrap trap(display_);
    const auto states =
        ReadAtomListProperty(display_, target_win, atoms.net_wm_state);
    if (trap.SyncAndGetError() == 0) {
      if (HasAtom(states, atoms.net_wm_state_hidden)) {
        hidden = true;
      } else {
        maximized = IsX11WindowMaximized(states, atoms);
      }
    }
  }

  const auto now = std::chrono::steady_clock::now();
  bool refresh_meta = false;
  {
    std::lock_guard lock(window_mutex_);
    refresh_meta = (next_window_meta_poll_ == std::chrono::steady_clock::time_point{} ||
                    now >= next_window_meta_poll_);
    if (refresh_meta) {
      next_window_meta_poll_ = now + std::chrono::milliseconds(250);
    }
  }

  std::string title;
  std::string app_name;
  uint32_t pid = 0;
  bool is_active = false;
  if (refresh_meta) {
    ScopedX11ErrorTrap trap(display_);
    title = ReadWindowTitle(display_, target_win, atoms);
    app_name = ReadWindowAppName(display_, target_win);
    pid = ReadWindowPid(display_, target_win, atoms);
    const Window active_win = ReadActiveWindow(display_, root_, atoms);
    if (trap.SyncAndGetError() == 0) {
      is_active = (!hidden && active_win == target_win);
    }
  }

  if (hidden) {
    std::lock_guard lock(window_mutex_);
    if (target_window_id_.load(std::memory_order_acquire) == target_id) {
      window_state_.window_id = target_id;
      window_state_.closed = false;
      window_state_.minimized = true;
      window_state_.active = false;
      window_state_.maximized = false;
      window_state_.frame_width = 0;
      window_state_.frame_height = 0;
      if (refresh_meta) {
        if (!title.empty()) window_state_.title = std::move(title);
        if (!app_name.empty()) window_state_.app_name = std::move(app_name);
        if (pid != 0) window_state_.pid = pid;
      }
    }
    return false;
  }

  const int cl = std::max(0, rx);
  const int ct = std::max(0, ry);
  const int cr = std::min(root_attr.width, rx + win_attr.width);
  const int cb = std::min(root_attr.height, ry + win_attr.height);
  const int vis_w = std::max(0, cr - cl);
  const int vis_h = std::max(0, cb - ct);
  const int even_w = vis_w & ~1;
  const int even_h = vis_h & ~1;

  {
    std::lock_guard lock(window_mutex_);
    if (target_window_id_.load(std::memory_order_acquire) == target_id) {
      window_state_.window_id = target_id;
      window_state_.closed = false;
      window_state_.minimized = false;
      window_state_.maximized = maximized;
      window_state_.left = ClampX11Coord(cl);
      window_state_.top = ClampX11Coord(ct);
      window_state_.width = ClampX11Dimension(vis_w);
      window_state_.height = ClampX11Dimension(vis_h);
      window_state_.frame_width = ClampX11Dimension(even_w);
      window_state_.frame_height = ClampX11Dimension(even_h);
      if (refresh_meta) {
        if (!title.empty()) window_state_.title = std::move(title);
        if (!app_name.empty()) window_state_.app_name = std::move(app_name);
        if (pid != 0) window_state_.pid = pid;
        window_state_.active = is_active;
      }
    }
  }

  if (even_w < 2 || even_h < 2) {
    return false;
  }

  left_ = cl;
  top_ = ct;
  width_ = even_w;
  height_ = even_h;
  return true;
}

int ScreenCapturerX11::Stop() {
  if (!running_) return 0;
  running_ = false;
  Wake();
  if (thread_.joinable()) thread_.join();
  return 0;
}

int ScreenCapturerX11::Pause(int monitor_index) {
  if (!paused_.exchange(true)) Wake();
  return 0;
}

int ScreenCapturerX11::Resume(int monitor_index) {
  if (paused_.exchange(false)) Wake();
  return 0;
}

int ScreenCapturerX11::SwitchTo(int monitor_index) {
  std::lock_guard lock(display_info_mutex_);
  if (monitor_index < 0 ||
      monitor_index >= static_cast<int>(display_info_list_.size())) return -1;
  if (monitor_index_.exchange(monitor_index) != monitor_index) Wake();
  return 0;
}

int ScreenCapturerX11::ResetToInitialMonitor() {
  return SwitchTo(initial_monitor_index_);
}
std::vector<DisplayInfo> ScreenCapturerX11::GetDisplayInfoList() {
  std::lock_guard lock(display_info_mutex_);
  return display_info_list_;
}

bool ScreenCapturerX11::ConsumeDisplayEvents() {
  bool changed = false;
  while (XPending(display_)) {
    XEvent event{};
    XNextEvent(display_, &event);
    if (randr_event_base_ >= 0 &&
        (event.type == randr_event_base_ + RRScreenChangeNotify ||
         event.type == randr_event_base_ + RRNotify)) {
      XRRUpdateConfiguration(&event);
      changed = true;
    }
  }
  return changed;
}

bool ScreenCapturerX11::HandleDisplayEvents() {
  const bool changed = ConsumeDisplayEvents();
  const auto now = std::chrono::steady_clock::now();
  // A driver can announce a mode transition before its new CRTC is usable,
  // without sending another event when it settles. Retry even while paused.
  if (changed || ((displays_need_refresh_ || capture_error_count_ > 0) &&
                  now >= next_display_refresh_)) {
    // Some drivers never update their cache after a missed hotplug event.
    // Escalate a persistent recovery to a hardware probe at most twice a minute.
    const bool probe = changed || now >= next_recovery_probe_;
    if (probe) next_recovery_probe_ = now + std::chrono::seconds(30);
    const bool recovering = displays_need_refresh_;
    RefreshDisplays({}, probe);
    if (changed || (recovering && !displays_need_refresh_)) ++display_generation_;
    if (capture_error_count_ > 0) {
      std::lock_guard lock(display_info_mutex_);
      const int index = monitor_index_;
      if (index >= 0 && index < static_cast<int>(display_info_list_.size())) {
        const auto& selected = display_info_list_[index];
        // Only a newly usable rectangle may bypass a failed frame's deadline.
        return selected.width > 1 && selected.height > 1 &&
               (selected.left != left_ || selected.top != top_ ||
                (selected.width & ~1) != width_ || (selected.height & ~1) != height_);
      }
    }
  }
  return false;
}

bool ScreenCapturerX11::RefreshDisplays(const AcceptLayout& accept, bool probe_outputs) {
  if (accept && (running_ || !display_)) return false;
  next_display_refresh_ =
      std::chrono::steady_clock::now() + std::chrono::seconds(1);
  displays_need_refresh_ = true;
  ScopedX11ErrorTrap trap(display_);
  XWindowAttributes attr{};
  if (!XGetWindowAttributes(display_, root_, &attr)) return false;
  if (attr.width <= 1 || attr.height <= 1) {
    if (accept) return false;
    // Keep the slots for recovery, but their old rectangles cannot be read.
    std::lock_guard lock(display_info_mutex_);
    for (auto& output : display_info_list_) MarkOutputUnavailable(output);
    return false;
  }
  std::vector<DisplayInfo> latest;
  XRRScreenResources* resources = nullptr;
  if (randr_event_base_ >= 0) {
    if (accept) probe_outputs = ConsumeDisplayEvents();
    resources = probe_outputs ? XRRGetScreenResources(display_, root_)
                              : XRRGetScreenResourcesCurrent(display_, root_);
  }
  // A failed query is not evidence that every output was disconnected.
  if (randr_event_base_ >= 0 && !resources) return false;
  bool query_failed = false;
  if (resources) {
    const auto primary = XRRGetOutputPrimary(display_, root_);
    for (int i = 0; i < resources->noutput; ++i) {
      const auto id = resources->outputs[i];
      auto* output = XRRGetOutputInfo(display_, resources, id);
      if (!output) {
        query_failed = true;
        continue;
      }
      if (output->connection == RR_Connected && output->crtc) {
        auto* crtc = XRRGetCrtcInfo(display_, resources, output->crtc);
        if (crtc) {
          if (crtc->mode && crtc->width > 1 && crtc->height > 1 &&
              crtc->x >= 0 && crtc->y >= 0 &&
              crtc->x + crtc->width <= static_cast<unsigned>(attr.width) &&
              crtc->y + crtc->height <= static_cast<unsigned>(attr.height)) {
            latest.emplace_back(reinterpret_cast<void*>(id),
                                std::string(output->name, output->nameLen),
                                id == primary, crtc->x, crtc->y,
                                crtc->x + crtc->width, crtc->y + crtc->height);
          }
          XRRFreeCrtcInfo(crtc);
        } else {
          query_failed = true;
        }
      }
      XRRFreeOutputInfo(output);
    }
    XRRFreeScreenResources(resources);
  }
  if (trap.SyncAndGetError() || query_failed) return false;
  displays_need_refresh_ = latest.empty();
  std::lock_guard lock(display_info_mutex_);
  if (accept || display_info_list_.empty()) {
    if (latest.empty()) {
      latest.emplace_back(nullptr, "Virtual Display", true, 0, 0,
                          attr.width & ~1, attr.height & ~1);
    }
    if (accept && !accept(latest)) return false;
    display_info_list_ = std::move(latest);
    if (accept) monitor_index_ = initial_monitor_index_ = 0;
    return true;
  }
  // Keep stream slots stable across mode changes and unplug/replug. Newly
  // attached outputs need peer stream registration before they can be used.
  bool root_fallback = false;
  for (auto& existing : display_info_list_) {
    if (!existing.handle) {
      existing.right = existing.width = attr.width & ~1;
      existing.bottom = existing.height = attr.height & ~1;
      continue;
    }
    const auto found = std::find_if(latest.begin(), latest.end(),
        [&](const auto& item) {
          return item.handle == existing.handle && item.name == existing.name;
        });
    if (found != latest.end()) {
      existing = *found;
    } else {
      displays_need_refresh_ = true;
      if (display_info_list_.size() == 1 && latest.empty()) {
        // With no active outputs, X11 can still provide a virtual root
        // desktop. Preserve the output identity so waking it restores the
        // same stream slot and mouse geometry. Never substitute another
        // active screen for a missing screen in a multi-monitor session.
        existing.left = existing.top = 0;
        existing.right = existing.width = attr.width & ~1;
        existing.bottom = existing.height = attr.height & ~1;
        root_fallback = true;
      } else {
        MarkOutputUnavailable(existing);
      }
    }
  }
  if (root_fallback != root_fallback_) {
    LOG_INFO("X11 root desktop fallback {}: root={}x{}",
             root_fallback ? "enabled" : "disabled", attr.width, attr.height);
    root_fallback_ = root_fallback;
  }
  return true;
}

void ScreenCapturerX11::CaptureFailed(const char* reason, int x11_error) {
  ++capture_error_count_;
  const auto now = std::chrono::steady_clock::now();
  if (capture_error_count_ == 1 || now >= next_capture_error_log_) {
    LOG_WARN("X11 capture unavailable: reason={}, size={}x{}, x11_error={}, "
             "consecutive={}; retrying display detection",
             reason, width_, height_, x11_error, capture_error_count_);
    next_capture_error_log_ = now + std::chrono::seconds(5);
  }
}

XImage* ScreenCapturerX11::ReadImage(int& x11_error) {
  if (shm_available_) {
    if (!shared_image_ || shared_image_->image->width != width_ ||
        shared_image_->image->height != height_) {
      shared_image_ = std::make_unique<SharedImage>(display_);
      if (!shared_image_->Create(width_, height_)) {
        shared_image_.reset();
        shm_available_ = false;
        LOG_INFO("MIT-SHM is unavailable on this display; using XGetImage");
      }
    }
    if (shared_image_) {
      ScopedX11ErrorTrap trap(display_);
      const bool ok = XShmGetImage(display_, root_, shared_image_->image,
                                   left_, top_, AllPlanes);
      x11_error = trap.FinishAfterReply();
      if (ok && !x11_error) return shared_image_->image;
    }
  }
  XImage* image;
  {
    ScopedX11ErrorTrap trap(display_);
    image = XGetImage(display_, root_, left_, top_, width_, height_, AllPlanes,
                      ZPixmap);
    x11_error = trap.FinishAfterReply();
  }
  if (!image || x11_error) {
    if (image) XDestroyImage(image);
    return nullptr;
  }
  if (shared_image_) {
    // The geometry was readable but this server rejected shared retrieval.
    shared_image_.reset();
    shm_available_ = false;
  }
  return image;
}

void ScreenCapturerX11::OnFrame() {
  if (!display_) {
    LOG_ERROR("Display is not initialized");
    return;
  }

  const uint64_t target_window_id =
      target_window_id_.load(std::memory_order_acquire);
  int monitor_index = 0;
  if (target_window_id != 0) {
    if (!UpdateTargetWindowRect(target_window_id)) {
      return;
    }
  } else {
    monitor_index = monitor_index_.load();
    {
      std::lock_guard lock(display_info_mutex_);
      if (monitor_index < 0 ||
          monitor_index >= static_cast<int>(display_info_list_.size())) return;
      const auto& selected = display_info_list_[monitor_index];
      left_ = selected.left;
      top_ = selected.top;
      width_ = selected.width & ~1;
      height_ = selected.height & ~1;
    }
  }

  if (width_ <= 1 || height_ <= 1) {
    CaptureFailed("invalid display geometry");
    return;
  }

  int x11_error = 0;
  XImage* image = ReadImage(x11_error);
  if (!image) {
    CaptureFailed("X11 image read failed", x11_error);
    return;
  }
  const auto destroy = [](XImage* p) { XDestroyImage(p); };
  std::unique_ptr<XImage, decltype(destroy)> owned_image(
      shared_image_ ? nullptr : image, destroy);

  // if enable show cursor, draw cursor
  if (show_cursor_) {
    Window root_return, child_return;
    int root_x, root_y, win_x, win_y;
    unsigned int mask;
    if (XQueryPointer(display_, root_, &root_return, &child_return, &root_x,
                      &root_y, &win_x, &win_y, &mask)) {
      if (root_x >= left_ && root_x < left_ + width_ && root_y >= top_ &&
          root_y < top_ + height_) {
        DrawCursor(image, root_x - left_, root_y - top_);
      }
    }
  }

  if (image->bits_per_pixel != 32 || image->bytes_per_line <= 0) {
    CaptureFailed("unsupported X11 image layout");
    return;
  }

  const uint8_t* src_argb = reinterpret_cast<const uint8_t*>(image->data);
  const int src_stride_argb = image->bytes_per_line;

  const size_t y_size =
      static_cast<size_t>(width_) * static_cast<size_t>(height_);
  nv12_.resize(y_size + y_size / 2);
  auto* y = nv12_.data();
  auto* uv = y + y_size;

  const int convert_ret =
      use_abgr_to_nv12_
          ? libyuv::ABGRToNV12(src_argb, src_stride_argb, y, width_, uv, width_, width_, height_)
          : libyuv::ARGBToNV12(src_argb, src_stride_argb, y, width_, uv, width_, width_, height_);
  if (convert_ret != 0) {
    CaptureFailed("NV12 conversion failed");
    return;
  }
  if (capture_error_count_ > 0) {
    LOG_INFO("X11 capture recovered: size={}x{}, failed_frames={}",
             width_, height_, capture_error_count_);
    capture_error_count_ = 0;
  }

  if (callback_) {
    const std::string stream_id = MakeDisplayStreamId(monitor_index);
    callback_(nv12_.data(), static_cast<int>(nv12_.size()), width_, height_,
              stream_id.c_str(), nullptr);
  }
}

void ScreenCapturerX11::DrawCursor(XImage* image, int x, int y) {
  if (!display_ || !image) {
    return;
  }

  // check XFixes extension
  int event_base, error_base;
  if (!XFixesQueryExtension(display_, &event_base, &error_base)) {
    return;
  }

  XFixesCursorImage* cursor_image = XFixesGetCursorImage(display_);
  if (!cursor_image) {
    return;
  }

  int cursor_width = cursor_image->width;
  int cursor_height = cursor_image->height;

  int draw_x = x - cursor_image->xhot;
  int draw_y = y - cursor_image->yhot;

  struct ChannelLayout {
    unsigned long mask = 0;
    unsigned shift = 0;
    unsigned max_value = 255;

    static ChannelLayout FromMask(unsigned long channel_mask,
                                  unsigned fallback_shift) {
      if (channel_mask == 0) {
        return {0xFFul << fallback_shift, fallback_shift, 255u};
      }
      unsigned shift = 0;
      unsigned long shifted = channel_mask;
      while ((shifted & 1ul) == 0ul) {
        shifted >>= 1;
        ++shift;
      }
      return {channel_mask, shift,
              static_cast<unsigned>(shifted == 0 ? 255ul : shifted)};
    }

    unsigned char Extract(unsigned long pixel) const {
      const unsigned raw = static_cast<unsigned>((pixel & mask) >> shift);
      if (max_value == 255u) return static_cast<unsigned char>(raw);
      return static_cast<unsigned char>(
          (raw * 255u + max_value / 2u) / max_value);
    }

    unsigned long Encode(unsigned char value) const {
      const unsigned scaled =
          max_value == 255u
              ? static_cast<unsigned>(value)
              : (static_cast<unsigned>(value) * max_value + 127u) / 255u;
      return (static_cast<unsigned long>(scaled) << shift) & mask;
    }
  };

  const ChannelLayout red_layout = ChannelLayout::FromMask(image->red_mask, 16);
  const ChannelLayout green_layout =
      ChannelLayout::FromMask(image->green_mask, 8);
  const ChannelLayout blue_layout =
      ChannelLayout::FromMask(image->blue_mask, 0);
  const unsigned long preserve_mask =
      ~(red_layout.mask | green_layout.mask | blue_layout.mask);

  // draw cursor on image
  for (int cy = 0; cy < cursor_height; ++cy) {
    for (int cx = 0; cx < cursor_width; ++cx) {
      int img_x = draw_x + cx;
      int img_y = draw_y + cy;

      if (img_x < 0 || img_x >= image->width || img_y < 0 ||
          img_y >= image->height) {
        continue;
      }

      unsigned long cursor_pixel = cursor_image->pixels[cy * cursor_width + cx];
      unsigned char a = (cursor_pixel >> 24) & 0xFF;

      // if alpha is 0, skip
      if (a == 0) {
        continue;
      }

      unsigned long img_pixel = XGetPixel(image, img_x, img_y);

      unsigned char img_r = red_layout.Extract(img_pixel);
      unsigned char img_g = green_layout.Extract(img_pixel);
      unsigned char img_b = blue_layout.Extract(img_pixel);

      unsigned char cursor_r = (cursor_pixel >> 16) & 0xFF;
      unsigned char cursor_g = (cursor_pixel >> 8) & 0xFF;
      unsigned char cursor_b = cursor_pixel & 0xFF;

      // alpha mix
      unsigned char final_r, final_g, final_b;
      if (a == 255) {
        // if alpha is 255, use cursor color
        final_r = cursor_r;
        final_g = cursor_g;
        final_b = cursor_b;
      } else {
        float alpha = a / 255.0f;
        float inv_alpha = 1.0f - alpha;
        final_r =
            static_cast<unsigned char>(cursor_r * alpha + img_r * inv_alpha);
        final_g =
            static_cast<unsigned char>(cursor_g * alpha + img_g * inv_alpha);
        final_b =
            static_cast<unsigned char>(cursor_b * alpha + img_b * inv_alpha);
      }

      // set pixel using the XImage visual channel masks
      unsigned long new_pixel = (img_pixel & preserve_mask) |
                                red_layout.Encode(final_r) |
                                green_layout.Encode(final_g) |
                                blue_layout.Encode(final_b);
      XPutPixel(image, img_x, img_y, new_pixel);
    }
  }

  XFree(cursor_image);
}

bool ScreenCapturerX11::ProbeCapture() {
  if (!display_ || display_info_list_.empty()) {
    return false;
  }

  const auto& first_display = display_info_list_[0];
  XImage* probe_image = nullptr;
  int x11_error = 0;
  {
    ScopedX11ErrorTrap trap(display_);
    probe_image = XGetImage(display_, root_, first_display.left,
                            first_display.top, 1, 1, AllPlanes, ZPixmap);
    x11_error = trap.SyncAndGetError();
  }

  if (x11_error != 0 || !probe_image) {
    LOG_WARN("X11 probe XGetImage failed: x11_error={}, image={}", x11_error,
             probe_image ? "valid" : "null");
    return false;
  }

  const bool red_in_low_byte = (probe_image->red_mask & 0x000000FFu) != 0;
  const bool blue_in_low_byte = (probe_image->blue_mask & 0x000000FFu) != 0;
  use_abgr_to_nv12_ = red_in_low_byte && !blue_in_low_byte;

  XDestroyImage(probe_image);

  return true;
}
}  // namespace crossdesk
