#include "application/gui_application.h"
#include "application/local_resolution_match.h"
#include "application/login_launch_policy.h"
#include "application/main_direct_scanout_policy.h"

#include <SDL3/SDL.h>
#include <display_stream_id.h>
#include <extended_display_protocol.h>
#include <openssl/rand.h>
#include <remote_action.h>
#include <remote_app_protocol.h>
#include <slint.h>
#include <tinyfiledialogs.h>

#include <algorithm>
#include <bitset>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/build_flavor.h"
#include "common/private_file.h"
#include "config_center/function_shortcuts.h"
#include "config_center/video_quality_preset.h"
#include "crossdesk_ui.h"
#include "fa_solid_900.h"
#include "features/about/about_catalog.h"
#include "features/feedback/diagnostic_export.h"
#include "features/file_transfer/transfer_notification_layout.h"
#include "features/file_transfer/transfer_notification_state.h"
#include "features/devices/port_forwarding_window.h"
#include "features/file_transfer/file_browser_window.h"
#include "features/gallery/gallery_fullscreen_transition.h"
#include "features/gallery/gallery_window_state.h"
#include "features/gallery/gallery_workspace.h"
#include "features/gallery/preview_bandwidth.h"
#include "features/gallery/preview_resolution.h"
#include "features/input/pointer_motion.h"
#include "features/input/smart_game_mouse.h"
#include "relative_mouse_motion.h"
#include "features/input/stream_keyboard_focus.h"
#include "drop_directory.h"
#include "filesystem_utf8.h"
#include "keyboard_layout_mode.h"
#include "localization.h"
#include "platform.h"
#ifndef __OHOS__
#include "platform/instance_activation.h"
#endif
#include "platform/native_cursor.h"
#include "platform/video_renderer.h"
#include "platform/window_drag.h"
#include "rendering/slint_video_presenter.h"
#include "rendering/video_geometry.h"
#include "rendering/video_frame_diagnostics.h"
#include "runtime/connection_mode_classifier.h"
#include "runtime/memory_trim.h"
#include "runtime/peer_transport.h"
#include "runtime/privacy_control_state.h"
#include "runtime/display_window_frame.h"
#if _WIN32
#include <windows.h>
#include <GL/gl.h>

#include "platform/path_backend.h"
#include "platform/windows/gui/folder_dialog.h"
#include "platform/windows/gui/slint_backend.h"
#include "platform/windows/gui/session_end_observer.h"
#include "platform/windows/gui/stream_file_drop.h"
#include "platform/windows/gui/stream_fullscreen.h"
#include "platform/windows/gui/stream_titlebar.h"
#include "platform/windows/gui/tray/win_tray.h"
#include "platform/windows/gui/window_fullscreen_shortcut.h"
#include "platform/windows/gui/window_icons.h"
#include "platform/windows/gui/window_taskbar.h"
#include "platform/windows/runtime_daemon.h"
#include "platform/windows/service/autostart_control.h"
#include "platform/windows/service/interactive_desktop.h"
#include "platform/windows/service/unattended_config.h"
#include "platform/windows/screen_capturer/capture_timing_guard.h"
#include "platform/windows/speaker_capturer/process_audio_loopback.h"
#elif defined(__APPLE__)
#include <CoreGraphics/CGEventSource.h>

#include "platform/macos/runtime_daemon.h"
#include "platform/macos/gui/runtime/raw_mouse_mac.h"
#include "platform/macos/gui/tray/mac_tray.h"
#include "platform/macos/gui/video_frame_scheduler.h"
#include "platform/macos/gui/metal_video_renderer.h"
#elif defined(__OHOS__)
#include "platform/harmony/harmony_autostart.h"
#include "platform/harmony/gui/tray/harmony_tray.h"
#include "platform/harmony/gui/window_state.h"
#include "tools/file_transfer.h"
#elif (defined(__linux__) && !defined(__OHOS__))
#include <GL/gl.h>
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xcursor/Xcursor.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <unistd.h>

#include "platform/linux/gui/cuda_graphics.h"
#include "platform/linux/gui/tray/linux_tray.h"
#include "platform/linux/gui/wayland_activation.h"
#include "platform/linux/headless/headless_console.h"
// Xlib defines Status as a macro, which collides with UpdateChecker::Status.
#undef Status
#endif
#include "rd_log.h"
#include "server_window_state.h"
#include "signal_server_settings.h"
#include <minirtc.h>
#include "ui/announcement_text.h"
#include "ui/model_update.h"
#include "ui/release_notes_text.h"
#include "ui/ui_localization.h"
#include "ui/ui_theme.h"
#include "update_checker.h"
#include "updater/update_mirror.h"
#if CROSSDESK_HAS_UPDATER
#include "updater/update_controller.h"
#include "updater/update_platform.h"
#endif
#include "window_geometry.h"
#include "common/crash_diagnostics.h"
#include "window_presentation.h"
#include "window_work_area.h"
#define CROSSDESK_LOCAL_DISPLAY_MODES_PLATFORM 1
#include "application/local_display_modes.h"

namespace crossdesk {
namespace {

using namespace std::chrono_literals;

#if CROSSDESK_HAS_UPDATER
bool CheckUpdateShutdownSignaled() noexcept {
  static const std::filesystem::path executable_path =
      []() noexcept -> std::filesystem::path {
    try {
      return updater::ExecutablePath();
    } catch (...) {
      return {};
    }
  }();
  if (executable_path.empty()) return false;
  return updater::IsUpdateShutdownSignaled(executable_path);
}
#endif

std::optional<MouseFlag> PointerButtonFlag(int button, bool down) {
  using Button = slint::PointerEventButton;
  switch (static_cast<Button>(button)) {
    case Button::Left: return down ? MouseFlag::left_down : MouseFlag::left_up;
    case Button::Right: return down ? MouseFlag::right_down : MouseFlag::right_up;
    case Button::Middle: return down ? MouseFlag::middle_down : MouseFlag::middle_up;
    case Button::Back: return down ? MouseFlag::back_down : MouseFlag::back_up;
    case Button::Forward: return down ? MouseFlag::forward_down : MouseFlag::forward_up;
    default: return std::nullopt;  // Other has no unique physical button number.
  }
}

void RequestDisplayKeyFrame(gui_detail::RemoteSession& session, int display) {
  {
    std::lock_guard lock(session.remote_version_mutex_);
    if (session.wayland_share_ended_) return;
  }
  const auto& id = session.lan_session_ ? session.lan_session_->remote_id : session.remote_id_;
  const auto stream = MakeDisplayStreamId(display);
  MiniRtcRequestRemoteVideoKeyFrame(session.peer_, id.data(), id.size(), stream.c_str());
}

int PrimaryFrameRefreshTarget(gui_detail::RemoteSession& session, bool expected, bool presented,
                              FirstFrameRetry::Clock::time_point now) {
  if (!expected && session.primary_video_expected_) session.received_display_ = -1;
  session.primary_video_expected_ = expected;
  const auto display = session.display_windows_.Poll(now);
  const int slot = display.pending >= 0 ? display.pending : display.current;
  const bool waiting = expected && (!presented || session.received_display_ != slot);
  return session.first_frame_retry_.Due(waiting, now) ? slot : -1;
}

bool IsPreciseScrollEvent([[maybe_unused]] const slint::Window& window) {
#ifdef __APPLE__
  return window.is_precise_scroll_event();
#else
  return false;
#endif
}

bool SupportsControlHandCursor([[maybe_unused]] const slint::Window& window) {
#if defined(_WIN32)
  return LoadCursorW(nullptr, IDC_HAND) != nullptr;
#elif defined(__linux__) && !defined(__OHOS__)
  // Match winit's pointer aliases, without using any move/grab fallback.
  constexpr const char* names[] = {"pointer", "hand2", "hand1", "hand",
                                  "pointing_hand"};
  if (window.wayland_surface()) {
    const char* theme = std::getenv("XCURSOR_THEME");
    for (const char* name : names) {
      if (auto* images = XcursorLibraryLoadImages(name, theme, 24)) {
        const bool available = images->nimage > 0;
        XcursorImagesDestroy(images);
        if (available) return true;
      }
    }
    return false;
  }
  std::unique_ptr<Display, decltype(&XCloseDisplay)> display{
      XOpenDisplay(nullptr), XCloseDisplay};
  if (!display) return false;
  for (const char* name : names) {
    const Cursor cursor = XcursorLibraryLoadCursor(display.get(), name);
    if (cursor != None) {
      XFreeCursor(display.get(), cursor);
      return true;
    }
  }
  return false;
#else
  // AppKit supplies pointingHandCursor; other adapters resolve pointer.
  return true;
#endif
}

std::optional<std::string> GenerateRandomPassword(std::string_view current) {
  constexpr std::string_view alphabet =
      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  constexpr auto unbiased_limit = 256 - 256 % alphabet.size();
  std::string password;
  do {
    password.clear();
    while (password.size() < 6) {
      unsigned char value;
      if (RAND_bytes(&value, sizeof(value)) != 1) {
        return std::nullopt;
      }
      // Reject the incomplete bucket so every character is equally likely.
      if (value < unbiased_limit) {
        password.push_back(alphabet[value % alphabet.size()]);
      }
    }
  } while (password == current ||
           password.find_first_not_of("0123456789") == std::string::npos);
  return password;
}

std::string CreatePasswordChangeRequestId(uint64_t sequence) {
  const auto timestamp = std::chrono::system_clock::now()
                             .time_since_epoch()
                             .count();
  std::random_device random;
  return std::to_string(timestamp) + "-" + std::to_string(random()) + "-" +
         std::to_string(sequence);
}

#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
bool HasNonEmptyEnvironmentVariable(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr && value[0] != '\0';
}

class ScopedUnsetEnvironmentVariable {
 public:
  explicit ScopedUnsetEnvironmentVariable(const char* name) : name_(name) {
    if (const char* value = std::getenv(name_)) {
      original_value_ = value;
    }
    unsetenv(name_);
  }

  ~ScopedUnsetEnvironmentVariable() {
    if (original_value_) {
      setenv(name_, original_value_->c_str(), 1);
    } else {
      unsetenv(name_);
    }
  }

  ScopedUnsetEnvironmentVariable(const ScopedUnsetEnvironmentVariable&) =
      delete;
  ScopedUnsetEnvironmentVariable& operator=(
      const ScopedUnsetEnvironmentVariable&) = delete;

 private:
  const char* name_;
  std::optional<std::string> original_value_;
};

bool X11SupportsWindowMove(Display* display) {
  if (!display) return false;
  const Atom supported = XInternAtom(display, "_NET_SUPPORTED", True);
  const Atom move_resize = XInternAtom(display, "_NET_WM_MOVERESIZE", True);
  if (supported == None || move_resize == None) return false;

  Atom type = None;
  int format = 0;
  unsigned long count = 0, remaining = 0;
  unsigned char* data = nullptr;
  const int result = XGetWindowProperty(display, DefaultRootWindow(display),
      supported, 0, 1024, False, XA_ATOM, &type, &format, &count, &remaining, &data);
  const auto* atoms = reinterpret_cast<const Atom*>(data);
  const bool found = result == Success && type == XA_ATOM && format == 32 &&
                     atoms && std::find(atoms, atoms + count, move_resize) != atoms + count;
  if (data) XFree(data);
  return found;
}

::Window X11GetActiveWindow(Display* display) {
  if (!display) {
    return 0;
  }

  const ::Window root = DefaultRootWindow(display);
  const Atom active_window_atom =
      XInternAtom(display, "_NET_ACTIVE_WINDOW", True);
  if (active_window_atom != None) {
    Atom actual_type = None;
    int actual_format = 0;
    unsigned long item_count = 0;
    unsigned long bytes_after = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(display, root, active_window_atom, 0, 1, False,
                           XA_WINDOW, &actual_type, &actual_format, &item_count,
                           &bytes_after, &data) == Success &&
        actual_type == XA_WINDOW && actual_format == 32 && item_count == 1 &&
        data) {
      const ::Window active_window = *reinterpret_cast<const ::Window*>(data);
      XFree(data);
      return active_window;
    }
    if (data) {
      XFree(data);
    }
  }

  ::Window focused_window = 0;
  int revert_to = RevertToNone;
  XGetInputFocus(display, &focused_window, &revert_to);
  return focused_window == None || focused_window == PointerRoot
             ? 0
             : focused_window;
}

std::optional<unsigned long> X11GetWindowProcessId(Display* display,
                                                   ::Window x11_window) {
  if (!display || !x11_window) {
    return std::nullopt;
  }

  const Atom process_id_atom = XInternAtom(display, "_NET_WM_PID", True);
  if (process_id_atom == None) {
    return std::nullopt;
  }

  Atom actual_type = None;
  int actual_format = 0;
  unsigned long item_count = 0;
  unsigned long bytes_after = 0;
  unsigned char* data = nullptr;
  const int status = XGetWindowProperty(
      display, x11_window, process_id_atom, 0, 1, False, XA_CARDINAL,
      &actual_type, &actual_format, &item_count, &bytes_after, &data);
  if (status != Success || actual_type != XA_CARDINAL || actual_format != 32 ||
      item_count != 1 || !data) {
    if (data) {
      XFree(data);
    }
    return std::nullopt;
  }

  const auto process_id = *reinterpret_cast<const unsigned long*>(data);
  XFree(data);
  return process_id;
}

bool X11WindowMatches(Display* display, ::Window x11_window,
                      const slint::Window& slint_window) {
  if (!display || !x11_window) {
    return false;
  }

  XWindowAttributes attributes;
  if (!XGetWindowAttributes(display, x11_window, &attributes)) {
    return false;
  }

  int root_x = 0;
  int root_y = 0;
  ::Window child = 0;
  if (!XTranslateCoordinates(display, x11_window, DefaultRootWindow(display), 0,
                             0, &root_x, &root_y, &child)) {
    return false;
  }

  const auto position = slint_window.position();
  const auto size = slint_window.size();
  constexpr int kGeometryTolerance = 4;
  return std::abs(root_x - position.x) <= kGeometryTolerance &&
         std::abs(root_y - position.y) <= kGeometryTolerance &&
         std::abs(attributes.width - static_cast<int>(size.width)) <=
             kGeometryTolerance &&
         std::abs(attributes.height - static_cast<int>(size.height)) <=
             kGeometryTolerance;
}

::Window ActiveX11StreamWindow(Display* display, const slint::Window& window) {
  const auto active = X11GetActiveWindow(display);
  if (!X11WindowMatches(display, active, window) ||
      X11GetWindowProcessId(display, active) != static_cast<unsigned long>(getpid()))
    return 0;
  return active;
}

bool X11PointOnDisplay(Display* display, ::Window root, int x, int y) {
  XWindowAttributes bounds{};
  if (!XGetWindowAttributes(display, root, &bounds) ||
      x < 0 || y < 0 || x >= bounds.width || y >= bounds.height) return false;

  // The X screen can include gaps between outputs that have no physical display.
  std::unique_ptr<XRRScreenResources, decltype(&XRRFreeScreenResources)> resources(
      XRRGetScreenResourcesCurrent(display, root), XRRFreeScreenResources);
  if (!resources) return true;
  bool has_active_output = false;
  for (int i = 0; i < resources->ncrtc; ++i) {
    std::unique_ptr<XRRCrtcInfo, decltype(&XRRFreeCrtcInfo)> info(
        XRRGetCrtcInfo(display, resources.get(), resources->crtcs[i]), XRRFreeCrtcInfo);
    if (!info || !info->mode || !info->width || !info->height) continue;
    has_active_output = true;
    if (x >= info->x && y >= info->y &&
        x - info->x < static_cast<int>(info->width) &&
        y - info->y < static_cast<int>(info->height)) return true;
  }
  return !has_active_output;
}

std::string X11WindowTitle(Display* display, ::Window window) {
  if (!display || !window) return {};
  unsigned char* name = nullptr;
  unsigned long length = 0, remaining = 0;
  Atom type = None;
  int format = 0;
  XGetWindowProperty(display, window, XInternAtom(display, "_NET_WM_NAME", False),
                     0, 1024, False, XInternAtom(display, "UTF8_STRING", False),
                     &type, &format, &length, &remaining, &name);
  const std::string title = name && format == 8
      ? std::string(reinterpret_cast<char*>(name), length) : std::string{};
  if (name) XFree(name);
  return title;
}

bool X11ActivateWindow(Display* display, std::string_view title) {
  if (!display) return false;
  Atom type = None;
  int format = 0;
  unsigned long count = 0, remaining = 0;
  unsigned char* data = nullptr;
  const auto root = DefaultRootWindow(display);
  if (XGetWindowProperty(display, root, XInternAtom(display, "_NET_CLIENT_LIST", False),
                         0, 4096, False, XA_WINDOW, &type, &format, &count,
                         &remaining, &data) != Success || !data) {
    if (data) XFree(data);
    return false;
  }
  bool activated = false;
  if (type == XA_WINDOW && format == 32) {
    const auto* windows = reinterpret_cast<const ::Window*>(data);
    for (unsigned long i = 0; i < count; ++i) {
      if (X11GetWindowProcessId(display, windows[i]) !=
          static_cast<unsigned long>(getpid())) continue;
      if (X11WindowTitle(display, windows[i]) != title) continue;
      XEvent event{};
      event.xclient.type = ClientMessage;
      event.xclient.window = windows[i];
      event.xclient.message_type = XInternAtom(display, "_NET_ACTIVE_WINDOW", False);
      event.xclient.format = 32;
      event.xclient.data.l[0] = 1;
      event.xclient.data.l[1] = CurrentTime;
      activated = XSendEvent(display, root, False,
                             SubstructureRedirectMask | SubstructureNotifyMask,
                             &event) != 0;
      XFlush(display);
      break;
    }
  }
  XFree(data);
  return activated;
}

#endif

#if _WIN32
HICON LoadSlintTrayIcon() {
  HMODULE module = GetModuleHandleW(nullptr);
  HICON icon = reinterpret_cast<HICON>(
      LoadImageW(module, L"IDI_ICON1", IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
  return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}
#endif

slint::SharedString UiText(std::string_view value) {
  return slint::SharedString(value);
}

void ApplyStreamExtraStrings(
    const slint::ComponentHandle<ui::StreamWindow>& stream, int language) {
  stream->set_text_mini_window(
      UiText(localization::Literal("悬浮小窗模式", language)));
  stream->set_text_exit_mini_window(
      UiText(localization::Literal("还原主窗口", language)));
  stream->set_text_mini_window_opacity(
      UiText(localization::Literal("不透明度", language)));
  stream->set_text_switch_session(
      UiText(localization::Literal("切换会话", language)));
  stream->set_text_conflict_title(
      UiText(localization::Literal("目标位置已存在同名文件", language)));
  stream->set_text_conflict_keep_both(
      UiText(localization::Literal("保留两者", language)));
  stream->set_text_conflict_overwrite(
      UiText(localization::Literal("覆盖", language)));
  stream->set_text_conflict_skip(
      UiText(localization::Literal("跳过", language)));
}

slint::SharedString LocalDateTime(int64_t seconds) {
  const auto timestamp = static_cast<std::time_t>(seconds);
  std::tm local{};
#ifdef _WIN32
  if (localtime_s(&local, &timestamp) != 0) return {};
#else
  if (!localtime_r(&timestamp, &local)) return {};
#endif
  char date[32]{};
  std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &local);
  return UiText(date);
}

std::vector<std::string> ReservedGroupNames(int language) {
  return {localization::Literal("全部设备", language),
          localization::Literal("未分组", language)};
}

const char* GroupNameErrorMessage(gallery::Workspace::GroupNameError error) {
  using Error = gallery::Workspace::GroupNameError;
  switch (error) {
    case Error::kOk: return nullptr;
    case Error::kEmpty: return "请输入分组名称";
    case Error::kTooLong: return "分组名称过长";
    case Error::kReserved: return "不能使用系统保留分组名称";
    case Error::kDuplicate: return "分组名称已存在";
    case Error::kNotFound: return "此分组已更名或删除，请重新选择。";
  }
  return "保存失败，请重试";
}

slint::SharedString TrustFingerprint(std::string fingerprint) {
  for (size_t i = 8; i < fingerprint.size(); i += 9) fingerprint.insert(i, " ");
  return UiText(fingerprint);
}

ui::TrustedDeviceEntry TrustRow(const TrustedDevices::Device& device,
                               const std::string& remote = {}) {
  auto id = device.device_id;
  if (id.rfind("C-", 0) == 0) id.erase(0, 2);
  return {UiText(remote), UiText(device.public_key),
      UiText(device.name.empty() ? id : device.name), UiText(id), {}};
}

void RegisterFontAwesome(slint::Window& window) {
  if (const auto error = window.window_handle().register_font_from_data(
          fa_solid_900_ttf, fa_solid_900_ttf_len)) {
    LOG_ERROR("Failed to register Font Awesome for Slint window: {}",
              error->data());
  }
}

std::string FormatPeerId(const char* id) {
  if (!id) {
    return {};
  }
  std::string compact(id);
  if (compact.size() != 9) {
    return compact;
  }
  compact.insert(3, " ");
  compact.insert(7, " ");
  return compact;
}

std::string FormatRemotePeerIdInput(std::string_view input) {
  std::string digits = gallery::Workspace::NormalizeId(std::string(input));
  digits.erase(std::remove_if(digits.begin(), digits.end(),
                              [](unsigned char c) {
                                return c < '0' || c > '9';
                              }),
               digits.end());
  if (digits.size() > 9) {
    digits.resize(9);
  }
  if (digits.size() > 3) {
    digits.insert(3, " ");
  }
  if (digits.size() > 7) {
    digits.insert(7, " ");
  }
  return digits;
}

std::string CompactPeerId(std::string id) {
  return gallery::Workspace::NormalizeId(id);
}

std::string Trim(std::string value) {
  const auto first =
      std::find_if_not(value.begin(), value.end(),
                       [](unsigned char ch) { return std::isspace(ch) != 0; });
  const auto last =
      std::find_if_not(value.rbegin(), value.rend(), [](unsigned char ch) {
        return std::isspace(ch) != 0;
      }).base();
  if (first >= last) {
    return {};
  }
  return std::string(first, last);
}

std::optional<int> ParsePort(const slint::SharedString& text) {
  const std::string value(text);
  int port = 0;
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), port);
  if (error != std::errc{} || end != value.data() + value.size() || port <= 0 ||
      port > 65535) {
    return std::nullopt;
  }
  return port;
}

std::string ConnectionStatusText(MiniRtcConnectionStatus status, int language) {
  switch (status) {
    case MiniRtcConnectionConnected:
      return localization::p2p_connected[language];
    case MiniRtcConnectionConnecting:
      return localization::p2p_connecting[language];
    case MiniRtcConnectionGathering:
      return localization::p2p_gathering[language];
    case MiniRtcConnectionDisconnected:
      return localization::p2p_disconnected[language];
    case MiniRtcConnectionNoSuchTransmissionId:
      return localization::no_such_id[language];
    case MiniRtcConnectionIncorrectPassword:
      return localization::reinput_password[language];
    case MiniRtcConnectionClosed:
      return localization::p2p_closed[language];
    case MiniRtcConnectionRemoteUnavailable:
      return localization::device_offline[language];
    case MiniRtcConnectionProxyRelayUnavailable:
      return localization::proxy_relay_unavailable[language];
    case MiniRtcConnectionFailed:
    default:
      return localization::p2p_failed[language];
  }
}

HomeRemoteUpdateTransportStatus ToHomeRemoteUpdateTransportStatus(
    MiniRtcConnectionStatus status) noexcept {
  switch (status) {
    case MiniRtcConnectionConnecting:
      return HomeRemoteUpdateTransportStatus::Connecting;
    case MiniRtcConnectionConnected:
      return HomeRemoteUpdateTransportStatus::Connected;
    case MiniRtcConnectionGathering:
      return HomeRemoteUpdateTransportStatus::Gathering;
    case MiniRtcConnectionDisconnected:
      return HomeRemoteUpdateTransportStatus::Disconnected;
    case MiniRtcConnectionClosed:
      return HomeRemoteUpdateTransportStatus::Closed;
    case MiniRtcConnectionIncorrectPassword:
      return HomeRemoteUpdateTransportStatus::IncorrectPassword;
    case MiniRtcConnectionNoSuchTransmissionId:
      return HomeRemoteUpdateTransportStatus::NoSuchTransmissionId;
    case MiniRtcConnectionRemoteUnavailable:
      return HomeRemoteUpdateTransportStatus::RemoteUnavailable;
    case MiniRtcConnectionProxyRelayUnavailable:
      return HomeRemoteUpdateTransportStatus::ProxyRelayUnavailable;
    case MiniRtcConnectionFailed:
    default:
      return HomeRemoteUpdateTransportStatus::Failed;
  }
}

MiniRtcConnectionStatus FromHomeRemoteUpdateTransportStatus(
    HomeRemoteUpdateTransportStatus status) noexcept {
  switch (status) {
    case HomeRemoteUpdateTransportStatus::Connecting:
      return MiniRtcConnectionConnecting;
    case HomeRemoteUpdateTransportStatus::Connected:
      return MiniRtcConnectionConnected;
    case HomeRemoteUpdateTransportStatus::Gathering:
      return MiniRtcConnectionGathering;
    case HomeRemoteUpdateTransportStatus::Disconnected:
      return MiniRtcConnectionDisconnected;
    case HomeRemoteUpdateTransportStatus::Closed:
      return MiniRtcConnectionClosed;
    case HomeRemoteUpdateTransportStatus::IncorrectPassword:
      return MiniRtcConnectionIncorrectPassword;
    case HomeRemoteUpdateTransportStatus::NoSuchTransmissionId:
      return MiniRtcConnectionNoSuchTransmissionId;
    case HomeRemoteUpdateTransportStatus::RemoteUnavailable:
      return MiniRtcConnectionRemoteUnavailable;
    case HomeRemoteUpdateTransportStatus::ProxyRelayUnavailable:
      return MiniRtcConnectionProxyRelayUnavailable;
    case HomeRemoteUpdateTransportStatus::Failed:
    default:
      return MiniRtcConnectionFailed;
  }
}

std::string FormatHomeRemoteUpdateReason(const std::string& reason, int lang);

const char* PlatformLabel(HostPlatform platform) {
  const char* name = "—";
  switch (platform) {
    case HostPlatform::Windows: name = "Windows"; break;
    case HostPlatform::MacOS: name = "macOS"; break;
    case HostPlatform::Linux: name = "Linux"; break;
    case HostPlatform::IOS: name = "iOS"; break;
    case HostPlatform::Android: name = "Android"; break;
    case HostPlatform::HarmonyOS: name = "HarmonyOS"; break;
    default: break;
  }
  return name;
}

std::string PlatformVersion(HostPlatform platform, const std::string& version) {
  const auto* name = PlatformLabel(platform);
  if (platform == HostPlatform::Unknown && version.empty()) return "—";
  return std::string(name) + " / " + (version.empty() ? "—" : version);
}

std::string FormatResolution(int width, int height) {
  return std::to_string(width) + " × " + std::to_string(height);
}

std::string FormatBitrate(uint32_t bits_per_second) {
  char text[48];
  if (bits_per_second < 1000) {
    std::snprintf(text, sizeof(text), "%u bps", bits_per_second);
  } else if (bits_per_second < 1000000) {
    std::snprintf(text, sizeof(text), "%u kbps", bits_per_second / 1000);
  } else {
    std::snprintf(text, sizeof(text), "%.1f Mbps", bits_per_second / 1000000.0);
  }
  return text;
}

std::string FormatTransferRate(uint32_t bits_per_second) {
  return bits_per_second == 0 ? std::string{} : FormatBitrate(bits_per_second);
}

std::string FormatLossRate(float loss_rate) {
  if (loss_rate < 0.01f) {
    return "0%";
  }
  char text[24];
  std::snprintf(text, sizeof(text), "%.0f%%", loss_rate * 100.0f);
  return text;
}

template <size_t N>
std::string_view BoundedStringView(const char (&buffer)[N]) {
  return std::string_view(buffer, strnlen(buffer, N));
}

std::string FormatNatStep(int32_t step) {
  if (step == 0) return {};
  return "(" + std::string(step > 0 ? "+" : "") + std::to_string(step) + ")";
}

std::string FormatNatEndpoint(std::string_view nat_type, int32_t step) {
  if (nat_type.empty()) return {};
  if (nat_type == "none") return "None";
  if (nat_type == "cone") return "Cone";
  if (nat_type == "linear-symmetric") return "Linear" + FormatNatStep(step);
  if (nat_type == "random-symmetric") return "Random";
  if (nat_type == "unknown") return "Unknown";
  std::string formatted(nat_type);
  if (step != 0) formatted += FormatNatStep(step);
  return formatted;
}

std::string FormatNatFilterBadge(std::string_view filter) {
  if (filter == "full-cone") return "(FC)";
  if (filter == "restricted") return "(AR)";
  if (filter == "port-restricted") return "(PR)";
  return {};
}

std::string FormatNatSummary(const MiniRtcNetTrafficStats& stats) {
  std::string local = FormatNatEndpoint(
      BoundedStringView(stats.local_nat_type), stats.local_nat_step);
  const std::string filter_badge =
      FormatNatFilterBadge(BoundedStringView(stats.local_nat_filter));
  if (!local.empty() && !filter_badge.empty()) {
    local += filter_badge;
  }
  const std::string remote = FormatNatEndpoint(
      BoundedStringView(stats.remote_nat_type), stats.remote_nat_step);
  if (local.empty() && remote.empty()) return {};
  std::string out = (local.empty() ? "?" : local) + " ↔ " +
                    (remote.empty() ? "?" : remote);
  const std::string_view tcp_nat = BoundedStringView(stats.tcp_nat_type);
  if (!tcp_nat.empty() && tcp_nat != "unknown") {
    out += " · TCP:" + FormatNatEndpoint(tcp_nat, 0);
  }
  return out;
}

std::string FormatPunchSummary(const MiniRtcNetTrafficStats& stats) {
  const std::string_view strategy = BoundedStringView(stats.punch_strategy);
  const std::string_view stage = BoundedStringView(stats.punch_stage);
  const std::string_view transport = BoundedStringView(stats.p2p_transport);
  std::string summary;
  if (transport == "TCP") {
    summary = "[TCP P2P]";
  }
  if (!strategy.empty()) {
    if (!summary.empty()) summary += " ";
    summary.append(strategy.data(), strategy.size());
  }
  if (!stage.empty()) {
    if (!summary.empty()) summary += " · ";
    summary.append(stage.data(), stage.size());
  }
  std::string detail;
  if (stats.punch_epoch > 0) {
    detail = "E" + std::to_string(stats.punch_epoch);
  }
  if (stats.multi_egress_ip_count > 1) {
    if (!detail.empty()) detail += " · ";
    detail += std::to_string(stats.multi_egress_ip_count) + "IP";
  }
  if (stats.path_mtu > 1200) {
    if (!detail.empty()) detail += " · ";
    detail += "MTU " + std::to_string(stats.path_mtu);
  }
  if (stats.roam_rebind_count > 0) {
    if (!detail.empty()) detail += " · ";
    detail += "Roam×" + std::to_string(stats.roam_rebind_count);
  }
  if (stats.captive_portal_detected) {
    if (!detail.empty()) detail += " · ";
    detail += "CaptivePortal";
  }
  if (stats.punch_elapsed_ms > 0) {
    if (!detail.empty()) detail += " · ";
    if (stats.punch_elapsed_ms >= 1000) {
      detail += std::to_string(stats.punch_elapsed_ms / 1000) + "s";
    } else {
      detail += std::to_string(stats.punch_elapsed_ms) + "ms";
    }
  }
  if (!detail.empty()) {
    if (!summary.empty()) {
      summary += " (" + detail + ")";
    } else {
      summary = std::move(detail);
    }
  }
  return summary;
}

std::string FormatPortMapping(const MiniRtcNetTrafficStats& stats) {
  const std::string_view protocol =
      BoundedStringView(stats.port_mapping_protocol);
  const std::string_view endpoint =
      BoundedStringView(stats.port_mapping_endpoint);
  if (protocol.empty() && endpoint.empty()) return {};
  std::string result;
  if (protocol.empty()) {
    result.assign(endpoint.data(), endpoint.size());
  } else if (endpoint.empty()) {
    result.assign(protocol.data(), protocol.size());
  } else {
    result.assign(protocol.data(), protocol.size());
    result.push_back(' ');
    result.append(endpoint.data(), endpoint.size());
  }
  if (stats.port_mapping_injected) {
    result += " ✓";
  }
  if (stats.port_mapping_renew_count > 0) {
    result += " (↻" + std::to_string(stats.port_mapping_renew_count) + ")";
  }
  return result;
}

std::string FormatDegradeSummary(const MiniRtcNetTrafficStats& stats,
                                 int language_index) {
  if (stats.route_degrade_count == 0) return {};
  const int lang = localization::detail::ClampLanguageIndex(language_index);
  std::string summary;
  if (lang == 0) {
    summary = "自动降级 " + std::to_string(stats.route_degrade_count) + " 次";
  } else if (lang == 3) {
    summary = "自動降級 " + std::to_string(stats.route_degrade_count) + " 次";
  } else {
    summary =
        "Auto-downgraded " + std::to_string(stats.route_degrade_count) + "x";
  }
  const std::string_view reason = BoundedStringView(stats.route_degrade_reason);
  if (!reason.empty()) {
    summary += " (";
    summary.append(reason.data(), reason.size());
    summary.push_back(')');
  }
  return summary;
}

gui_detail::ConnectionModeKind ClassifySessionConnectionMode(
    const gui_detail::RemoteSession& props,
    const MiniRtcNetTrafficStats& stats) {
  const bool is_lan_session = props.lan_session_ != nullptr;
  const MiniRtcTraversalMode traversal =
      is_lan_session ? MiniRtcTraversalP2P : props.traversal_mode_.load();
  const std::string_view target_address =
      is_lan_session ? std::string_view(props.lan_session_->target.address)
                     : std::string_view{};
  return gui_detail::ClassifyConnectionMode(traversal, stats, is_lan_session,
                                            target_address);
}

VideoRenderer::DirectScanoutStatsOverlay::Tone GameHudModeTone(
    gui_detail::ConnectionModeKind mode, const MiniRtcNetTrafficStats& stats,
    std::optional<double> rtt_ms) {
  using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
  if (mode == gui_detail::ConnectionModeKind::Unknown) return Tone::Neutral;
  const float loss =
      (stats.video_inbound_stats.rtp_packet_count > 0 &&
       std::isfinite(stats.video_inbound_stats.loss_rate))
          ? std::clamp(stats.video_inbound_stats.loss_rate, 0.0f, 1.0f)
          : 0.0f;
  if (loss >= 0.05f || (rtt_ms && *rtt_ms >= 150.0)) return Tone::Danger;
  if (gui_detail::IsRelayConnectionMode(mode)) return Tone::Warning;
  if (loss >= 0.01f || (rtt_ms && *rtt_ms >= 60.0)) return Tone::Warning;
  return Tone::Good;
}

VideoRenderer::DirectScanoutStatsOverlay::Tone GameHudVideoLatencyTone(
    const std::optional<VideoLatencyStats::Snapshot>& latency) {
  using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
  if (!latency) return Tone::Neutral;
  const double ms = latency->MedianE2eMs();
  if (ms < 25.0) return Tone::Good;
  if (ms < 60.0) return Tone::Warning;
  return Tone::Danger;
}

VideoRenderer::DirectScanoutStatsOverlay::Tone GameHudRttTone(
    std::optional<double> rtt_ms) {
  using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
  if (!rtt_ms) return Tone::Neutral;
  if (*rtt_ms < 40.0) return Tone::Good;
  if (*rtt_ms < 100.0) return Tone::Warning;
  return Tone::Danger;
}

VideoRenderer::DirectScanoutStatsOverlay::Tone GameHudFpsTone(
    int fps, std::optional<int> target_fps) {
  using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
  if (fps <= 0) return Tone::Neutral;
  const int target = target_fps ? std::max(*target_fps, 30) : 60;
  if (fps >= std::max(55, target * 9 / 10)) return Tone::Good;
  if (fps >= 30) return Tone::Warning;
  return Tone::Danger;
}

VideoRenderer::DirectScanoutStatsOverlay::Tone GameHudBitrateLossTone(
    const MiniRtcNetTrafficStats& stats) {
  using Tone = VideoRenderer::DirectScanoutStatsOverlay::Tone;
  if (stats.video_inbound_stats.rtp_packet_count == 0 ||
      !std::isfinite(stats.video_inbound_stats.loss_rate)) {
    return Tone::Neutral;
  }
  const float loss = std::clamp(stats.video_inbound_stats.loss_rate, 0.0f, 1.0f);
  if (loss >= 0.05f) return Tone::Danger;
  if (loss >= 0.01f) return Tone::Warning;
  return Tone::Neutral;
}

std::string FormatGameHudBitrateLoss(const MiniRtcNetTrafficStats& stats) {
  const uint32_t bps = stats.video_inbound_stats.bitrate > 0
                           ? stats.video_inbound_stats.bitrate
                           : stats.total_inbound_stats.bitrate;
  if (bps == 0 && stats.video_inbound_stats.rtp_packet_count == 0) {
    return "—";
  }
  return FormatBitrate(bps) + " · " +
         FormatLossRate(stats.video_inbound_stats.loss_rate);
}

std::optional<uint64_t> ParseRemoteAppWindowId(const slint::SharedString& text) {
  const std::string_view value(text.data(), text.size());
  if (value.empty()) return std::nullopt;
  uint64_t id = 0;
  const auto [end, ec] =
      std::from_chars(value.data(), value.data() + value.size(), id);
  if (ec != std::errc{} || end != value.data() + value.size() || id == 0) {
    return std::nullopt;
  }
  return id;
}

std::string RemoteAppUnsupportedText(HostPlatform platform, int language) {
  return platform == HostPlatform::Linux
             ? localization::Literal(
                   "应用远控仅支持 Windows、macOS 与 Linux X11 会话，Wayland "
                   "会话请使用全桌面模式。",
                   language)
             : localization::Literal("当前远端设备不支持应用远控。", language);
}

std::string RemoteAppErrorMessage(std::string_view code, HostPlatform platform,
                                  int language) {
  if (code.empty()) return {};
  if (code == "window_closed" || code == "window_not_found") {
    return localization::Literal(
        "远端应用窗口已关闭，请选择其他应用或切回全桌面。", language);
  }
  if (code == "capture_failed" || code == "capture_start_failed") {
    return localization::Literal(
        "远端应用窗口捕获失败，请重试、选择其他应用或切回全桌面。", language);
  }
  if (code == "screen_locked") {
    return localization::Literal(
        "远端设备已锁屏，请先解锁后再使用应用远控。", language);
  }
  if (code == "privacy_paused") {
    return localization::Literal(
        "远端隐私保护已暂停远程会话，请恢复隐私屏状态后再使用应用远控。", language);
  }
  if (code == "remote_app_unsupported" || code == "host_mirror_unsupported" ||
      code == "local_system_forbidden" || code == "unattended_host_forbidden" ||
      code == "unsupported_version" || code == "unsupported_slot") {
    return RemoteAppUnsupportedText(platform, language);
  }
  return localization::Literal("当前远端设备不支持应用远控。", language);
}

std::string FormatFileSize(uint64_t bytes) {
  char text[48];
  if (bytes < 1024) {
    std::snprintf(text, sizeof(text), "%llu B",
                  static_cast<unsigned long long>(bytes));
  } else if (bytes < 1024 * 1024) {
    std::snprintf(text, sizeof(text), "%.2f KB", bytes / 1024.0);
  } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
    std::snprintf(text, sizeof(text), "%.2f MB", bytes / (1024.0 * 1024.0));
  } else {
    std::snprintf(text, sizeof(text), "%.2f GB",
                  bytes / (1024.0 * 1024.0 * 1024.0));
  }
  return text;
}

uint32_t DecodeFirstUtf8CodePoint(const std::string& text) {
  if (text.empty()) {
    return 0;
  }
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  if (bytes[0] < 0x80) {
    return bytes[0];
  }
  if ((bytes[0] & 0xE0) == 0xC0 && text.size() >= 2) {
    return ((bytes[0] & 0x1F) << 6) | (bytes[1] & 0x3F);
  }
  if ((bytes[0] & 0xF0) == 0xE0 && text.size() >= 3) {
    return ((bytes[0] & 0x0F) << 12) | ((bytes[1] & 0x3F) << 6) |
           (bytes[2] & 0x3F);
  }
  if ((bytes[0] & 0xF8) == 0xF0 && text.size() >= 4) {
    return ((bytes[0] & 0x07) << 18) | ((bytes[1] & 0x3F) << 12) |
           ((bytes[2] & 0x3F) << 6) | (bytes[3] & 0x3F);
  }
  return 0;
}

int SlintKeyToWindowsVk(const std::string& text) {
  const uint32_t key = DecodeFirstUtf8CodePoint(text);
  if (const int vk = UsTypingKey(key).vk) return vk;
  if (key >= 0xF704 && key <= 0xF71B) {
    return 0x70 + static_cast<int>(key - 0xF704);
  }

  switch (key) {
    case 0x08:
      return 0x08;
    case 0x09:
    case 0x19:
      return 0x09;
    case 0x0A:
    case 0x0D:
      return 0x0D;
    case 0x1B:
      return 0x1B;
    case 0x7F:
      return 0x2E;
    case 0x10:
      return 0xA0;
    case 0x15:
      return 0xA1;
#ifdef __APPLE__
    // Slint reports Command as Control and Control as Meta on macOS.
    // Match native capture before the per-session Ctrl/Command swap.
    case 0x11:
      return 0x5B;
    case 0x16:
      return 0x5C;
    case 0x17:
      return 0xA2;
    case 0x18:
      return 0xA3;
#else
    case 0x11:
      return 0xA2;
    case 0x16:
      return 0xA3;
    case 0x17:
      return 0x5B;
    case 0x18:
      return 0x5C;
#endif
    case 0x12:
      return 0xA4;
#if defined(__linux__) && !defined(__OHOS__)
    case 0xF749:  // Right Alt in the Linux Slint runtime.
#endif
    case 0x13:
      return 0xA5;
    case 0x14:
      return 0x14;
    case 0x20:
      return 0x20;
    case 0xF700:
      return 0x26;
    case 0xF701:
      return 0x28;
    case 0xF702:
      return 0x25;
    case 0xF703:
      return 0x27;
    case 0xF727:
      return 0x2D;
    case 0xF729:
      return 0x24;
    case 0xF72B:
      return 0x23;
    case 0xF72C:
      return 0x21;
    case 0xF72D:
      return 0x22;
    case 0xF72F:
      return 0x91;
    case 0xF730:
      return 0x13;
    case 0xF731:
      return 0x2C;
    case 0xF734:
      return 0xB2;
    case 0xF735:
      return 0x5D;
    case 0xF748:
      return 0xA6;
    default:
      return -1;
  }
}

struct WindowDragState {
  bool active = false;
  bool use_global_pointer = false;
  float pointer_start_x = 0;
  float pointer_start_y = 0;
  float last_local_x = 0;
  float last_local_y = 0;
  float global_to_physical_scale = 1;
  slint::PhysicalPosition window_start;
  slint::PhysicalPosition last_target;
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  std::unique_ptr<Display, decltype(&XCloseDisplay)> x11_display{nullptr,
                                                              XCloseDisplay};
  slint::Timer pointer_timer;
#endif

  bool ReadGlobalPointer(float* x, float* y) {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    const char* driver = SDL_GetCurrentVideoDriver();
    if (driver && std::strcmp(driver, "x11") == 0) {
      // Slint can dispatch motion before SDL pumps its XInput2 events, and
      // pointer warps do not emit raw motion at all. Query X11 directly so
      // dragging never depends on SDL's cached global pointer position.
      if (!x11_display) {
        x11_display.reset(XOpenDisplay(nullptr));
      }
      if (!x11_display) {
        return false;
      }
      ::Window root, child;
      int root_x, root_y, local_x, local_y;
      unsigned int buttons;
      if (!XQueryPointer(x11_display.get(), DefaultRootWindow(x11_display.get()),
                         &root, &child, &root_x, &root_y, &local_x, &local_y,
                         &buttons)) {
        return false;
      }
      *x = static_cast<float>(root_x);
      *y = static_cast<float>(root_y);
      return true;
    }
#endif
    SDL_GetGlobalMouseState(x, y);
    return true;
  }
};

bool CanUseGlobalPointerPosition() {
  const char* driver = SDL_GetCurrentVideoDriver();
  if (driver == nullptr) {
    return false;
  }
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  // Wayland deliberately does not expose global pointer coordinates or allow
  // clients to position top-level windows.
  return std::strcmp(driver, "wayland") != 0;
#else
  return true;
#endif
}

#ifndef __OHOS__
using ScreenPoint = std::pair<int, int>;

std::optional<ScreenPoint> RemoteFilePoint(gui_detail::RemoteSession& session, VideoPoint position) {
  std::lock_guard lock(session.remote_version_mutex_);
  const int index = session.selected_display_;
  if (index < 0 || index >= static_cast<int>(session.display_info_list_.size())) return {};
  const auto& d = session.display_info_list_[index];
  if (d.width <= 0 || d.height <= 0) return {};
  return ScreenPoint{d.left + std::clamp(static_cast<int>(position.x * d.width), 0, d.width - 1),
                     d.top + std::clamp(static_cast<int>(position.y * d.height), 0, d.height - 1)};
}

std::optional<ScreenPoint> LocalFilePoint(const slint::Window& window, float x, float y) {
  // Winit can deliver a captured release after CursorLeft with (-1, -1)
  // instead of a final CursorMoved. Never treat that sentinel as a folder.
#if defined(__APPLE__)
  int sx, sy;
  if (MacFileDragScreenPoint(window.appkit_view(), x, y, sx, sy)) return ScreenPoint{sx, sy};
#elif defined(_WIN32)
  POINT point{std::lround(x * window.scale_factor()), std::lround(y * window.scale_factor())};
  if ((x == -1 && y == -1) ? GetCursorPos(&point) : ClientToScreen(window.win32_hwnd(), &point))
    return ScreenPoint{point.x, point.y};
#elif defined(__linux__)
  if (window.wayland_surface()) return {};
  std::unique_ptr<Display, decltype(&XCloseDisplay)> display(XOpenDisplay(nullptr), XCloseDisplay);
  if (!display) return {};
  int sx, sy;
  ::Window child;
  if (x == -1 && y == -1) {
    ::Window root;
    int local_x, local_y;
    unsigned buttons;
    if (XQueryPointer(display.get(), DefaultRootWindow(display.get()), &root, &child,
                      &sx, &sy, &local_x, &local_y, &buttons)) return ScreenPoint{sx, sy};
    return {};
  }
  const auto active = ActiveX11StreamWindow(display.get(), window);
  if (active && XTranslateCoordinates(display.get(), active, DefaultRootWindow(display.get()),
      std::lround(x * window.scale_factor()), std::lround(y * window.scale_factor()), &sx, &sy, &child))
    return ScreenPoint{sx, sy};
#endif
  return {};
}

std::optional<VideoPoint> FileDropPosition(const slint::Window& window) {
  float x = 0, y = 0;
#if defined(_WIN32)
  POINT point{};
  if (!GetCursorPos(&point) || !ScreenToClient(window.win32_hwnd(), &point)) return {};
  x = point.x / window.scale_factor();
  y = point.y / window.scale_factor();
#elif defined(__APPLE__)
  if (!MacFileDropPosition(window.appkit_view(), x, y)) return {};
#elif defined(__linux__)
  if (window.wayland_surface()) return {};
  std::unique_ptr<Display, decltype(&XCloseDisplay)> display(XOpenDisplay(nullptr), XCloseDisplay);
  if (!display) return {};
  ::Window current = DefaultRootWindow(display.get()), root, child;
  int rx, ry, cx, cy;
  unsigned int buttons;
  for (;;) {
    if (!XQueryPointer(display.get(), current, &root, &child, &rx, &ry, &cx, &cy, &buttons))
      return {};
    if (X11GetWindowProcessId(display.get(), current) == static_cast<unsigned long>(getpid())) break;
    if (!child) return {};
    current = child;
  }
  x = cx / window.scale_factor();
  y = cy / window.scale_factor();
#else
  return {};
#endif
  return VideoPoint{x, y};
}
#endif

#if defined(_WIN32) || defined(__APPLE__)
auto StreamKeyboardTarget(const slint::Window& window) {
#if defined(_WIN32)
  return [hwnd = window.win32_hwnd()] {
    POINT point{};
    return hwnd && GetForegroundWindow() == hwnd && GetCursorPos(&point) &&
           GetAncestor(WindowFromPoint(point), GA_ROOT) == hwnd;
  };
#else
  return [view = window.appkit_view()] { return IsMacStreamKeyboardTarget(view); };
#endif
}

auto StreamExtendedKeyboardTarget(const slint::Window& window) {
#if defined(_WIN32)
  return [hwnd = window.win32_hwnd()] {
    return hwnd && GetForegroundWindow() == hwnd;
  };
#else
  return [view = window.appkit_view()] {
    return view && IsStreamWindowActive(view);
  };
#endif
}
#endif

std::optional<VideoPoint> StreamPointerPosition(const slint::Window& window) {
#if defined(_WIN32)
  const HWND hwnd = window.win32_hwnd();
  POINT point{};
  if (!hwnd || GetForegroundWindow() != hwnd || !GetCursorPos(&point) ||
      !ScreenToClient(hwnd, &point)) return {};
  const float scale = window.scale_factor();
  return VideoPoint{point.x / scale, point.y / scale};
#elif defined(__APPLE__)
  VideoPoint point{};
  if (GetMacStreamPointerPosition(window.appkit_view(), point.x, point.y)) return point;
  return {};
#elif defined(__linux__) && !defined(__OHOS__)
  if (window.wayland_surface()) return {};
  std::unique_ptr<Display, decltype(&XCloseDisplay)> display(XOpenDisplay(nullptr), XCloseDisplay);
  const auto active = ActiveX11StreamWindow(display.get(), window);
  ::Window root, child;
  int root_x, root_y, client_x, client_y;
  unsigned int buttons;
  if (!active || !XQueryPointer(display.get(), active, &root, &child, &root_x, &root_y,
                               &client_x, &client_y, &buttons)) return {};
  const float scale = window.scale_factor();
  return VideoPoint{client_x / scale, client_y / scale};
#else
  return {};
#endif
}

// Place the native cursor in the stream's client area so Slint hit-tests its
// controls at the same position as the scaled video cursor. A video edge exit
// can also land outside the window if the destination is on a display.
bool PlaceStreamControlPointer(const slint::Window& window, float x, float y,
                               bool edge_exit = false) {
#if defined(_WIN32)
  const HWND hwnd = window.win32_hwnd();
  if (!hwnd || GetForegroundWindow() != hwnd) return false;
  RECT client{};
  POINT current{};
  if (!GetClientRect(hwnd, &client) || IsRectEmpty(&client) || !GetCursorPos(&current) ||
      GetAncestor(WindowFromPoint(current), GA_ROOT) != hwnd ||
      !ScreenToClient(hwnd, &current) || !PtInRect(&client, current)) return false;
  const float scale = window.scale_factor();
  POINT target{std::lround(x * scale), std::lround(y * scale)};
  if (!edge_exit) {
    target.x = std::clamp(target.x, client.left, client.right - 1);
    target.y = std::clamp(target.y, client.top, client.bottom - 1);
  }
  if (!ClientToScreen(hwnd, &target)) return false;
  const bool valid_target = edge_exit ? MonitorFromPoint(target, MONITOR_DEFAULTTONULL) != nullptr
                                     : GetAncestor(WindowFromPoint(target), GA_ROOT) == hwnd;
  return valid_target && SetCursorPos(target.x, target.y) && GetCursorPos(&current) &&
         current.x == target.x && current.y == target.y;
#elif defined(__APPLE__)
  return edge_exit ? PlaceMacStreamEdgePointer(window.appkit_view(), x, y)
                   : PlaceMacStreamControlPointer(window.appkit_view(), x, y);
#elif defined(__linux__) && !defined(__OHOS__)
  if (window.wayland_surface()) return false;
  std::unique_ptr<Display, decltype(&XCloseDisplay)> display(XOpenDisplay(nullptr), XCloseDisplay);
  const auto active = ActiveX11StreamWindow(display.get(), window);
  if (!active) return false;
  const auto size = window.size();
  if (!size.width || !size.height) return false;
  const float scale = window.scale_factor();
  int px = std::lround(x * scale);
  int py = std::lround(y * scale);
  if (edge_exit) {
    const auto screen_root = DefaultRootWindow(display.get());
    int screen_x, screen_y;
    ::Window child;
    if (!XTranslateCoordinates(display.get(), active, screen_root, px, py,
                               &screen_x, &screen_y, &child) ||
        !X11PointOnDisplay(display.get(), screen_root, screen_x, screen_y)) return false;
    XWarpPointer(display.get(), active, screen_root, 0, 0, 0, 0, screen_x, screen_y);
  } else {
    px = std::clamp(px, 0, static_cast<int>(size.width) - 1);
    py = std::clamp(py, 0, static_cast<int>(size.height) - 1);
    XWarpPointer(display.get(), active, active, 0, 0, 0, 0, px, py);
  }
  ::Window root, child;
  int root_x, root_y, client_x, client_y;
  unsigned int buttons;
  return XQueryPointer(display.get(), active, &root, &child, &root_x, &root_y,
                       &client_x, &client_y, &buttons) && client_x == px && client_y == py;
#else
  return false;
#endif
}

constexpr int kStreamTitlebarLogicalHeight = 32;

template <typename Component>
bool PositionWindowAtCenter(const Component& component, const slint::Window& anchor,
                            window_work_area::WindowFit& fit, float width, float height) {
  const auto display = window_work_area::DisplayOf(anchor);
  const auto area = window_work_area::Query(display, anchor.scale_factor());
  if (!area) {
#if defined(_WIN32)
    return CenterWindowOnMonitor(component->window(), anchor, width, height);
#else
    return false;
#endif
  }
  fit.Remember(display, *area);
  fit.Fit(component, *area, {width, height}, &anchor);
  return window_work_area::CanPosition(component->window());
}

// A paused title-bar drag can span several work-area checks. Leave the frame
// and the saved normal size alone until the native move/resize loop exits.
template <typename Component>
bool UpdateStreamWindowFit(const Component& component, window_work_area::WindowFit& fit,
                           std::optional<window_work_area::Size> preferred = std::nullopt) {
  bool move_finished = false;
#if defined(_WIN32)
  const auto move = PollWindowsStreamMove(component);
  if (move == WindowsStreamMove::Active) return false;
  move_finished = move != WindowsStreamMove::Idle;
  // A border resize that crosses monitors takes precedence over the saved size.
  if (move == WindowsStreamMove::Resized) preferred.reset();
#endif
  const auto& window = component->window();
  if (const auto area = fit.Changed(window, move_finished)) {
    fit.Fit(component, *area, preferred ? *preferred : window_work_area::CurrentSize(window));
  }
  return true;
}

template <typename WindowHandle>
void DragWindow(WindowHandle& component, int phase, float mouse_x,
                float mouse_y, WindowDragState& state) {
  if (phase == 1) {
#if defined(__APPLE__)
    // Let AppKit run the native move loop. This preserves macOS window
    // snapping, Spaces, multi-display, and high-DPI behavior without manually
    // updating the window position for every pointer event.
    if (!StartNativeWindowDrag()) {
      LOG_WARN("Unable to start native macOS window drag");
    }
    state.active = false;
    return;
#endif
    auto& window = component->window();
    state.active = true;
    state.last_local_x = mouse_x;
    state.last_local_y = mouse_y;
    state.window_start = window.position();
    state.last_target = state.window_start;
    state.use_global_pointer =
        CanUseGlobalPointerPosition() &&
        state.ReadGlobalPointer(&state.pointer_start_x, &state.pointer_start_y);
    if (state.use_global_pointer) {
#if defined(__APPLE__)
      // Cocoa reports global pointer positions in logical screen points,
      // while Slint/winit accepts physical window positions.
      state.global_to_physical_scale = window.scale_factor();
#else
      state.global_to_physical_scale = 1.0f;
#endif
    }
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    if (state.use_global_pointer && state.x11_display) {
      // Moving the window can leave consecutive pointer events at identical
      // local coordinates, so Slint need not emit another TouchArea::moved.
      // Follow the global pointer throughout the drag, including those moves.
      state.pointer_timer.start(
          slint::TimerMode::Repeated, std::chrono::milliseconds(16),
          [weak = slint::ComponentWeakHandle(component), &state] {
            if (auto window = weak.lock()) {
              DragWindow(*window, 2, 0, 0, state);
            } else {
              state.active = false;
              state.pointer_timer.stop();
            }
          });
    }
#endif
    return;
  }
  if (phase == 0) {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    state.pointer_timer.stop();
    if (state.use_global_pointer && state.x11_display) {
      DragWindow(component, 2, mouse_x, mouse_y, state);
    }
#endif
    state.active = false;
    return;
  }
  if (!state.active || phase != 2) {
    return;
  }

  auto& window = component->window();
  if (state.use_global_pointer) {
    float pointer_x = 0;
    float pointer_y = 0;
    if (!state.ReadGlobalPointer(&pointer_x, &pointer_y)) {
      return;
    }
    const int delta_x = static_cast<int>(std::lround(
        (pointer_x - state.pointer_start_x) * state.global_to_physical_scale));
    const int delta_y = static_cast<int>(std::lround(
        (pointer_y - state.pointer_start_y) * state.global_to_physical_scale));
    const slint::PhysicalPosition target(slint::Point<int32_t>{
        state.window_start.x + delta_x, state.window_start.y + delta_y});
    if (target.x != state.last_target.x || target.y != state.last_target.y) {
      window.set_position(target);
      state.last_target = target;
    }
    return;
  }

  // Retain the previous behavior for backends without global pointer access.
  const float scale = window.scale_factor();
  const auto position = window.position();
  const int delta_x =
      static_cast<int>(std::lround((mouse_x - state.last_local_x) * scale));
  const int delta_y =
      static_cast<int>(std::lround((mouse_y - state.last_local_y) * scale));
  if (delta_x != 0 || delta_y != 0) {
    window.set_position(slint::PhysicalPosition(
        slint::Point<int32_t>{position.x + delta_x, position.y + delta_y}));
  }
  state.last_local_x = mouse_x;
  state.last_local_y = mouse_y;
}

struct CursorTexture {
  std::weak_ptr<const CapturedCursorImage> pixels;
  slint::Image image;
  float bitmap_scale = 1.f;
};

CursorTexture MakeCursorTexture(const std::shared_ptr<const CapturedCursorImage>& bitmap) {
  slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels(bitmap->width, bitmap->height);
  std::memcpy(pixels.begin(), bitmap->rgba.data(), bitmap->rgba.size());
  constexpr float kVisibleEdge = 21.f;  // Logical height of the fallback arrow.
  return {bitmap, slint::Image(std::move(pixels)), 1.f / CursorPixelsPerLogicalUnit(*bitmap, kVisibleEdge)};
}

void* NativeCursorWindow([[maybe_unused]] slint::Window& window) {
#if defined(__APPLE__)
  return window.appkit_view();
#elif defined(_WIN32)
  return window.win32_hwnd();
#else
  return nullptr;
#endif
}

template <class Window>
void SyncWindowCursor(Window& window, void* handle, const CapturedCursorImage* bitmap, uint64_t id) {
  if (!handle) return;
  NativeCursorSpec spec;
  if (window->get_native_cursor_wants_transparent()) {
    spec.mode = NativeCursorMode::Transparent;
  } else if (window->get_native_cursor_wants_bitmap() && bitmap) {
    spec.mode = NativeCursorMode::Bitmap;
    spec.image_id = id;
    spec.bitmap = bitmap;
    spec.scale = window->get_remote_cursor_bitmap_scale();
  }
  if (spec.mode != NativeCursorMode::System) {
    const auto bounds = window->get_remote_cursor_frame();
    spec.bounds = {bounds.x, bounds.y, bounds.width, bounds.height};
  }
  const auto mode = ApplyNativeStreamCursor(handle, spec);
  window->set_native_cursor_active(mode == NativeCursorMode::Bitmap);
  window->set_native_cursor_transparent(mode == NativeCursorMode::Transparent);
}

}  // namespace

struct GuiApplication::StreamView {
  explicit StreamView(std::shared_ptr<RemoteSession> props)
      : session(std::move(props)), renderer(CreateVideoRenderer()),
        presenter(renderer, session->remote_id_) {}

  std::shared_ptr<RemoteSession> session;
  bool waiting_for_peer = false;
  gui_detail::InSessionReconnectBackoff in_session_reconnect;
  struct ReconnectTarget {
    std::string remote_id;
    std::string password;
    bool remember_password = false;
    bool view_only = false;
    bool is_lan = false;
    std::string lan_address;
    uint16_t lan_port = 0;
    bool attempt_in_flight = false;
    std::string pending_session_id;
  } reconnect_target;
  bool remote_lock_banner_dismissed = false;
  bool remote_lock_was_locked = false;
  uint32_t remote_lock_dismissed_revision = 0;
  uint64_t privacy_query_last_status_tick = 0;
  uint32_t privacy_query_consecutive_retries = 0;
  bool privacy_last_confirmed_enabled = false;
  bool privacy_has_toast_revision = false;
  uint32_t privacy_last_toast_revision = 0;
  bool privacy_window_was_active = false;
  static constexpr uint32_t kMaxPrivacyQueryConsecutiveRetries = 3;
  int applied_quality_preset = 0;
  bool quality_preset_initialized = false;
  KeyboardMappingDraft mapping;
  bool device_mapping = false;
  bool reset_mapping = false;
  std::shared_ptr<VideoRenderer> renderer;
  SlintVideoPresenter<> presenter;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> display_model =
      std::make_shared<slint::VectorModel<slint::SharedString>>();
  std::shared_ptr<slint::VectorModel<slint::SharedString>> display_tab_model =
      std::make_shared<slint::VectorModel<slint::SharedString>>();
  std::shared_ptr<slint::VectorModel<slint::SharedString>> active_session_ids_model =
      std::make_shared<slint::VectorModel<slint::SharedString>>();
  std::shared_ptr<slint::VectorModel<slint::SharedString>> active_session_labels_model =
      std::make_shared<slint::VectorModel<slint::SharedString>>();
  bool mini_window_active = false;
  int mini_window_opacity = kMiniWindowMaxOpacityPercent;
  std::optional<ConfigCenter::StreamWindowSize> pre_mini_window_size;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> resolution_model =
      std::make_shared<slint::VectorModel<slint::SharedString>>();
  DisplayResolutionInfo resolution_choices;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> dpi_model =
      std::make_shared<slint::VectorModel<slint::SharedString>>();
  std::vector<int> dpi_choices;
  std::string dpi_choice_key;
  int dpi_choice_display_id = -1;
  int dpi_last_queried_display = -1;
  bool remote_update_toast_dismissed = false;
  RemoteUpdateStage remote_update_toast_stage = RemoteUpdateStage::idle;
  bool gamepad_save_failed = false;
  struct DisplayWindow {
    explicit DisplayWindow(std::shared_ptr<gui_detail::DisplayWindowFrame> frame)
        : frame(std::move(frame)), presenter(this->frame->renderer, this->frame->stream) {
      presenter.PrepareWindow(window, [weak = std::weak_ptr(this->frame)] {
        if (auto frame = weak.lock()) frame->MarkDirty();
      });
    }
    slint::ComponentHandle<ui::DisplayWindow> window = ui::DisplayWindow::create();
    std::shared_ptr<gui_detail::DisplayWindowFrame> frame;
    gui_detail::DisplayWindowFrame::Presenter presenter;
    window_work_area::WindowFit fit;
    FirstFrameRetry first_frame_retry;
    FirstFrameRetry::Clock::time_point visible_since = FirstFrameRetry::Clock::now();
#if defined(__APPLE__)
    bool titlebar_ready = false;
#elif defined(__linux__) && !defined(__OHOS__)
    WindowDragState drag;
#endif
#if defined(__APPLE__) || defined(_WIN32)
    DisplayDirectScanoutPolicy direct_scanout_policy;
#endif
#if defined(_WIN32)
    DisplayWindowedD3D11Policy windowed_d3d11_policy;
#endif
    std::weak_ptr<const CapturedCursorImage> cursor_pixels;
    void* native_cursor_window = nullptr;
    void DetachCursor() {
      if (auto* handle = std::exchange(native_cursor_window, nullptr)) ClearNativeStreamCursor(handle);
    }
    void Hide() {
      frame->visible = false;
      presenter.SetControlHandleOverlay({});
      presenter.SetDirectScanoutAllowed(false);
      presenter.SetWindowedD3D11Allowed(false);
      presenter.SetLowLatencyMode(false);
#if defined(__APPLE__) || defined(_WIN32)
      direct_scanout_policy.Reset();
#endif
#if defined(_WIN32)
      windowed_d3d11_policy.Reset();
#endif
      presenter.Detach();
      DetachCursor();
      window->hide();
    }
  };
  std::map<int, DisplayWindow> display_windows;
  struct RemoteAppSubWindow {
    explicit RemoteAppSubWindow(int slot_id,
                                std::shared_ptr<gui_detail::DisplayWindowFrame> frame_in)
        : slot(slot_id),
          frame(std::move(frame_in)),
          presenter(this->frame->renderer, this->frame->stream) {
      presenter.PrepareWindow(window, [weak = std::weak_ptr(this->frame)] {
        if (auto f = weak.lock()) f->MarkDirty();
      });
    }
    int slot = 1;
    uint64_t window_id = 0;
    slint::ComponentHandle<ui::DisplayWindow> window = ui::DisplayWindow::create();
    std::shared_ptr<gui_detail::DisplayWindowFrame> frame;
    gui_detail::DisplayWindowFrame::Presenter presenter;
    window_work_area::WindowFit fit;
    FirstFrameRetry first_frame_retry;
    FirstFrameRetry::Clock::time_point visible_since = FirstFrameRetry::Clock::now();
    std::chrono::steady_clock::time_point opened_at = std::chrono::steady_clock::now();
    bool seamless_pref = true;
    bool seamless_applied = false;
    int adapted_width = 0;
    int adapted_height = 0;
    slint::PhysicalSize last_observed_size{};
    std::chrono::steady_clock::time_point last_programmatic_resize{};
    std::chrono::steady_clock::time_point last_local_resize_sent{};
    std::chrono::steady_clock::time_point suppress_remote_adapt_until{};
    int pending_resize_w = 0;
    int pending_resize_h = 0;
    bool remote_app_has_popup = false;
    std::chrono::steady_clock::time_point remote_app_popup_exited_at{};
    int remote_app_frame_offset_x = 0;
    int remote_app_frame_offset_y = 0;
    int remote_app_applied_offset_x = 0;
    int remote_app_applied_offset_y = 0;
    int remote_app_anchor_shift_x = 0;
    int remote_app_anchor_shift_y = 0;
    std::optional<bool> last_remote_maximized;
    std::optional<bool> last_local_maximized;
    std::chrono::steady_clock::time_point suppress_local_maximize_sync_until{};
    std::chrono::steady_clock::time_point suppress_remote_maximize_sync_until{};
#if defined(__APPLE__)
    bool titlebar_ready = false;
#elif defined(__linux__) && !defined(__OHOS__)
    WindowDragState drag;
#endif
#if defined(__APPLE__) || defined(_WIN32)
    DisplayDirectScanoutPolicy direct_scanout_policy;
#endif
#if defined(_WIN32)
    DisplayWindowedD3D11Policy windowed_d3d11_policy;
#endif
    std::weak_ptr<const CapturedCursorImage> cursor_pixels;
    void* native_cursor_window = nullptr;
    void DetachCursor() {
      if (auto* handle = std::exchange(native_cursor_window, nullptr))
        ClearNativeStreamCursor(handle);
    }
    void Hide() {
      frame->visible = false;
      presenter.SetControlHandleOverlay({});
      presenter.SetDirectScanoutAllowed(false);
#if defined(_WIN32)
      if (HWND hwnd = window->window().win32_hwnd()) {
        ClearSeamlessFloatingBallRect(hwnd);
        CancelLocalImeComposition(hwnd);
        SetLocalImeConfig(hwnd, false, {}, {});
      }
#endif
      presenter.SetWindowedD3D11Allowed(false);
      presenter.SetLowLatencyMode(false);
#if defined(__APPLE__) || defined(_WIN32)
      direct_scanout_policy.Reset();
#endif
#if defined(_WIN32)
      windowed_d3d11_policy.Reset();
#endif
      presenter.Detach();
      DetachCursor();
      window->hide();
    }
  };
  std::map<int, RemoteAppSubWindow> remote_app_windows;
  bool HasVisibleVideo() const {
    return Visible() ||
           std::any_of(display_windows.begin(), display_windows.end(),
                       [](const auto& entry) { return entry.second.frame->visible.load(); }) ||
           std::any_of(remote_app_windows.begin(), remote_app_windows.end(),
                       [](const auto& entry) { return entry.second.frame->visible.load(); });
  }
  std::vector<int> tab_displays;  // Visible tab index to negotiated display slot.
  std::optional<std::pair<int, int>> detach_after_switch;  // Detached slot and replacement.
  std::vector<int> subscribed_displays;
  std::chrono::steady_clock::time_point retry_display_subscription{};

  CursorImageCache<CursorTexture> cursor_textures;
  std::weak_ptr<const CapturedCursorImage> stream_cursor_pixels;
  std::shared_ptr<const CapturedCursorImage> native_cursor_bitmap;
  uint64_t native_cursor_image_id = 0;
  void* native_cursor_window = nullptr;
  std::optional<int> confirmed_frame_rate;
  std::shared_ptr<slint::VectorModel<ui::NetworkStatsRow>> stats_model =
      std::make_shared<slint::VectorModel<ui::NetworkStatsRow>>();
  std::shared_ptr<slint::VectorModel<ui::RemoteAppWindowItem>> remote_app_model =
      std::make_shared<slint::VectorModel<ui::RemoteAppWindowItem>>();
  uint64_t remote_app_revision = UINT64_MAX;
  uint64_t remote_app_error_dismissed_revision = UINT64_MAX;
  bool remote_app_was_active = false;
  bool remote_app_auto_picker_opened = false;
  bool remote_app_closed_dismissed = false;
  bool remote_app_unsupported_dismissed = false;
  bool remote_app_seamless_pref = true;
  bool remote_app_seamless_applied = false;
  uint64_t remote_app_window_id = 0;
  int remote_app_adapted_width = 0;
  int remote_app_adapted_height = 0;
  slint::PhysicalSize remote_app_last_observed_size{};
  std::chrono::steady_clock::time_point remote_app_last_programmatic_resize{};
  std::chrono::steady_clock::time_point remote_app_last_local_resize_sent{};
  std::chrono::steady_clock::time_point remote_app_suppress_remote_adapt_until{};
  int remote_app_pending_resize_w = 0;
  int remote_app_pending_resize_h = 0;
  bool remote_app_has_popup = false;
  std::chrono::steady_clock::time_point remote_app_popup_exited_at{};
  int remote_app_frame_offset_x = 0;
  int remote_app_frame_offset_y = 0;
  int remote_app_applied_offset_x = 0;
  int remote_app_applied_offset_y = 0;
  int remote_app_anchor_shift_x = 0;
  int remote_app_anchor_shift_y = 0;
  std::optional<bool> last_remote_app_maximized;
  std::optional<bool> last_local_app_maximized;
  std::chrono::steady_clock::time_point suppress_local_maximize_sync_until{};
  std::chrono::steady_clock::time_point suppress_remote_maximize_sync_until{};
  bool video_quality_legacy_clamped = false;
  std::string last_unlock_prompt_nonce;
  std::optional<ConfigCenter::StreamWindowSize> pre_remote_app_size;
  bool extended_display_auto_fullscreen_done = false;
  bool extended_display_driver_installing = false;
  uint64_t extended_display_last_revision = UINT64_MAX;
  ExtendedDisplayState extended_display_last_state = ExtendedDisplayState::idle;
  int extended_display_applied_width = kDefaultExtendedDisplayWidth;
  int extended_display_applied_height = kDefaultExtendedDisplayHeight;
  int extended_display_applied_refresh_rate = kDefaultExtendedDisplayRefreshRate;
  int extended_display_applied_dpi_percent = 0;
  ExtendedDisplayPlacement extended_display_applied_placement = ExtendedDisplayPlacement::right;
  bool extended_display_applied_allow_input = true;
  bool extended_display_started_match_local = false;
  int extended_display_initial_width = 0;
  int extended_display_initial_height = 0;
  WindowDragState drag;
#ifndef __OHOS__
  struct FileDrag {
    ScreenPoint origin;
    VideoPoint press;
    bool requested = false, outside = false, handed_off = false;
    std::optional<std::vector<std::string>> paths;
    FileBrowser::DropTarget drop_target;
    std::chrono::steady_clock::time_point release_deadline;
  };
  std::shared_ptr<FileDrag> file_drag;
#endif
  RelativeMouseMotion game_motion;
  std::chrono::steady_clock::time_point next_game_mouse_send{};
  bool game_exit_requested = false;
  SmartGameMouseStateMachine smart_game_mouse;
  enum class SensitivityCapture { Ready, Active, Unavailable, Handoff, HandoffInside, WarpedEdge };
  SensitivityCapture sensitivity_capture = SensitivityCapture::Ready;
  std::optional<VideoEdge> sensitivity_exit_edge;
  PointerMotion sensitivity_motion;
  std::string endpoint;
  unsigned endpoint_window_number = 1;
  ConfigCenter::StreamWindowSize normal_size{1280, 720};
  window_work_area::WindowFit fit;
  int position_attempts = 2;
#if defined(_WIN32)
  WindowsStreamFullscreen windows_fullscreen;
  WindowsFileDrop windows_file_drop;
#endif
#if defined(__APPLE__)
  int chrome_attempts = 30;
  std::vector<slint::SharedString> titlebar_labels;
  std::vector<slint::SharedString> titlebar_full_names;
  slint::SharedString titlebar_open_label;
  slint::SharedString titlebar_open_help;
  bool titlebar_can_open = false;
  int titlebar_selection = -1;
  MacRawMouseCapture raw_mouse;
#endif
#if defined(__APPLE__) || defined(_WIN32)
  MainDirectScanoutPolicy direct_scanout_policy;
  std::chrono::steady_clock::time_point drop_error_until{};
  std::chrono::steady_clock::time_point last_metal_stats_sync{};
#endif
#if defined(_WIN32)
  MainWindowedD3D11Policy windowed_d3d11_policy;
#endif
  std::future<std::shared_ptr<unlock::SavedPassword>> unlock_lookup;
  std::string lookup_nonce;
  std::future<bool> unlock_saved;
  bool was_visible = false;
  slint::ComponentHandle<ui::StreamWindow> window = ui::StreamWindow::create();

  bool Visible() const {
    return window->window().is_visible() && !window->window().is_minimized();
  }

  enum class PrivacyAction { Toggle, Relock, Restore };
  void SendPrivacy(PrivacyAction request) {
    const bool relock = request == PrivacyAction::Relock;
    const auto& props = session;
    if (!props->peer_ || props->closing_ || props->view_only_ ||
        (!relock && !props->control_mouse_) ||
        props->connection_status_.load() != MiniRtcConnectionConnected) return;
    RemoteAction action{};
    action.type = ControlType::privacy_command;
    {
      std::lock_guard lock(props->privacy_status_mutex_);
      const auto& status = props->privacy_status_;
      auto& command = props->privacy_request_;
      const uint64_t now = SDL_GetTicks();
      const auto controls = GetPrivacyControlState(
          status, props->privacy_status_received_, command.pending,
          now - props->privacy_status_tick_, now - command.tick);
      if (!props->PrivacyAvailable() ||
          !(relock ? controls.can_lock : controls.can_toggle)) return;
      // A host update can race the UI tick. Restoration must never toggle an
      // already active screen off or override a local unlock.
      if (request == PrivacyAction::Restore &&
          (!props->privacy_restore_pending_ || !controls.can_restore ||
           props->privacy_unlock_notice_ || props->wall_managed_)) return;
      props->privacy_restore_pending_ = false;
      action.pc.flag = relock ? PrivacyCommandFlag::lock
          : controls.active ? PrivacyCommandFlag::disable : PrivacyCommandFlag::enable;
      action.pc.block_local_input = true;
      command = {true, now, status.revision, std::nullopt};
      if (request == PrivacyAction::Toggle) command.preference = !controls.active;
    }
    const auto message = action.to_json();
    if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                    props->control_data_label_.c_str()) != 0) {
      std::lock_guard lock(props->privacy_status_mutex_);
      props->privacy_request_ = {};
      props->privacy_query_requested_ = true;
      LOG_WARN("Privacy command send failed");
    }
  }

  bool Fullscreen() const {
#if defined(__APPLE__)
    return IsStreamWindowFullscreen(window->window().appkit_view());
#else
    return window->window().is_fullscreen();
#endif
  }

  static std::pair<bool, bool> ApplyMacWindowState(const ui::StreamWindow& stream) {
    const auto& native = stream.window();
#if defined(__APPLE__)
    const bool fullscreen = IsStreamWindowFullscreen(native.appkit_view());
    const bool maximized = !fullscreen && native.is_maximized();
    stream.set_immersive_fullscreen(fullscreen && IsMacStreamImmersiveFullscreen(native.appkit_view()));
#else
    const bool fullscreen = native.is_fullscreen();
    const bool maximized = native.is_maximized();
#endif
    stream.set_fullscreen_enabled(fullscreen);
    stream.set_window_maximized(maximized);
    return {fullscreen, maximized};
  }

  void ObserveWindowState() {
    const auto& native = window->window();
#if defined(__APPLE__)
    if (IsStreamWindowFullscreenTransitioning(native.appkit_view())) return;
    const auto [fullscreen, maximized] = ApplyMacWindowState(*window);
#else
    const bool fullscreen = Fullscreen();
    const bool maximized = native.is_maximized();
#endif
#if defined(_WIN32)
    const bool seamless_active =
        (window->get_remote_app_active() && window->get_remote_app_seamless()) ||
        window->get_mini_window_active();
    if (seamless_active) {
      if (native.win32_hwnd()) SetWindowsStreamSeamless(window, true);
    } else {
      if (window->get_windows_titlebar() && native.win32_hwnd() &&
          !ConfigureWindowsStreamTitlebar(window))
        window->set_windows_titlebar(false);
      if (!window->get_windows_titlebar()) ConfigureWindowsNativeTitlebar(window);
    }
    window->set_fullscreen_top_padding(
        windows_fullscreen.Update(native.win32_hwnd(), fullscreen));
#endif
#if !defined(__APPLE__)
    window->set_fullscreen_enabled(fullscreen);
    window->set_window_maximized(maximized);
#endif
    if (position_attempts > 0 || !Visible() || fullscreen || maximized || mini_window_active) return;
    const window_work_area::Size preferred{float(normal_size.width), float(normal_size.height)};
    if (!UpdateStreamWindowFit(window, fit, preferred)) return;
    if (fit.preferred.KeepPreferred(window_work_area::CurrentSize(native))) return;
    const auto size = native.size();
    const float scale = native.scale_factor();
    if (!(scale > 0)) return;
    // Save logical client dimensions so moving between displays with different
    // backing scales does not change the apparent size on the next connection.
    const int width = std::lround(size.width / scale);
    const int height = std::lround(size.height / scale);
    if (!remote_app_was_active && width >= 640 && height >= 360)
      normal_size = {width, height};
  }

  void SaveSize(ConfigCenter& config) {
    if (position_attempts > 0 || session->extended_display_only_.load()) return;  // The window closed before its first show.
    ObserveWindowState();
    const auto to_save = pre_remote_app_size.value_or(normal_size);
    if (config.SetStreamWindowSize(session->device_preference_key_, to_save) != 0)
      LOG_WARN("Could not save control window size");
  }

  void UpdateNativeCursorWindow() {
    if constexpr (!kHasNativeStreamCursor) return;
    void* handle = Visible() ? NativeCursorWindow(window->window()) : nullptr;
    if (native_cursor_window != handle) {
      DetachNativeCursor();
      native_cursor_window = handle;
    }
  }

  void SyncNativeCursor() {
    SyncWindowCursor(window, native_cursor_window, native_cursor_bitmap.get(), native_cursor_image_id);
  }

  std::optional<VideoBounds> VideoFrame() const {
    if (!window->get_has_frame()) return std::nullopt;
    const float scale = (std::max)(1.0f, window->window().scale_factor());
    if (window->get_display_scale_factor() != scale) {
      window->set_display_scale_factor(scale);
    }
    const auto frame = window->get_video_frame();
    if (!(frame.width > 0 && frame.height > 0)) return std::nullopt;
    return VideoBounds{frame.x, frame.y, frame.x + frame.width, frame.y + frame.height};
  }

  bool WaitingForSensitivityReentry() const {
    return sensitivity_capture == SensitivityCapture::Handoff ||
           sensitivity_capture == SensitivityCapture::HandoffInside ||
           sensitivity_capture == SensitivityCapture::WarpedEdge;
  }

  void DetachNativeCursor() {
    if (auto* handle = std::exchange(native_cursor_window, nullptr))
      ClearNativeStreamCursor(handle);
    window->set_native_cursor_active(false);
    window->set_native_cursor_transparent(false);
  }

  void ShowDropError(const slint::SharedString& message) {
#if defined(__APPLE__) || defined(_WIN32)
    drop_error_until =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(5500);
    presenter.SetControlHandleOverlay({});
    presenter.SetDirectScanoutAllowed(false);
#endif
#if defined(_WIN32)
    presenter.SetWindowedD3D11Allowed(false);
#endif
    window->invoke_show_drop_error(message);
  }

  void ResetPresentationModes() {
#if defined(__APPLE__) || defined(_WIN32)
    direct_scanout_policy.Reset();
#endif
#if defined(_WIN32)
    windowed_d3d11_policy.Reset();
#endif
    presenter.SetControlHandleOverlay({});
    presenter.SetDirectScanoutAllowed(false);
    presenter.SetWindowedD3D11Allowed(false);
    presenter.UpdateDirectScanoutStatsOverlay({});
    presenter.SetLowLatencyMode(false);
    for (auto& [_, display] : display_windows) {
#if defined(__APPLE__) || defined(_WIN32)
      display.direct_scanout_policy.Reset();
#endif
#if defined(_WIN32)
      display.windowed_d3d11_policy.Reset();
#endif
      display.presenter.SetControlHandleOverlay({});
      display.presenter.SetDirectScanoutAllowed(false);
      display.presenter.SetWindowedD3D11Allowed(false);
      display.presenter.UpdateDirectScanoutStatsOverlay({});
      display.presenter.SetLowLatencyMode(false);
    }
    for (auto& [_, sub] : remote_app_windows) {
#if defined(__APPLE__) || defined(_WIN32)
      sub.direct_scanout_policy.Reset();
#endif
#if defined(_WIN32)
      sub.windowed_d3d11_policy.Reset();
#endif
      sub.presenter.SetControlHandleOverlay({});
      sub.presenter.SetDirectScanoutAllowed(false);
      sub.presenter.SetWindowedD3D11Allowed(false);
      sub.presenter.UpdateDirectScanoutStatsOverlay({});
      sub.presenter.SetLowLatencyMode(false);
    }
  }

#if defined(__APPLE__) || defined(_WIN32)
  template <typename Window>
  static VideoRenderer::ControlHandleOverlay BuildControlHandleOverlay(
      const Window& target_window) {
    VideoRenderer::ControlHandleOverlay handle{};
    const float scale = (std::max)(1.0f, target_window.window().scale_factor());
    handle.visible = true;
    handle.x = static_cast<int>(
        std::lround(target_window.get_control_handle_x() * scale));
    handle.y = static_cast<int>(
        std::lround(target_window.get_control_handle_y() * scale));
    handle.size = static_cast<int>(
        std::lround(target_window.get_control_handle_size() * scale));
    handle.docked_left = target_window.get_control_handle_docked_left();
    handle.idle = target_window.get_control_handle_idle();
    handle.opacity =
        std::clamp(target_window.get_control_handle_opacity(), 0.0f, 1.0f);
    handle.scale_factor = scale;
    return handle;
  }
#endif

  void SyncDisplayPresentationModes(DisplayWindow& display, bool connected,
                                    bool game_mode_enabled) {
    auto& native = display.window->window();
    const bool visible =
        display.frame && display.frame->visible.load() &&
        native.is_visible() && !native.is_minimized();
    const bool display_ready =
        connected && visible && !waiting_for_peer &&
        display.window->get_has_frame() &&
        display.window->get_display_status().empty();
    display.presenter.SetLowLatencyMode(display_ready && game_mode_enabled);

    bool direct_scanout = false;
#if defined(__APPLE__) || defined(_WIN32)
    const auto now = std::chrono::steady_clock::now();
    bool native_fullscreen = false;
    bool native_active = false;
    bool pointer_in_top_wake_zone = false;
#if defined(__APPLE__)
    void* appkit_view = native.appkit_view();
    native_fullscreen =
        appkit_view != nullptr &&
        IsStreamWindowFullscreen(appkit_view) &&
        !IsStreamWindowFullscreenTransitioning(appkit_view);
    native_active = appkit_view != nullptr && IsStreamWindowActive(appkit_view);
    if (native_fullscreen) {
      float pointer_x = 0.0f;
      float pointer_y = 0.0f;
      if (GetMacStreamPointerPosition(appkit_view, pointer_x, pointer_y) &&
          pointer_y <= DisplayDirectScanoutPolicy::kTopWakeGuardPoints) {
        pointer_in_top_wake_zone = true;
      }
    }
#elif defined(_WIN32)
    const HWND hwnd = native.win32_hwnd();
    native_fullscreen = hwnd != nullptr && native.is_fullscreen();
    native_active = hwnd != nullptr && GetForegroundWindow() == hwnd;
    if (native_fullscreen) {
      if (const auto pos = StreamPointerPosition(native);
          pos && pos->y <= DisplayDirectScanoutPolicy::kTopWakeGuardPoints) {
        pointer_in_top_wake_zone = true;
      }
    }
#endif
    const bool slint_cursor_visible =
        (display.window->get_native_cursor_wants_bitmap() &&
         !display.window->get_native_cursor_active()) ||
        (!display.window->get_control_enabled() &&
         display.window->get_host_cursor().valid);
    const bool control_overlay_active =
        display.window->get_control_overlay_active();
    DisplayDirectScanoutInput display_in{};
    display_in.display_ready = display_ready && !control_overlay_active;
    display_in.native_video_enabled = display.window->get_native_video_enabled();
    display_in.fullscreen_enabled = display.window->get_fullscreen_enabled();
    display_in.native_fullscreen = native_fullscreen;
    display_in.video_area_top_zero = display.window->get_video_area_top() <= 0.5f;
    display_in.window_active = display.window->get_window_active();
    display_in.native_active = native_active;
    display_in.has_slint_cursor = slint_cursor_visible;
    display_in.pointer_in_top_wake_zone = pointer_in_top_wake_zone;
    direct_scanout = display.direct_scanout_policy.Evaluate(display_in, now);
    bool display_windowed_d3d11 = false;
#if defined(_WIN32)
    bool pointer_in_titlebar_zone = false;
    if (!native_fullscreen && display.window->get_video_area_top() > 0.5f) {
      if (const auto pos = StreamPointerPosition(native);
          pos && pos->y <= display.window->get_video_area_top() +
                               DisplayWindowedD3D11Policy::kTitlebarHoverMarginPoints) {
        pointer_in_titlebar_zone = true;
      }
    }
    const bool moving_or_resizing =
        PollWindowsStreamMove(display.window, /*consume_finished=*/false) ==
        WindowsStreamMove::Active;
    DisplayWindowedD3D11Input win_in{};
    win_in.display_ready = display_ready && !control_overlay_active;
    win_in.native_video_enabled = display.window->get_native_video_enabled();
    win_in.fullscreen_enabled = display.window->get_fullscreen_enabled();
    win_in.native_fullscreen = native_fullscreen;
    win_in.has_slint_cursor = slint_cursor_visible;
    win_in.pointer_in_titlebar_zone = pointer_in_titlebar_zone;
    win_in.moving_or_resizing = moving_or_resizing;
    display_windowed_d3d11 =
        display.windowed_d3d11_policy.Evaluate(win_in, now);
#endif
    VideoRenderer::ControlHandleOverlay handle{};
    if ((display_windowed_d3d11 || direct_scanout) &&
        display.window->get_control_handle_visible()) {
      handle = BuildControlHandleOverlay(*display.window);
    }
    display.presenter.SetControlHandleOverlay(handle);
#if defined(_WIN32)
    display.presenter.SetWindowedD3D11Allowed(display_windowed_d3d11);
#endif
#endif
    display.presenter.SetDirectScanoutAllowed(direct_scanout);
  }

  void SyncRemoteAppPresentationModes(RemoteAppSubWindow& sub, bool connected,
                                      bool game_mode_enabled) {
    auto& native = sub.window->window();
    const bool visible =
        sub.frame && sub.frame->visible.load() &&
        native.is_visible() && !native.is_minimized();
    const bool sub_ready =
        connected && visible && !waiting_for_peer &&
        sub.window->get_has_frame() &&
        sub.window->get_display_status().empty();
    sub.presenter.SetLowLatencyMode(sub_ready && game_mode_enabled);

    bool direct_scanout = false;
#if defined(__APPLE__) || defined(_WIN32)
    const auto now = std::chrono::steady_clock::now();
    bool native_fullscreen = false;
    bool native_active = false;
    bool pointer_in_top_wake_zone = false;
#if defined(__APPLE__)
    void* appkit_view = native.appkit_view();
    native_fullscreen =
        appkit_view != nullptr &&
        IsStreamWindowFullscreen(appkit_view) &&
        !IsStreamWindowFullscreenTransitioning(appkit_view);
    native_active = appkit_view != nullptr && IsStreamWindowActive(appkit_view);
    if (native_fullscreen) {
      float pointer_x = 0.0f;
      float pointer_y = 0.0f;
      if (GetMacStreamPointerPosition(appkit_view, pointer_x, pointer_y) &&
          pointer_y <= DisplayDirectScanoutPolicy::kTopWakeGuardPoints) {
        pointer_in_top_wake_zone = true;
      }
    }
#elif defined(_WIN32)
    const HWND hwnd = native.win32_hwnd();
    native_fullscreen = hwnd != nullptr && native.is_fullscreen();
    native_active = hwnd != nullptr && GetForegroundWindow() == hwnd;
    if (native_fullscreen) {
      if (const auto pos = StreamPointerPosition(native);
          pos && pos->y <= DisplayDirectScanoutPolicy::kTopWakeGuardPoints) {
        pointer_in_top_wake_zone = true;
      }
    }
#endif
    const bool slint_cursor_visible =
        (sub.window->get_native_cursor_wants_bitmap() &&
         !sub.window->get_native_cursor_active()) ||
        (!sub.window->get_control_enabled() &&
         sub.window->get_host_cursor().valid);
    const bool control_overlay_active = sub.window->get_control_overlay_active();
    DisplayDirectScanoutInput sub_in{};
    sub_in.display_ready = sub_ready && !control_overlay_active;
    sub_in.native_video_enabled = sub.window->get_native_video_enabled();
    sub_in.fullscreen_enabled = sub.window->get_fullscreen_enabled();
    sub_in.native_fullscreen = native_fullscreen;
    sub_in.video_area_top_zero = sub.window->get_video_area_top() <= 0.5f;
    sub_in.window_active = sub.window->get_window_active();
    sub_in.native_active = native_active;
    sub_in.has_slint_cursor = slint_cursor_visible;
    sub_in.pointer_in_top_wake_zone = pointer_in_top_wake_zone;
    direct_scanout = sub.direct_scanout_policy.Evaluate(sub_in, now);
    bool sub_windowed_d3d11 = false;
#if defined(_WIN32)
    bool pointer_in_titlebar_zone = false;
    if (!native_fullscreen && sub.window->get_video_area_top() > 0.5f) {
      if (const auto pos = StreamPointerPosition(native);
          pos && pos->y <= sub.window->get_video_area_top() +
                               DisplayWindowedD3D11Policy::kTitlebarHoverMarginPoints) {
        pointer_in_titlebar_zone = true;
      }
    }
    const bool moving_or_resizing =
        PollWindowsStreamMove(sub.window, /*consume_finished=*/false) ==
        WindowsStreamMove::Active;
    DisplayWindowedD3D11Input win_in{};
    win_in.display_ready = sub_ready && !control_overlay_active;
    win_in.native_video_enabled = sub.window->get_native_video_enabled();
    win_in.fullscreen_enabled = sub.window->get_fullscreen_enabled();
    win_in.native_fullscreen = native_fullscreen;
    win_in.has_slint_cursor = slint_cursor_visible;
    win_in.pointer_in_titlebar_zone = pointer_in_titlebar_zone;
    win_in.moving_or_resizing = moving_or_resizing;
    sub_windowed_d3d11 = sub.windowed_d3d11_policy.Evaluate(win_in, now);
#endif
    VideoRenderer::ControlHandleOverlay handle{};
    if ((sub_windowed_d3d11 || direct_scanout) &&
        sub.window->get_control_handle_visible()) {
      handle = BuildControlHandleOverlay(*sub.window);
    }
    sub.presenter.SetControlHandleOverlay(handle);
#if defined(_WIN32)
    sub.presenter.SetWindowedD3D11Allowed(sub_windowed_d3d11);
    if (hwnd) {
      if (sub.window->get_remote_app_mode() &&
          sub.window->get_remote_app_seamless() && !native_fullscreen) {
        const float bx = sub.window->get_floating_ball_x();
        const float by = sub.window->get_floating_ball_y();
        const float bw = sub.window->get_floating_ball_w();
        const float bh = sub.window->get_floating_ball_h();
        if (bw > 0.0f && bh > 0.0f) {
          SetSeamlessFloatingBallRect(hwnd, bx, by, bx + bw, by + bh, true);
        } else {
          ClearSeamlessFloatingBallRect(hwnd);
        }
      } else {
        ClearSeamlessFloatingBallRect(hwnd);
      }
    }
#endif
#endif
    sub.presenter.SetDirectScanoutAllowed(direct_scanout);
  }

  void SyncPresentationModes() {
    const auto& props = session;
    const bool connected = props && !props->closing_ &&
        props->connection_status_.load() == MiniRtcConnectionConnected;
    const bool visible = Visible();
    const bool game_mode_enabled = window->get_game_mode_enabled();
    const bool low_latency_mode =
        connected && visible && !waiting_for_peer && game_mode_enabled;
    presenter.SetLowLatencyMode(low_latency_mode);

    bool main_direct_scanout = false;
#if defined(__APPLE__) || defined(_WIN32)
    const auto now = std::chrono::steady_clock::now();
    const bool game_mouse_active = window->get_game_mouse_active();
    const bool drop_error_active =
        drop_error_until != std::chrono::steady_clock::time_point{} &&
        now < drop_error_until;
    bool platform_fullscreen = false;
    bool platform_active = false;
    bool pointer_in_top_wake_zone = false;
    bool video_area_top_zero = window->get_video_area_top() <= 0.5f;
#if defined(__APPLE__)
    void* appkit_view = window->window().appkit_view();
    platform_fullscreen =
        appkit_view != nullptr &&
        IsStreamWindowFullscreen(appkit_view) &&
        !IsStreamWindowFullscreenTransitioning(appkit_view);
    platform_active = appkit_view != nullptr && IsStreamWindowActive(appkit_view);
    if (platform_fullscreen && !game_mouse_active) {
      float pointer_x = 0.0f;
      float pointer_y = 0.0f;
      if (GetMacStreamPointerPosition(appkit_view, pointer_x, pointer_y) &&
          pointer_y <= MainDirectScanoutPolicy::kTopWakeGuardPoints) {
        pointer_in_top_wake_zone = true;
      }
    }
#elif defined(_WIN32)
    const HWND hwnd = window->window().win32_hwnd();
    platform_fullscreen = hwnd != nullptr && window->window().is_fullscreen();
    platform_active = hwnd != nullptr && GetForegroundWindow() == hwnd;
    if (platform_fullscreen && !game_mouse_active) {
      if (const auto pos = StreamPointerPosition(window->window());
          pos && pos->y <= MainDirectScanoutPolicy::kTopWakeGuardPoints) {
        pointer_in_top_wake_zone = true;
      }
    }
    // WGL fullscreen adds a 1 physical pixel clipped top padding while not in
    // direct scanout; subtract that padding so the first entry into D3D11
    // DirectScanout is not self-blocked before WindowsStreamFullscreen clears it.
    const float scale = window->window().scale_factor();
    const float top_pad =
        (window->get_fullscreen_top_padding() && scale > 0.0f)
            ? (1.0f / scale)
            : 0.0f;
    video_area_top_zero = (window->get_video_area_top() - top_pad) <= 0.5f;
#endif
    // Only block direct scanout when Slint is actually painting a software
    // cursor (e.g. Always-Lock AdjustedPointer, sensitivity capture, or fallback
    // bitmap when native hardware cursor is inactive). Native hardware cursors
    // composite cleanly over DirectScanout with zero extra latency.
    const bool has_slint_cursor =
        window->get_slint_software_cursor_visible() ||
        (window->get_native_cursor_wants_bitmap() &&
         !window->get_native_cursor_active());
    // Opening the stats overlay does not block direct scanout; a lightweight
    // native overlay renders the stats card while the Slint overlay stays hidden.
    const bool has_slint_overlay =
        window->get_modal_visible() ||
        window->get_local_input_active() ||
        window->get_video_menu_open() ||
        window->get_file_transfer_visible() ||
        window->get_disconnect_lock_pending() ||
        window->get_microphone_setup_needed() ||
        window->get_view_only() ||
        window->get_remote_update_toast_visible() ||
        !window->get_service_warning().empty() ||
        !window->get_video_warning().empty() ||
        !window->get_remote_app_status_message().empty() ||
        (window->get_extended_display_mode() &&
         window->get_extended_display_state() !=
             static_cast<int>(ExtendedDisplayState::active)) ||
        window->get_native_display_hint_x() >= 0.0f ||
        drop_error_active;
    MainDirectScanoutInput scanout_in{};
    scanout_in.connected = connected;
    scanout_in.visible = visible;
    scanout_in.waiting_for_peer = waiting_for_peer;
    scanout_in.native_video_enabled = window->get_native_video_enabled();
    scanout_in.has_frame = window->get_has_frame();
    scanout_in.has_status_overlay =
        !window->get_status_text().empty() ||
        !window->get_recovery_text().empty() ||
        !window->get_receiving_text().empty();
    scanout_in.fullscreen_enabled = window->get_fullscreen_enabled();
    scanout_in.fullscreen_transitioning = window->get_fullscreen_transitioning();
    scanout_in.video_area_top_zero = video_area_top_zero;
    scanout_in.window_active = window->get_window_active();
    scanout_in.native_fullscreen = platform_fullscreen;
    scanout_in.native_active = platform_active;
    scanout_in.game_mode_enabled = game_mode_enabled;
    scanout_in.game_mouse_active = game_mouse_active;
    scanout_in.game_exit_requested = game_exit_requested;
    scanout_in.control_overlay_active = window->get_control_overlay_active();
    scanout_in.has_slint_overlay = has_slint_overlay;
    scanout_in.has_slint_cursor = has_slint_cursor;
    scanout_in.pointer_in_top_wake_zone = pointer_in_top_wake_zone;
    main_direct_scanout = direct_scanout_policy.Evaluate(scanout_in, now);
    bool windowed_d3d11 = false;
#if defined(_WIN32)
    bool pointer_in_titlebar_zone = false;
    if (!platform_fullscreen && !game_mouse_active &&
        window->get_video_area_top() > 0.5f) {
      if (const auto pos = StreamPointerPosition(window->window());
          pos && pos->y <= window->get_video_area_top() +
                               MainWindowedD3D11Policy::kTitlebarHoverMarginPoints) {
        pointer_in_titlebar_zone = true;
      }
    }
    const bool moving_or_resizing =
        PollWindowsStreamMove(window, /*consume_finished=*/false) ==
        WindowsStreamMove::Active;
    MainWindowedD3D11Input win_in{};
    win_in.connected = scanout_in.connected;
    win_in.visible = scanout_in.visible;
    win_in.waiting_for_peer = scanout_in.waiting_for_peer;
    win_in.native_video_enabled = scanout_in.native_video_enabled;
    win_in.has_frame = scanout_in.has_frame;
    win_in.has_status_overlay = scanout_in.has_status_overlay;
    win_in.fullscreen_enabled = scanout_in.fullscreen_enabled;
    win_in.fullscreen_transitioning = scanout_in.fullscreen_transitioning;
    win_in.platform_fullscreen = platform_fullscreen;
    win_in.game_mode_enabled = game_mode_enabled;
    win_in.game_exit_requested = game_exit_requested;
    win_in.has_slint_overlay = has_slint_overlay;
    win_in.control_overlay_active = scanout_in.control_overlay_active;
    win_in.stats_visible = window->get_stats_visible();
    win_in.has_slint_cursor = has_slint_cursor;
    win_in.pointer_in_titlebar_zone = pointer_in_titlebar_zone;
    win_in.moving_or_resizing = moving_or_resizing;
    windowed_d3d11 = windowed_d3d11_policy.Evaluate(win_in, now);
#endif
    VideoRenderer::ControlHandleOverlay control_handle{};
    if ((windowed_d3d11 || main_direct_scanout) &&
        window->get_control_handle_visible() &&
        !window->get_fullscreen_transitioning()) {
      control_handle = BuildControlHandleOverlay(*window);
    }
    presenter.SetControlHandleOverlay(control_handle);
#if defined(_WIN32)
    presenter.SetWindowedD3D11Allowed(windowed_d3d11);
    if (hwnd) {
      if (window->get_remote_app_active() &&
          window->get_remote_app_seamless() && !platform_fullscreen) {
        const float bx = window->get_floating_ball_x();
        const float by = window->get_floating_ball_y();
        const float bw = window->get_floating_ball_w();
        const float bh = window->get_floating_ball_h();
        if (bw > 0.0f && bh > 0.0f) {
          SetSeamlessFloatingBallRect(hwnd, bx, by, bx + bw, by + bh, true);
        } else {
          ClearSeamlessFloatingBallRect(hwnd);
        }
      } else {
        ClearSeamlessFloatingBallRect(hwnd);
      }
    }
#endif
#endif
    presenter.SetDirectScanoutAllowed(main_direct_scanout);

    for (auto& [_, display] : display_windows) {
      SyncDisplayPresentationModes(display, connected, game_mode_enabled);
    }
    for (auto& [_, sub] : remote_app_windows) {
      SyncRemoteAppPresentationModes(sub, connected, game_mode_enabled);
    }
  }

  ~StreamView() {
#if defined(_WIN32)
    if (HWND hwnd = window->window().win32_hwnd()) {
      ClearSeamlessFloatingBallRect(hwnd);
      CancelLocalImeComposition(hwnd);
      SetLocalImeConfig(hwnd, false, {}, {});
    }
#endif
#if defined(__APPLE__)
    raw_mouse.Stop();
#endif
#ifndef __OHOS__
    if (sensitivity_capture == SensitivityCapture::Active ||
        window->get_game_mouse_active())
      window->window().set_relative_mouse_capture(false);
#endif
    ResetPresentationModes();
    for (auto& [_, display] : display_windows) display.Hide();
    for (auto& [_, sub] : remote_app_windows) sub.Hide();
    session->display_windows_.CloseAllRemoteApps();
    session->display_windows_.Reset();
    DetachNativeCursor();
    session->SetVideoRenderer(nullptr);
#if defined(__APPLE__)
    ReleaseMacStreamFullscreenPresentation(window->window().appkit_view());
#endif
    presenter.Detach();
    window->hide();
  }
};

struct GuiApplication::SlintUi {
  slint::Timer pointer_timer;
#ifndef __OHOS__
  slint::Timer relative_mouse_timer;
#endif
  slint::Timer gamepad_poll_timer;
  std::optional<RemoteAction> pending_move;
  std::weak_ptr<RemoteSession> move_session;
  std::chrono::steady_clock::time_point next_pointer_send{};
#if _WIN32
  SessionEndObserver session_end;
  WindowsStreamFullscreen wall_fullscreen;
  std::bitset<256> local_ime_suppressed_window_keys;
#endif
  gallery::Workspace gallery;
  std::filesystem::path gallery_path;
  std::vector<std::string> gallery_ids;
  std::set<std::string> gallery_hidden_active_ids;
  struct GroupEditor {
    std::string id;
    std::shared_ptr<slint::VectorModel<ui::DeviceGroupOption>> options =
        std::make_shared<slint::VectorModel<ui::DeviceGroupOption>>();
  };
  GroupEditor group_editors[2];
  // Snapshot while the import picker is open; never includes credentials.
  std::shared_ptr<slint::VectorModel<ui::GalleryRecentDevice>> gallery_recent_model =
      std::make_shared<slint::VectorModel<ui::GalleryRecentDevice>>();
  std::string gallery_focus, gallery_auth_id, gallery_requested_auth,
      gallery_control_id;
  std::chrono::steady_clock::time_point gallery_synced{};
  std::chrono::steady_clock::time_point gallery_network_synced{};
  std::shared_ptr<slint::VectorModel<ui::GalleryNetworkDevice>> gallery_network_model =
      std::make_shared<slint::VectorModel<ui::GalleryNetworkDevice>>();
  gallery::WindowState connection_window, gallery_window;
  window_work_area::WindowFit window_fit[2];
  gallery::FullscreenTransition gallery_transition;
  int restore_ticks[2] = {};
  bool gallery_shown = false;
  std::optional<slint::PhysicalSize> observed_gallery_size;
  struct Preview {
    std::weak_ptr<RemoteSession> session;
    uint64_t sequence = 0;
    slint::Image image;
    CursorTexture cursor;

    void UpdateCursor(RemoteSession& props, int display, bool use_remote_cursor, ui::GalleryTile& tile) {
      const int legacy = props.legacy_display_input_.Target();
      if (display < 0 || display != props.selected_display_ || (legacy >= 0 && legacy != display)) return;
      CursorState state{};
      std::shared_ptr<const CapturedCursorImage> bitmap;
      {
        std::lock_guard lock(props.remote_cursor_state_mutex_);
        if (!props.remote_cursor_state_received_) return;
        state = props.remote_cursor_state_;
        if (use_remote_cursor && state.image_id) {
          if (const auto* image = props.cursor_images_.Find(state.image_id)) bitmap = *image;
        }
      }
      const auto position = HostCursorPositionFor(state, bool(bitmap));
      if (position.display_id != display) return;
      tile.host_cursor.valid = true;
      tile.host_cursor.x = position.x;
      tile.host_cursor.y = position.y;
      tile.cursor_shape = use_remote_cursor ? static_cast<int>(state.shape) : 0;
      if (!bitmap) return;
      if (cursor.pixels.lock() != bitmap) cursor = MakeCursorTexture(bitmap);
      tile.cursor_image = cursor.image;
      tile.cursor_scale = cursor.bitmap_scale;
      tile.cursor_hotspot_x = bitmap->hotspot_x;
      tile.cursor_hotspot_y = bitmap->hotspot_y;
    }
  };
  std::unordered_map<std::string, Preview> gallery_previews;
  struct PendingPreview {
    std::shared_ptr<RemoteSession> props;
    PreviewSubscription demand;
    bool needs_sync = false;
    bool primary_visible = false;
    bool primary_presented = false;
  };
  std::vector<PendingPreview> gallery_pending_previews;
  std::vector<gallery::PreviewBandwidthDemand> gallery_bandwidth_demands;
  gallery::PreviewBandwidthAllocator gallery_bandwidth_allocator;
  struct BatchOperation {
    std::string id, action, file;
    // Only explicit add-device requests carry credentials; never persisted.
    std::optional<std::string> password;
    bool remember_password = false;
    enum class State { Queued, Running, AwaitingPassword, Finished };
    State state = State::Queued;
    uint32_t file_id = 0;
    std::weak_ptr<RemoteSession> session;
    std::chrono::steady_clock::time_point started{};
  };
  // Transient concurrency control only; completed operations are discarded.
  std::vector<BatchOperation> batch_operations;
  std::string saved_window_signature;
  std::chrono::steady_clock::time_point window_saved{};
  std::shared_ptr<slint::VectorModel<ui::GalleryTile>> gallery_model =
      std::make_shared<slint::VectorModel<ui::GalleryTile>>();
  std::shared_ptr<slint::VectorModel<ui::GalleryActionDevice>> gallery_selected_model =
      std::make_shared<slint::VectorModel<ui::GalleryActionDevice>>();
  int input_display = -1;  // Detached window owning input, or -1 for the main view.
  int input_remote_app_slot = -1;  // Secondary RemoteApp window slot (1..3), or -1.
  int pointer_display = -1;  // Target of the last sent position, also used for forced button-up.
  int pointer_remote_app_slot = -1;
  int PointerDisplay(const RemoteSession& session) const {
    if (input_remote_app_slot >= 1) return -1;
    if (!session.display_input_supported_) return -1;
    if (input_display >= 0 || !gallery_control_id.empty() ||
        !session.display_windows_.RoutesByDisplay())
      return input_display;
    const int selected = session.selected_display_.load();
    return selected < kMaxResolutionDisplays ? selected : -1;
  }
  float pointer_x = 0, pointer_y = 0;
  std::set<int> pressed_mouse_buttons;
  PointerMotion pointer_motion;
  uint64_t announcement_version = UINT64_MAX;
  std::string announcement_selected_id, announcement_selected_revision;
  // Share the window shell and dialogs, but keep each component's UI state and
  // native window independent. Only the wall instance ever uses gallery mode,
  // and it is created lazily on first open to save idle memory.
  slint::ComponentHandle<ui::MainWindow> main = ui::MainWindow::create();
  std::optional<slint::ComponentHandle<ui::MainWindow>> wall;
  float saved_gallery_tile_width = 216.0f;
  float saved_gallery_focus_rail_height = 70.875f;
  bool HasWallWindow() const { return wall.has_value(); }
  bool IsWallVisible() const { return wall.has_value() && (*wall)->window().is_visible(); }
  slint::ComponentHandle<ui::MainWindow>* FindWindow(bool gallery) {
    return gallery ? (wall ? &*wall : nullptr) : &main;
  }
  template <typename Fn>
  void ForEachMainWindow(Fn&& fn) {
    fn(main);
    if (wall) fn(*wall);
  }
  auto& Window(bool gallery) { return gallery ? *wall : main; }
  std::shared_ptr<slint::VectorModel<ui::ReleaseNoteBlock>>
      release_note_blocks_model =
          std::make_shared<slint::VectorModel<ui::ReleaseNoteBlock>>();
  std::string confirming_update;
  std::map<std::string, StreamView> streams;
  std::unordered_set<std::string> pending_remote_app_picker_ids;
  std::unordered_map<std::string, std::string> pending_cli_remote_app_names;
#ifndef __OHOS__
  struct PendingCliConnect {
    platform::InstanceActivationRequest request;
    std::chrono::steady_clock::time_point enqueued_at{};
  };
  std::deque<PendingCliConnect> pending_cli_connects;
#endif
  uint64_t last_remote_shell_revision = UINT64_MAX;
  int last_remote_shell_lang = -1;
  bool releasing_input = false;
  bool gallery_video_focused = false;
  bool gallery_previous_mouse_control = false;
  std::shared_ptr<slint::VectorModel<ui::RecentConnection>> recent_model =
      std::make_shared<slint::VectorModel<ui::RecentConnection>>();
  struct TransferNotification {
    std::chrono::steady_clock::time_point completed_at{};
    RemoteSession::FileTransferInfo info;
    transfer_notification::Presentation presentation;
  };
  std::map<uint32_t, TransferNotification> transfer_notifications;
  std::optional<slint::ComponentHandle<ui::FileTransferNotification>> transfer_window;
  std::vector<uint32_t> visible_transfer_ids;
  std::string transfer_details_peer;
  std::chrono::steady_clock::time_point next_transfer_sync{};
  bool transfers_pending = false;
  std::optional<slint::ComponentHandle<ui::ClipboardFileNotification>> clipboard_notification;
  uint64_t clipboard_notification_id = 0;
  SDL_DisplayID clipboard_notification_display = 0;
  std::map<std::string, std::unique_ptr<FileBrowserWindow>> file_browsers;
  std::map<std::string, std::unique_ptr<PortForwardingWindow>>
      port_forwarding_windows;
  SDL_DisplayID transfer_display = 0;
  std::shared_ptr<slint::VectorModel<ui::ControllerEntry>> controller_model =
      std::make_shared<slint::VectorModel<ui::ControllerEntry>>();
  std::vector<std::string> controller_ids;
  std::string trusted_device_signature;
  std::shared_ptr<slint::VectorModel<ui::TrustedDeviceEntry>> trusted_device_model =
      std::make_shared<slint::VectorModel<ui::TrustedDeviceEntry>>();
  std::shared_ptr<slint::VectorModel<ui::TrustedDeviceEntry>> trust_candidate_model =
      std::make_shared<slint::VectorModel<ui::TrustedDeviceEntry>>();
  std::string connection_dialog_remote_id;
  bool connection_password_initialized = false;
  bool connection_dialog_gallery = false;
  bool portable_service_dialog_initialized = false;
  std::string recent_model_signature;
  gallery::PreviewResolutionDebouncer recent_preview_resolution;
  gallery::PreviewResolution recent_preview_size;
  std::unordered_map<std::string, slint::Image> recent_preview_images;
  std::optional<std::string> recent_group_filter;
  std::vector<std::string> recent_filter_groups;
  slint::Timer timer;
  std::shared_ptr<void> file_dialog_lifetime = std::make_shared<int>(0);
  bool file_dialog_open = false;
  struct HomeRemoteUpdateState {
    enum class Phase {
      Idle = 0,
      Connecting = 1,
      Checking = 2,
      UpToDate = 3,
      Available = 4,
      Downloading = 5,
      Verifying = 6,
      ReadyForAuth = 7,
      Installing = 8,
      Restarting = 9,
      VerifyingReconnect = 10,
      Succeeded = 11,
      Failed = 12,
    };
    bool open = false;
    bool reused_existing_session = false;
    bool awaiting_lan_password = false;
    bool check_sent = false;
    bool waiting_reconnect = false;
    bool legacy_local_result = false;
    bool silent_capable = false;
    bool requires_local_auth = false;
    std::string target_id;
    std::string session_id;
    std::string device_name;
    bool is_lan = false;
    std::string lan_address;
    unsigned lan_port = 0;
    std::string current_version;
    std::string latest_version;
    std::string confirmed_version;
    std::string error_message;
    int progress = -1;
    Phase phase = Phase::Idle;
    std::chrono::steady_clock::time_point started_at{};
    std::chrono::steady_clock::time_point handshake_started_at{};
    std::chrono::steady_clock::time_point connected_at{};
  } home_remote_update;
  struct ExtendedDisplayConnectState {
    bool open = false;
    std::string target_id;
    std::string device_name;
    bool is_lan = false;
    std::string lan_address;
    unsigned lan_port = 0;
    std::string lan_endpoint;
    std::string preference_key;
    int local_match_width = kDefaultExtendedDisplayWidth;
    int local_match_height = kDefaultExtendedDisplayHeight;
    int custom_resolution_index = 0;
    bool is_hidpi_display = false;
    bool user_touched_dpi = false;
    std::vector<ExtendedDisplayResolutionOption> resolution_options;
    ExtendedDisplayPlacement loaded_placement = ExtendedDisplayPlacement::right;
    int loaded_effective_width = kDefaultExtendedDisplayWidth;
    int loaded_effective_height = kDefaultExtendedDisplayHeight;
    bool loaded_has_custom_position = false;
    int loaded_custom_left = 0;
    int loaded_custom_top = 0;
  } extended_display_connect;
  ExtendedDisplayCommand pending_lan_extended_display_cmd{};
#if _WIN32
  struct WindowsPathDialog {
    bool gallery;
    WindowsPathKind kind;
    std::stop_source stop;
    std::future<std::string> result;
  };
  std::optional<WindowsPathDialog> path_dialog;

  bool StartPathDialog(bool gallery, WindowsPathKind kind,
                       const std::string& title, const std::string& initial) {
    auto* target_window = FindWindow(gallery);
    if (!target_window) return false;
    const HWND owner = (*target_window)->window().win32_hwnd();
    if (!owner) return false;
    try {
      std::stop_source stop;
      std::packaged_task<std::string()> select(
          [owner, kind, title, initial, token = stop.get_token()] {
            return ChooseWindowsPath(owner, kind, title, initial, token);
          });
      // Discarding the future on shutdown must never wait for the shell.
      auto result = select.get_future();
      std::thread(std::move(select)).detach();
      path_dialog.emplace(gallery, kind, std::move(stop), std::move(result));
      file_dialog_open = true;
      return true;
    } catch (const std::system_error& error) {
      LOG_WARN("Failed to start the Windows file dialog: {}", error.what());
      return false;
    }
  }
#endif
  std::chrono::steady_clock::time_point system_proxy_checked{};
  std::future<int> proxy_check;
  bool proxy_check_gallery = false;
  int proxy_check_revision = 0;
  std::string proxy_check_target;
  std::future<feedback::ExportResult> diagnostic_export;
  std::string diagnostic_saved_path;
  WindowDragState main_drag, gallery_drag;
  int main_native_titlebar_attempts = 30;
  int gallery_native_titlebar_attempts = 0;
  int localized_language = -1;
  LoginLaunchTrayPolicy login_launch_tray;
  slint::Timer video_timer;
  slint::Timer cursor_share_timer;
#if defined(__APPLE__)
  bool keychain_preparation_started = false;
  std::future<bool> keychain_preparation;
  MacVideoFrameScheduler video_scheduler;
#endif
#ifndef __OHOS__
  std::unique_ptr<platform::InstanceActivationReceiver> activation_receiver;
#endif
#if _WIN32
  std::unique_ptr<WinTray> tray;
  WindowFullscreenShortcut window_shortcut;
  std::optional<TimerPeriodGuard> viewer_timer_period;
  bool vb_cable_settings_was_open = false;

  void SetViewerTimerPeriodActive(bool active) {
    if (active) {
      if (!viewer_timer_period) viewer_timer_period.emplace(1);
    } else {
      viewer_timer_period.reset();
    }
  }
#elif defined(__APPLE__)
  std::unique_ptr<MacTray> tray;
#elif defined(__OHOS__)
  std::unique_ptr<HarmonyTray> tray;
#elif (defined(__linux__) && !defined(__OHOS__))
  std::unique_ptr<LinuxTray> tray;
  Display* x11_focus_display = nullptr;
  bool native_titlebar_move = false;
  bool x11_window_resize = false;

  void ConfigureLinuxTitlebar(const auto& window, bool custom) const {
    window->set_custom_titlebar(custom);
    window->template global<ui::LinuxTitlebarStyle>().set_native_move(native_titlebar_move);
  }

  int main_activation_attempts = 0;
  std::string main_activation_token;
  std::chrono::steady_clock::time_point last_x11_activation_poll{};
#endif

  ~SlintUi() {
#ifndef __OHOS__
    for (auto& pending : pending_cli_connects) {
      pending.request.ClearSensitive();
    }
    pending_cli_connects.clear();
#endif
#if defined(__APPLE__)
    SetMacMouseCoalescingDisabled(false);
#endif
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    if (x11_focus_display) {
      XCloseDisplay(x11_focus_display);
    }
#endif
  }
};

GuiApplication::GuiApplication(std::unique_ptr<ConfigCenter> config) {
  config_center_ = std::move(config);
}
GuiApplication::~GuiApplication() {
#if defined(__linux__) && !defined(__OHOS__)
  crossdesk_set_wayland_keyboard_observer(nullptr, nullptr);
#endif
}

int GuiApplication::Run(bool login_launch) {
#ifndef __OHOS__
  // Publish the GUI endpoint before configuration/media initialization, so a
  // second launch can queue activation even while this window is starting.
  auto activation_receiver =
      std::make_unique<platform::InstanceActivationReceiver>();
  std::string activation_error;
  activation_receiver->Start(activation_error);
#endif
  path_manager_ = std::make_unique<PathManager>("CrossDeck");
  if (!path_manager_) {
    return -1;
  }
  exec_log_path_ = path_manager_->GetLogPath();
  dll_log_path_ = PathToUtf8(exec_log_path_);
  if (!dll_log_path_.empty()) {
    MiniRtcSetLogDirectory(dll_log_path_.c_str());
  }
  InitializeLogger();
  crash_diagnostics::Install(
      crash_diagnostics::CrashDirectoryForLogs(exec_log_path_),
      CROSSDESK_VERSION, crash_diagnostics::kDefaultMaxRetainedDumps);
#ifdef _WIN32
  RecoverVbCablePlaybackDefaults();
  session_microphone_defaults_.Recover();
#endif
#ifndef __OHOS__
  if (!activation_error.empty()) LOG_WARN("{}", activation_error);
#endif
  cache_path_ = PathToUtf8(path_manager_->GetCachePath());
  announcements_.SetStorageDirectory(path_manager_->GetCachePath() /
                                     "announcement_reads");
  if (!config_center_)
    config_center_ = std::make_unique<ConfigCenter>(path_manager_->GetCachePath() / "config.ini");
#if defined(__linux__) && !defined(__OHOS__)
  if (config_center_->IsIpDirectOnly() &&
      (HeadlessConsole::Instance().active() || std::getenv("CROSSDESK_HEADLESS_ACTIVE"))) {
    auto& console = HeadlessConsole::Instance();
    console.SetLanguage(static_cast<int>(config_center_->GetLanguage()));
    const auto message = console.Text("console_ip_only_unsupported");
    console.Notify(message);
    LOG_ERROR("{}", message);
    return -1;
  }
#endif
#ifdef _WIN32
  if (SupportsServiceAutostart() && SharedHostIdentity::Configured()) {
    // User-session features attach after unlock; the persistent host keeps
    // its transport, capture and input across this transition.
    if (IsUnattendedEnabled() && !IsCurrentSessionUserDesktopActive()) {
      LOG_INFO("Waiting for the unlocked user desktop before attaching GUI features");
      do {
#if CROSSDESK_HAS_UPDATER
        if (CheckUpdateShutdownSignaled()) {
          LOG_INFO(
              "Update shutdown signal detected while waiting for unlocked "
              "desktop; exiting GUI for update installation");
          return 0;
        }
#endif
        Sleep(250);
      } while (IsUnattendedEnabled() && !IsCurrentSessionUserDesktopActive());
    }
#if CROSSDESK_HAS_UPDATER
    if (CheckUpdateShutdownSignaled()) {
      LOG_INFO(
          "Update shutdown signal detected before attaching GUI identity; "
          "exiting GUI for update installation");
      return 0;
    }
#endif
    std::string identity_error;
    if (!AttachExistingGuiIdentity(!login_launch, identity_error)) {
      // Startup has already retried transient I/O. A new process would reset
      // the retry budget and hide a persistent failure.
      platform::WindowsRuntimeDaemon::Instance().Shutdown(false);
      if (!login_launch) {
        std::wstring text =
            L"CrossDeck could not attach to the shared machine identity.\n\n";
        if (!identity_error.empty()) {
          const int needed = MultiByteToWideChar(
              CP_UTF8, 0, identity_error.data(),
              static_cast<int>(identity_error.size()), nullptr, 0);
          if (needed > 0) {
            std::wstring wide_error(static_cast<size_t>(needed), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, identity_error.data(),
                                static_cast<int>(identity_error.size()),
                                wide_error.data(), needed);
            text += L"Reason: " + wide_error + L"\n\n";
          }
        }
        text += L"Correct the reported problem, then open CrossDeck again.";
        MessageBoxW(nullptr, text.c_str(), L"CrossDeck",
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
      }
      return -1;
    }
  }
#endif
  InitializeTrustedDevices(path_manager_->GetConfigPath() / "trusted-devices");
#ifdef __APPLE__
  StartMacPermissionMigration(false);
#endif

  LOG_INFO("CrossDeck version: {} (Slint UI)", CROSSDESK_VERSION);

  strncpy(signal_server_ip_self_, config_center_->GetSignalServerHost().c_str(),
          sizeof(signal_server_ip_self_) - 1);
  const int signal_port = config_center_->GetSignalServerPort();
  if (signal_port > 0 && signal_port <= 65535) {
    std::snprintf(signal_server_port_self_, sizeof(signal_server_port_self_),
                  "%d", signal_port);
  }

#if defined(__linux__) && !defined(__OHOS__)
  try {
    if (!InitializeSettings()) return -1;
  } catch (const std::system_error&) {
    // Credential I/O errors are logged by SettingsManager. Exit cleanly rather
    // than initializing a new identity or crashing with an uncaught exception.
    return -1;
  }
#elif defined(__APPLE__)
  if (!InitializeSettings()) {
    // Retrying the same inaccessible identity directory would loop on login.
    platform::MacRuntimeDaemon::Instance().Shutdown(false);
    if (!login_launch) {
      const auto message = localization::Literal(
          "无法加载或保存设备身份。请检查以下目录及其读写权限，然后重新打开 CrossDesk。",
          static_cast<int>(config_center_->GetLanguage())) + "\n\n" + cache_path_;
      SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "CrossDeck", message.c_str(), nullptr);
    }
    return -1;
  }
#else
  if (!InitializeSettings()) return -1;
#endif
#ifdef _WIN32
  // Older credential caches and trust stores are available after settings initialization.
  std::string autostart_migration_error;
  MigrateServiceAutostart(true, autostart_migration_error);
  // Upgrade an already-enabled standalone host before the GUI opens its peer.
  // Until an identity is attached the GUI can still run on its own identity,
  // e.g. before its first connection has obtained a device ID.
  if (SupportsServiceAutostart() && IsUnattendedEnabled() && !shared_identity_) {
    std::string error;
    if (!SetGuiAutostart(true, error)) {
      LOG_WARN("Could not upgrade the unattended host: {}", error);
      // A pre-existing, armed machine identity still owns the network peer.
      if (IsUnattendedEnabled() && SharedHostIdentity::Configured()) return -1;
    }
  }
#endif
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().BindServers([this](const auto& line) { return ServerCommand(line); });
  HeadlessConsole::Instance().BindSettings(
      config_center_.get(), [this] {
        std::lock_guard<std::mutex> lock(password_change_mutex_);
        return server_switching_ || HasActiveSession() || password_change_pending_ || credential_recovery_in_progress_;
      }, [this](SettingEffect effect) {
        ApplySettingsFromConfig(effect == SettingEffect::reconnect);
      });
#endif
#ifdef __APPLE__
  if (login_launch) SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");
#endif
  if (!InitializeSDL()) {
    return -1;
  }
#if _WIN32
  const auto backend = ConfigureWindowsSlintBackend(config_center_->GetSlintBackend());
  if (!backend.success) {
    LOG_ERROR("{}", backend.diagnostic);
    SDL_Quit();
    return -1;
  }
  LOG_INFO("Slint backend: {}; {}", backend.backend, backend.diagnostic);
#endif
  InitializeModules();
  update_checker_ = std::make_unique<UpdateChecker>(
      CROSSDESK_VERSION,
      UpdateChecker::DetailedFetch([this] {
        return CheckUpdateWithDetails(config_center_->GetUpdateProxy(),
                                      config_center_->GetUpdateMirror());
      }));
#if CROSSDESK_HAS_UPDATER
  if (!IsPortableBuild()) {
    updater_ = std::make_unique<updater::Controller>(path_manager_->GetCachePath());
    updater_->SetRemoteUpdateCallback(
        [this](const updater::RemoteUpdateSnapshot& snap) {
          BroadcastHostRemoteUpdateSnapshot(snap);
        });
  }
#endif
  InitializeUi();
#ifdef _WIN32
  if (!autostart_migration_error.empty()) {
    const auto& reason = localization::Literal(autostart_migration_error, localization_language_index_);
    const auto& retry = localization::Literal("Startup settings will be retried on the next launch",
                                              localization_language_index_);
    ui_->main->set_autostart_warning(UiText(
        (reason.empty() ? autostart_migration_error : reason) + " " + retry));
  }
#endif
  InitializeLan();
#ifndef __OHOS__
  ui_->activation_receiver = std::move(activation_receiver);
  {
    platform::InstanceActivationRequest launch_request;
    if (platform::TakePendingLaunchActivationRequest(launch_request) &&
        launch_request.HasConnectRequest()) {
      login_launch = false;
      EnqueueCliConnectRequest(std::move(launch_request));
    }
  }
#endif
  // Configure the initial geometry before the native window becomes visible.
  // Subsequent ticks only acknowledge that placement and its resolved DPI.
  RestoreWindowGeometry(true);

  // The native tray icon is managed outside Slint, so Slint cannot count it
  // when deciding whether the last hidden window should stop the event loop.
  // Keep the loop alive until the tray's explicit Exit action requests quit.
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  const bool tray_supported = ui_->tray != nullptr;
#else
  const bool tray_supported = false;
#endif
  const bool minimized_to_tray =
      login_launch && tray_supported && MinimizeMainWindowToTray();
  if (ui_->login_launch_tray.Begin(login_launch, tray_supported,
                                   minimized_to_tray,
                                   std::chrono::steady_clock::now()) ==
      LoginLaunchTrayPolicy::Action::kShowMainWindow) {
    PresentInitialMainWindow();
  }
  UpdateTickInterval();
  slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
  Cleanup();
#ifdef _WIN32
  if (stop_service_on_tray_exit_) {
    // A reconnect may have queued a service start. Finish it before the final stop.
    session_cleanup_queue_.Stop();
    while (!StopInstalledServiceForTrayExit()) {
      const auto message = localization::GetTrayServiceStopError(localization_language_index_);
      if (MessageBoxW(nullptr, message, L"CrossDeck",
                      MB_RETRYCANCEL | MB_ICONERROR | MB_SETFOREGROUND) != IDRETRY) break;
    }
  }
#endif
  return 0;
}

void GuiApplication::InitializeLogger() { InitLogger(exec_log_path_); }

bool GuiApplication::InitializeSettings() {
  try {
    settings_.Load();
  } catch (const private_file::PrivateFileError& error) {
    LOG_ERROR(
        "Cannot read device identities in '{}' {}. Existing credentials were preserved.",
        cache_path_, private_file::FormatCredentialLoadFailureSummary(error));
    return false;
  } catch (const private_file::CacheDataError& error) {
    LOG_ERROR(
        "Cannot decode device identities in '{}' {}. Existing credentials were preserved.",
        cache_path_, private_file::FormatCredentialLoadFailureSummary(error));
    return false;
  } catch (const std::system_error& error) {
    LOG_ERROR(
        "Cannot initialize device identities in '{}' [{}]: {} ({}). Existing credentials were preserved.",
        cache_path_,
        private_file::CredentialLoadFailureKindName(
            private_file::CredentialLoadFailureKind::kSystemIo),
        error.what(), error.code().value());
    return false;
  } catch (const std::exception& error) {
    LOG_ERROR(
        "Cannot read or initialize device identities in '{}' {}. Existing credentials were preserved.",
        cache_path_, private_file::FormatCredentialLoadFailureSummary(error));
    return false;
  } catch (...) {
    LOG_ERROR(
        "Cannot read or initialize device identities in '{}' [unknown_error]. Existing credentials were preserved.",
        cache_path_);
    return false;
  }
  settings_.UpgradeHistory();
  settings_.SelectHistoryServer();
  settings_.ApplyPreviewPreference();
  ReloadRecentConnections();
  if (!remote_display_settings_.Load(
          path_manager_->GetCachePath() / "remote_display_resolutions.json"))
    LOG_WARN("Could not load remembered remote display settings");
  if (!port_forward_.LoadStore(
          path_manager_->GetConfigPath() / "port_forwarding.json"))
    LOG_WARN("Could not load saved port forwarding rules");
  SyncHostPortForwardPolicy(/*announce_capabilities=*/false);
  SyncHostRemoteShellPolicy(/*announce_capabilities=*/false);
  localization_language_index_ =
      localization::detail::ClampLanguageIndex(language_button_value_);
  localization_language_ =
      static_cast<ConfigCenter::LANGUAGE>(language_button_value_);
  SyncPrivacyScreenSettings();
  return true;
}

bool GuiApplication::InitializeSDL() {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  ConfigureLinuxCudaGraphics();
  // Standard Wayland top-level windows cannot choose an absolute screen
  // position. Use the session's XWayland compatibility server for the GUI so
  // auxiliary windows such as the controlled-side status window can be
  // placed deterministically. Capture and input still detect the surrounding
  // Wayland session through XDG_SESSION_TYPE and continue to use the portal.
  const char* requested_video_driver = std::getenv("SDL_VIDEODRIVER");
  const bool video_driver_allows_x11 =
      requested_video_driver == nullptr || requested_video_driver[0] == '\0' ||
      std::strcmp(requested_video_driver, "x11") == 0;
  use_xwayland_gui_ = IsWaylandSession() &&
                      HasNonEmptyEnvironmentVariable("DISPLAY") &&
                      video_driver_allows_x11;
  if (use_xwayland_gui_) {
    setenv("SDL_VIDEODRIVER", "x11", 1);
    LOG_INFO(
        "Wayland session detected; using XWayland for positioned GUI "
        "windows while retaining Wayland portal capture and input");
  }
#endif
  // SDL disables the screensaver by default. A background remote desktop app
  // should leave automatic display sleep under the user's system settings.
#ifndef __OHOS__
  SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
#endif
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    LOG_ERROR("SDL initialization failed: {}", SDL_GetError());
    return false;
  }
#ifdef _WIN32
  // Slint owns the visible windows. SDL needs a window of its own to take
  // ownership of the Win32 clipboard. SDL_Quit destroys it with the video driver.
  if (!SDL_CreateWindow("CrossDeck Clipboard", 1, 1, SDL_WINDOW_HIDDEN)) {
    LOG_WARN("Failed to create clipboard owner window: {}", SDL_GetError());
  }
#endif
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  const char* active_video_driver = SDL_GetCurrentVideoDriver();
  // Keep native decorations for windows created directly on Wayland.
  use_x11_custom_titlebar_ =
      active_video_driver != nullptr &&
      std::strcmp(active_video_driver, "x11") == 0;
#endif

  if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(0)) {
    screen_width_ = mode->w;
    screen_height_ = mode->h;
  }
  clipboard_.Initialize(config_center_->IsClipboardSyncEnabled());
  return true;
}

void GuiApplication::InitializeModules() {
  if (modules_inited_) {
    return;
  }
  devices_.Initialize();
  CreateConnectionPeer();
  modules_inited_ = true;
}

void GuiApplication::InitializeUi() {
#if defined(__linux__) && !defined(__OHOS__)
  crossdesk_set_wayland_keyboard_observer(
      [](void* context, uint64_t surface, uint32_t seat, WaylandKeyEvent kind,
         uint32_t value, uint64_t order) {
        static_cast<KeyboardController*>(context)->ObserveWaylandKey(
            surface, seat, kind, value, order);
      },
      &keyboard_);
#endif
#if defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  // The first component fixes the backend for the lifetime of this process.
  const char* requested_slint_backend = std::getenv("SLINT_BACKEND");
  if (requested_slint_backend && *requested_slint_backend) {
    LOG_INFO("Using requested Slint backend: {}", requested_slint_backend);
  } else {
    auto preference = config_center_->GetSlintBackend();
#ifdef __APPLE__
    // Prefer the bundled Skia (Metal) renderer on macOS.
    if (preference == SlintBackendPreference::automatic) preference = SlintBackendPreference::gpu;
#endif
    if (preference != SlintBackendPreference::automatic) {
      const char* backend = SlintBackendName(preference);
      if (setenv("SLINT_BACKEND", backend, 1) == 0) {
        LOG_INFO("Using Slint backend: {}", backend);
      } else {
        LOG_WARN("Unable to select Slint backend: {}", backend);
      }
    }
  }
#endif
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  // Detect the desktop session before temporarily hiding Wayland variables
  // for the XWayland GUI backend below.
  const bool is_wayland_session = IsWaylandSession();
  // Winit prefers Wayland whenever WAYLAND_DISPLAY/WAYLAND_SOCKET is present.
  // Hide them only while Slint selects its process-wide window backend, then
  // restore the environment before the rest of the application starts.
  std::optional<ScopedUnsetEnvironmentVariable> wayland_display_guard;
  std::optional<ScopedUnsetEnvironmentVariable> wayland_socket_guard;
  if (use_xwayland_gui_) {
    wayland_display_guard.emplace("WAYLAND_DISPLAY");
    wayland_socket_guard.emplace("WAYLAND_SOCKET");
  }
  // Match crossdeck.desktop even when the Debian launcher runs crossdeck-bin.
  // Set this before creating any windows so X11 and Wayland share the same id.
  slint::set_xdg_app_id("crossdeck");
#endif
  ui_ = std::make_unique<SlintUi>();
  gamepad_capture_ = std::make_unique<GamepadCaptureManager>();
  gamepad_capture_->SetRumbleEnabled(
      config_center_ ? config_center_->IsGamepadRumbleEnabled() : true);
  gamepad_capture_->SetStateCallback([this](const GamepadState& state) {
    const std::string target = gamepad_target_remote_id_;
    if (target.empty()) return;
    const bool reliable =
        !state.connected || !gamepad_capture_ || !gamepad_capture_->IsActive();
    SendGamepadState(target, state, reliable);
  });
#ifdef _WIN32
  // The probe runs in a different process. Identify the actual main window's
  // GL renderer on its first draw after Windows has shown the HWND.
  const auto main_error = ui_->main->window().set_rendering_notifier(
      [weak = slint::ComponentWeakHandle(ui_->main), logged = false](
          slint::RenderingState state, slint::GraphicsAPI api) mutable {
        if (logged || state != slint::RenderingState::AfterRendering ||
            api != slint::GraphicsAPI::NativeOpenGL) return;
        const auto main = weak.lock();
        if (!main || !IsWindowVisible((*main)->window().win32_hwnd())) return;
        logged = true;
        const auto* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        LOG_INFO("Slint main window first draw after show: renderer={}, OpenGL={}",
                 renderer ? renderer : "unknown", version ? version : "unknown");
      });
#else
  const auto main_error = ui_->main->window().set_rendering_notifier(
      [](slint::RenderingState, slint::GraphicsAPI) {});
#endif
  // The software backend does not support rendering notifiers or transforms.
  // The DeskHub gallery window is created lazily on first open to save idle RAM.
  ui_->main->set_scale_supported(main_error != slint::SetRenderingNotifierError::Unsupported);
  ApplyWindowThemes();
  SetRemoteAppBeginLocalMoveCallback(
      [this](const std::string& remote_id, int slot, uint64_t window_id) {
        slint::invoke_from_event_loop([this, remote_id, slot, window_id] {
          HandleRemoteAppBeginLocalMove(remote_id, slot, window_id);
        });
      });
  keyboard_.SetGameModeExitHandler([this] {
    if (!focus_on_stream_window_ || ui_->input_display >= 0 ||
        ui_->input_remote_app_slot >= 1 || !ui_->gallery_control_id.empty())
      return false;
    auto* view = FindStreamView(controlled_remote_id_);
    if (!view || !view->window->get_game_mode_enabled()) return false;
    // SyncPointerShift can drain the keyboard in the middle of a button
    // press. Finish that input before releasing the captured mouse.
    view->game_exit_requested = true;
    view->presenter.SetControlHandleOverlay({});
    view->presenter.SetDirectScanoutAllowed(false);
#if defined(_WIN32)
    view->presenter.SetWindowedD3D11Allowed(false);
#endif
    return true;
  });
  keyboard_.SetToggleGameHudCallback([this] {
    return HandleFunctionShortcutAction("toggle_hud_overlay");
  });
  keyboard_.SetFunctionShortcutHandler(
      [this](const std::string& action_id) -> bool {
        return HandleFunctionShortcutAction(action_id);
      });
  drain_keyboard_ = std::make_shared<std::function<void()>>([this] {
    if (exit_ || !start_keyboard_capturer_ || !keyboard_capturer_is_started_) return;
#if defined(__linux__) && !defined(__OHOS__)
    SyncXWaylandWindowActivation();
#else
    if (ui_->gallery_control_id.empty()) {
      if (auto* stream = FindStreamView(controlled_remote_id_))
        SetStreamKeyboardFocus(*stream, true, ui_->input_display,
                               ui_->input_remote_app_slot);
    } else {
      SyncStreamKeyboardFocus();
    }
#endif
    if (start_keyboard_capturer_ && focus_on_stream_window_)
      devices_.DrainCapturedKeyboardInput();
  });
  auto wake_keyboard = [weak = std::weak_ptr(drain_keyboard_)] {
    slint::invoke_from_event_loop([weak] {
      if (const auto drain = weak.lock()) (*drain)();
    });
  };
#ifdef _WIN32
  ui_->window_shortcut.SetKeyboardWakeup(std::move(wake_keyboard));
#else
  devices_.SetKeyboardWakeup(std::move(wake_keyboard));
#endif
#if defined(__linux__) && !defined(__OHOS__)
  // Headless sessions already report the corrections in the log.
  if (!HeadlessConsole::Instance().active() && !std::getenv("CROSSDESK_HEADLESS_ACTIVE"))
#endif
  {
    for (const auto& correction : config_center_->TakeInvalidStartingBitrates()) {
      LOG_WARN("Invalid config.ini starting bitrate {}='{}' reset to {} bps",
               correction.key, correction.entered, correction.fallback_bps);
    }
    ui_->main->set_config_warning("");
  }
  ui_->ForEachMainWindow([this](auto& window) {
    window->set_ip_direct_enabled(config_center_->IsIpDirectEnabled());
    window->set_update_server_host(kUpdateServerHost);
  });
  ui_->main->set_lan_mode(config_center_->GetConnectionMode() ==
                          ConfigCenter::CONNECTION_MODE::DIRECT_IP);
#if defined(__APPLE__)
  keyboard_.MonitorMacDeadKeys([this](bool held) {
    if (!ui_ || exit_ || ui_->releasing_input || controlled_remote_id_.empty() ||
        (keyboard_capturer_is_started_ && !keyboard_capturer_uses_window_events_) ||
        privacy_.Snapshot().input_blocked) return false;
    if (!ui_->gallery_control_id.empty()) {
      if (!SyncGalleryInputFocus()) return false;
    } else {
      auto* view = FindStreamView(controlled_remote_id_);
      const int slot = ui_->input_display;
      const int ra_slot = ui_->input_remote_app_slot;
      if (!view || (slot >= 0 && !view->display_windows.contains(slot)) ||
          (ra_slot >= 1 && !view->remote_app_windows.contains(ra_slot)) ||
          !AcceptStreamInput(*view, slot, ra_slot) ||
          !UpdateStreamKeyboardCapture(*view)) return false;
    }
    MappedTypingKeys keys;
    return held || !TranslatesLayoutKeys(CurrentKeyboardLayoutMode(keys));
  });
#elif defined(_WIN32)
  ui_->session_end.Start();
  ui_->window_shortcut.SetLockKeyHandler(
      [this](HWND target, int key, bool down, bool repeat) {
        if (!ui_ || exit_ || !target || target != GetForegroundWindow() ||
            controlled_remote_id_.empty() || privacy_.Snapshot().input_blocked)
          return false;
        if ((!down || repeat) && !keyboard_.HasWindowPress(key)) return false;
        if (!ui_->gallery_control_id.empty()) {
          if (ui_->gallery_transition.Active() || !ui_->HasWallWindow() ||
              target != (*ui_->wall)->window().win32_hwnd())
            return false;
        } else {
          // The native hook owns both edges while active.
          if (keyboard_capturer_is_started_ && !keyboard_capturer_uses_window_events_)
            return false;
          auto* view = FindStreamView(controlled_remote_id_);
          const int slot = ui_->input_display;
          const int ra_slot = ui_->input_remote_app_slot;
          if (!view || (slot >= 0 && !view->display_windows.contains(slot)) ||
              (ra_slot >= 1 && !view->remote_app_windows.contains(ra_slot)))
            return false;
          const auto& window =
              ra_slot >= 1 ? view->remote_app_windows.at(ra_slot).window->window()
              : slot < 0   ? view->window->window()
                           : view->display_windows.at(slot).window->window();
          if (target != window.win32_hwnd() ||
              !AcceptStreamInput(*view, slot, ra_slot) ||
              !UpdateStreamKeyboardCapture(*view)) return false;
        }
        if (!repeat) keyboard_.SendKeyCommand(key, down);
        return true;
      });
  if (!ui_->window_shortcut.Start([this](HWND target) {
        if (!ui_ || exit_ || !target || target != GetForegroundWindow()) return false;
        for (auto& [_, view] : ui_->streams) {
          if (view.Visible() && target == view.window->window().win32_hwnd())
            return RequestWindowFullscreen(view);
        }
        return false;
      }, [this](const MSG& release) { devices_.ObserveWindowKeyRelease(release); })) {
    LOG_WARN("Could not install the window keyboard message hook");
  }
#endif
  const auto last_presented = config_center_->GetLastPresentedRelease();
  ui_->main->set_release_welcome_pending(
      last_presented.empty() || IsNewerVersion(last_presented, CROSSDESK_VERSION));
#if defined(__APPLE__)
  SetMacStreamImmersiveFullscreen(config_center_->IsMacosImmersiveFullscreenEnabled());
  ui_->video_scheduler.Start([this](double queued_ms) {
    for (auto& [_, view] : ui_->streams)
      if (view.Visible() && view.session->frame_dirty_)
        view.session->video_latency_->RecordFrameWake(queued_ms);
    PresentPendingVideoFrame();
  });
  std::atomic_store_explicit(&video_frame_wakeup_,
      std::make_shared<const std::function<void()>>(
          ui_->video_scheduler.Notifier()), std::memory_order_release);
#else
  // Wake the event loop as decoded frames arrive, including on high-rate
  // streams. The timer also handles redraws when no new frames arrive.
  std::atomic_store_explicit(&video_frame_wakeup_,
      std::make_shared<const std::function<void()>>(
          [this] { RequestVideoPresent(); }), std::memory_order_release);
#endif
  // Keep the native Windows frame. On some OpenGL drivers winit's undecorated
  // window draws at the caption inset while mouse events use the client origin.
#if defined(__linux__) && !defined(__OHOS__)
  // COSMIC ignores position changes on mapped XWayland windows. Let winit
  // initiate the move on its own X connection so it can release the grab.
  if (use_xwayland_gui_) {
    if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
    ui_->native_titlebar_move = X11SupportsWindowMove(ui_->x11_focus_display);
  }
  if (use_x11_custom_titlebar_) {
    if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
    ui_->x11_window_resize = SupportsX11WindowResize(ui_->x11_focus_display);
  }
  ui_->ConfigureLinuxTitlebar(ui_->main, use_x11_custom_titlebar_);
  ui_->main->set_x11_resize_supported(use_x11_custom_titlebar_ &&
                                      ui_->x11_window_resize);
  // Show the Wayland notice at startup unless the user has suppressed it.
  ui_->main->set_wayland_notice_do_not_remind(true);
  ui_->main->set_wayland_notice_open(
      is_wayland_session && !config_center_->IsWaylandNoticeSuppressed());
#endif
  ui_->main->set_release_note_blocks(ui_->release_note_blocks_model);
  RegisterFontAwesome(ui_->main->window());
  ui_->main->set_recent_connections(ui_->recent_model);
  LoadHistoryWorkspace();
  // The first DeskHub window is 960 x 720 logical pixels including its titlebar.
  // Slint sizes the client area, which excludes native window decorations.
  auto default_gallery_size =
      slint::LogicalSize(slint::Size<float>{960.0f, 720.0f});
#if defined(_WIN32)
  default_gallery_size =
      WindowsGalleryClientSize(ui_->main->window(), default_gallery_size);
#elif defined(__APPLE__)
  default_gallery_size.height -= MainWindowInitialPositionYOffset();
#endif
  ui_->gallery_window.wall_size = default_gallery_size;
  try {
    std::ifstream file(std::filesystem::path(cache_path_) / "deskhub.json.window");
    if (file) {
      const auto saved = nlohmann::json::parse(file);
      const int width = std::clamp(
          saved.value("width", int(default_gallery_size.width)), 640, 7680);
      const int height = std::clamp(
          saved.value("height", int(default_gallery_size.height)), 486, 4320);
      ui_->gallery_window.wall_size =
          slint::LogicalSize(slint::Size<float>{float(width), float(height)});
      ui_->gallery_window.wall_fullscreen = saved.value("fullscreen", false);
      ui_->gallery_window.wall_maximized = saved.value("maximized", false);
#if defined(__APPLE__)
      // Older state used Slint's cached zoom flag, which could misclassify the
      // fixed-size connection window as maximized. Keep its geometry/fullscreen
      // state, but only trust the maximized flag written by the native check.
      if (saved.value("version", 1) < 2)
        ui_->gallery_window.wall_maximized = false;
#endif
      if (saved.contains("wall_x"))
        ui_->gallery_window.wall_position =
            slint::LogicalPosition({saved.at("wall_x").get<float>(),
                                    saved.at("wall_y").get<float>()});
      if (saved.contains("connection_x"))
        ui_->connection_window.connection_position =
            slint::LogicalPosition({saved.at("connection_x").get<float>(),
                                    saved.at("connection_y").get<float>()});
      if (saved.contains("connection_width") &&
          saved.contains("connection_height") &&
          saved.at("connection_width").is_number() &&
          saved.at("connection_height").is_number()) {
        const int conn_width = std::clamp(
            int(std::lround(saved.at("connection_width").get<double>())),
            640, 7680);
        const int conn_height = std::clamp(
            int(std::lround(saved.at("connection_height").get<double>())),
            472, 4320);
        ui_->connection_window.connection_size = slint::LogicalSize(
            slint::Size<float>{float(conn_width), float(conn_height)});
      }
      ui_->connection_window.connection_maximized =
          saved.value("connection_maximized", false);
#if defined(__APPLE__)
      if (saved.value("version", 1) < 2)
        ui_->connection_window.connection_maximized = false;
#endif
      ui_->gallery_window.position_scale = saved.value("wall_position_scale", 0.0f);
      ui_->connection_window.position_scale = saved.value("connection_position_scale", 0.0f);
      const float tile_width = saved.value("tile_width", 216.0f);
      if (std::isfinite(tile_width))
        // The rendered grid constrains the restored width to available space.
        ui_->saved_gallery_tile_width = (std::max)(tile_width, 184.0f);
      const float focus_rail_height = saved.value("focus_rail_height", 70.875f);
      if (std::isfinite(focus_rail_height))
        ui_->saved_gallery_focus_rail_height = (std::max)(focus_rail_height, 54.0f);
    }
  } catch (...) {
    LOG_WARN("Could not restore DeskHub window state");
  }
  ui_->connection_window.BeginRestore();
  ResetSettingsUi();
  ui_->main->set_controllers(ui_->controller_model);
  ui_->main->on_controller_selected([this](int index) {
    if (index >= 0 && index < static_cast<int>(ui_->controller_ids.size()))
      selected_server_remote_id_ = ui_->controller_ids[index];
  });
  ui_->main->on_send_controller_file([this](slint::SharedString id) {
    OpenFileManager(std::string(id));
  });
  ui_->main->on_disconnect_controller([this](slint::SharedString id) {
    CloseServerController(std::string(id));
  });
  ui_->main->on_disconnect_all_controllers([this] {
    const auto ids = ui_->controller_ids;
    for (const auto& id : ids) CloseServerController(id);
  });
  SetExtendedDisplayStatusCallback(
      [this](const std::string& remote_id, const ExtendedDisplayStatus&) {
        slint::invoke_from_event_loop([this, remote_id] {
          if (exit_ || !ui_) return;
          if (auto* view = FindStreamView(remote_id)) {
            SyncStreamExtendedDisplay(*view);
            view->SyncPresentationModes();
          }
        });
      });
  BindMainCallbacks();
  InitializeSystemTray();
  UpdateLocalization();
  SyncMainWindow(true);
}

void GuiApplication::EnsureWallWindow() {
  if (!ui_ || ui_->wall) return;
  ui_->wall.emplace(ui::MainWindow::create());
  auto& wall = *ui_->wall;
  const auto wall_error = wall->window().set_rendering_notifier(
      [](slint::RenderingState, slint::GraphicsAPI) {});
  wall->set_scale_supported(wall_error != slint::SetRenderingNotifierError::Unsupported);
  ui_theme::Apply(wall, config_center_->GetThemePreference());
  wall->set_ip_direct_enabled(config_center_->IsIpDirectEnabled());
  wall->set_update_server_host(kUpdateServerHost);
#if defined(__linux__) && !defined(__OHOS__)
  ui_->ConfigureLinuxTitlebar(wall, use_x11_custom_titlebar_);
  wall->set_x11_resize_supported(use_x11_custom_titlebar_ &&
                                 ui_->x11_window_resize);
#endif
  wall->set_gallery_tiles(ui_->gallery_model);
  wall->set_gallery_selected_devices(ui_->gallery_selected_model);
  wall->set_gallery_network_devices(ui_->gallery_network_model);
  wall->set_gallery_mode(true);
  wall->set_release_note_blocks(ui_->release_note_blocks_model);
  wall->set_update_open(false);
  RegisterFontAwesome(wall->window());
  wall->set_gallery_tile_width((std::max)(ui_->saved_gallery_tile_width, 184.0f));
  wall->set_gallery_focus_rail_height(
      (std::max)(ui_->saved_gallery_focus_rail_height, 54.0f));
  ResetSettingsUi(true);
  BindMainCallbacks(true);
  ui_->localized_language = -1;
  ui_->announcement_version = UINT64_MAX;
  ui_->trusted_device_signature.clear();
  UpdateLocalization();
  SyncMainWindow(true);
  SyncPlatformDialogs();
}

void GuiApplication::PurgeRecentPreviewCacheForTray() {
  if (!ui_) return;
  ui_->recent_preview_images.clear();
  ui_->recent_model_signature.clear();
  if (ui_->recent_model && ui_->recent_model->row_count() > 0) {
    ui_->recent_model->set_vector({});
  }
}

void GuiApplication::TickIdleMemoryMaintenance() {
  if (exit_ || !ui_) return;
  const auto now = std::chrono::steady_clock::now();
  const bool session_busy =
      HasActiveSession() || !ui_->streams.empty() ||
      !session_cleanup_tasks_.empty() || !controller_cleanup_tasks_.empty() ||
      connection_peer_cleanup_.valid() || lan_connecting_ || server_switching_;

  if (session_busy) {
    had_active_session_for_trim_ = true;
    sessions_idle_since_ = {};
    session_idle_trimmed_ = false;
  } else if (had_active_session_for_trim_) {
    if (sessions_idle_since_ == std::chrono::steady_clock::time_point{}) {
      clipboard_.ClearCachedContent();
      if (gamepad_capture_) {
        gamepad_capture_->ReleaseBackendIfIdle();
      }
      sessions_idle_since_ = now;
    } else if (!session_idle_trimmed_ && now - sessions_idle_since_ >= 4s) {
      TrimProcessMemoryIfIdle(false);
      session_idle_trimmed_ = true;
      had_active_session_for_trim_ = false;
    }
  }

  const bool tray_hidden_idle =
      !session_busy && !ui_->main->window().is_visible() &&
      !ui_->IsWallVisible() && ui_->file_browsers.empty() &&
      ui_->port_forwarding_windows.empty() && !ui_->file_dialog_open;
  if (tray_hidden_idle) {
    if (!ui_->recent_preview_images.empty() ||
        (ui_->recent_model && ui_->recent_model->row_count() > 0)) {
      PurgeRecentPreviewCacheForTray();
    }
    if (tray_hidden_since_ == std::chrono::steady_clock::time_point{}) {
      tray_hidden_since_ = now;
    } else if (!tray_idle_trimmed_ && now - tray_hidden_since_ >= 5s) {
      TrimProcessMemoryIfIdle(false);
      tray_idle_trimmed_ = true;
    }
  } else {
    tray_hidden_since_ = {};
    tray_idle_trimmed_ = false;
  }

#ifdef _WIN32
  bool vb_job_running = false;
  {
    std::lock_guard lock(incoming_microphone_mutex_);
    vb_job_running = vb_cable_job_.valid();
  }
  if (!vb_job_running) {
    ReleaseHostMicrophoneAudioSubsystemIfIdle();
  }
#else
  ReleaseHostMicrophoneAudioSubsystemIfIdle();
#endif
}

void GuiApplication::PresentInitialMainWindow() {
  if (!ui_) {
    return;
  }
  ui_->login_launch_tray.Cancel();
  ui_->main->show();
  SyncMainWindow(true);
#if _WIN32
  ConfigureWindowsWindowIcons(ui_->main->window().win32_hwnd());
#elif defined(__APPLE__)
  ConfigureMainWindowChrome(ui_->main->window().appkit_view());
  PrepareNativeFileDialog();
#endif
}

void GuiApplication::ShowMainWindow(const std::string& activation_token) {
#if !defined(__linux__) || defined(__OHOS__)
  (void)activation_token;
#endif
  if (!ui_) {
    return;
  }
  ui_->login_launch_tray.Cancel();
  if (boss_key_hidden_) {
    ToggleBossKeyHideAllWindows();
  }
  if (!ui_->main->window().is_visible()) {
    ui_->connection_window.BeginRestore();
    RestoreWindowGeometry(true);
  }
  ui_->main->show();
  ui_->main->window().set_minimized(false);
  SyncMainWindow(true);
#if _WIN32
  const HWND window = ui_->main->window().win32_hwnd();
  ConfigureWindowsWindowIcons(window);
  ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(window);
#endif
#if defined(__APPLE__)
  ConfigureMainWindowChrome(ui_->main->window().appkit_view());
  MacActivateWindow(ui_->main->window().appkit_view());
  // A window restored from the tray may only obtain its NSWindow after the
  // callback returns, so let the regular UI tick configure it.
  ui_->main_native_titlebar_attempts = 30;
#elif defined(__linux__) && !defined(__OHOS__)
  // Mapping/unminimizing through Slint is asynchronous. Retry native lookup
  // after the window manager has updated its client list and geometry.
  ui_->main_activation_attempts = 30;
  ui_->main_activation_token = activation_token;
#endif
}

void GuiApplication::InitializeSystemTray() {
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  if (!ui_) {
    return;
  }
  auto show_window = [this] { ShowMainWindow(); };
  auto hide_window = [this] {
    if (ui_) {
      ui_->main->hide();
      if (!HasActiveSession() && ui_->streams.empty() && !ui_->IsWallVisible()) {
        PurgeRecentPreviewCacheForTray();
      }
    }
  };
  auto open_settings = [this, show_window] {
    if (!ui_) {
      return;
    }
    show_window();
    ui_->main->set_settings_open(true);
  };
  auto exit_app = [this] {
#if _WIN32
    stop_service_on_tray_exit_ = SupportsServiceAutostart();
    platform::WindowsRuntimeDaemon::Instance().Shutdown(false);
#endif
    exit_ = true;
  };
#if _WIN32
  ui_->tray = std::make_unique<WinTray>(
      std::move(show_window), std::move(hide_window),
      std::move(open_settings), std::move(exit_app), LoadSlintTrayIcon(),
      L"CrossDeck", localization_language_index_);
#elif defined(__APPLE__)
  ui_->tray = std::make_unique<MacTray>(
      std::move(show_window), std::move(hide_window), std::move(open_settings),
      std::move(exit_app), "CrossDeck", localization_language_index_);
#elif defined(__OHOS__)
  ui_->tray = std::make_unique<HarmonyTray>(
      std::move(show_window), std::move(hide_window), std::move(open_settings),
      std::move(exit_app), "CrossDeck", localization_language_index_);
#elif (defined(__linux__) && !defined(__OHOS__))
  ui_->tray = std::make_unique<LinuxTray>(
      std::move(show_window), std::move(hide_window),
      std::move(open_settings), std::move(exit_app), "CrossDeck",
      localization_language_index_);
#endif
#endif
}

bool GuiApplication::MinimizeMainWindowToTray() {
  if (!ui_) {
    return false;
  }
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  return ui_->tray && ui_->tray->MinimizeToTray();
#else
  return false;
#endif
}

void GuiApplication::ApplyWindowThemes() {
  const auto preference = config_center_->GetThemePreference();
#if defined(__APPLE__)
  SetMacApplicationTheme(preference);
#endif
  ui_theme::Apply(ui_->main, preference);
  if (ui_->wall) ui_theme::Apply(*ui_->wall, preference);
  for (const auto& [_, stream] : ui_->streams) {
    ui_theme::Apply(stream.window, preference);
    for (const auto& [_, display] : stream.display_windows)
      ui_theme::Apply(display.window, preference);
    for (const auto& [_, sub] : stream.remote_app_windows)
      ui_theme::Apply(sub.window, preference);
  }
  for (const auto& [_, browser] : ui_->file_browsers)
    browser->SetTheme(preference);
  for (const auto& [_, pf_window] : ui_->port_forwarding_windows)
    pf_window->SetTheme(preference);
  if (ui_->transfer_window) ui_theme::Apply(*ui_->transfer_window, preference);
  if (ui_->clipboard_notification) ui_theme::Apply(*ui_->clipboard_notification, preference);
}

void GuiApplication::ResetSettingsUi(bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) {
    return;
  }
#if _WIN32
  if (ui_->path_dialog && ui_->path_dialog->kind == WindowsPathKind::receive_folder &&
      ui_->path_dialog->gallery == gallery_window) {
    CancelWindowsPathDialog();
  }
#endif
  auto& main = ui_->Window(gallery_window);
  main->set_language_index(language_button_value_);
  main->set_theme_index(static_cast<int>(config_center_->GetThemePreference()));
  main->set_slint_backend_index(static_cast<int>(config_center_->GetSlintBackend()));
  main->set_codec_index(config_center_->GetUiVideoEncodeFormatIndex());
  main->set_network_mode_index(config_center_->IsIpDirectOnly() ? 1 :
                               config_center_->IsIpDirectEnabled() ? 2 : 0);
  main->set_can_change_ip_only(CanChangeIpOnlyPolicy());
  main->set_settings_save_error("");
  main->set_settings_action_notice("");
  main->set_recording_shortcut_id("");
  main->set_shortcut_feedback_error("");
  try {
    const bool listen_all = lan_ ? lan_->identity().listen_all()
                                 : lan::Identity::ReadListenAll(LanDirectory());
    main->set_lan_listen_all(listen_all);
    main->set_lan_listen_all_draft(listen_all);
  } catch (const std::exception& error) {
    main->set_settings_save_error(
        main->global<ui::LanStrings>().invoke_error_message(UiText(error.what())));
  }
  main->set_roughtime_enabled(config_center_->IsRoughtimeEnabled());
  main->set_force_relay_enabled(config_center_->IsForceRelay());
  {
    const auto turn_mode = config_center_->GetTurnMode();
    int turn_ui_index = 0;
    switch (turn_mode) {
      case ConfigCenter::TURN_MODE::AUTO_UDP_TCP: turn_ui_index = 0; break;
      case ConfigCenter::TURN_MODE::DISABLED: turn_ui_index = 1; break;
      case ConfigCenter::TURN_MODE::FORCE_UDP_TCP: turn_ui_index = 2; break;
      case ConfigCenter::TURN_MODE::FORCE_UDP: turn_ui_index = 3; break;
      case ConfigCenter::TURN_MODE::FORCE_TCP: turn_ui_index = 4; break;
    }
    main->set_turn_mode_index(turn_ui_index);
  }
  main->set_allow_remote_update(config_center_->IsAllowRemoteUpdateEnabled());
  ResetServerDraft(gallery_window);
#ifdef _WIN32
  // The machine setting can also be changed by the CLI or another admin.
  enable_autostart_ = config_center_->IsEnableAutostart();
  main->set_vb_cable_setup_visible(true);
  main->set_capture_all_audio_outputs_available(ProcessAudioLoopback::IsSupported());
  main->set_capture_all_audio_outputs(config_center_->IsCaptureAllAudioOutputsEnabled());
  if (main->get_settings_open() && devices_.AcquireAudioSubsystem()) {
    RefreshVbCableEndpoint();
    devices_.ReleaseAudioSubsystem();
  }
#endif
  main->set_autostart_enabled(enable_autostart_);
  main->set_keep_awake_index(static_cast<int>(config_center_->GetKeepAwakeMode()));
#if defined(__OHOS__)
  main->set_autostart_system_managed(true);
#endif
  main->set_daemon_enabled(enable_daemon_);
  main->set_save_remote_previews(config_center_->IsSaveRemotePreviews());
#if CROSSDESK_HAS_UPDATER
  if (!IsPortableBuild()) {
    const bool updates_supported = updater_ && updater_->Supported();
    main->set_auto_download_updates_supported(updates_supported);
    main->set_auto_install_updates_supported(updates_supported && updater::Controller::kSupportsIdleInstall);
    const bool auto_dl = config_center_->AutoDownloadUpdates();
    const bool auto_inst = main->get_auto_install_updates_supported() &&
                           config_center_->AutoInstallUpdates();
    main->set_auto_download_updates(auto_dl);
    main->set_auto_install_updates(auto_inst);
    main->set_update_mode_index(!auto_dl ? 2 : (auto_inst ? 1 : 0));
  }
#endif
  main->set_update_mirror_index(
      updater::UpdateMirrorToIndex(config_center_->GetUpdateMirror()));
  main->set_desktop_realtime_rate_control(config_center_->IsDesktopRealtimeRateControlEnabled());
  main->set_clipboard_sync_enabled(config_center_->IsClipboardSyncEnabled());
  main->set_use_remote_cursor(config_center_->UseRemoteCursor());
  main->set_pause_video_when_minimized(config_center_->IsPauseVideoWhenMinimized());
  main->set_mute_local_audio_available(SpeakerCapturer::SupportsMutedOutput());
  main->set_mute_local_audio(config_center_->IsMuteLocalAudio());
  const bool privacy_on_connect = config_center_->IsEnablePrivacyScreen();
  main->set_privacy_on_connect_enabled(privacy_on_connect);
  main->set_privacy_local_unlock_allowed(config_center_->IsPrivacyLocalUnlockAllowed());
#ifdef __APPLE__
  main->set_auto_virtual_display_available(true);
  main->set_auto_virtual_display(config_center_->IsAutoVirtualDisplay());
  main->set_immersive_fullscreen_available(true);
  main->set_immersive_fullscreen(config_center_->IsMacosImmersiveFullscreenEnabled());
#endif
  main->set_lock_on_disconnect_enabled(config_center_->IsLockOnDisconnect());
  main->set_port_forward_mode(config_center_->GetPortForwardMode());
  main->set_remote_shell_mode(config_center_->GetRemoteShellMode());
  main->set_trusted_devices_only(config_center_->IsTrustedDevicesOnly());
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  main->set_privacy_setting_available(true);
  main->set_lock_on_disconnect_available(true);
#else
  main->set_privacy_setting_available(false);
  main->set_lock_on_disconnect_available(false);
#endif
#if defined(_WIN32) || defined(__APPLE__)
  const auto mode = config_center_->GetPrivacyScreenMode();
  const auto& modes = kPrivacyScreenModes;
  const auto selected = std::find(std::begin(modes), std::end(modes), mode);
  const int mode_idx = selected == std::end(modes) ? 0 : static_cast<int>(selected - modes);
  main->set_privacy_mode_index(mode_idx);
  main->set_privacy_unified_index(privacy_on_connect ? (mode_idx + 1) : 0);
#else
  main->set_privacy_unified_index(privacy_on_connect ? 1 : 0);
#endif
  {
    KeyboardMappingDraft km_draft;
    km_draft.local_mac = ClientPlatform() == HostPlatform::MacOS;
    km_draft.remote_mac = !km_draft.local_mac;
    km_draft.default_swap = config_center_->IsSwapMacosCtrlCmd();
    const std::string scope = km_draft.local_mac ? "windows" : "macos";
    km_draft.profile.Decode(config_center_->KeyboardMapping(scope).value_or(""));
    int preset_idx = static_cast<int>(km_draft.Layout());
    if (preset_idx < 0 || preset_idx > 2) preset_idx = 0;
    main->set_key_mapping_preset_index(preset_idx);
  }
  SyncFunctionShortcutsUi(gallery_window);
#if defined(__OHOS__)
  // The sandbox default is not the system desktop. Show the actual receive
  // location until a public directory has been selected and authorized.
  main->set_file_save_path(UiText(file_transfer_save_path_buf_[0]
      ? std::string(file_transfer_save_path_buf_)
      : FileReceiver().OutputDir().string()));
#else
  main->set_file_save_path(file_transfer_save_path_buf_);
#endif
  const auto proxy = config_center_->GetProxySettings();
  main->set_proxy_mode_index(static_cast<int>(proxy.mode));
  main->set_system_proxy_display(UiText(proxy.mode == ProxyMode::System ? proxy.url : ""));
  main->set_legacy_proxy_available(proxy.mode == ProxyMode::SignalingOnly);
  main->set_signaling_proxy(UiText(proxy.url));
  main->set_proxy_username(UiText(proxy.username));
  main->set_proxy_password("");
  main->set_proxy_has_password(!proxy.credential.empty());

  main->set_self_host_settings_error("");
  main->set_gallery_resolution_index(ui_->gallery.stream_settings.resolution);
  main->set_gallery_frame_rate_index(ui_->gallery.stream_settings.FrameRateIndex());
  main->set_gallery_resolution_draft(ui_->gallery.stream_settings.resolution);
  main->set_gallery_frame_rate_draft(ui_->gallery.stream_settings.FrameRateIndex());
  main->set_gallery_bandwidth_index(ui_->gallery.stream_settings.BandwidthIndex());
  main->set_gallery_bandwidth_draft(ui_->gallery.stream_settings.BandwidthIndex());
  main->set_gallery_settings_error("");
}

void GuiApplication::BindMainCallbacks(bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return;
  auto* main = ui_->Window(gallery_window).operator->();
  main->on_gallery_pointer([this, main](slint::PointerEventButton button,
                                 slint::PointerEventKind kind, float x,
                                 float y) {
    if (SyncGalleryInputFocus())
      SendPointerInput(static_cast<int>(button), static_cast<int>(kind), x, y,
                       main->get_gallery_pointer_shift());
  });
  main->on_gallery_scroll([this, main](float dx, float dy, float x, float y) {
    if (SyncGalleryInputFocus())
      SendScrollInput(dx, dy, x, y, main->get_gallery_pointer_shift(),
                      IsPreciseScrollEvent(main->window()));
  });
  main->on_gallery_key([this](slint::SharedString text, bool pressed,
                             bool ctrl, bool alt, bool shift, bool meta) {
    if (SyncGalleryInputFocus())
      SendKeyInput(std::string(text), pressed, ctrl, alt, shift, meta);
  });
  main->on_open_gallery([this] { ShowGalleryWindow(); });
  main->on_connection_mode_changed([this, main](bool lan_mode) {
    if (!IdConnectionsAllowed()) return;
    const auto mode = lan_mode ? ConfigCenter::CONNECTION_MODE::DIRECT_IP
                               : ConfigCenter::CONNECTION_MODE::DEVICE_ID;
    if (config_center_->SetConnectionMode(mode) != 0) {
      LOG_WARN("Could not save connection mode preference");
      main->set_offline_warning(UiText(
          localization::Literal("无法保存连接模式，下次启动可能不会恢复当前模式。", localization_language_index_)));
    }
  });
  main->on_toggle_gallery_fullscreen(
      [this] { ToggleGalleryFullscreen(); });
  main->on_gallery_action(
      [this, main](slint::SharedString action, slint::SharedString value) {
        GalleryAction(std::string(action), std::string(value),
                      main->get_gallery_mode());
      });
  main->on_gallery_swap([this, main](slint::SharedString source,
                                     slint::SharedString target) {
    if (!main->get_gallery_mode()) return true;
    auto updated = ui_->gallery;
    if (!updated.SwapPositions(std::string(source), std::string(target),
                               ui_->gallery_ids))
      return true;
    if (!updated.Save(ui_->gallery_path)) return false;
    ui_->gallery = std::move(updated);
    ui_->gallery_synced = {};
    SyncGallery();
    return true;
  });
  main->on_gallery_add_device(
      [this](slint::SharedString id, slint::SharedString password,
             slint::SharedString group, bool remember) {
        return AddGalleryDevice(std::string(id), std::string(password),
                                std::string(group), remember);
      });
  main->on_gallery_add_ip(
      [this](slint::SharedString endpoint, slint::SharedString password,
             slint::SharedString group, bool remember) {
        return AddGalleryDevice(std::string(endpoint), std::string(password),
                                std::string(group), remember, true);
      });
  main->on_gallery_import_recent([this](slint::SharedString group) {
    return ImportGalleryRecent(std::string(group));
  });
  main->on_device_group_action(
      [this, main](slint::SharedString action, slint::SharedString value) {
        DeviceGroupAction(std::string(action), std::string(value),
                          main->get_gallery_mode());
      });
  main->on_device_group_save([this, main](slint::SharedString group) {
    return SaveDeviceGroups(std::string(group), main->get_gallery_mode());
  });
  main->on_recent_group_selected([this](int index) {
    if (index == 1) ui_->recent_group_filter = "";
    else if (index >= 2 && index - 2 < int(ui_->recent_filter_groups.size()))
      ui_->recent_group_filter = ui_->recent_filter_groups[index - 2];
    else ui_->recent_group_filter.reset();
    SyncMainWindow();
  });
  main->on_recent_direction_selected([this] { SyncMainWindow(); });
  main->on_rename_group(
      [this, main](slint::SharedString old_name, slint::SharedString new_name) {
        return RenameGroup(std::string(old_name), std::string(new_name),
                           main->get_gallery_mode());
      });
  main->on_delete_group([this](slint::SharedString name) {
    return DeleteGroup(std::string(name));
  });
  main->on_delete_announcement([this](slint::SharedString id,
                                          slint::SharedString revision) {
    const auto parse = [](const slint::SharedString& value)
        -> std::optional<int64_t> {
      const std::string_view text(value.data());
      int64_t number = 0;
      const auto result =
          std::from_chars(text.data(), text.data() + text.size(), number);
      if (result.ec != std::errc{} ||
          result.ptr != text.data() + text.size() || number <= 0)
        return std::nullopt;
      return number;
    };
    const auto announcement_id = parse(id);
    const auto announcement_revision = parse(revision);
    if (!announcement_id || !announcement_revision) return;
    announcements_.Dismiss(*announcement_id, *announcement_revision);
    SyncAnnouncements();
  });
  main->on_refresh_announcements([this] { announcements_.Refresh(); });
  main->on_read_all_announcements([this] {
    announcements_.ReadAll();
    SyncAnnouncements();
  });
  main->on_open_announcement_link([this](slint::SharedString link) {
    const std::string url(link);
    if (announcement_text::IsWebUrl(url)) OpenUrl(url);
  });
  main->on_load_more_announcements([this] {
    announcements_.LoadMore();
    SyncAnnouncements();
  });
  main->on_open_announcement([this](slint::SharedString id,
                                         slint::SharedString revision) {
    const auto snapshot = announcements_.Get();
    for (const auto& item : snapshot.items) {
      if (std::to_string(item["id"].get<int64_t>()) != id.data() ||
          std::to_string(item["revision"].get<int64_t>()) != revision.data())
        continue;
      ui_->announcement_selected_id = id.data();
      ui_->announcement_selected_revision = revision.data();
      ui_->announcement_version = UINT64_MAX;
      announcements_.Read(item["id"], item["revision"]);
      SyncAnnouncements();
      break;
    }
  });
  main->window().on_close_requested([this, main] {
    // Closing DeskHub disconnects its remote sessions. The connection window
    // still minimizes to the tray without terminating the application.
    if (main->get_gallery_mode()) CloseGalleryWindow();
    else MinimizeMainWindowToTray();
    return slint::CloseRequestResponse::HideWindow;
  });
  main->on_main_title_drag([this, main](int phase, float x, float y) {
    if (ui_) {
      DragWindow(ui_->Window(main->get_gallery_mode()), phase, x, y,
                 main->get_gallery_mode() ? ui_->gallery_drag : ui_->main_drag);
    }
  });
  main->on_minimize_main_window([this, main] {
    if (ui_) {
      main->window().set_minimized(true);
    }
  });
  main->on_toggle_maximize_main_window([this, main] {
    if (!ui_) return;
    const bool gallery = main->get_gallery_mode();
    auto& placement = gallery ? ui_->gallery_window : ui_->connection_window;
    auto& window = main->window();
#if defined(__APPLE__)
    const bool was_maximized = IsWindowMaximized(window.appkit_view());
    if (was_maximized) {
      window.set_maximized(false);
      if (IsWindowMaximized(window.appkit_view())) {
        if (gallery) placement.wall_maximized = false;
        else placement.connection_maximized = false;
        placement.BeginRestore();
        ui_->restore_ticks[gallery] = 0;
        RestoreWindowGeometry(false, gallery);
      }
    } else if (!MaximizeWindowWithoutAnimation(window.appkit_view())) {
      window.set_maximized(true);
    }
    const bool next_maximized = !was_maximized;
#else
    const bool next_maximized = !window.is_maximized();
    window.set_maximized(next_maximized);
#endif
    main->set_window_maximized(next_maximized);
    if (gallery) placement.wall_maximized = next_maximized;
    else placement.connection_maximized = next_maximized;
  });
  main->on_request_window_resize([this, main](int direction) {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    (void)main;
    if (!ui_ || !use_x11_custom_titlebar_ || !ui_->x11_window_resize) return;
    if (!IsValidX11ResizeDirection(direction)) return;
    if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
    StartX11WindowResize(direction, ui_->x11_focus_display, 0);
#else
    (void)this;
    (void)main;
    (void)direction;
#endif
  });
  main->on_close_main_window([this, main] {
    if (!ui_) {
      return;
    }
    if (main->get_gallery_mode()) CloseGalleryWindow();
    else MinimizeMainWindowToTray();
    main->hide();
  });
  main->on_copy_local_id([this] {
    if (server_switching_ || !client_id_[0]) return false;
    if (!SDL_SetClipboardText(client_id_)) {
      LOG_WARN("Copy local id failed: {}", SDL_GetError());
      return false;
    }
    return true;
  });
  main->on_is_invite([](slint::SharedString input) {
    return !TemporaryPassword::Normalize(std::string_view(input)).empty();
  });
  main->on_parse_invite_uses([](slint::SharedString value) {
    const std::string_view text(value);
    int uses = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, uses);
    return result.ec == std::errc{} && result.ptr == end && uses > 0 &&
           uses <= TemporaryPassword::max_uses ? uses : 0;
  });
  main->on_manage_invite([this, main](slint::SharedString action, int minutes, int uses) {
    ManageInvite(main->get_lan_mode(), std::string(action), minutes, uses);
    SyncTemporaryPassword();
  });
  main->on_copy_password([this](slint::SharedString password) {
    return !server_switching_ && !password.empty() && clipboard_.SetLocalTextWithoutSync(std::string(password));
  });
  main->on_signal_reconnect_requested([this](bool register_device) {
    if (!server_switching_ && (!HasRegistration() ||
        (managed_host_frontend_ && config_center_->IsSelfHosted() && !client_id_[0]))) {
      SwitchServer(config_center_->ActiveServer());
      return;
    }
#ifdef _WIN32
    if (DetachedHostFrontend() && service_host_in_other_session_) {
      offline_warning_text_ = localization::host_other_session[localization_language_index_];
      show_offline_warning_window_ = true;
      return;
    }
#endif
    LOG_INFO("Signal reconnect requested from the status bar");
    if (ForceSignalReconnect(register_device) != 0) {
      LOG_WARN("Signal reconnect could not be started");
      offline_warning_text_ = localization::host_reconnect_failed[localization_language_index_];
      show_offline_warning_window_ = true;
    }
  });
  main->on_toggle_password_visibility([this, main] {
    show_password_ = !show_password_;
    main->set_password_visible(show_password_);
  });
  main->on_reset_password([this, main](slint::SharedString value) {
    const std::string password(value);
    if (!main->get_lan_mode()) return RequestPasswordChange(password);
    if (!lan::ValidPassword(password)) return false;
    if (!LanAvailable()) return true;  // The initialization error is shown on the main view.
    try {
      lan_error_.clear();
      lan_->SetPassword(password);
      main->set_lan_password_pending(lan_->password_pending());
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    return true;
  });
  main->on_refresh_password([this] {
    const auto password = GenerateRandomPassword(password_saved_);
    if (!password) {
      LOG_ERROR("Could not generate a random password");
      offline_warning_text_ = localization::failed[localization_language_index_];
      show_offline_warning_window_ = true;
      return;
    }
    RequestPasswordChange(*password);
  });
  main->on_lan_select_address([this, main](slint::SharedString address) {
    if (!LanAvailable()) {
      main->set_lan_endpoint_error(UiText(lan_error_.empty() ? "Busy" : lan_error_));
      return false;
    }
    try {
      lan_->identity().SelectAddress(std::string(address));
      const auto port =
          UiText(std::to_string(lan_->PortFor(std::string(address))));
      main->set_lan_listener_ip(address);
      main->set_lan_listener_ipv6(std::string(address).find(':') !=
                                  std::string::npos);
      main->set_lan_listener_port(port);
      main->set_lan_local_port(port);
      main->set_lan_port_dirty(false);
      main->set_lan_endpoint_error("");
      return true;
    } catch (const std::exception& error) {
      main->set_lan_endpoint_error(UiText(error.what()));
      return false;
    }
  });
  main->on_lan_configure([this, main](slint::SharedString address,
                                      slint::SharedString port) {
    if (!LanAvailable()) {
      main->set_lan_endpoint_error(UiText(lan_error_.empty() ? "Busy" : lan_error_));
      return false;
    }
    try {
      const auto port_number = lan::ParsePort(std::string(port));
      lan_->Configure(std::string(address), port_number);
      SyncHostPortForwardPolicy(/*announce_capabilities=*/false);
      SyncHostRemoteShellPolicy(/*announce_capabilities=*/false);
      const auto normalized_port = UiText(std::to_string(port_number));
      main->set_lan_listener_ip(address);
      main->set_lan_listener_ipv6(std::string(address).find(':') !=
                                  std::string::npos);
      main->set_lan_listener_port(normalized_port);
      main->set_lan_local_port(normalized_port);
      main->set_lan_port_dirty(false);
      lan_error_.clear();
      main->set_lan_endpoint_error("");
      return true;
    } catch (const std::exception& error) {
      main->set_lan_endpoint_error(UiText(error.what()));
      return false;
    }
  });
  main->on_lan_reset_password([this] {
    if (LanAvailable()) {
      lan_error_.clear();
      lan_->ResetPassword();
    }
  });
  main->on_lan_copy_text([this](slint::SharedString value) {
    if (!SDL_SetClipboardText(std::string(value).c_str())) {
      lan_error_ = "Cannot copy text";
      return false;
    }
    return true;
  });
  main->on_lan_prepare_connect([this, main, gallery_window](slint::SharedString endpoint, bool use_saved_password) {
    auto* other_window = ui_->FindWindow(!gallery_window);
    if ((other_window && (*other_window)->get_lan_open()) || lan_connecting_)
      return UiText("Busy");
    try {
      const auto [address, port] = lan::ParseEndpoint(Trim(std::string(endpoint)), 52888);
      if (!LanAvailable()) return UiText(lan_error_.empty() ? "Busy" : lan_error_);
      lan_expected_key_.clear();
      lan_saved_password_ = false;
      main->set_lan_key_change("");
      main->set_lan_prompt_endpoint(UiText(lan::FormatEndpoint(address, port)));
      main->set_lan_remote_address(UiText(address));
      main->set_lan_remote_port(UiText(std::to_string(port)));
      main->set_lan_retry_after(lan_->RetryAfter(address, port));
      // History is newest first. Match both address and port, and only use
      // the latest matching record when an endpoint has been reused.
      for (const auto& [_, recent] : recent_connections_) {
        if (recent.lan.address != address ||
            recent.lan.port != port)
          continue;
        lan_expected_key_ = recent.lan.fingerprint;
        const auto origin = gallery_window ? Thumbnail::ConnectionOrigin::Background
                                           : Thumbnail::ConnectionOrigin::Foreground;
        const auto password = use_saved_password && recent.remember_password
            ? thumbnail_->LoadConnectionPassword(recent.remote_id, origin, lan_expected_key_) : "";
        if (!password.empty()) {
          lan_saved_password_ = true;
          main->set_lan_access_password(UiText(password));
          main->set_lan_remember_password(true);
        }
        break;
      }
      lan_error_.clear();
      main->set_lan_message("");
      return slint::SharedString{};
    } catch (const std::exception& error) {
      return UiText(error.what());
    }
  });
  main->on_lan_cancel_connect([this, main] {
    if (lan_ && lan_connecting_) lan_->Close(lan_connecting_);
    lan_connecting_.reset();
    main->set_lan_connecting(false);
    lan_error_.clear();
    main->set_lan_message("");
    if (ui_ && ui_->home_remote_update.open &&
        ui_->home_remote_update.awaiting_lan_password) {
      DismissHomeRemoteUpdate(false);
    }
  });
  main->on_lan_connect([this, main](slint::SharedString address,
                              slint::SharedString port,
                              slint::SharedString password, bool remember,
                              bool view_only, bool file_transfer) {
    const bool gallery = main->get_gallery_mode();
    try {
      ConnectLan(std::string(address), lan::ParsePort(std::string(port)),
                 std::string(password), remember,
                 {.background = gallery,
                  .view_only = view_only && !file_transfer,
                  .file_transfer = file_transfer && !gallery});
      if (lan_connecting_) main->set_lan_key_change("");
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    main->set_lan_connecting(lan_connecting_ != nullptr);
    main->set_lan_message(UiText(lan_error_));
  });
  main->on_lan_connect_port_forward([this, main](slint::SharedString address,
                                                 slint::SharedString port,
                                                 slint::SharedString password,
                                                 bool remember) {
    const bool gallery = main->get_gallery_mode();
    try {
      ConnectLan(std::string(address), lan::ParsePort(std::string(port)),
                 std::string(password), remember,
                 {.background = gallery,
                  .view_only = false,
                  .file_transfer = false,
                  .port_forward = !gallery});
      if (lan_connecting_) main->set_lan_key_change("");
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    main->set_lan_connecting(lan_connecting_ != nullptr);
    main->set_lan_message(UiText(lan_error_));
  });
  main->on_lan_connect_remote_app([this, main](slint::SharedString address,
                                               slint::SharedString port,
                                               slint::SharedString password,
                                               bool remember) {
    const bool gallery = main->get_gallery_mode();
    try {
      ConnectLan(std::string(address), lan::ParsePort(std::string(port)),
                 std::string(password), remember,
                 {.background = gallery,
                  .view_only = false,
                  .file_transfer = false,
                  .port_forward = false,
                  .remote_app = !gallery});
      if (lan_connecting_) main->set_lan_key_change("");
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    main->set_lan_connecting(lan_connecting_ != nullptr);
    main->set_lan_message(UiText(lan_error_));
  });
  main->on_lan_connect_remote_update([this, main](slint::SharedString address,
                                                  slint::SharedString port,
                                                  slint::SharedString password,
                                                  bool remember) {
    try {
      const unsigned port_num = lan::ParsePort(std::string(port));
      const auto res = OpenHeadlessRemoteUpdateSession(
          ui_->home_remote_update.target_id, std::string(password), remember,
          /*is_lan=*/true, std::string(address), port_num);
      if (res.ok) {
        ui_->home_remote_update.session_id = res.session_id;
        ui_->home_remote_update.reused_existing_session =
            res.reused_existing_session;
        ui_->home_remote_update.awaiting_lan_password = false;
        ui_->home_remote_update.started_at = std::chrono::steady_clock::now();
        ui_->home_remote_update.handshake_started_at = {};
        ui_->home_remote_update.phase =
            SlintUi::HomeRemoteUpdateState::Phase::Connecting;
        ui_->home_remote_update.error_message.clear();
        if (lan_connecting_) main->set_lan_key_change("");
        lan_error_.clear();
      } else {
        lan_error_ = res.error;
      }
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    main->set_lan_connecting(lan_connecting_ != nullptr);
    main->set_lan_message(UiText(lan_error_));
  });
  main->on_lan_connect_extended_display([this, main](slint::SharedString address,
                                                     slint::SharedString port,
                                                     slint::SharedString password,
                                                     bool remember) {
    const bool gallery = main->get_gallery_mode();
    try {
      RemoteSession::StartMode mode{};
      mode.background = gallery;
      mode.view_only = false;
      mode.extended_display = !gallery;
      mode.extended_display_initial_cmd = ui_->pending_lan_extended_display_cmd;
      ConnectLan(std::string(address), lan::ParsePort(std::string(port)),
                 std::string(password), remember, mode);
      if (lan_connecting_) main->set_lan_key_change("");
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    main->set_lan_connecting(lan_connecting_ != nullptr);
    main->set_lan_message(UiText(lan_error_));
  });
  main->on_update_mirror_changed([this, main](int index) {
    const auto previous = config_center_->GetUpdateMirror();
    const auto selected = updater::UpdateMirrorFromIndex(index);
    const int normalized_index = updater::UpdateMirrorToIndex(selected);
    if (selected == previous) {
      ui_->ForEachMainWindow([&](auto& window) {
        window->set_update_mirror_index(normalized_index);
      });
      return;
    }
    if (config_center_->SetUpdateMirror(selected) != 0) {
      const int prev_index = updater::UpdateMirrorToIndex(previous);
      ui_->ForEachMainWindow([&](auto& window) {
        window->set_update_mirror_index(prev_index);
      });
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return;
    }
    ui_->ForEachMainWindow([&](auto& window) {
      window->set_update_mirror_index(normalized_index);
    });
    main->set_settings_save_error("");
    if (update_checker_) {
      update_checker_->NotifyMirrorChanged();
      update_checker_->Poll();
    }
    SyncMainWindow();
  });
  main->on_port_forward_mode_changed([this, main](int mode) {
    const int previous = config_center_->GetPortForwardMode();
    const int clamped = std::clamp(mode, ConfigCenter::kPortForwardModeDisabled,
                                   ConfigCenter::kPortForwardModeLan);
    if (config_center_->SetPortForwardMode(clamped) != 0) {
      main->set_port_forward_mode(previous);
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return;
    }
    if (!PublishSharedIdentity(true)) {
      config_center_->SetPortForwardMode(previous);
      ui_->ForEachMainWindow([&](auto& window) {
        window->set_port_forward_mode(previous);
      });
      SyncHostPortForwardPolicy(/*announce_capabilities=*/true);
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return;
    }
    ui_->ForEachMainWindow([&](auto& window) {
      window->set_port_forward_mode(clamped);
    });
    main->set_settings_save_error("");
    SyncHostPortForwardPolicy(/*announce_capabilities=*/true);
  });
  main->on_remote_shell_mode_changed([this, main](int mode) {
    const int previous = config_center_->GetRemoteShellMode();
    const int clamped = ConfigCenter::NormalizeRemoteShellMode(mode);
    if (config_center_->SetRemoteShellMode(clamped) != 0) {
      main->set_remote_shell_mode(previous);
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return;
    }
    if (!PublishSharedIdentity(true)) {
      config_center_->SetRemoteShellMode(previous);
      ui_->ForEachMainWindow([&](auto& window) {
        window->set_remote_shell_mode(previous);
      });
      SyncHostRemoteShellPolicy(/*announce_capabilities=*/true);
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return;
    }
    ui_->ForEachMainWindow([&](auto& window) {
      window->set_remote_shell_mode(clamped);
    });
    main->set_settings_save_error("");
    if (clamped == ConfigCenter::kRemoteShellModeDisabled) {
      DisconnectAllRemoteShellSessions("policy_disabled");
    }
    SyncHostRemoteShellPolicy(/*announce_capabilities=*/true);
  });
  const auto connect = [this, main](slint::SharedString id) {
    ConnectFromUi(std::string(id), main->get_connect_view_only(), false, false, false);
  };
  const auto connect_file_transfer = [this](slint::SharedString id) {
    ConnectFromUi(std::string(id), false, true, false, false);
  };
  const auto connect_port_forward = [this](slint::SharedString id) {
    ConnectFromUi(std::string(id), false, false, true, false);
  };
  const auto connect_remote_app = [this](slint::SharedString id) {
    ConnectFromUi(std::string(id), false, false, false, true);
  };
  main->on_connect_requested(connect);
  main->on_file_transfer_requested(connect_file_transfer);
  main->on_port_forward_requested(connect_port_forward);
  main->on_remote_app_requested(connect_remote_app);
  main->on_format_remote_id([](slint::SharedString value) {
    return UiText(FormatRemotePeerIdInput(std::string_view(value)));
  });
  main->on_recent_connect(connect);
  main->on_recent_file_transfer(connect_file_transfer);
  main->on_recent_port_forward(connect_port_forward);
  main->on_recent_remote_app(connect_remote_app);
  main->on_recent_remote_update([this](slint::SharedString id) {
    StartHomeRemoteUpdate(std::string(id));
  });
  main->on_home_remote_update_start_upgrade([this] {
    TriggerHomeRemoteUpdateUpgrade();
  });
  main->on_home_remote_update_open_desktop([this] {
    PromoteHomeRemoteUpdateToDesktop();
  });
  main->on_home_remote_update_retry([this] {
    RetryHomeRemoteUpdate();
  });
  main->on_home_remote_update_dismiss([this] {
    DismissHomeRemoteUpdate(false);
  });
  main->on_recent_extended_display([this](slint::SharedString id) {
    OpenExtendedDisplayConnectDialog(std::string(id));
  });
  main->on_confirm_extended_display_connect(
      [this](int placement, int resolution_index,
             slint::SharedString custom_width,
             slint::SharedString custom_height, int refresh_index,
             int dpi_index, bool allow_input, bool keep_custom_position) {
        ConfirmExtendedDisplayConnect(
            placement, resolution_index, std::string(custom_width),
            std::string(custom_height), refresh_index, dpi_index, allow_input,
            keep_custom_position);
      });
  main->on_cancel_extended_display_connect([this] {
    CancelExtendedDisplayConnect();
  });
  main->on_extended_display_connect_resolution_changed([this](int index) {
    if (!ui_ || !ui_->extended_display_connect.open) return;
    auto& dlg = ui_->extended_display_connect;
    if (index < 0 ||
        static_cast<std::size_t>(index) >= dlg.resolution_options.size()) {
      return;
    }
    const auto& opt = dlg.resolution_options[static_cast<std::size_t>(index)];
    if (opt.kind != ExtendedDisplayResolutionOption::Kind::Custom &&
        opt.width > 0 && opt.height > 0) {
      ui_->main->set_extended_display_connect_custom_width(
          UiText(std::to_string(opt.width)));
      ui_->main->set_extended_display_connect_custom_height(
          UiText(std::to_string(opt.height)));
    }
    if (!dlg.user_touched_dpi &&
        opt.kind != ExtendedDisplayResolutionOption::Kind::Custom) {
      ui_->main->set_extended_display_connect_dpi_index(
          ExtendedDisplayDpiScaleIndex(opt.suggested_dpi_percent));
    }
  });
  main->on_extended_display_connect_dpi_changed([this](int) {
    if (!ui_ || !ui_->extended_display_connect.open) return;
    ui_->extended_display_connect.user_touched_dpi = true;
  });
  main->on_open_extended_display_share([this] {
    OpenExtendedDisplayShareDialog();
  });
  main->on_refresh_extended_display_share([this] {
    RefreshExtendedDisplayShareStatus();
  });
  main->on_recent_view_only(
      [this](slint::SharedString id) { ConnectFromUi(std::string(id), true, false); });
  main->on_recent_disconnect([this](slint::SharedString id) {
    const std::string remote_id(id);
    if (auto props = FindRemoteSession(remote_id);
        props && props->connection_status_ == MiniRtcConnectionConnected &&
        !props->closing_) {
      DisconnectSession(props->remote_id_);
      SyncMainWindow();
    }
  });
  main->on_recent_edit_alias(
      [this](slint::SharedString id, slint::SharedString alias) {
        const std::string remote_id(id);
        const std::string trimmed = Trim(std::string(alias));
        if (trimmed.empty()) {
          settings_.EraseRecentConnectionAlias(remote_id);
        } else {
          settings_.SetRecentConnectionAlias(remote_id, trimmed);
        }
        settings_.SaveRecentConnectionAliases();
        reload_recent_connections_ = true;
        ui_->gallery_synced = {};
      });
  main->on_save_recent_password([this](slint::SharedString id, bool lock_screen,
                                       slint::SharedString input, bool blank) -> slint::SharedString {
    const auto error = [this](const char* message) {
      return UiText(localization::Literal(message, localization_language_index_));
    };
    const std::string remote_id(id);
    const auto row = std::find_if(recent_connections_.begin(), recent_connections_.end(),
        [&](const auto& entry) {
          return entry.second.remote_id == remote_id && entry.second.controller_id.empty();
        });
    if (!thumbnail_ || row == recent_connections_.end())
      return error("无法保存密码，请检查系统凭据库后重试。");
    if (blank && (!lock_screen || row->second.platform != HostPlatform::Windows))
      return error("此设备暂不支持自动解锁。");
    unlock::Password password;
    password.blank = blank;
    password.text.assign(input.data(), input.size());
    if (lock_screen) {
      if ((row->second.platform != HostPlatform::Windows &&
           row->second.platform != HostPlatform::Linux &&
           row->second.platform != HostPlatform::MacOS &&
           row->second.platform != HostPlatform::Unknown) ||
          (row->second.platform == HostPlatform::MacOS && password.text.empty()) ||
          !unlock::EditPassword(thumbnail_->UnlockHistoryKey(remote_id), password))
        return error("无法保存密码，请检查系统凭据库后重试。");
    } else {
      if (!row->second.lan.address.empty() && !lan::ValidPassword(password.text))
        return error("访问密码必须为 6 位英文字母或数字，区分大小写。");
      if (password.text.empty() || password.text.size() > 6 ||
          password.text.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") != std::string::npos)
        return error("请输入 1–6 位英文字母或数字密码");
      const auto result = thumbnail_->EditConnectionPassword(remote_id, password.text);
      if (result == Thumbnail::PasswordEditResult::MissingFingerprint)
        return error("请先通过此域名连接并勾选「保存密码」，以确认设备身份。");
      if (result != Thumbnail::PasswordEditResult::Saved)
        return error("无法保存密码，请检查系统凭据库后重试。");
      ReloadRecentConnections();
    }
    return {};
  });
  main->on_recent_delete([this](slint::SharedString id) {
    const std::string remote_id(id);
    const auto connection = std::find_if(
        recent_connections_.begin(), recent_connections_.end(),
        [&](const auto& entry) { return entry.second.remote_id == remote_id; });
    if (connection != recent_connections_.end()) {
      if (thumbnail_->DeleteThumbnail(connection->first) != 0) return;
      if (auto session = FindRemoteSession(remote_id);
          session && !session->lan_session_ && !session->was_connected_) {
        if (session->rejoin_ || pending_reconnects_.count(remote_id))
          DisconnectSession(remote_id);
        std::memset(session->remote_password_, 0, sizeof(session->remote_password_));
        session->remember_password_ = false;
      }
      if (ui_->gallery.HasAssignments(remote_id) && !ui_->gallery.Contains(remote_id)) {
        auto updated = ui_->gallery;
        updated.Forget(remote_id);
        if (updated.Save(ui_->gallery_path)) ui_->gallery = std::move(updated);
      }
      settings_.EraseRecentConnectionAlias(remote_id);
      settings_.SaveRecentConnectionAliases();
      reload_recent_connections_ = true;
    }
  });
  main->on_browse_save_path([this, main, gallery_window] {
    const auto& title =
        localization::file_transfer_save_path[localization_language_index_];
    const std::string configured(main->get_file_save_path());
    const std::string initial_dir =
        FileBrowserDirectoryStore::ResolveExistingLocalDirectory(
            configured, transfers_.ResolveLastLocalDirectory());
#if _WIN32
    if (exit_ || ui_->file_dialog_open) return;
    if (ui_->StartPathDialog(gallery_window, WindowsPathKind::receive_folder,
                             title, initial_dir))
      main->set_receive_folder_pending(true);
#else
    (void)gallery_window;
    const char* folder = tinyfd_selectFolderDialog(
        title.c_str(),
        initial_dir.empty() ? nullptr : initial_dir.c_str());
    if (folder) {
      main->set_file_save_path(folder);
      transfers_.RememberBrowserDirectory("", false, folder);
    }
#endif
  });
  BindTrustedDeviceCallbacks(gallery_window);
  main->on_check_proxy([this, main] {
    if (ui_->proxy_check.valid()) return;
    const auto mode = static_cast<ProxyMode>(main->get_proxy_mode_index());
    auto endpoint = mode == ProxyMode::System ? FixedSystemProxy() :
        ConfigCenter::NormalizeNetworkProxy(std::string(main->get_signaling_proxy()));
    if (!endpoint || endpoint->empty()) {
      main->set_proxy_check_result(UiText((mode == ProxyMode::System ? localization::proxy_system_missing :
          localization::network_proxy_invalid)[localization_language_index_]));
      return;
    }
    const auto current = config_center_->GetProxySettings();
    const std::string user = mode == ProxyMode::Manual ? std::string(main->get_proxy_username()) : "";
    std::string password = mode == ProxyMode::Manual ? std::string(main->get_proxy_password()) : "";
    if (!user.empty() && password.empty() && current.username == user && current.url == *endpoint &&
        !config_center_->GetProxyPassword(current, password)) {
      main->set_proxy_check_result(UiText(localization::network_proxy_invalid[localization_language_index_]));
      return;
    }
    const bool self_hosted = main->get_self_hosted_enabled();
    const auto host = self_hosted ? std::string(main->get_server_host()) : config_center_->GetDefaultServerHost();
    const int port = self_hosted ? ParsePort(main->get_server_port()).value_or(0) :
        mode == ProxyMode::SignalingOnly ? config_center_->GetDefaultSignalServerPort() : ConfigCenter::PublicProxySignalPort();
    if (mode == ProxyMode::System) main->set_system_proxy_display(UiText(*endpoint));
    MiniRtcSignalServerAddress parsed{};
    if (MiniRtcParseSignalServerAddress(host.data(), host.size(), &parsed) != 0 || port < 1 || port > 65535) {
      main->set_proxy_check_result(UiText(localization::proxy_unreachable[localization_language_index_]));
      return;
    }
    ui_->proxy_check_target = std::string(parsed.host) + ":" + std::to_string(parsed.port ? parsed.port : port);
    ui_->proxy_check_gallery = main->get_gallery_mode();
    ui_->proxy_check_revision = main->get_proxy_draft_version();
    ui_->ForEachMainWindow([](auto& window) {
      window->set_proxy_check_pending(true);
    });
    main->set_proxy_check_result("");
    ui_->proxy_check = std::async(std::launch::async, [url = *endpoint, user, password = std::move(password), host, port] {
      const MiniRtcNetworkProxy proxy{sizeof(proxy), MiniRtcNetworkProxyVersion, url.c_str(), user.c_str(), password.c_str()};
      return MiniRtcCheckNetworkProxy(&proxy, host.c_str(), port);
    });
  });
  main->on_save_settings([this, main] {
    return SaveSettingsFromUi(main->get_gallery_mode());
  });
  main->on_cancel_settings([this, main] {
    ResetSettingsUi(main->get_gallery_mode());
  });
  main->on_save_gallery_settings([this, main] {
    return SaveGallerySettingsFromUi(main->get_gallery_mode());
  });
  main->on_clear_remote_previews([this, main] {
    settings_.ClearSavedPreviews();
    if (ui_) {
      ui_->recent_preview_images.clear();
      ui_->recent_model_signature.clear();
    }
    reload_recent_connections_ = true;
    main->set_settings_action_notice(UiText(localization::Literal(
        "已清除全部连接预览图", localization_language_index_)));
  });
  main->on_reset_device_memories([this, main] {
    config_center_->ResetAllDeviceMemories();
    remote_display_settings_.ClearAll();
    if (ui_) {
      for (auto& [_, view] : ui_->streams) {
        view.quality_preset_initialized = false;
        view.applied_quality_preset =
            static_cast<int>(VideoQualityPreset::SmartBalanced);
        view.window->set_quality_preset_index(view.applied_quality_preset);
      }
    }
    main->set_settings_action_notice(UiText(localization::Literal(
        "已重置所有设备的画质、分辨率、窗口与操控记忆",
        localization_language_index_)));
  });
  main->on_record_function_shortcut(
      [this, main](slint::SharedString action_id, slint::SharedString key_text,
                   bool ctrl, bool alt, bool shift, bool meta) -> bool {
        const std::string id(action_id);
        const auto chord = SlintKeyEventToShortcutChord(
            std::string_view(key_text.data(), key_text.size()), ctrl, alt, shift, meta);
        if (!chord) return false;
        const auto current = config_center_->GetFunctionShortcuts();
        if (const auto conflict_id = FindFunctionShortcutConflict(current, id, *chord)) {
          std::string conflict_label = *conflict_id;
          for (const auto& spec : kFunctionShortcutSpecs) {
            if (*conflict_id == spec.id) {
              conflict_label =
                  localization::Literal(spec.label_key, localization_language_index_);
              break;
            }
          }
          std::string msg = localization::Literal(
              "该快捷键与「{0}」冲突", localization_language_index_);
          if (const auto pos = msg.find("{0}"); pos != std::string::npos) {
            msg.replace(pos, 3, conflict_label);
          }
          main->set_shortcut_feedback_error(UiText(msg));
          return false;
        }
        if (config_center_->SetFunctionShortcut(id, *chord) != 0) {
          main->set_shortcut_feedback_error(UiText(localization::Literal(
              "保存失败，请重试", localization_language_index_)));
          return false;
        }
        main->set_shortcut_feedback_error("");
        SyncFunctionShortcutsUi(false);
        if (ui_ && ui_->HasWallWindow()) SyncFunctionShortcutsUi(true);
        return true;
      });
  main->on_clear_function_shortcut([this, main](slint::SharedString action_id) {
    config_center_->SetFunctionShortcut(std::string(action_id), "");
    main->set_shortcut_feedback_error("");
    SyncFunctionShortcutsUi(false);
    if (ui_ && ui_->HasWallWindow()) SyncFunctionShortcutsUi(true);
  });
  main->on_reset_function_shortcuts([this, main] {
    config_center_->ResetFunctionShortcuts();
    main->set_shortcut_feedback_error("");
    SyncFunctionShortcutsUi(false);
    if (ui_ && ui_->HasWallWindow()) SyncFunctionShortcutsUi(true);
  });
  main->on_trigger_main_shortcut(
      [this](slint::SharedString key_text, bool ctrl, bool alt, bool shift,
             bool meta) -> bool {
        if (!config_center_) return false;
        const auto chord = SlintKeyEventToShortcutChord(
            std::string_view(key_text.data(), key_text.size()), ctrl, alt, shift, meta);
        if (!chord) return false;
        const std::string boss = config_center_->GetFunctionShortcut("boss_key");
        const auto norm_boss = NormalizeFunctionShortcutChord(boss);
        if (norm_boss && !norm_boss->empty() && *norm_boss == *chord) {
          ToggleBossKeyHideAllWindows();
          return true;
        }
        return false;
      });
#if defined(__OHOS__)
  main->on_refresh_autostart_status([] { RefreshHarmonyAutostartStatus(); });
#endif
  main->on_select_server([this, gallery_window](int index) {
    SelectDraftServer(gallery_window, index);
  });
  main->on_edit_server([this, gallery_window](int index) {
    EditDraftServer(gallery_window, index);
  });
  main->on_save_self_hosted_settings([this, gallery_window] {
    return ValidateSelfHostedSettingsFromUi(gallery_window);
  });
  main->on_remove_server([this, main, gallery_window] {
    auto& draft = server_drafts_[gallery_window];
    const int index = main->get_server_edit_index();
    if (index <= 0 || index >= static_cast<int>(draft.size()) ||
        draft[index].Key() == config_center_->ActiveServer().Key()) return;
    const int selected = main->get_server_index();
    draft.erase(draft.begin() + index);
    server_draft_dirty_[gallery_window] = true;
    RefreshServerDraft(gallery_window, selected == index ? -1 : selected - (selected > index));
  });
  main->on_cancel_self_hosted_settings([this, main, gallery_window] {
    SelectDraftServer(gallery_window, main->get_server_index());
  });
  main->on_server_action([this](int action) {
    const auto& change = server_switch_;
    if (!action) return CancelServerSwitch();
    if (change.state != SwitchState::Confirm && change.state != SwitchState::Rejected) return;
    const auto choice = action == 2 ? SwitchAction::Register :
        change.state == SwitchState::Confirm || change.action == SwitchAction::Reuse
            ? SwitchAction::Reuse : SwitchAction::Select;
    SwitchServer(change.target, choice, change.expected_id);
  });
  main->on_cancel_update([this] {
#if CROSSDESK_HAS_UPDATER
    const auto& latest = update_checker_->latest();
    if (updater_ && latest) updater_->Defer(latest->update_envelope);
    if (updater_ && updater_->busy() && !updater_->downloading_in_background()) updater_->Cancel();
#endif
  });
  main->on_open_manual_download([this] {
    const auto& latest = update_checker_->latest();
    const std::string raw_url =
        (latest && !latest->download_url.empty() &&
         updater::IsCanonicalGitHubDownloadUrl(latest->download_url))
            ? latest->download_url
            : std::string(kUpdateReleasesPageUrl);
    OpenUrl(updater::RewriteManualDownloadUrl(
        raw_url, updater::UpdateMirror::Direct, std::nullopt));
  });
  main->on_open_download([this, main] {
#if CROSSDESK_HAS_UPDATER
    const auto& latest = update_checker_->latest();
    if (updater_ && updater_->busy()) return;
    if (updater_ && latest && updater_->Available(latest->update_envelope, latest->version)) {
      // A manual choice, including dismissing the confirmation, takes
      // precedence over this launch's idle timer.
      updater_->Defer(latest->update_envelope);
      ui_->confirming_update = latest->update_envelope;
      main->set_about_open(false);
      main->set_update_open(true);
      main->set_update_confirm_open(true);
      return;
    }
#endif
    main->invoke_open_manual_download();
  });
  main->on_confirm_update([this, main] {
    if (!main->get_update_confirm_open()) return;
    ui_->ForEachMainWindow([](auto& window) {
      window->set_update_confirm_open(false);
    });
#if CROSSDESK_HAS_UPDATER
    const auto& latest = update_checker_->latest();
    if (!updater_ || updater_->busy() || !latest || !update_checker_->update_available() ||
        ui_->confirming_update != latest->update_envelope ||
        !updater_->Available(latest->update_envelope, latest->version)) return;
    updater_->Start(latest->update_envelope, config_center_->GetUpdateProxy(),
                    config_center_->GetUpdateMirror(),
                    update_checker_->last_effective_mirror());
    // Disable both windows immediately, before the next polling tick.
    ui_->ForEachMainWindow([this](auto& window) {
      window->set_update_download_state(ui::UpdateDownloadState::Idle);
      window->set_update_install_busy(updater_->busy());
      window->set_update_install_failed(
          updater_->state() == updater::Controller::State::Failed);
      window->set_update_install_status("");
    });
#endif
  });
  about::Populate(ui_->Window(gallery_window));
  main->on_open_about_link([this](slint::SharedString url) {
    const std::string link(url);
    if (link.starts_with("https://")) OpenUrl(link);
  });
  main->on_open_website([this] { OpenUrl("https://github.com/Dawnnnnnn/crossdeck"); });
  main->on_prepare_vb_cable([this] {
#ifdef _WIN32
    EnsureHostMicrophoneAudioSubsystem();
    std::lock_guard lock(incoming_microphone_mutex_);
    StartVbCableSetupLocked();
#endif
  });
  main->on_open_feedback_github([this, main] {
    if (!OpenUrl("https://github.com/Dawnnnnnn/crossdeck/issues/new/choose")) {
      main->set_feedback_succeeded(false);
      main->set_feedback_status(UiText(localization::Literal(
          "无法打开浏览器，请访问 GitHub 项目页面。", localization_language_index_)));
    }
  });
  main->on_copy_diagnostics([this](bool failure) {
    const auto text = DiagnosticReport(failure);
    if (text.empty()) return false;
    return SDL_SetClipboardText(text.c_str());
  });
  main->on_export_diagnostic_logs([this, gallery_window] { ExportDiagnosticLogs(gallery_window); });
  main->on_open_afdian_sponsor([this] {
    OpenUrl("https://afdian.com/a/kunkundi");
  });
  main->on_open_github_sponsor([this] {
    OpenUrl("https://github.com/sponsors/kunkundi");
  });
  main->on_open_kofi_sponsor([this] {
    OpenUrl("https://ko-fi.com/kunkundi");
  });
  main->on_dismiss_release_welcome([this] {
    ui_->main->set_release_welcome_open(false);
    // Retry if the initial write failed while the dialog was on screen.
    if (config_center_->GetLastPresentedRelease() != CROSSDESK_VERSION &&
        config_center_->SetLastPresentedRelease(CROSSDESK_VERSION) != 0) {
      LOG_WARN("Could not persist the displayed release version");
    }
  });
  main->on_check_for_updates([this] {
    update_checker_->RequestCheck();
    SyncMainWindow();
  });
  main->on_connection_cancel([this] {
    const auto id = ui_->connection_dialog_remote_id;
    const auto props = FindRemoteSession(id);
    if (props &&
        (props->stream_window_open_ || props->wall_managed_ ||
         HasVisiblePortForwardingWindow(id) ||
         (ui_->file_browsers.count(id) && ui_->file_browsers.at(id)->Visible())) &&
        (props->file_browser_auto_open_ || props->file_browser_unsupported_prompt_ ||
         props->port_forward_auto_open_ || props->port_forward_unsupported_prompt_)) {
      props->file_browser_auto_open_ = false;
      props->file_browser_unsupported_prompt_ = false;
      props->file_browser_legacy_fallback_ = false;
      props->port_forward_auto_open_ = false;
      props->port_forward_unsupported_prompt_ = false;
      show_connection_status_window_ = false;
      return;
    }
    if (ui_ && ui_->home_remote_update.open &&
        !ui_->home_remote_update.reused_existing_session &&
        ui_->home_remote_update.session_id == id) {
      DismissHomeRemoteUpdate(false);
      show_connection_status_window_ = false;
      return;
    }
    DisconnectSession(id);
    re_enter_remote_id_ = true;
    show_connection_status_window_ = false;
  });
  main->on_connection_retry([this] {
    const auto id = ui_->connection_dialog_remote_id;
    const auto props = FindRemoteSession(id);
    const auto error = reconnect_errors_.find(id);
    if (error == reconnect_errors_.end() && (!props || !props->join_error_)) return;
    auto mode = error != reconnect_errors_.end() ? error->second.mode
        : RemoteSession::StartMode{.background = ui_->connection_dialog_gallery,
                                   .view_only = props->view_only_.load(),
                                   .load_saved_password = props->used_saved_password_,
                                   .file_transfer = props->file_transfer_only_.load(),
                                   .port_forward = props->tunnel_only_.load(),
                                   .remote_app = props->remote_app_only_.load(),
                                   .remote_update = props->remote_update_only_.load(),
                                   .extended_display = props->extended_display_only_.load()};
    if (error == reconnect_errors_.end() && props &&
        props->extended_display_only_.load()) {
      std::lock_guard ext_lock(props->extended_display_mutex_);
      mode.extended_display_initial_cmd = props->extended_display_initial_cmd_;
    }
    ConnectTo(id, props && !mode.load_saved_password ? props->remote_password_ : "",
              props && props->remember_password_,
              true, mode);
    SyncConnectionDialog();
  });
  main->on_connection_acknowledge([this] {
    const auto& id = ui_->connection_dialog_remote_id;
    const auto props = FindRemoteSession(id);
    if (props &&
        (props->file_browser_unsupported_prompt_ || props->file_browser_auto_open_ ||
         props->port_forward_unsupported_prompt_ || props->port_forward_auto_open_)) {
      props->file_browser_auto_open_ = false;
      props->file_browser_unsupported_prompt_ = false;
      props->file_browser_legacy_fallback_ = false;
      props->port_forward_auto_open_ = false;
      props->port_forward_unsupported_prompt_ = false;
      const bool has_browser =
          ui_->file_browsers.count(id) && ui_->file_browsers.at(id)->Visible();
      if (!props->stream_window_open_ && !props->wall_managed_ &&
          !has_browser && !HasVisiblePortForwardingWindow(id) &&
          !HasActiveFileTransfers(id) &&
          !port_forward_.HasActiveClientRules(id)) {
        DisconnectSession(id);
      }
      show_connection_status_window_ = false;
      return;
    }
    if (reconnect_errors_.count(id) ||
        (props && (props->join_error_ || props->connection_status_ == MiniRtcConnectionNoSuchTransmissionId ||
                   props->connection_status_ == MiniRtcConnectionRemoteUnavailable))) {
      DisconnectSession(id);
      re_enter_remote_id_ = true;
    }
    show_connection_status_window_ = false;
  });
  main->on_connection_open_desktop([this] {
    const auto props = FindRemoteSession(ui_->connection_dialog_remote_id);
    show_connection_status_window_ = false;
    if (props && !props->closing_) PromoteSessionToDesktop(props);
  });
  main->on_connection_send_file([this] {
    const auto props = FindRemoteSession(ui_->connection_dialog_remote_id);
    show_connection_status_window_ = false;
    if (!props || props->closing_) return;
    props->file_browser_unsupported_prompt_ = false;
    props->file_browser_legacy_fallback_ = false;
    OpenLegacyFileSendDialog(props);
  });
  main->on_connection_submit_password([this](slint::SharedString value,
                                             bool remember) {
    const auto props = FindRemoteSession(ui_->connection_dialog_remote_id);
    const std::string password(value);
    const bool temporary = !TemporaryPassword::Normalize(password).empty();
    if (!props || password.empty() || (password.size() > 6 && !temporary)) {
      return;
    }
    if (!props->connection_auth_.Begin(password)) return;
    ui_->connection_password_initialized = false;
    std::memset(props->remote_password_, 0, sizeof(props->remote_password_));
    std::memcpy(props->remote_password_, password.data(), password.size());
    props->remember_password_ = remember && !temporary;
    props->rejoin_ = true;
    need_to_rejoin_ = true;
    if (ui_->home_remote_update.open &&
        ui_->home_remote_update.session_id == props->remote_id_) {
      ui_->home_remote_update.started_at = std::chrono::steady_clock::now();
      ui_->home_remote_update.handshake_started_at = {};
    }
  });
  main->on_open_permissions([this, main] {
#ifdef __APPLE__
    mac_permission_dialog_dismissed_ = false;
    mac_permission_dialog_requested_ = true;
    show_request_permission_window_ = true;
    if (main->get_gallery_mode()) ShowMainWindow();
#endif
  });
  main->on_dismiss_permissions([this] {
#ifdef __APPLE__
    mac_permission_dialog_dismissed_ = true;
    mac_permission_dialog_requested_ = false;
    show_request_permission_window_ = false;
#endif
  });
  main->on_retry_permission_migration([this] {
#ifdef __APPLE__
    StartMacPermissionMigration(true);
#endif
  });
  main->on_request_screen_recording_permission([this] {
#ifdef __APPLE__
    OpenScreenRecordingPreferences();
    mac_screen_recording_permission_requested_ = true;
    RefreshMacPermissionStatus(true);
#endif
  });
  main->on_install_virtual_microphone([this] {
#ifdef __APPLE__
    OpenMacMicrophoneInstaller();
#endif
  });
  main->on_request_accessibility_permission([this] {
#ifdef __APPLE__
    OpenAccessibilityPreferences();
    mac_accessibility_permission_requested_ = true;
    RefreshMacPermissionStatus(true);
#endif
  });
  main->on_open_portable_service([this] {
#if _WIN32
    if (!IsPortableBuild()) return;
    if (portable_service_install_state_.load(std::memory_order_acquire) ==
        PortableServiceInstallState::installing) return;
    JoinPortableWindowsServiceInstallThread();
    portable_service_prompt_checked_ = false;
    CheckPortableWindowsService();
    portable_service_needs_repair_ =
        portable_service_needs_repair_ || portable_service_installed_;
    portable_service_install_state_.store(PortableServiceInstallState::idle,
                                          std::memory_order_release);
    show_portable_service_install_window_ = true;
    ShowMainWindow();
#endif
  });
  main->on_install_portable_service([this, main] {
#if _WIN32
    if (!IsPortableBuild()) return;
    portable_service_do_not_remind_ = false;
    main->set_portable_service_do_not_remind(false);
    if (main->get_gallery_mode()) ui_->main->show();
    StartPortableWindowsServiceInstall();
#endif
  });
  main->on_cancel_portable_service([this, main] {
#if _WIN32
    if (!IsPortableBuild()) return;
    if (portable_service_install_state_.load(std::memory_order_acquire) ==
        PortableServiceInstallState::installing) {
      return;
    }
    portable_service_do_not_remind_ =
        main->get_portable_service_do_not_remind();
    if (portable_service_do_not_remind_ && !portable_service_needs_repair_) {
      portable_service_prompt_suppressed_ = true;
      config_center_->SetPortableServicePromptSuppressed(true);
      show_portable_service_prompt_suppressed_window_ = true;
    }
    show_portable_service_install_window_ = false;
#endif
  });
  main->on_acknowledge_portable_service([this] {
#if _WIN32
    if (!IsPortableBuild()) return;
    show_portable_service_install_window_ = false;
    portable_service_installed_ =
        portable_service_install_state_.load(std::memory_order_acquire) ==
        PortableServiceInstallState::succeeded;
    JoinPortableWindowsServiceInstallThread();
#endif
  });
  main->on_acknowledge_portable_service_suppressed([this] {
#if _WIN32
    if (!IsPortableBuild()) return;
    show_portable_service_prompt_suppressed_window_ = false;
#endif
  });
  main->on_acknowledge_wayland_notice([this](bool suppress) {
#if defined(__linux__) && !defined(__OHOS__)
    if (suppress) {
      config_center_->SetWaylandNoticeSuppressed(true);
    }
#else
    (void)suppress;
#endif
  });
}

bool GuiApplication::SaveClipboardSyncSetting(bool enabled) {
  if (config_center_->IsClipboardSyncEnabled() == enabled) return true;
  if (config_center_->SetClipboardSyncEnabled(enabled) != 0) return false;
  clipboard_.SetSyncEnabled(enabled);
  RefreshHostCapabilities();
  ui_->ForEachMainWindow([enabled](auto& window) {
    window->set_clipboard_sync_enabled(enabled);
  });
  for (auto& [_, view] : ui_->streams) {
    view.window->set_clipboard_globally_enabled(enabled);
    view.window->set_clipboard_save_error("");
  }
  return true;
}

void GuiApplication::BindKeyboardMapping(StreamView& view) {
  view.window->on_mapping_command([this, &view](slint::SharedString action, int index) {
    auto& w = view.window;
    auto& draft = view.mapping;
    const std::string op(action);
    const auto error = [&] {
      w->set_mapping_error(UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
    };
    std::string platform, device;
    {
      std::lock_guard lock(view.session->remote_version_mutex_);
      if (view.session->remote_platform_ == HostPlatform::Unknown) return;
      platform = view.session->MappingScope(false);
      device = view.session->MappingScope(true);
    }
    w->set_mapping_error("");
    if (op == "open" || op == "reset") {
      draft = {};
      draft.local_mac = ClientPlatform() == HostPlatform::MacOS;
      draft.remote_mac = platform == "macos";
      const bool cross = draft.local_mac != draft.remote_mac;
      draft.default_swap = cross && config_center_->IsSwapMacosCtrlCmd();
      auto saved = config_center_->KeyboardMapping(platform);
      auto override_profile = config_center_->KeyboardMapping(device);
      view.device_mapping = override_profile.has_value();
      view.reset_mapping = op == "reset" && view.device_mapping;
      if (op == "reset" && !view.device_mapping) {
        draft.profile.swap = cross;
      } else {
        if (!view.reset_mapping && override_profile) saved = override_profile;
        draft.profile.Decode(saved.value_or(""));
      }
      const auto names = [](auto keys, bool mac, bool linux_host) {
        std::vector<slint::SharedString> labels;
        for (auto key : keys)
          labels.push_back(UiText(linux_host && key == 91 ? "Super" : KeyboardMappingDraft::Name(key, mac)));
        return std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(labels));
      };
      w->set_mapping_sources(names(draft.Sources(), draft.local_mac, ClientPlatform() == HostPlatform::Linux));
      w->set_mapping_targets(names(draft.Targets(), draft.remote_mac, platform == "linux"));
      w->set_mapping_cross(cross);
      w->set_mapping_open(true);
    } else if (op == "save") {
      const auto& scope = view.device_mapping ? device : platform;
      if (config_center_->SetKeyboardMapping(scope, view.reset_mapping
              ? std::nullopt : std::optional(draft.profile.Encode())) != 0) return error();
      std::shared_lock sessions(remote_sessions_mutex_);
      for (const auto& [id, session] : remote_sessions_) {
        if (!session) continue;
        std::lock_guard lock(session->remote_version_mutex_);
        if (session->MappingScope(false) == platform) session->LoadKeyboardMapping(*config_center_);
      }
      w->set_mapping_open(false);
      return;
    } else {
      if (op == "preset" && index == KeyboardMappingDraft::Custom) {
        w->set_mapping_preset(index);
        return;
      }
      const bool ok = op == "preset" ? draft.SelectPreset(index)
                    : op == "first" ? draft.SelectKey(0, index)
                    : op == "second" ? draft.SelectKey(1, index)
                    : op == "third" && draft.SelectKey(2, index);
      if (!ok) return error();
      view.reset_mapping = false;
    }
    w->set_mapping_device(view.device_mapping && !view.reset_mapping);
    w->set_mapping_preset(int(draft.Layout()));
    w->set_mapping_selected(std::make_shared<slint::VectorModel<int>>(
        std::vector<int>{draft.Selection(0), draft.Selection(1), draft.Selection(2)}));
  });
}

void GuiApplication::BindStreamCallbacks(StreamView& view) {
  BindKeyboardMapping(view);
  auto& stream = view.window;
  stream->set_session_unlock_can_save(unlock::VaultAvailable());
  stream->on_submit_session_unlock([this, &view](slint::SharedString text, bool remember,
                                                 bool blank, slint::SharedString mode) {
    if (text.size() > 1024) return;
    const std::string_view mode_sv(mode.data(), mode.size());
    if (!unlock::IsValidMode(mode_sv)) return;
    SubmitWindowsUnlock(view.session, std::string_view(text.data(), text.size()),
                        remember, blank, mode_sv);
  });
  stream->on_cancel_session_unlock([&view] {
    view.last_unlock_prompt_nonce.clear();
    auto& state = view.session->unlock_;
    std::lock_guard lock(state.mutex);
    state.to_save.reset();
    state.saved.reset();
    state.step = unlock::Step::done;
    state.notice.clear();
    state.result_reason.clear();
    view.session->unlock_result_reason_.clear();
  });
  stream->on_request_remote_unlock([this, &view] {
    if (!view.session || view.session->closing_ || view.session->view_only_.load()) return;
    if (RequestSessionUnlock(view.session, /*manual=*/true)) {
      view.window->set_remote_lock_unlocking(true);
    }
  });
  stream->on_dismiss_remote_lock_banner([this, &view] {
    view.remote_lock_banner_dismissed = true;
    if (view.session) {
      view.remote_lock_dismissed_revision =
          GetRemoteScreenLockSnapshot(view.session->remote_id_).revision;
    }
    view.window->set_remote_lock_banner_visible(false);
  });
#if defined(__APPLE__)
  stream->on_fullscreen_video_inset([&view](float width, float height) {
    return StreamWindowVideoTransitionInset(view.window->window().appkit_view(), width, height);
  });
#endif
#ifndef __OHOS__
  stream->set_sensitivity_capture_enabled(true);
  stream->set_game_mouse_always_lock(
      config_center_->IsGameMouseAlwaysLockEnabled());
  stream->on_save_game_mouse_always_lock([this, &view](bool enabled) {
    if (config_center_->SetGameMouseAlwaysLock(enabled) != 0) {
      view.window->set_game_mouse_always_lock(
          config_center_->IsGameMouseAlwaysLockEnabled());
      view.window->set_sensitivity_error(UiText(localization::Literal(
          "保存失败，请重试", localization_language_index_)));
      return;
    }
    for (auto& [_, other] : ui_->streams) {
      other.window->set_game_mouse_always_lock(enabled);
      other.window->set_sensitivity_error("");
      other.smart_game_mouse.Reset();
      SyncGameCursorPosition(other);
      other.SyncPresentationModes();
    }
  });
  stream->on_toggle_game_mode([this, &view] {
    if (view.window->get_game_mode_enabled()) {
      EndGameMouse(view);
      return;
    }
    if (!view.session->relative_mouse_supported_ || !AcceptStreamInput(view)) return;
    ReleasePressedMouseButtons();
    view.window->invoke_reset_pressed_input();
    ResetPointerMotion();
    view.smart_game_mouse.Reset();
#if defined(__APPLE__) || defined(_WIN32)
    const auto now = std::chrono::steady_clock::now();
    view.direct_scanout_policy.OnGameModeEnabled(now);
#if defined(_WIN32)
    view.windowed_d3d11_policy.OnGameModeEnabled(now);
#endif
#endif
    view.window->set_game_mode_enabled(true);
    SyncLocalImeState();
    SyncSmartGameMouse(view);
    view.SyncPresentationModes();
  });
  stream->on_capture_game_mouse([this, &view](float x, float y) {
    if (!AcceptStreamInput(view) || !view.window->get_game_mode_enabled() ||
        !view.session->relative_mouse_supported_) return;
    // Capture begins over the actual video, even with custom desktop pointer gain.
    if (!MapRemotePointer(*view.session, x, y, false)) return;
    FlushPointerMove();
    if (!EnterGameMouseLock(view)) {
      EndGameMouse(view);
      view.ShowDropError(UiText(localization::Literal(
          "无法捕获游戏鼠标", localization_language_index_)));
    }
  });
#endif
  stream->on_pointer_left_video([&view] {
    using Capture = StreamView::SensitivityCapture;
    if (view.sensitivity_capture == Capture::Unavailable ||
        view.sensitivity_capture == Capture::HandoffInside) {
      view.sensitivity_capture = Capture::Ready;
      view.sensitivity_motion = {};
    }
  });
  stream->on_native_cursor_changed([&view] {
    view.SyncNativeCursor();
    view.SyncPresentationModes();
  });
  stream->on_presentation_overlay_changed([this, &view] {
    view.SyncPresentationModes();
    SyncLocalImeState();
  });
  stream->on_place_control_pointer([&view](float x, float y) {
    return PlaceStreamControlPointer(view.window->window(), x, y);
  });
  stream->set_clipboard_globally_enabled(config_center_->IsClipboardSyncEnabled());
  stream->set_clipboard_enabled(view.session->clipboard_sync_enabled_.load());
  stream->on_toggle_clipboard([this, &view] {
    if (view.session->view_only_ || !config_center_->IsClipboardSyncEnabled()) return;
    const auto& device = view.session->device_preference_key_;
    const bool enabled = !view.session->clipboard_sync_enabled_.load();
    if (config_center_->SetDeviceClipboardSyncEnabled(device, enabled) != 0) {
      view.window->set_clipboard_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return;
    }
    clipboard_.SetDeviceSyncEnabled(device, enabled);
    for (auto& [_, other] : ui_->streams) {
      if (other.session->device_preference_key_ == device) {
        other.window->set_clipboard_enabled(enabled);
        other.window->set_clipboard_save_error("");
      }
    }
  });
  stream->set_mouse_sensitivity_percent(config_center_->GetMouseSensitivityPercent());
  stream->set_game_mouse_sensitivity_percent(
      config_center_->GetGameMouseSensitivityPercent());
  stream->set_wheel_sensitivity_percent(
      config_center_->GetWheelSensitivityPercent(view.session->device_preference_key_));
  stream->on_save_input_sensitivity([this, &view](int mouse, int wheel, int game_mouse) {
    auto& window = view.window;
    const int old_mouse = config_center_->GetMouseSensitivityPercent();
    const int old_game_mouse = config_center_->GetGameMouseSensitivityPercent();
    const auto& device = view.session->device_preference_key_;
    const int old_wheel = config_center_->GetWheelSensitivityPercent(device);
    if (mouse == old_mouse && wheel == old_wheel && game_mouse == old_game_mouse) return;
    if (config_center_->SetInputSensitivity(device, mouse, wheel, game_mouse) != 0) {
      window->set_mouse_sensitivity_percent(old_mouse);
      window->set_game_mouse_sensitivity_percent(old_game_mouse);
      window->set_wheel_sensitivity_percent(old_wheel);
      window->set_sensitivity_error(UiText(localization::Literal(
          "保存失败，请重试", localization_language_index_)));
      return;
    }
    for (auto& [_, other] : ui_->streams) {
      if (mouse != old_mouse) other.window->set_mouse_sensitivity_percent(mouse);
      if (game_mouse != old_game_mouse) {
        other.window->set_game_mouse_sensitivity_percent(game_mouse);
      }
      if (other.session->device_preference_key_ == device) {
        other.window->set_wheel_sensitivity_percent(wheel);
      }
      if (other.session->device_preference_key_ == device ||
          mouse != old_mouse || game_mouse != old_game_mouse) {
        other.window->set_sensitivity_error("");
      }
    }
    if (mouse != old_mouse) ResetPointerMotion();
  });
  stream->set_invert_wheel(config_center_->IsWheelInverted(view.session->device_preference_key_));
  stream->on_save_invert_wheel([this, &view](bool inverted) {
    const auto& device = view.session->device_preference_key_;
    if (config_center_->SetWheelInverted(device, inverted) != 0) {
      view.window->set_invert_wheel(config_center_->IsWheelInverted(device));
      view.window->set_sensitivity_error(UiText(localization::Literal(
          "保存失败，请重试", localization_language_index_)));
      return;
    }
    for (auto& [_, other] : ui_->streams) {
      if (other.session->device_preference_key_ != device) continue;
      other.window->set_invert_wheel(inverted);
      other.window->set_sensitivity_error("");
    }
  });
#ifndef __OHOS__
  stream->set_gamepad_passthrough_available(true);
  stream->set_gamepad_rumble_available(true);
#else
  stream->set_gamepad_passthrough_available(false);
  stream->set_gamepad_rumble_available(false);
#endif
  stream->set_gamepad_passthrough_enabled(
      config_center_->IsGamepadPassthroughEnabled());
  stream->set_gamepad_rumble_enabled(config_center_->IsGamepadRumbleEnabled());
  stream->on_save_gamepad_passthrough([this, &view](bool enabled) {
    if (config_center_->SetGamepadPassthroughEnabled(enabled) != 0) {
      view.window->set_gamepad_passthrough_enabled(
          config_center_->IsGamepadPassthroughEnabled());
      view.gamepad_save_failed = true;
      return;
    }
    for (auto& [_, other] : ui_->streams) {
      other.window->set_gamepad_passthrough_enabled(enabled);
      other.gamepad_save_failed = false;
    }
    SyncGamepadCapture();
  });
  stream->on_save_gamepad_rumble([this, &view](bool enabled) {
    if (config_center_->SetGamepadRumbleEnabled(enabled) != 0) {
      view.window->set_gamepad_rumble_enabled(
          config_center_->IsGamepadRumbleEnabled());
      view.gamepad_save_failed = true;
      return;
    }
    for (auto& [_, other] : ui_->streams) {
      other.window->set_gamepad_rumble_enabled(enabled);
      other.gamepad_save_failed = false;
    }
    if (gamepad_capture_) {
      gamepad_capture_->SetRumbleEnabled(enabled);
    }
  });
#ifdef _WIN32
  stream->set_global_keyboard_hook_visible(true);
  stream->set_global_keyboard_hook(config_center_->IsGlobalKeyboardHookEnabled());
  stream->on_save_global_keyboard_hook([this, &view](bool enabled) {
    if (config_center_->SetGlobalKeyboardHook(enabled) != 0) {
      view.window->set_global_keyboard_hook(config_center_->IsGlobalKeyboardHookEnabled());
      view.window->set_sensitivity_error(UiText(localization::Literal(
          "保存失败，请重试", localization_language_index_)));
      return;
    }
    for (auto& [_, other] : ui_->streams) {
      other.window->set_global_keyboard_hook(enabled);
      other.window->set_sensitivity_error("");
    }
  });
  stream->set_local_ime_visible(true);
  stream->set_local_ime_enabled(config_center_->IsLocalImeEnabled());
  stream->on_save_local_ime([this, &view](bool enabled) {
    if (config_center_->SetLocalImeEnabled(enabled) != 0) {
      view.window->set_local_ime_enabled(config_center_->IsLocalImeEnabled());
      view.window->set_sensitivity_error(UiText(localization::Literal(
          "保存失败，请重试", localization_language_index_)));
      return;
    }
    for (auto& [_, other] : ui_->streams) {
      other.window->set_local_ime_enabled(enabled);
      other.window->set_sensitivity_error("");
    }
    SyncLocalImeState();
  });
#endif
  stream->on_dismiss_remote_update([&view] {
    std::lock_guard lock(view.session->remote_version_mutex_);
    view.session->remote_update_dismissed_ = true;
  });
  stream->on_trigger_remote_update_button([this, &view] {
    const auto& props = view.session;
    if (!props || !props->peer_ || props->closing_ || props->view_only_.load() ||
        props->connection_status_.load() != MiniRtcConnectionConnected) {
      return;
    }
    bool supported = false;
    bool silent_capable = false;
    bool requires_auth = false;
    RemoteUpdateStage stage = RemoteUpdateStage::idle;
    std::string current_ver;
    std::string latest_ver;
    {
      std::lock_guard lock(props->remote_update_mutex_);
      supported = props->remote_update_supported_;
      silent_capable = props->remote_update_silent_capable_;
      requires_auth = props->remote_update_requires_local_auth_;
      stage = props->remote_update_stage_;
      current_ver = props->remote_update_current_version_;
      latest_ver = props->remote_update_latest_version_;
    }
    if (!supported) return;
    if (stage == RemoteUpdateStage::checking ||
        stage == RemoteUpdateStage::downloading ||
        stage == RemoteUpdateStage::verifying ||
        stage == RemoteUpdateStage::installing ||
        stage == RemoteUpdateStage::restarting) {
      return;
    }
    bool known_outdated = (stage == RemoteUpdateStage::available);
    if (!known_outdated && update_checker_ && update_checker_->latest()) {
      std::string host_ver = current_ver;
      if (host_ver.empty()) {
        std::lock_guard lock(props->remote_version_mutex_);
        host_ver = props->remote_app_version_;
      }
      if (!host_ver.empty() &&
          AvailableAppUpdate(host_ver, *update_checker_->latest()).has_value()) {
        known_outdated = true;
        if (latest_ver.empty()) latest_ver = update_checker_->latest()->version;
      }
    }
    if (!known_outdated) {
      view.remote_update_toast_dismissed = false;
      SendRemoteUpdateCommand(view, RemoteUpdateAction::check_only);
      return;
    }
    const int lang = localization_language_index_;
    std::string message;
    if (!latest_ver.empty()) {
      message = localization::Literal(
          "将把被控端升级至 v{0}。", lang);
      if (const auto pos = message.find("{0}"); pos != std::string::npos) {
        message.replace(pos, 3, latest_ver);
      }
    } else {
      message = localization::Literal("将把被控端升级至官方最新签名版本。", lang);
    }
    message += "\n";
    if (silent_capable && !requires_auth) {
      message += localization::Literal(
          "被控端支持后台静默升级，安装完成后将自动重启，控制端会自动重连。",
          lang);
    } else {
      message += localization::Literal(
          "被控端将先在后台下载并验签更新包，安装时需要在远端桌面确认系统管理员授权。",
          lang);
    }
    view.window->set_remote_update_confirm_message(UiText(message));
    view.window->set_remote_update_confirm_open(true);
    view.SyncPresentationModes();
  });
  stream->on_confirm_start_remote_update([this, &view] {
    view.remote_update_toast_dismissed = false;
    SendRemoteUpdateCommand(view, RemoteUpdateAction::start_upgrade);
  });
  stream->on_cancel_remote_update_reconnect([this, &view] {
    if (remote_update_reconnect_.Matches(view.session->remote_id_)) {
      remote_update_reconnect_.Cancel();
      if (remote_update_reconnect_banner_active_) {
        remote_update_reconnect_banner_active_ = false;
        ui_->main->set_offline_warning("");
      }
    }
  });
  stream->on_dismiss_remote_update_toast([this, &view] {
    view.remote_update_toast_dismissed = true;
    if (remote_update_completed_remote_id_ == view.session->remote_id_) {
      remote_update_completed_remote_id_.clear();
      remote_update_completed_message_.clear();
      remote_update_completed_succeeded_ = false;
      remote_update_completed_failed_ = false;
      remote_update_completed_until_ = {};
    }
  });
  const auto close_window = [this, &view] {
    view.in_session_reconnect.Reset();
    const std::string pending_reconnect_id =
        std::exchange(view.reconnect_target.pending_session_id, {});
    view.reconnect_target.attempt_in_flight = false;
    view.window->set_recovery_text("");
    view.window->set_recovery_detail("");
    const auto& props = view.session;
    if (!pending_reconnect_id.empty() && pending_reconnect_id != props->remote_id_) {
      DisconnectSession(pending_reconnect_id);
    }
    if (props->extended_display_only_.load()) {
      const std::string id = props->remote_id_;
      StopExtendedDisplay(id);
      DisconnectSession(id);
      return;
    }
    if (props->wall_managed_) {
      if (ui_->gallery_control_id.empty() && controlled_remote_id_ == props->remote_id_)
        ReleaseControl();
      if (microphone_target_ == props) StopMicrophone();
      props->stream_window_open_ = false;
    } else if (FindRemoteSession(props->remote_id_) == props) {
      if (view.window->get_disconnect_lock_pending()) return;
      if (view.window->invoke_load_disconnect_lock() && TryRequestDisconnectLock(view)) return;
      DisconnectSession(props->remote_id_);
    }
  };
  stream->on_extended_display_change_placement([this, &view](int placement_int) {
    if (!view.session->extended_display_only_.load() ||
        !ValidExtendedDisplayPlacement(placement_int)) {
      return;
    }
    const auto placement = static_cast<ExtendedDisplayPlacement>(placement_int);
    view.extended_display_applied_placement = placement;
    view.window->set_extended_display_placement(placement_int);
    SetExtendedDisplayPlacement(view.session->remote_id_, placement, true);
  });
  stream->on_extended_display_toggle_input([this, &view] {
    if (!view.session->extended_display_only_.load()) return;
    const bool next_allow = !view.extended_display_applied_allow_input;
    SetExtendedDisplayAllowInput(view.session->remote_id_, next_allow);
    const bool effective_allow = next_allow && !view.session->view_only_.load();
    view.extended_display_applied_allow_input = effective_allow;
    view.window->set_extended_display_allow_input(effective_allow);
    view.window->set_mouse_control_enabled(effective_allow);
    if (!effective_allow && controlled_remote_id_ == view.session->remote_id_) {
      ReleaseControl(true);
    } else if (effective_allow) {
      SetStreamKeyboardFocus(view, true);
      UpdateStreamKeyboardCapture(view);
    }
  });
  stream->on_extended_display_install_driver([this, &view] {
    if (!view.session->extended_display_only_.load() ||
        view.extended_display_driver_installing) {
      return;
    }
    view.extended_display_driver_installing = true;
    RequestExtendedDisplayDriverInstall(view.session->remote_id_);
    SyncStreamExtendedDisplay(view);
  });
  stream->on_extended_display_retry([this, &view] {
    if (!view.session->extended_display_only_.load()) return;
    view.extended_display_driver_installing = false;
    ExtendedDisplayCommand cmd{};
    {
      std::lock_guard lock(view.session->extended_display_mutex_);
      cmd = view.session->extended_display_initial_cmd_;
    }
    cmd.action = ExtendedDisplayAction::start;
    cmd = NormalizeExtendedDisplayCommand(cmd);
    SendExtendedDisplayCommand(view.session->remote_id_, std::move(cmd));
    SyncStreamExtendedDisplay(view);
  });
  stream->on_extended_display_disconnect([this, &view] {
    const std::string id = view.session->remote_id_;
    StopExtendedDisplay(id);
    DisconnectSession(id);
  });
  stream->window().on_close_requested([close_window] {
    close_window();
    // The next UI tick detaches the renderer and native chrome before hiding.
    return slint::CloseRequestResponse::KeepWindowShown;
  });
  stream->on_close_stream_window(close_window);
  stream->on_stream_title_drag([&view](int phase, float x, float y) {
    DragWindow(view.window, phase, x, y, view.drag);
  });
  stream->on_minimize_stream_window([&view] {
    view.ResetPresentationModes();
    view.ObserveWindowState();
#if defined(__APPLE__)
    MinimizeMacStreamWindow(view.window->window().appkit_view());
#else
    view.window->window().set_minimized(true);
#endif
  });
  stream->on_toggle_maximize_stream_window([&view] {
    view.ObserveWindowState();
    auto& window = view.window->window();
    const bool maximize = !window.is_maximized();
    view.window->set_window_maximized(maximize);
    window.set_maximized(maximize);
  });
  stream->on_open_display_window([this, &view](int tab) {
    const auto& session = view.session;
    if (tab < 0 || size_t(tab) >= view.tab_displays.size() || view.tab_displays.size() < 2 ||
        !session->display_windows_supported_ || session->closing_ ||
        session->connection_status_ != MiniRtcConnectionConnected) return;
    const int slot = view.tab_displays[tab];
    if (slot >= kMaxResolutionDisplays || view.display_windows.contains(slot)) return;
    if (slot == session->selected_display_) {
      const int next = view.tab_displays[tab == 0 ? 1 : tab - 1];
      // Keep the current tab until the replacement actually delivers video.
      if (SwitchStreamDisplay(view, next)) view.detach_after_switch.emplace(slot, next);
      return;
    }
    auto frame = session->display_windows_.Open(
        slot, std::atomic_load_explicit(&video_frame_wakeup_, std::memory_order_acquire));
    if (!frame) return;
    auto& display = view.display_windows.try_emplace(slot, std::move(frame)).first->second;
    BindDisplayWindowInput(view, slot);
    SyncStreamDisplayTabs(view, true);
    PositionWindowAtCenter(display.window, view.window->window(), display.fit, 960,
        540 + (display.window->get_custom_titlebar() ? kStreamTitlebarLogicalHeight : 0));
    display.window->window().set_minimized(false);
    display.window->show();
#if defined(__APPLE__)
    MacActivateWindow(display.window->window().appkit_view());
#elif defined(_WIN32)
    SetForegroundWindow(display.window->window().win32_hwnd());
#elif defined(__linux__) && !defined(__OHOS__)
    auto& native = display.window->window();
    if (native.wayland_surface()) {
      platform::ActivateWaylandWindow(native.wayland_display(), native.wayland_surface(), {});
    }
#endif
  });
  stream->on_switch_display([this, &view](int tab) {
    if (tab >= 0 && size_t(tab) < view.tab_displays.size())
      SwitchStreamDisplay(view, view.tab_displays[tab]);
  });
  stream->on_send_shortcut([this, &view](slint::SharedString shortcut) {
    const auto& props = view.session;
    if (!props->peer_ || props->closing_ || props->view_only_ || !props->control_mouse_ ||
        view.window->get_modal_visible() || props->connection_status_ != MiniRtcConnectionConnected)
      return;
    const std::string_view name(shortcut.data(), shortcut.size());
    {
      std::lock_guard lock(props->remote_version_mutex_);
      if (props->remote_platform_ != HostPlatform::Windows ||
          (name == "Ctrl+Alt+Del" && props->remote_service_available_ != true))
        return;
    }
    const auto send = [&](const RemoteAction& action, const std::string& channel) {
      const auto message = action.to_json();
      if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                      channel.c_str()) == 0) return true;
      view.ShowDropError(UiText(localization::Literal(
          "指令发送失败，请重试", localization_language_index_)));
      return false;
    };
    RemoteAction action{};
    if (name == "Win") {
      if (privacy_.Snapshot().input_blocked || !AcceptStreamInput(view)) return;
      // This is an explicit remote Windows key, independent of local modifier swapping.
      action.type = ControlType::keyboard;
      action.k = {0x5B, 0x5B, true, KeyFlag::key_down};
      if (send(action, props->keyboard_label_)) {
        action.k.flag = KeyFlag::key_up;
        send(action, props->keyboard_label_);
      }
    } else if (name == "Ctrl+Alt+Del" || name == "Win+L") {
      action.type = ControlType::service_command;
      action.c.flag = name == "Ctrl+Alt+Del" ? ServiceCommandFlag::send_sas
                                              : ServiceCommandFlag::lock_workstation;
      send(action, props->control_data_label_);
    }
  });
  stream->on_toggle_privacy([&view] { view.SendPrivacy(StreamView::PrivacyAction::Toggle); });
  stream->on_lock_privacy([&view] { view.SendPrivacy(StreamView::PrivacyAction::Relock); });
  stream->on_dismiss_privacy_unlock([&view] {
    std::lock_guard lock(view.session->privacy_status_mutex_);
    view.session->privacy_unlock_notice_ = false;
  });
  stream->on_toggle_mouse_control([this, &view] {
    const auto& props = view.session;
    if (!props->connection_established_.load(std::memory_order_acquire)) {
      return;
    }
    SetSessionViewOnly(props, props->control_mouse_);
    SetStreamKeyboardFocus(view, true);
  });
  stream->on_change_video_settings([this, &view](int quality, int frame_rate_index, int preference) {
    const auto& props = view.session;
    if (!props->peer_ ||
        props->connection_status_.load() != MiniRtcConnectionConnected)
      return;
    if (quality < kMinVideoQuality || quality > kMaxVideoQuality) return;
    if (frame_rate_index < 0 || frame_rate_index >= int(kVideoFrameRates.size())) return;
    RemoteAction action{};
    action.type = ControlType::video_settings;
    action.vs = VideoSettings{};
    action.vs.frame_rate = kVideoFrameRates[frame_rate_index];
    action.vs.preference = preference;
    bool legacy_clamped = false;
    int effective_quality = quality;
    {
      std::lock_guard lock(props->video_settings_mutex_);
      if (!props->video_settings_supported_) return;
      effective_quality = props->ClampVideoQualityLocked(quality);
      legacy_clamped = !props->host_supports_extended_video_quality_ &&
                       quality > kLegacyMaxVideoQuality;
      action.vs.quality = effective_quality;
      if (!ValidVideoSettings(action.vs) ||
          (action.vs.frame_rate > 60 && !props->high_frame_rate_supported_))
        return;
      action.vs.request_id = props->video_settings_.request_id + 1;
      const bool want_hdr10 =
          props->hdr_10bit_requested_ &&
          !props->true_color_444_requested_ &&
          props->local_hdr10_decode_supported_ &&
          props->remote_hdr10_encode_supported_ &&
          props->remote_host_display_hdr_active_;
      action.vs.hdr_10bit = want_hdr10;
      action.vs.chroma_444 =
          !want_hdr10 &&
          props->true_color_444_requested_ &&
          props->local_hevc_444_decode_supported_ &&
          props->remote_hevc_444_encode_supported_;
      action.vs.hdr_reason[0] = '\0';
      const auto message = action.to_json();
      if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                props->control_data_label_.c_str()) != 0)
        return;
      props->video_settings_ = action.vs;
      props->video_settings_pending_ = true;
      props->video_settings_failed_ = false;
      props->video_settings_request_tick_ = SDL_GetTicks();
    }
    view.video_quality_legacy_clamped = legacy_clamped;
    if (legacy_clamped) {
      view.window->set_video_quality_index(effective_quality);
      view.window->set_video_quality_feedback(UiText(localization::Literal(
          "当前被控端版本不支持超清/原画，已自动按高 (20M) 发送。",
          localization_language_index_)));
    } else {
      view.window->set_video_quality_feedback("");
    }
    RefreshStreamQualityPresetUi(view);
    remote_display_settings_.RememberQualityPreset(
        props->device_preference_key_, view.applied_quality_preset);
    const auto& strings = view.window->global<ui::StreamStrings>();
    const char* q_labels[] = {"低 (4M)", "中 (10M)", "高 (20M)", "超清 (35M)", "原画 (50M)"};
    std::string q_text = (effective_quality >= 0 && effective_quality < 5)
                             ? localization::Literal(q_labels[effective_quality],
                                                     localization_language_index_)
                             : std::string(strings.get_quality_high());
    ShowStreamActionToast(
        view, q_text + " · " + std::to_string(kVideoFrameRates[frame_rate_index]) + " fps");
  });
  stream->on_select_quality_preset([this, &view](int preset_index) {
    ApplyQualityPresetToSession(view, preset_index, /*show_toast=*/true);
  });
  stream->on_toggle_hide_floating_ball_in_fullscreen([this, &view](bool enabled) {
    if (config_center_->SetHideFloatingBallInFullscreen(enabled) != 0) {
      LOG_WARN("Could not save hide_floating_ball_in_fullscreen preference");
    }
    if (ui_) {
      for (auto& [_, other] : ui_->streams) {
        other.window->set_hide_floating_ball_in_fullscreen(enabled);
      }
    }
    ShowStreamActionToast(
        view, localization::Literal(
                  enabled ? "已开启全屏隐藏悬浮球（边缘停靠或按快捷键唤出）"
                          : "已关闭全屏隐藏悬浮球",
                  localization_language_index_));
  });
  stream->on_reconnect_now([this, &view] {
    StartInSessionReconnect(view, /*immediate=*/true);
  });
  stream->on_toggle_true_color_444([this, &view](bool enabled) {
    const auto& props = view.session;
    if (!props || props->closing_) return;
    const bool saved = remote_display_settings_.RememberTrueColor444(
        props->device_preference_key_, enabled);
    std::string message;
    {
      std::lock_guard lock(props->video_settings_mutex_);
      props->true_color_444_save_failed_ = !saved;
      if (!saved) {
        view.window->set_true_color_444_enabled(props->true_color_444_requested_);
        return;
      }
      const bool was_hdr =
          enabled && (props->hdr_10bit_requested_ || props->hdr_10bit_active_);
      props->true_color_444_requested_ = enabled;
      props->true_color_444_switched_from_hdr_ = was_hdr;
      if (!enabled) {
        props->true_color_444_fallback_ = false;
      } else {
        // Mutually exclusive with HDR 10-bit: disable HDR automatically.
        props->hdr_10bit_requested_ = false;
        props->hdr_10bit_active_ = false;
        props->hdr_10bit_fallback_ = false;
        props->hdr_10bit_switched_from_444_ = false;
        props->hdr_10bit_reason_.clear();
        view.window->set_hdr_10bit_enabled(false);
      }
      const bool both_supported =
          props->local_hevc_444_decode_supported_ &&
          props->remote_hevc_444_encode_supported_;
      if (!props->peer_ ||
          props->connection_status_.load() != MiniRtcConnectionConnected ||
          !props->video_settings_supported_ || (enabled && !both_supported)) {
        if (!enabled) props->true_color_444_active_ = false;
        return;
      }
      RemoteAction action{};
      action.type = ControlType::video_settings;
      action.vs = props->video_settings_;
      action.vs.request_id = props->video_settings_.request_id + 1;
      action.vs.chroma_444 = enabled;
      action.vs.hdr_10bit = false;
      action.vs.hdr_reason[0] = '\0';
      message = action.to_json();
      if (message.empty()) return;
      if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                       props->control_data_label_.c_str()) != 0) {
        props->video_settings_failed_ = true;
        return;
      }
      props->video_settings_ = action.vs;
      props->video_settings_pending_ = true;
      props->video_settings_failed_ = false;
      props->video_settings_request_tick_ = SDL_GetTicks();
    }
    RefreshStreamQualityPresetUi(view);
    remote_display_settings_.RememberQualityPreset(
        props->device_preference_key_, view.applied_quality_preset);
    ShowStreamActionToast(
        view, localization::Literal(
                  enabled ? "已开启真彩模式 (4:4:4)" : "已关闭真彩模式 (4:4:4)",
                  localization_language_index_));
  });
  stream->on_toggle_hdr_10bit([this, &view](bool enabled) {
    const auto& props = view.session;
    if (!props || props->closing_) return;
    const bool saved = remote_display_settings_.RememberHdr10Bit(
        props->device_preference_key_, enabled);
    std::string message;
    {
      std::lock_guard lock(props->video_settings_mutex_);
      props->hdr_10bit_save_failed_ = !saved;
      if (!saved) {
        view.window->set_hdr_10bit_enabled(props->hdr_10bit_requested_);
        return;
      }
      const bool was_444 =
          enabled &&
          (props->true_color_444_requested_ || props->true_color_444_active_);
      props->hdr_10bit_requested_ = enabled;
      props->hdr_10bit_switched_from_444_ = was_444;
      props->hdr_10bit_fallback_ = false;
      props->hdr_10bit_reason_.clear();
      if (enabled) {
        // Mutually exclusive with True Color 4:4:4: disable 4:4:4 automatically.
        props->true_color_444_requested_ = false;
        props->true_color_444_active_ = false;
        props->true_color_444_fallback_ = false;
        props->true_color_444_switched_from_hdr_ = false;
        view.window->set_true_color_444_enabled(false);
      }
      const bool hdr_capable =
          props->local_hdr10_decode_supported_ &&
          props->remote_hdr10_encode_supported_ &&
          props->remote_host_display_hdr_active_;
      if (!props->peer_ ||
          props->connection_status_.load() != MiniRtcConnectionConnected ||
          !props->video_settings_supported_ || (enabled && !hdr_capable)) {
        if (!enabled) props->hdr_10bit_active_ = false;
        return;
      }
      RemoteAction action{};
      action.type = ControlType::video_settings;
      action.vs = props->video_settings_;
      action.vs.request_id = props->video_settings_.request_id + 1;
      action.vs.chroma_444 = false;
      action.vs.hdr_10bit = enabled;
      action.vs.hdr_reason[0] = '\0';
      message = action.to_json();
      if (message.empty()) return;
      if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                       props->control_data_label_.c_str()) != 0) {
        props->video_settings_failed_ = true;
        return;
      }
      props->video_settings_ = action.vs;
      props->video_settings_pending_ = true;
      props->video_settings_failed_ = false;
      props->video_settings_request_tick_ = SDL_GetTicks();
    }
    RefreshStreamQualityPresetUi(view);
    remote_display_settings_.RememberQualityPreset(
        props->device_preference_key_, view.applied_quality_preset);
    ShowStreamActionToast(
        view, localization::Literal(
                  enabled ? "已开启 HDR 10-bit" : "已关闭 HDR 10-bit",
                  localization_language_index_));
  });
  stream->on_toggle_auto_match_resolution([this, &view](bool enabled) {
    const auto& props = view.session;
    if (!props || props->closing_ || props->view_only_.load()) return;
    const bool saved = remote_display_settings_.RememberAutoMatchResolution(
        props->device_preference_key_, enabled);
    bool should_send = false;
    {
      std::lock_guard lock(props->display_resolution_mutex_);
      props->auto_match_resolution_save_failed_ = !saved;
      if (!saved) {
        view.window->set_auto_match_resolution_enabled(
            props->auto_match_resolution_enabled_);
        return;
      }
      props->auto_match_resolution_enabled_ = enabled;
      props->auto_match_resolution_initial_sent_ = true;
      props->auto_match_resolution_failed_ = false;
      props->auto_match_resolution_request_tick_ = 0;
      props->auto_match_resolution_retry_.Reset();
      props->auto_match_resolution_reason_.clear();
      should_send =
          props->connection_status_.load() == MiniRtcConnectionConnected &&
          props->auto_match_resolution_supported_;
      if (!enabled && !should_send) {
        props->auto_match_resolution_pending_ = false;
        props->auto_match_resolution_active_ = false;
        props->auto_match_resolution_mode_ = AutoMatchResolutionMode::off;
      }
    }
    if (should_send) {
      SendAutoMatchResolution(view, enabled);
    }
  });
  stream->on_change_remote_resolution([this, &view](int index) {
    const auto& props = view.session;
    if (!props->peer_ || props->closing_ || props->view_only_ || index < 0 ||
        props->connection_status_ != MiniRtcConnectionConnected ||
        view.resolution_choices.display_id != props->selected_display_ ||
        index >= int(view.resolution_choices.modes.size())) return;
    RemoteAction action;
    action.type = ControlType::display_resolution;
    {
      std::lock_guard lock(props->display_resolution_mutex_);
      auto& state = props->display_resolution_;
      const DisplayResolutionChange selection{props->selected_display_,
          view.resolution_choices.display_key, view.resolution_choices.modes[index]};
      // Explicitly choosing the current mode also establishes a preference.
      const auto current = std::find_if(state.displays.begin(), state.displays.end(),
          [&](const auto& display) {
            return SupportsDisplayResolution(display, selection) &&
                   display.current == selection.resolution;
          });
      if (!state.pending && current != state.displays.end()) {
        if (!remote_display_settings_.RememberResolution(props->device_preference_key_,
                current->CurrentPreference()))
          LOG_WARN("Could not save remote display resolution");
        return;
      }
      if (!state.Begin(selection, SDL_GetTicks())) return;
      action.resolution_change = state.requested;
    }
    const auto message = action.to_json();
    const int result = MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                                    props->control_data_label_.c_str());
    if (result != 0) {
      LOG_WARN("Display resolution: request={} slot={} send failed, ret={}",
               action.resolution_change.request_id, action.resolution_change.display_id, result);
      std::lock_guard lock(props->display_resolution_mutex_);
      if (props->display_resolution_.requested.request_id == action.resolution_change.request_id) {
        props->display_resolution_.pending = false;
        props->display_resolution_.failed = true;
      }
    }
  });
  stream->on_change_remote_dpi([this, &view](int index) {
    const auto& props = view.session;
    if (!props || !props->peer_ || props->closing_ || props->view_only_.load() ||
        props->connection_status_.load() != MiniRtcConnectionConnected ||
        index < 0 || index >= static_cast<int>(view.dpi_choices.size()) ||
        view.dpi_choice_display_id != props->selected_display_.load()) {
      return;
    }
    SendDisplayDpiChange(view, view.dpi_choices[static_cast<std::size_t>(index)]);
  });
  stream->on_toggle_audio([this, &view] {
    const auto& props = view.session;
    if (!props->connection_established_.load(std::memory_order_acquire)) {
      return;
    }
    if (props->audio_capture_button_pressed_)
      MuteRemoteAudio(props);
    else
      UnmuteRemoteAudio(props);
    SyncAudioPlayback();
    SaveToolbarPreference(*props, &ToolbarPreferences::audio, props->audio_capture_button_pressed_);
  });
  stream->on_toggle_host_audio([this, &view] {
    const auto& props = view.session;
    if (!props || props->closing_ || props->view_only_.load() ||
        props->connection_status_.load() != MiniRtcConnectionConnected ||
        !props->peer_) {
      return;
    }
    RemoteAction action{};
    action.type = ControlType::host_audio_command;
    {
      std::lock_guard lock(props->host_audio_status_mutex_);
      if (!props->host_audio_mute_supported_) return;
      if (++props->next_host_audio_request_id_ == 0)
        ++props->next_host_audio_request_id_;
      action.hac.mute_local_output = !props->host_audio_muted_;
      action.hac.request_id = props->next_host_audio_request_id_;
      props->host_audio_mute_failed_ = false;
    }
    const auto message = action.to_json();
    if (message.empty()) return;
    const int ret = MiniRtcSendReliableDataFrame(
        props->peer_, message.data(), message.size(),
        props->control_data_label_.c_str());
    if (ret != 0) {
      LOG_WARN("Host audio command send failed, ret={}", ret);
      std::lock_guard lock(props->host_audio_status_mutex_);
      props->host_audio_mute_failed_ = true;
    }
  });
  stream->on_toggle_microphone([this, &view] {
    if (microphone_target_ != view.session && !viewer_audio_subsystem_acquired_) {
      if (devices_.AcquireAudioSubsystem()) {
        viewer_audio_subsystem_acquired_ = true;
      }
    }
    ToggleMicrophone(view.session);
  });
  stream->on_select_file([this, &view] {
    OpenFileManager(view.session->remote_id_);
  });
  stream->on_open_port_forward([this, &view] {
    const auto& props = view.session;
    if (!props || props->closing_ || props->view_only_.load() ||
        props->connection_status_.load() != MiniRtcConnectionConnected ||
        !props->port_forward_supported_.load()) {
      return;
    }
    OpenPortForwardingWindow(props->remote_id_);
  });
#ifndef __OHOS__
  struct DropBatch {
    int x, y;
    std::vector<std::string> paths;
  };
  auto drop = [this, window = slint::ComponentWeakHandle(stream), session = view.session,
               pending = std::weak_ptr<DropBatch>{}]
      (std::optional<VideoPoint> position, std::vector<std::string> paths) mutable {
        const auto target = window.lock();
        if (!target || (*target)->get_modal_visible() || (*target)->get_fullscreen_transitioning() ||
            !session->stream_window_open_ || session->view_only_ ||
            session->closing_ ||
            session->connection_status_ != MiniRtcConnectionConnected)
          return;
        const auto& stream = *target;
        stream->invoke_pulse_file_drop_border();
        const auto local = position ? position : FileDropPosition(stream->window());
        if (!local) {
          SendDroppedFilesToDefaultDirectory(session, paths);
          return;
        }
        const float y = local->y - stream->get_video_area_top();
        if (stream->invoke_is_local_control_area(local->x, y)) return;
        std::optional<VideoPoint> point;
        {
          std::lock_guard lock(session->video_frame_mutex_);
          point = MapVideoPoint(local->x, y, stream->get_video_area_width(),
              stream->get_video_area_height(), session->video_width_, session->video_height_,
              stream->window().scale_factor(),
              NormalizeRenderScaleMode(config_center_->GetRenderScaleMode()));
        }
        const auto remote = point ? RemoteFilePoint(*session, *point) : std::nullopt;
        if (!remote) {
          // Fallback: when dropped outside a remote file manager / desktop target,
          // automatically send files to the host's default receive directory instead of rejecting.
          SendDroppedFilesToDefaultDirectory(session, paths);
          return;
        }
        const auto [screen_x, screen_y] = *remote;
        // Winit delivers one event per path. Resolve the destination once for
        // all paths in this native drop, independent of later pointer motion.
        auto batch = pending.lock();
        if (position || !batch || batch->x != screen_x || batch->y != screen_y) {
          batch = std::make_shared<DropBatch>(DropBatch{screen_x, screen_y, {}});
          if (!position) pending = batch;
          slint::invoke_from_event_loop([this, window, session, batch, position] {
            if (session->closing_ || session->view_only_ || !session->stream_window_open_ || !window.lock() ||
                FindRemoteSession(session->remote_id_) != session) return;
#ifdef _WIN32
            if (position) {
              const auto target = window.lock();
              if (!target || !ConfirmWindowsFileDrop((*target)->window().win32_hwnd(),
                      localization::Literal("发送到远端", localization_language_index_), batch->paths) ||
                  session->closing_ || session->view_only_ || !session->stream_window_open_ ||
                  session->connection_status_ != MiniRtcConnectionConnected ||
                  FindRemoteSession(session->remote_id_) != session) return;
            }
#endif
            auto fallback_paths =
                std::make_shared<std::vector<std::string>>(batch->paths);
            const auto fallback = [this, session, fallback_paths]() {
              slint::invoke_from_event_loop([this, session, fallback_paths]() {
                if (exit_ || !ui_) return;
                if (session->closing_ || session->view_only_ ||
                    FindRemoteSession(session->remote_id_) != session)
                  return;
                SendDroppedFilesToDefaultDirectory(session, *fallback_paths);
              });
            };
            if (!transfers_.CopyToPoint(session->remote_id_, std::move(batch->paths),
                                        batch->x, batch->y, fallback)) {
              fallback();
            }
          });
        }
        for (auto& path : paths) batch->paths.emplace_back(std::move(path));
      };
  stream->window().on_file_dropped([drop](const slint::SharedString& path) mutable {
    drop(std::nullopt, {std::string(path)});
  });
#ifdef _WIN32
  view.windows_file_drop = [window = slint::ComponentWeakHandle(stream), drop]
      (POINT point, std::vector<std::string> paths) mutable {
    if (const auto target = window.lock()) {
      const auto scale = (*target)->window().scale_factor();
      if (scale > 0) drop(VideoPoint{point.x / scale, point.y / scale}, std::move(paths));
    }
  };
#endif
#endif
  stream->on_toggle_stats([&view] {
    view.session->net_traffic_stats_button_pressed_ =
        !view.session->net_traffic_stats_button_pressed_;
    const bool keep_game_hud =
        view.window->get_fullscreen_enabled() &&
        !view.window->get_extended_display_mode() &&
        (view.window->get_game_mode_enabled() ||
         ConfigCenter::NormalizeGameModeHudStyle(view.window->get_game_hud_style()) !=
             ConfigCenter::kGameModeHudStyleOff);
    if (!view.session->net_traffic_stats_button_pressed_ && !keep_game_hud) {
      view.presenter.UpdateDirectScanoutStatsOverlay({});
    }
  });
  stream->on_game_hud_style_changed([this](int style) {
    const int normalized = ConfigCenter::NormalizeGameModeHudStyle(style);
    if (config_center_->SetGameModeHudStyle(normalized) != 0) {
      LOG_WARN("Could not save game mode HUD style");
    }
    for (auto& [_, other] : ui_->streams) {
      other.window->set_game_hud_style(normalized);
      if (normalized == ConfigCenter::kGameModeHudStyleOff &&
          !other.session->net_traffic_stats_button_pressed_) {
        other.presenter.UpdateDirectScanoutStatsOverlay({});
      }
    }
  });
  stream->on_change_render_sharpness_mode([this, &view](int mode) {
    const int normalized = ConfigCenter::NormalizeRenderSharpnessMode(mode);
    if (config_center_->SetRenderSharpnessMode(normalized) != 0) {
      LOG_WARN("Could not save render sharpness mode");
    }
    const RenderSharpnessMode sharpness =
        NormalizeRenderSharpnessMode(normalized);
    for (auto& [_, other] : ui_->streams) {
      other.window->set_render_sharpness_mode(normalized);
      other.presenter.SetRenderSharpnessMode(sharpness);
      for (auto& [__, display] : other.display_windows) {
        display.presenter.SetRenderSharpnessMode(sharpness);
      }
      for (auto& [__, sub] : other.remote_app_windows) {
        sub.presenter.SetRenderSharpnessMode(sharpness);
      }
    }
    RefreshStreamQualityPresetUi(view);
    if (view.session && !view.session->device_preference_key_.empty()) {
      remote_display_settings_.RememberQualityPreset(
          view.session->device_preference_key_, view.applied_quality_preset);
    }
    const char* s_labels[] = {"画面锐化：关", "画面锐化：标准", "画面锐化：文字增强"};
    ShowStreamActionToast(
        view, localization::Literal(s_labels[std::clamp(normalized, 0, 2)],
                                    localization_language_index_));
  });
  stream->on_change_render_scale_mode([this, &view](int mode) {
    const int normalized = ConfigCenter::NormalizeRenderScaleMode(mode);
    if (config_center_->SetRenderScaleMode(normalized) != 0) {
      LOG_WARN("Could not save render scale mode");
    }
    const RenderScaleMode scale_mode = NormalizeRenderScaleMode(normalized);
    for (auto& [_, other] : ui_->streams) {
      const float scale_factor =
          (std::max)(1.0f, other.window->window().scale_factor());
      other.window->set_display_scale_factor(scale_factor);
      other.window->set_render_scale_mode(normalized);
      other.presenter.SetRenderScaleMode(scale_mode);
      for (auto& [__, display] : other.display_windows) {
        const float display_scale =
            (std::max)(1.0f, display.window->window().scale_factor());
        display.window->set_display_scale_factor(display_scale);
        display.window->set_render_scale_mode(normalized);
        display.presenter.SetRenderScaleMode(scale_mode);
      }
    }
    const char* m_labels[] = {"显示缩放：铺满", "显示缩放：整数倍", "显示缩放：1:1 原始"};
    ShowStreamActionToast(
        view, localization::Literal(m_labels[std::clamp(normalized, 0, 2)],
                                    localization_language_index_));
  });
  stream->on_request_remote_app_list([this, &view] {
    const auto& props = view.session;
    if (!props || props->closing_ || props->view_only_.load() ||
        props->connection_status_.load() != MiniRtcConnectionConnected) {
      return;
    }
    view.remote_app_error_dismissed_revision = UINT64_MAX;
    RequestRemoteAppList(props->remote_id_);
  });
  stream->on_select_remote_app_window([this, &view](slint::SharedString window_id_text) {
    const auto& props = view.session;
    if (!props || props->closing_ || props->view_only_.load() ||
        props->connection_status_.load() != MiniRtcConnectionConnected) {
      return;
    }
    const auto parsed = ParseRemoteAppWindowId(window_id_text);
    if (!parsed) return;
    const auto snap = GetRemoteAppSnapshot(props->remote_id_);
    view.remote_app_closed_dismissed = false;
    view.remote_app_unsupported_dismissed = false;
    view.remote_app_error_dismissed_revision = UINT64_MAX;
    view.window->set_remote_app_picker_open(false);
    const int existing_slot = snap.FindActiveSlotForWindow(*parsed);
    if (existing_slot >= 1) {
      if (auto it = view.remote_app_windows.find(existing_slot);
          it != view.remote_app_windows.end()) {
        auto& sub_native = it->second.window->window();
        sub_native.set_minimized(false);
        it->second.window->show();
#if defined(__APPLE__)
        MacActivateWindow(sub_native.appkit_view());
#elif defined(_WIN32)
        SetForegroundWindow(sub_native.win32_hwnd());
#endif
      }
      if (snap.slots[static_cast<size_t>(existing_slot)].minimized) {
        RestoreRemoteAppWindow(props->remote_id_, *parsed, existing_slot);
      } else {
        FocusRemoteAppWindow(props->remote_id_, *parsed, existing_slot);
      }
      return;
    }
    if (snap.active && snap.state.window_id == *parsed) {
      if (snap.state.minimized) {
        RestoreRemoteAppWindow(props->remote_id_, *parsed, 0);
      } else {
        FocusRemoteAppWindow(props->remote_id_, *parsed, 0);
      }
      return;
    }
    SelectRemoteAppWindow(props->remote_id_, *parsed, 0);
  });
  stream->on_open_remote_app_in_new_window([this, &view](slint::SharedString window_id_text) {
    const auto& props = view.session;
    if (!props || props->closing_ || props->view_only_.load() ||
        props->connection_status_.load() != MiniRtcConnectionConnected) {
      return;
    }
    const auto parsed = ParseRemoteAppWindowId(window_id_text);
    if (!parsed) return;
    const auto snap = GetRemoteAppSnapshot(props->remote_id_);
    view.remote_app_closed_dismissed = false;
    view.remote_app_unsupported_dismissed = false;
    view.remote_app_error_dismissed_revision = UINT64_MAX;
    const int existing_slot = snap.FindActiveSlotForWindow(*parsed);
    if (existing_slot == 0) {
      view.window->set_remote_app_picker_open(false);
      if (snap.state.minimized) {
        RestoreRemoteAppWindow(props->remote_id_, *parsed, 0);
      } else {
        FocusRemoteAppWindow(props->remote_id_, *parsed, 0);
      }
      return;
    }
    if (existing_slot >= 1) {
      view.window->set_remote_app_picker_open(false);
      if (!view.remote_app_windows.contains(existing_slot)) {
        OpenRemoteAppSubWindow(view, existing_slot, *parsed);
      }
      if (auto it = view.remote_app_windows.find(existing_slot);
          it != view.remote_app_windows.end()) {
        auto& sub_native = it->second.window->window();
        sub_native.set_minimized(false);
        it->second.window->show();
#if defined(__APPLE__)
        MacActivateWindow(sub_native.appkit_view());
#elif defined(_WIN32)
        SetForegroundWindow(sub_native.win32_hwnd());
#endif
      }
      if (snap.slots[static_cast<size_t>(existing_slot)].minimized) {
        RestoreRemoteAppWindow(props->remote_id_, *parsed, existing_slot);
      } else {
        FocusRemoteAppWindow(props->remote_id_, *parsed, existing_slot);
      }
      return;
    }
    if (!snap.multi_app_supported || snap.max_slots <= 1) {
      view.window->set_remote_app_picker_open(false);
      SelectRemoteAppWindow(props->remote_id_, *parsed, 0);
      return;
    }
    if (!snap.active) {
      view.window->set_remote_app_picker_open(false);
      SelectRemoteAppWindow(props->remote_id_, *parsed, 0);
      return;
    }
    const int limit = (std::clamp)(snap.max_slots, 1, kMaxRemoteAppSlots);
    int free_slot = -1;
    for (int s = 1; s < limit; ++s) {
      if (!snap.slots[static_cast<size_t>(s)].active &&
          !view.remote_app_windows.contains(s)) {
        free_slot = s;
        break;
      }
    }
    if (free_slot < 1) {
      std::string msg = localization::Literal(
          "最多同时打开 {0} 个远端应用窗口。", localization_language_index_);
      if (const auto pos = msg.find("{0}"); pos != std::string::npos) {
        msg.replace(pos, 3, std::to_string(limit));
      }
      view.window->set_remote_app_status_message(UiText(msg));
      return;
    }
    view.window->set_remote_app_picker_open(false);
    if (OpenRemoteAppSubWindow(view, free_slot, *parsed)) {
      SelectRemoteAppWindow(props->remote_id_, *parsed, free_slot);
    }
  });
  stream->on_toggle_remote_app_seamless([this, &view] {
    view.remote_app_seamless_pref = !view.remote_app_seamless_pref;
    if (view.window->get_remote_app_active()) {
      ApplyRemoteAppSeamlessMode(view, view.remote_app_seamless_pref);
    }
  });
  stream->on_start_seamless_window_move([this, &view](int phase, float x, float y) {
#if defined(_WIN32)
    (void)this;
    (void)x;
    (void)y;
    if (phase == 1) {
      if (HWND hwnd = view.window->window().win32_hwnd()) {
        ReleaseCapture();
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
      }
    }
#elif defined(__APPLE__)
    (void)this;
    (void)view;
    (void)x;
    (void)y;
    if (phase == 1) StartNativeWindowDrag();
#elif defined(__linux__) && !defined(__OHOS__)
    (void)this;
    DragWindow(view.window, phase, x, y, view.drag);
#else
    (void)this;
    (void)view;
    (void)phase;
    (void)x;
    (void)y;
#endif
  });
  stream->on_request_window_resize([this, &view](int direction) {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    (void)view;
    if (!ui_ || !ui_->x11_window_resize) return;
    if (!IsValidX11ResizeDirection(direction)) return;
    if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
    StartX11WindowResize(direction, ui_->x11_focus_display, 0);
#else
    (void)this;
    (void)view;
    (void)direction;
#endif
  });
  stream->on_restore_remote_app_window([this, &view] {
    const auto& props = view.session;
    if (!props || props->closing_ || props->view_only_.load() ||
        props->connection_status_.load() != MiniRtcConnectionConnected) {
      return;
    }
    view.remote_app_error_dismissed_revision = UINT64_MAX;
    RestoreRemoteAppWindow(props->remote_id_, 0, 0);
  });
  stream->on_exit_remote_app([this, &view] {
    const auto& props = view.session;
    if (!props || props->closing_) return;
    view.window->set_remote_app_picker_open(false);
    view.window->set_remote_app_status_message("");
    view.remote_app_closed_dismissed = true;
    view.remote_app_unsupported_dismissed = true;
    view.remote_app_error_dismissed_revision =
        GetRemoteAppSnapshot(props->remote_id_).revision;
    ui_->pending_remote_app_picker_ids.erase(props->remote_id_);
    while (!view.remote_app_windows.empty()) {
      CloseRemoteAppSubWindow(view, view.remote_app_windows.begin()->first,
                              /*notify_host=*/false);
    }
    const bool was_remote_app_only = props->remote_app_only_.exchange(false);
    if (props->connection_status_.load() != MiniRtcConnectionConnected) return;
    if (IsRemoteAppSupported(props->remote_id_)) {
      ExitRemoteApp(props->remote_id_, 0, /*exit_all=*/true);
    } else if (was_remote_app_only && props->peer_) {
      bool auto_match_enabled = false;
      {
        std::lock_guard lock(props->display_resolution_mutex_);
        auto_match_enabled = props->auto_match_resolution_enabled_;
      }
      auto info = BuildHostInformation(
          true,
          auto_match_enabled
              ? std::vector<DisplayResolutionPreference>{}
              : remote_display_settings_.GetResolutions(
                    props->device_preference_key_));
      info["host_info"]["remote_app_only"] = false;
      const auto msg = info.dump();
      if (MiniRtcSendReliableDataFrame(props->peer_, msg.data(), msg.size(),
                                       props->control_data_label_.c_str()) != 0) {
        LOG_WARN("Failed to send full-desktop fallback host information");
      }
      props->received_display_ = -1;
      RequestDisplayKeyFrame(*props, props->selected_display_.load());
    }
  });
  stream->on_close_remote_app_picker([&view] {
    view.window->set_remote_app_picker_open(false);
  });
  stream->on_toggle_fullscreen([this, &view] {
#if defined(__APPLE__)
    if (IsStreamWindowFullscreenTransitioning(view.window->window().appkit_view())) return;
#endif
    EndSensitivityCapture(view);
    view.sensitivity_capture = StreamView::SensitivityCapture::Ready;
    view.ObserveWindowState();
    const bool fullscreen = !view.window->get_fullscreen_enabled();
    SetStreamFullscreen(view, fullscreen);
    SaveToolbarPreference(*view.session, &ToolbarPreferences::fullscreen, fullscreen);
  });
  stream->on_load_disconnect_lock([this, &view] {
    return remote_display_settings_.GetToolbarPreferences(view.session->device_preference_key_).lock_remote;
  });
  stream->on_save_disconnect_lock([this, &view](bool enabled) {
    SaveToolbarPreference(*view.session, &ToolbarPreferences::lock_remote, enabled);
  });
  stream->on_lock_and_disconnect([this, &view] { TryRequestDisconnectLock(view); });
  stream->on_disconnect([this, &view] {
    view.in_session_reconnect.Reset();
    const std::string pending_reconnect_id =
        std::exchange(view.reconnect_target.pending_session_id, {});
    view.reconnect_target.attempt_in_flight = false;
    view.window->set_recovery_text("");
    view.window->set_recovery_detail("");
    if (!pending_reconnect_id.empty() &&
        pending_reconnect_id != view.session->remote_id_) {
      DisconnectSession(pending_reconnect_id);
    }
    if (FindRemoteSession(view.session->remote_id_) == view.session) {
      if (view.session->extended_display_only_.load()) {
        StopExtendedDisplay(view.session->remote_id_);
      }
      DisconnectSession(view.session->remote_id_);
    }
  });
  stream->on_pointer_input([this, &view](slint::PointerEventButton button,
                                        slint::PointerEventKind kind, float x,
                                        float y) {
    if (kind == slint::PointerEventKind::Cancel) {
#ifndef __OHOS__
      view.file_drag.reset();
#endif
      // Pointer capture can end while the same window still owns the keyboard.
      if (ui_->input_display < 0 && ui_->input_remote_app_slot < 1 &&
          ui_->gallery_control_id.empty() &&
          controlled_remote_id_ == view.session->remote_id_) {
        ReleasePressedMouseButtons(view.window->get_game_mouse_active());
      }
      return;
    }
    const auto mouse_button = static_cast<int>(button);
    const bool relative = view.window->get_game_mouse_active();
#if defined(__APPLE__) || defined(_WIN32)
    if (!relative && view.window->get_fullscreen_enabled() &&
        y <= MainDirectScanoutPolicy::kTopWakeGuardPoints) {
      view.SyncPresentationModes();
    }
#endif
#if defined(_WIN32)
    if (!relative && !view.window->get_fullscreen_enabled() &&
        view.window->get_video_area_top() > 0.5f &&
        y <= MainWindowedD3D11Policy::kTitlebarHoverMarginPoints) {
      view.SyncPresentationModes();
    }
#endif
    if (view.session->extended_display_only_.load() &&
        kind == slint::PointerEventKind::Down &&
        view.session->control_mouse_ && !view.session->view_only_) {
#if defined(_WIN32)
      if (const HWND hwnd = view.window->window().win32_hwnd();
          hwnd && GetForegroundWindow() != hwnd) {
        WindowsStreamFullscreen::ActivateWindow(hwnd);
      }
#elif defined(__APPLE__)
      if (void* appkit_view = view.window->window().appkit_view();
          appkit_view && !IsStreamWindowActive(appkit_view)) {
        MacActivateWindow(appkit_view);
      }
#elif defined(__linux__) && !defined(__OHOS__)
      if (!view.window->get_window_active()) {
        view.window->set_window_active(true);
        if (auto* surface = view.window->window().wayland_surface()) {
          platform::ActivateWaylandWindow(
              view.window->window().wayland_display(), surface, {});
        }
      }
#endif
    }
    const bool accepted = AcceptStreamInput(view);
#if defined(_WIN32)
    if (accepted && !relative && kind == slint::PointerEventKind::Down &&
        button == slint::PointerEventButton::Left) {
      if (HWND hwnd = view.window->window().win32_hwnd()) {
        const float scale = (std::max)(1.0f, view.window->window().scale_factor());
        const int px = static_cast<int>(std::lround(x * scale));
        const int py = static_cast<int>(
            std::lround((view.window->get_video_area_top() + y) * scale));
        SetLocalImeAnchorPoint(hwnd, px, py);
      }
    }
#endif
    const bool remote_app_active = view.window->get_remote_app_active();
#ifndef __OHOS__
    const auto drag_position = view.sensitivity_capture == StreamView::SensitivityCapture::Active
        ? view.sensitivity_motion.Position() : VideoPoint{x, y};
    if (accepted && !remote_app_active &&
        HandleFileDrag(view, mouse_button, static_cast<int>(kind), drag_position)) return;
#endif
    bool send = false;
    if (accepted && relative) {
      if (kind == slint::PointerEventKind::Move) {
        FlushGameMouseMotion(view, false);
        return;
      }
      send = FlushGameMouseMotion(view, true);
    } else if (accepted && view.sensitivity_capture == StreamView::SensitivityCapture::Active) {
      if (kind == slint::PointerEventKind::Move) {
        FlushSensitivityCapture(view);
        return;
      }
      send = FlushSensitivityCapture(view);
    } else if (accepted) {
      send = kind == slint::PointerEventKind::Up ||
          PrepareSensitivityCapture(view, {x, y}, kind == slint::PointerEventKind::Down);
    }
    if (send) {
      SendPointerInput(mouse_button, static_cast<int>(kind), x, y,
                       view.window->get_pointer_shift(), relative);
#ifndef __OHOS__
      if (!remote_app_active && kind == slint::PointerEventKind::Down &&
          button == slint::PointerEventButton::Left &&
          !relative && !view.window->get_game_mode_enabled() && ui_->pressed_mouse_buttons.size() == 1 &&
          ui_->pressed_mouse_buttons.count(mouse_button) && transfers_.SupportsDragSources(view.session->remote_id_) &&
          SupportsFolderHitTesting() && CanUseGlobalPointerPosition()) {
        if (auto origin = RemoteFilePoint(*view.session, {ui_->pointer_x, ui_->pointer_y})) {
          view.file_drag = std::make_shared<StreamView::FileDrag>();
          view.file_drag->origin = *origin;
          view.file_drag->press = drag_position;
          keyboard_.TakeEscapePress();
        }
      }
#endif
    }
    // A down over a letterbox or an inactive window never starts a remote drag.
    if (kind == slint::PointerEventKind::Down &&
        (!accepted || !ui_->pressed_mouse_buttons.count(mouse_button))) {
      view.window->invoke_set_remote_button(button, false);
    }
  });
  stream->on_scroll_input([this, &view](float dx, float dy, float x, float y) {
    const bool relative = view.window->get_game_mouse_active();
    if (!AcceptStreamInput(view)) return;
    const bool send = relative ? FlushGameMouseMotion(view)
        : view.sensitivity_capture == StreamView::SensitivityCapture::Active
            ? FlushSensitivityCapture(view)
            : !view.WaitingForSensitivityReentry();
    if (send)
      SendScrollInput(dx, dy, x, y, view.window->get_pointer_shift(),
                      IsPreciseScrollEvent(view.window->window()), relative);
  });
  stream->on_key_input([this, &view](slint::SharedString text, bool pressed,
                              bool control, bool alt, bool shift, bool meta) {
#ifndef __OHOS__
    if (pressed && text == slint::platform::key_codes::Escape) CancelFileDrag(view, true);
#endif
    if (pressed && !shift && ((control && alt && !meta) || (meta && alt && !control)) &&
        (text == "o" || text == "O")) {
      ToggleMiniWindow(view);
      return;
    }
    if (!AcceptStreamInput(view) || !UpdateStreamKeyboardCapture(view)) return;
    SendKeyInput(std::string(text), pressed, control, alt, shift, meta);
  });
  stream->on_toggle_mini_window([this, &view] { ToggleMiniWindow(view); });
  stream->on_change_mini_window_opacity([this, &view](int opacity_percent) {
    SetMiniWindowOpacity(view, opacity_percent);
  });
  stream->on_switch_active_session([this](slint::SharedString remote_id) {
    FocusStreamSession(std::string(remote_id));
  });
  stream->on_resolve_file_conflict([this, &view](int file_id, int choice) {
    ResolveStreamFileConflict(view, static_cast<uint32_t>(file_id), choice);
  });
  stream->on_keyboard_focus_changed([this, &view](bool focused) {
    SetStreamKeyboardFocus(view, focused);
  });
  stream->on_keyboard_pointer_changed([this, &view] { UpdateStreamKeyboardCapture(view); });
}

void GuiApplication::UpdateTickInterval() {
  const auto visible = [](const auto& window) {
    return window->window().is_visible() && !window->window().is_minimized();
  };
  const bool active = exit_ || visible(ui_->main) ||
      (ui_->wall && visible(*ui_->wall)) ||
      !ui_->streams.empty() || !ui_->file_browsers.empty() ||
      !ui_->batch_operations.empty() ||
#ifndef __OHOS__
      !ui_->pending_cli_connects.empty() ||
#endif
      show_connection_status_window_ ||
      ui_->home_remote_update.open ||
      !session_cleanup_tasks_.empty() || !controller_cleanup_tasks_.empty() ||
      connection_peer_cleanup_.valid() || HasActiveSession();
  // Tray actions, instance activation and incoming LAN requests are polled here.
  const auto interval = active ? 16ms : 100ms;
  if (ui_->timer.interval() != interval)
    ui_->timer.start(slint::TimerMode::Repeated, interval, [this] { Tick(); });
}

void GuiApplication::Tick() {
#if _WIN32
  if (ui_) {
    ui_->session_end.Start();  // Retry a transient native-window creation failure.
    if (ui_->session_end.Ending()) exit_ = true;
    if (ui_->session_end.ConsumeResume()) {
      devices_.OnSystemResume();
      NotifyActivePeersNetworkChanged(true);
    }
  }
#elif defined(__APPLE__)
  if (ConsumeMacSystemWake()) {
    NotifyActivePeersNetworkChanged(true);
  }
#endif
  if (exit_) {
    UpdateTickInterval();
    BeginShutdown();
    if (ShutdownDrained()) slint::quit_event_loop();
    return;
  }
  if (ui_->proxy_check.valid() && ui_->proxy_check.wait_for(0ms) == std::future_status::ready) {
    const int code = ui_->proxy_check.get();
    ui_->ForEachMainWindow([](auto& w) { w->set_proxy_check_pending(false); });
    if (auto* window = ui_->FindWindow(ui_->proxy_check_gallery);
        window && (*window)->get_settings_open() &&
        (*window)->get_proxy_draft_version() == ui_->proxy_check_revision) {
      std::string result = (code == MiniRtcProxyWssReady ? localization::proxy_ready :
          localization::proxy_unreachable)[localization_language_index_];
      if (code > 0) result += " (CONNECT HTTP " + std::to_string(code) + ")";
      if (code == MiniRtcProxyCertificateFailed) result += " (TLS)";
      if (code == MiniRtcProxyTimeout) result += " (15 s)";
      if (code <= -1000) result += " (SOCKS5 " + std::to_string(-1000 - code) + ")";
      (*window)->set_proxy_check_result(UiText(result + " · " + ui_->proxy_check_target));
    }
  }
  PollDiagnosticExport();
#ifdef _WIN32
  PollWindowsPathDialog();
  TickLocalHost();
#endif
  TickLan();
  TickControllerTrust();
  FlushPendingMicrophoneRequests();
  TickMicrophone();
  auto& lan_dialog = ui_->Window(ui_->wall && (*ui_->wall)->get_lan_open());
  if (LanAvailable()) {
    const auto address = lan_->identity().settings().value("address", "");
    ui_->main->set_lan_listen_all(lan_->identity().listen_all());
    ui_->main->set_lan_password_pending(lan_->password_pending());
    ui_->main->set_lan_listening(lan_->listening());
    if (lan_connecting_ && lan_connecting_->authorized) {
      const auto props = FindRemoteSession(lan_connecting_->key);
      lan_dialog->set_lan_open(false);
      lan_connecting_.reset();
      if (props &&
          (props->file_browser_auto_open_ || props->port_forward_auto_open_) &&
          !props->wall_managed_) {
        connection_dialog_target_ = props->remote_id_;
        show_connection_status_window_ = true;
      }
    } else if (lan_connecting_ && lan_connecting_->closing) {
      const auto& observed = lan_connecting_->observed_host_key;
      if (!observed.empty()) {
        lan_dialog->set_lan_key_change(
            UiText(lan_expected_key_ + "\n↓\n" + observed));
        lan_dialog->set_lan_access_password("");
        lan_expected_key_ = observed;
        lan_saved_password_ = false;
        lan_error_ = "HostKeyChanged";
      }
      lan_connecting_.reset();
    }
    lan_dialog->set_lan_connecting(lan_connecting_ != nullptr);
    int retry_after = 0;
    if (lan_dialog->get_lan_open()) {
      try {
        retry_after = lan_->RetryAfter(
            std::string(lan_dialog->get_lan_remote_address()),
            lan::ParsePort(std::string(lan_dialog->get_lan_remote_port())));
      } catch (const std::exception&) {
        // An incomplete address has no cooldown; input validation handles it.
      }
    }
    lan_dialog->set_lan_retry_after(retry_after);
    if (auto password = lan_->TakeNewPassword(); !password.empty())
      ui_->main->set_lan_new_password(UiText(password));
    const auto& available_interfaces = lan_->interfaces();
    const auto previous = ui_->main->get_lan_interfaces();
    bool changed = !previous || previous->row_count() != available_interfaces.size();
    for (size_t i = 0; !changed && i < available_interfaces.size(); ++i)
      changed = std::string_view(previous->row_data(i).value()) !=
                available_interfaces[i].address;
    if (changed) {
      std::vector<slint::SharedString> addresses;
      addresses.reserve(available_interfaces.size());
      std::vector<slint::SharedString> labels;
      labels.reserve(available_interfaces.size());
      for (const auto& network_interface : available_interfaces) {
        const auto& ip = network_interface.address;
        addresses.push_back(UiText(ip));
        labels.push_back(
            UiText(ip.find(':') == std::string::npos ? ip : "[" + ip + "]"));
      }
      ui_->main->set_lan_interface_labels(
          std::make_shared<slint::VectorModel<slint::SharedString>>(
              std::move(labels)));
      ui_->main->set_lan_interfaces(
          std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(addresses)));
    }
    // Keep the current displayed address while it remains available, including
    // when a previously missing preferred address returns during a port edit.
    const auto previous_address = std::string(ui_->main->get_lan_listener_ip());
    auto display_address = previous_address.empty() ? address : previous_address;
    int interface_index = -1;
    for (size_t i = 0; i < available_interfaces.size(); ++i)
      if (available_interfaces[i].address == display_address) {
        interface_index = static_cast<int>(i);
        break;
      }
    if (interface_index < 0) {
      interface_index = available_interfaces.empty() ? -1 : 0;
      display_address = interface_index == 0
          ? available_interfaces.front().address : "";
    }
    const auto port =
        UiText(std::to_string(lan_->PortFor(display_address)));
    if (previous_address != display_address) {
      // A disappearing address must not transfer its unfinished port edit to
      // another interface. Explicit selection commits the old edit first.
      if (!previous_address.empty() && ui_->main->get_lan_port_dirty()) {
        ui_->main->set_lan_access_warning_endpoint(UiText(previous_address));
        ui_->main->set_lan_access_warning("Selected LAN interface is unavailable");
      }
      ui_->main->set_lan_port_dirty(false);
      ui_->main->set_lan_endpoint_error("");
      ui_->main->set_lan_local_port(port);
    }
    ui_->main->set_lan_listener_ip(UiText(display_address));
    ui_->main->set_lan_listener_ipv6(display_address.find(':') !=
                                     std::string::npos);
    ui_->main->set_lan_listener_port(port);
    ui_->main->set_lan_interface_index(interface_index);
    ui_->main->set_lan_interface_draft_index(interface_index);
    if (!ui_->main->get_lan_port_editing() && !ui_->main->get_lan_port_dirty())
      ui_->main->set_lan_local_port(port);
    ui_->main->set_lan_listener_error(UiText(
        display_address.empty() && !lan_->identity().listen_all()
                                ? "Selected LAN interface is unavailable"
                                : lan_->ListenerError(display_address)));
    // Show failures one address at a time, without interrupting edits or another
    // dialog. A working listener must not clear another address's error.
    if (ui_->main->get_lan_mode() && ui_->main->get_can_show_release_welcome() &&
        !ui_->main->get_lan_port_editing() && !ui_->main->get_lan_port_dirty()) {
      if (auto issue = lan_->TakeListenerWarning()) {
        ui_->main->set_lan_access_warning_endpoint(
            UiText(lan::FormatEndpoint(issue->address, issue->port)));
        ui_->main->set_lan_access_warning(UiText(issue->error));
      }
    }
  }
  const auto lan_message = lan_error_.rfind("ConnectionFailed", 0) == 0
                               ? std::string("ConnectionFailed")
                               : lan_error_;
  lan_dialog->set_lan_message(UiText(lan_message));
  HandleSessionCleanup();
  HandlePasswordChangeResult();
  HandleCredentialRecovery();
  TickServerSwitch();
#if CROSSDESK_HAS_DEVICE_CLI
  TickDeviceCli();
#endif
  if (!HasRegistration() && (managed_host_frontend_ || IdConnectionsAllowed())) {
    signal_connection_indicator_.Reset();
    CreateConnectionPeer();
  }
  TickSignalReconnect();
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().Poll(
      signal_connected_.load(),
      [this](const std::string& password) { RequestPasswordChange(password); },
      [this] {
        const auto password = GenerateRandomPassword(password_saved_);
        if (password) RequestPasswordChange(*password);
        else HeadlessConsole::Instance().NotifyKey("console_random_failed");
      },
      [this] { exit_ = true; });
#endif

  auto clipboard_update = ClipboardController::LocalUpdate::Poll;
  SDL_Event event;
#if defined(__APPLE__)
  // Slint's winit backend owns the macOS AppKit event loop. SDL_PollEvent()
  // implicitly pumps Cocoa events, so calling it from this Slint timer would
  // re-enter winit's event handler and abort the process. Only drain events
  // that are already in SDL's queue; clipboard changes are polled below and
  // tray/window actions use direct Slint callbacks on macOS.
  while (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_EVENT_FIRST,
                        SDL_EVENT_LAST) > 0) {
#else
  while (SDL_PollEvent(&event)) {
#endif
    if (event.type == SDL_EVENT_QUIT) {
      exit_ = true;
#ifndef __OHOS__
#ifdef _WIN32
    } else if (event.type == SDL_EVENT_AUDIO_DEVICE_ADDED) {
      RefreshVbCableEndpoint();
      if (event.adevice.recording) session_microphone_defaults_.Refresh();
      else RecoverVbCablePlaybackDefaults();
#endif
    } else if (event.type == SDL_EVENT_AUDIO_DEVICE_REMOVED) {
#ifdef _WIN32
      RefreshVbCableEndpoint();
#endif
      HandleMicrophoneDeviceRemoved(event.adevice.which);
#endif
    } else if (event.type == SDL_EVENT_CLIPBOARD_UPDATE) {
#ifdef __OHOS__
      // Harmony's pasteboard reports content changes without an SDL owner.
      clipboard_update = ClipboardController::LocalUpdate::ExternalChange;
#else
      if (!event.clipboard.owner)
        clipboard_update = ClipboardController::LocalUpdate::ExternalChange;
      else if (clipboard_update == ClipboardController::LocalUpdate::Poll)
        clipboard_update = ClipboardController::LocalUpdate::Check;
#endif
    }
  }
  // Focus can change before the clipboard notification from the other app.
  SyncGalleryInputFocus();
  clipboard_.HandleLocalUpdate(clipboard_update);
  clipboard_.ApplyPendingRemoteText();
  ProcessAutomationRequests();
#ifndef __OHOS__
  std::string activation_token;
  bool activation_requested = false;
  if (ui_->activation_receiver) {
    platform::InstanceActivationRequest activation_request;
    while (ui_->activation_receiver->TakeRequest(activation_request)) {
      activation_requested = true;
      if (!activation_request.activation_token.empty()) {
        activation_token = activation_request.activation_token;
      }
      if (activation_request.HasConnectRequest()) {
        EnqueueCliConnectRequest(std::move(activation_request));
      }
    }
  }
#ifdef __APPLE__
  if (ui_->tray) {
    // Winit has finished ordering pre-existing windows by the first Slint tick.
    ui_->tray->CreatePendingStatusItem();
    const auto reopen = ui_->tray->TakeReopenRequest();
    if (reopen == MacTray::ReopenRequest::MainWindow) activation_requested = true;
    if (reopen == MacTray::ReopenRequest::Dock && !activation_requested)
      ShowWindowForDockReopen();
  }
#endif
  if (activation_requested) ShowMainWindow(activation_token);
  ProcessPendingCliConnects();
#endif
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  if (ui_->main_activation_attempts > 0) {
    --ui_->main_activation_attempts;
    const auto& window = ui_->main->window();
    if (window.wayland_surface()) {
      if (platform::ActivateWaylandWindow(window.wayland_display(),
              window.wayland_surface(), ui_->main_activation_token))
        ui_->main_activation_attempts = 0;
    } else {
      if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
      if (X11ActivateWindow(ui_->x11_focus_display, "CrossDeck"))
        ui_->main_activation_attempts = 0;
    }
    if (ui_->main_activation_attempts == 0) ui_->main_activation_token.clear();
  }
  if (ui_->tray) {
    ui_->tray->ProcessEvents();
  }
#elif defined(_WIN32)
  if (ui_->tray) {
    ui_->tray->ProcessEvents();
  }
#endif
  if (ui_->login_launch_tray.pending()) {
    bool tray_ready_now = false;
#if defined(_WIN32) || defined(__APPLE__)
    tray_ready_now = ui_->tray && ui_->tray->IsReady();
#endif
    const auto poll_time = std::chrono::steady_clock::now();
    if (ui_->login_launch_tray.Poll(poll_time, tray_ready_now) ==
        LoginLaunchTrayPolicy::Action::kRetryMinimizeToTray) {
      if (ui_->login_launch_tray.CompleteRetry(MinimizeMainWindowToTray(),
                                               poll_time) ==
          LoginLaunchTrayPolicy::Action::kShowMainWindow) {
        LOG_WARN(
            "System tray did not become ready during login startup; showing "
            "main window");
        PresentInitialMainWindow();
      }
    }
  }
  const auto now = std::chrono::steady_clock::now();

  if (!unattended_host_ && now - ui_->system_proxy_checked >= 30s) {
    ui_->system_proxy_checked = now;
    const auto active = config_center_->GetProxySettings();
    if (active.mode == ProxyMode::System && !HasActiveSession() && !config_center_->IsIpDirectOnly()
#ifdef _WIN32
        && (!managed_host_frontend_ || (pending_local_config_.is_null() && !local_host_status_.config_dirty))
#endif
        ) {
      const auto current = FixedSystemProxy();
      if (current && *current != active.url &&
          config_center_->SetProxySettings({ProxyMode::System, *current}) == 0) {
        if (PublishSharedIdentity(true)) ApplySettingsFromConfig(true);
        else config_center_->SetProxySettings(active);
      }
    }
  }
  if (now - last_rejoin_check_time_ >= 1s) {
    last_rejoin_check_time_ = now;
    PollPendingIdJoins();
    if (need_to_rejoin_) HandlePendingRejoins();
  }

#ifdef __APPLE__
  if (!ui_->keychain_preparation_started && ui_->main->window().is_visible() &&
      !ui_->main->window().is_minimized()) {
    ui_->keychain_preparation_started = true;
    std::vector<std::string> remembered;
    for (const auto& [_, record] : recent_connections_)
      if (record.remember_password && record.controller_id.empty()) remembered.push_back(record.remote_id);
    ui_->keychain_preparation = std::async(std::launch::async,
        [store = thumbnail_, cache = cache_path_, ids = std::move(remembered)] {
          return store->PrepareMacKeychain(cache, ids);
        });
  }
  if (ui_->keychain_preparation.valid() && ui_->keychain_preparation.wait_for(0ms) ==
      std::future_status::ready && ui_->keychain_preparation.get())
    reload_recent_connections_ = true;
#endif
  const bool was_reloading_recent_connections = reload_recent_connections_;
  HandleRecentConnections();
  if (was_reloading_recent_connections && !reload_recent_connections_) {
    ui_->recent_model_signature.clear();
    ui_->recent_preview_images.clear();
  }
  HandleConnectionStatusChange();
  HandlePendingPresenceProbe();
  HandlePresenceProbeTimeout();
  HandlePrivacy();
  if (privacy_settings_changed_) {
    ui_->ForEachMainWindow([this](auto& window) {
      window->set_privacy_local_unlock_allowed(config_center_->IsPrivacyLocalUnlockAllowed());
    });
    privacy_settings_changed_ = false;
  }
  HandleScreenLock();
  HandleWindowsServiceIntegration();
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  SyncXWaylandWindowActivation();
#else
  SyncStreamKeyboardFocus();
#endif
  auto* focused_stream = focus_on_stream_window_ ? FindStreamView(controlled_remote_id_) : nullptr;
#ifdef _WIN32
  // Another window may receive the up after taking mouse capture without
  // changing keyboard focus. Repair only buttons confirmed physically up.
  using Button = slint::PointerEventButton;
  const auto recover_release = [&](Button button, int vk) {
    const int id = static_cast<int>(button);
    if (!ui_->pressed_mouse_buttons.count(id) || GetCapture() ||
        GetAsyncKeyState(vk) < 0 || !IsDesktopReceivingInput(GetThreadDesktop(GetCurrentThreadId())))
      return;
    const bool main_stream =
        focused_stream && ui_->input_display < 0 && ui_->input_remote_app_slot < 1;
    FlushPointerMove();
    ReleasePressedMouseButtons(main_stream && focused_stream->window->get_game_mouse_active(), id);
    if (main_stream) focused_stream->window->invoke_set_remote_button(button, false);
  };
  if (!ui_->pressed_mouse_buttons.empty()) {
    recover_release(Button::Right, GetSystemMetrics(SM_SWAPBUTTON) ? VK_LBUTTON : VK_RBUTTON);
    recover_release(Button::Back, VK_XBUTTON1);
    recover_release(Button::Forward, VK_XBUTTON2);
  }
#endif
  if (focused_stream) {
    UpdateStreamKeyboardCapture(*focused_stream);
#ifndef __OHOS__
    const auto& drag = focused_stream->file_drag;
    if (drag && ((drag->drop_target.valid() && now >= drag->release_deadline) ||
        (focused_stream->sensitivity_capture != StreamView::SensitivityCapture::Active &&
         keyboard_.TakeEscapePress()))) CancelFileDrag(*focused_stream, true);
#endif
  }
#ifdef __APPLE__
  else {
    SetMacMouseCoalescingDisabled(false);
  }
#endif
#ifdef _WIN32
  {
    bool viewer_active = false;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      viewer_active = std::any_of(
          remote_sessions_.begin(), remote_sessions_.end(),
          [](const auto& entry) {
            const auto& session = entry.second;
            return session && !session->closing_ &&
                   (session->connection_status_ == MiniRtcConnectionConnecting ||
                    session->connection_status_ == MiniRtcConnectionConnected);
          });
    }
    ui_->SetViewerTimerPeriodActive(viewer_active);
  }
#endif
  if (devices_.TakeFullscreenToggle() && focused_stream && ui_->gallery_control_id.empty()) {
    if (ui_->input_remote_app_slot >= 1) {
      if (auto it = focused_stream->remote_app_windows.find(ui_->input_remote_app_slot);
          it != focused_stream->remote_app_windows.end()) {
        it->second.window->invoke_toggle_fullscreen();
      }
    } else if (ui_->input_display < 0) {
      focused_stream->window->invoke_toggle_fullscreen();
    } else if (auto it = focused_stream->display_windows.find(ui_->input_display);
               it != focused_stream->display_windows.end()) {
      it->second.window->invoke_toggle_fullscreen();
    }
  }
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  MappedTypingKeys mapped_keys;
  const auto layout = start_keyboard_capturer_ ? CurrentKeyboardLayoutMode(mapped_keys)
                                               : KeyboardLayoutMode::Physical;
  devices_.SetKeyboardLayoutMode(layout, mapped_keys);
#endif
  keyboard_.FlushPendingPaste();
  devices_.UpdateInteractions(WindowFullscreenKeyDown(),
                              !ui_->gallery_control_id.empty() && !controlled_remote_id_.empty() &&
                                  !ui_->gallery_transition.Active());
  if (devices_.TakeLocalMuteFailure()) {
    if (!HandleLocalAudioMuteFailure()) {
      ui_->main->set_offline_warning(UiText(localization::mute_local_audio_failed[localization_language_index_]));
    }
  }
  if (!ui_->cursor_share_timer.running()) {
    ShareLocalCursorState();
  }

  CloseDisconnectedSessions();
  TickRemoteUpdateReconnect();
  UpdateLocalization();
  SyncHomeRemoteUpdateDialog();
  SyncMainWindow();
  SyncGallery();
  SyncFileTransferSessions();
  SyncPortForwardingSessions();
  SyncConnectionDialog();
  SyncPlatformDialogs();
  // A background or obstructed launch must not consume the first presentation.
  if (ui_->main->get_release_welcome_pending() &&
      ui_->main->window().is_visible() &&
      !ui_->main->window().is_minimized() &&
      ui_->main->get_can_show_release_welcome() &&
      !ui_->file_dialog_open && !HasActiveSession()) {
    ui_->main->set_release_welcome_open(true);
    ui_->main->set_release_welcome_pending(false);
    if (config_center_->SetLastPresentedRelease(CROSSDESK_VERSION) != 0) {
      LOG_WARN("Could not persist the displayed release version");
    }
  }
  SyncStreamWindows();
  SyncGamepadCapture();
  SyncSessionVideoStats();
  UpdateVideoFrameScheduler();
  SyncIncomingControllers();
  SyncTrustedDevices();
  for (auto it = ui_->file_browsers.begin(); it != ui_->file_browsers.end();) {
    if (!it->second->Tick()) it = ui_->file_browsers.erase(it);
    else {
      const auto props = FindRemoteSession(it->first);
      it->second->SetCanOpenDesktop(
          props && !props->closing_ && !props->stream_window_open_);
      it->second->SetCanOpenPortForward(
          props && !props->closing_ && !props->view_only_.load() &&
          props->connection_status_.load() == MiniRtcConnectionConnected &&
          props->port_forward_supported_.load());
      if (it->second->Visible())
        it->second->SetPeerName(SessionDisplayName(it->first));
      ++it;
    }
  }
  SyncClipboardNotification();
  SyncFileTransferNotifications();
  // Process queued connection requests and transfer updates before deciding
  // whether an automatic installation can start or commit on this tick.
  PollUpdateCheck();
  TickIdleMemoryMaintenance();
#if defined(__APPLE__)
  // Native hide/show may complete after its callback. Re-evaluate after all
  // session windows have been synchronized, including the last session close.
  if (ui_->tray) ui_->tray->SyncDockVisibility();
#endif
  UpdateTickInterval();
}

#if CROSSDESK_HAS_UPDATER
bool GuiApplication::IdleForUpdate() {
  if (updater_ && updater_->remote_update_active()) return false;
  if (exit_ || server_switching_ || lan_connecting_ || show_connection_status_window_ ||
      !ui_->batch_operations.empty() || ui_->transfers_pending || ui_->file_dialog_open ||
      ui_->diagnostic_export.valid() || !session_cleanup_tasks_.empty() ||
      !controller_cleanup_tasks_.empty() || connection_peer_cleanup_.valid() ||
      SessionWorkPending()) return false;
  bool dialog_open = false;
  ui_->ForEachMainWindow([&](auto& window) {
    if (window->get_settings_open() || window->get_update_confirm_open() ||
        window->get_connection_dialog_open() || window->get_lan_open() ||
        window->get_home_remote_update_open() ||
        window->get_extended_display_connect_open())
      dialog_open = true;
  });
  if (dialog_open) return false;
  {
    std::shared_lock lock(connection_status_mutex_);
    for (const auto& [_, status] : connection_status_)
      if (status == MiniRtcConnectionGathering) return false;
  }
#ifdef _WIN32
  // The background host can own a connection that has no GUI mirror yet.
  if (managed_host_frontend_ &&
      (!local_host_ || !local_host_->Connected() || !local_status_deadline_ ||
       !local_host_status_.values.value("update_idle", false))) return false;
#endif
  const auto clipboard = clipboard_.NotificationSnapshot();
  return !clipboard || clipboard->transfer.status != file_transfer::ReceiveStatus::Receiving;
}
#endif

void GuiApplication::PollUpdateCheck() {
  HandleHostRemoteUpdateCommands();
  const bool checked = update_checker_->Poll();
#if CROSSDESK_HAS_UPDATER
  if (!exit_ && !IsPortableBuild()) {
    static std::chrono::steady_clock::time_point last_shutdown_signal_check{};
    const auto now = std::chrono::steady_clock::now();
    if (last_shutdown_signal_check == std::chrono::steady_clock::time_point{} ||
        now - last_shutdown_signal_check >= 250ms) {
      last_shutdown_signal_check = now;
      if (CheckUpdateShutdownSignaled()) {
        LOG_INFO(
            "Update shutdown signal detected in main loop; exiting GUI "
            "gracefully for update installation");
        exit_ = true;
        BeginShutdown();
        return;
      }
    }
  }
  if (updater_) {
    // The event loop is running and initialization has completed.
    static bool startup_confirmed = false;
    if (!startup_confirmed) {
      updater_->ConfirmStartup();
      startup_confirmed = true;
    }
    if (updater_->PollRemoteUpdate()) {
      exit_ = true;
      BeginShutdown();
      return;
    }
    const auto& latest = update_checker_->latest();
    const bool can_install = update_checker_->update_available() && latest &&
        updater_->Available(latest->update_envelope, latest->version);
    const bool install = updater::Controller::kSupportsIdleInstall && can_install &&
        config_center_->AutoInstallUpdates() &&
        (update_checker_->status() == UpdateChecker::Status::Available ||
         updater_->installing_when_idle());
    const bool scheduled = updater_->ScheduleAutomatic(
        can_install ? &latest->update_envelope : nullptr,
        {config_center_->AutoDownloadUpdates(), install, install && IdleForUpdate(),
         ui_->main->get_update_confirm_open() ||
             (ui_->wall && (*ui_->wall)->get_update_confirm_open()),
         config_center_->GetUpdateMirror(),
         update_checker_->last_effective_mirror()},
        [this] { return config_center_->GetUpdateProxy(); });
    bool allow_commit = true;
#ifdef _WIN32
    // Wait for the service host to observe the maintenance lock. It cannot
    // take new connections while the GUI exits and Windows requests UAC.
    if (updater_->installing_when_idle() && managed_host_frontend_)
      allow_commit = local_host_status_.values.value("update_maintenance", false);
#endif
    if (updater_->Poll(allow_commit)) {
      exit_ = true;
      BeginShutdown();
      return;
    }
    const bool retrying = updater_->state() == updater::Controller::State::WaitingToRetry;
    const bool failed = updater_->state() == updater::Controller::State::Failed;
    const int language = localization::detail::ClampLanguageIndex(localization_language_index_);
    const int progress = updater_->progress();
    auto download_state = ui::UpdateDownloadState::Idle;
    std::string status;
    if (updater_->downloading_in_background() ||
        (updater_->installing_when_idle() && updater_->state() == updater::Controller::State::Downloading)) {
      download_state = ui::UpdateDownloadState::Downloading;
      status = localization::update_downloading[language] + " " + std::to_string(progress) + "%";
    } else if (updater_->busy()) {
      status = localization::update_preparing[language];
      if (updater_->state() == updater::Controller::State::Downloading)
        status += " " + std::to_string(progress) + "%";
    } else if (updater_->state() == updater::Controller::State::Downloaded && can_install) {
      // Receiving 100% of the bytes is not sufficient. The worker must have
      // verified and published the package before offering installation.
      download_state = ui::UpdateDownloadState::Downloaded;
      status = localization::update_downloaded[language];
      if (scheduled) status += " " + localization::auto_install_updates_hint[language];
    } else if (scheduled) {
      status = localization::auto_install_updates_hint[language];
    } else if (retrying) {
      status = localization::update_download_retry[language] + "\n" + updater_->error();
    } else if (failed) {
      status = (can_install ? localization::update_install_failed[language]
                            : localization::update_install_failed_manual[language]) +
               "\n" + updater_->error();
    }
    ui_->ForEachMainWindow([&](auto& main) {
      if (checked && (!can_install || ui_->confirming_update != latest->update_envelope))
        main->set_update_confirm_open(false);
      main->set_update_download_progress(progress);
      main->set_update_download_state(download_state);
      main->set_update_install_available(can_install);
      main->set_update_install_busy(updater_->busy());
      main->set_update_install_failed(failed || retrying);
      main->set_update_install_status(UiText(status));
    });
  }
#endif
  // The first tick runs after show()/event-loop startup. Poll never waits for
  // networking and all application/model changes remain on this UI thread.
  if (!checked ||
      (update_checker_->status() != UpdateChecker::Status::Available &&
       update_checker_->status() != UpdateChecker::Status::UpToDate)) {
    return;
  }
  const auto& info = *update_checker_->latest();
  latest_version_ = "v" + info.version;
  release_name_ = info.release_name;
  release_notes_ = info.release_notes;
  release_date_ = info.release_date;
  update_available_ = update_checker_->update_available();
  std::vector<ui::ReleaseNoteBlock> blocks;
  for (const auto& parsed : release_notes_text::Parse(release_notes_)) {
    ui::ReleaseNoteBlock block;
    block.content = parsed.content;
    block.section_gap = parsed.section_gap;
    blocks.push_back(std::move(block));
  }
  ui_->release_note_blocks_model->set_vector(std::move(blocks));
}

void GuiApplication::ShareLocalCursorState() {
  constexpr auto kCursorEchoSuppressionInterval = 300ms;
  constexpr auto kCursorStateHeartbeatInterval = 500ms;
  constexpr auto kCursorInteractiveWindow = 500ms;
  constexpr float kCursorPositionEpsilon = 0.00005f;

  struct Controller {
    std::string id;
    uint64_t epoch;
    bool supports_bitmap;
  };
  std::vector<Controller> connected_controllers;
  std::vector<std::string> connected_controller_ids;
  {
    std::shared_lock lock(connection_status_mutex_);
    connected_controllers.reserve(connection_status_.size());
    connected_controller_ids.reserve(connection_status_.size());
    for (const auto& [remote_id, status] : connection_status_) {
      if (UsesHostMirror(remote_id)) continue;
      if (status == MiniRtcConnectionConnected) {
        const auto epoch = controller_connection_epochs_.find(remote_id);
        if (epoch != controller_connection_epochs_.end()) {
          connected_controllers.push_back({remote_id, epoch->second,
                                           cursor_image_controllers_.contains(remote_id)});
          connected_controller_ids.push_back(remote_id);
        }
      }
    }
  }
  if (!is_server_mode_ || connected_controllers.empty()) {
    cursor_delivery_states_.clear();
    if (ui_ && ui_->cursor_share_timer.running()) {
      ui_->cursor_share_timer.stop();
    }
    return;
  }

  const int capture_rate =
      preview_subscriptions_.CaptureFrameRate(connected_controller_ids);
  const auto cursor_position_share_interval =
      capture_rate > 60
          ? std::chrono::milliseconds(
                std::clamp(1000 / capture_rate - 1, 7, 15))
          : 16ms;

  CursorState sampled{};
  std::shared_ptr<const CapturedCursorImage> bitmap;
  const bool needs_bitmap = std::any_of(connected_controllers.begin(), connected_controllers.end(),
                                       [](const auto& controller) { return controller.supports_bitmap; });
  const bool sample_ok = cursor_state_provider_.Sample(
      devices_.display_info_list(), selected_display_, &sampled, needs_bitmap ? &bitmap : nullptr);
  if (!sample_ok) {
    sampled.render_mode = CursorRenderMode::unknown;
    if (sampled.hidden_reason == CursorHiddenReason::unspecified) {
      sampled.hidden_reason = CursorHiddenReason::sampling_failed;
    }
  } else if (sampled.render_mode == CursorRenderMode::legacy) {
    // Providers without platform-specific presentation metadata only need to
    // sample visible/shape; normalize that common case once for every peer.
    sampled.render_mode = sampled.visible ? CursorRenderMode::separate
                                          : CursorRenderMode::hidden;
    sampled.hidden_reason = sampled.visible ? CursorHiddenReason::unspecified
                                            : CursorHiddenReason::system_hidden;
  }

  const std::string* encoded_image = nullptr;
  if (sample_ok && sampled.visible && sampled.render_mode == CursorRenderMode::separate && bitmap) {
    if (last_captured_cursor_image_ != bitmap) {
      last_captured_cursor_image_ = bitmap;
      last_captured_cursor_image_id_ = CursorImageId(*bitmap);
    }
    const auto id = last_captured_cursor_image_id_;
    if (!encoded_cursor_images_.Touch(id))
      encoded_cursor_images_.Insert(id, EncodeCursorImage(*bitmap, id));
    encoded_image = encoded_cursor_images_.Find(id);
    if (!encoded_image->empty()) sampled.image_id = id;
  }

  const auto now = std::chrono::steady_clock::now();

  std::unordered_map<std::string, std::chrono::steady_clock::time_point>
      last_input_times;
  bool recently_interactive = false;
  {
    std::lock_guard lock(remote_pointer_input_mutex_);
    for (const auto& controller : connected_controllers) {
      const auto& remote_id = controller.id;
      const auto input_it = last_remote_pointer_input_time_.find(remote_id);
      if (input_it != last_remote_pointer_input_time_.end()) {
        last_input_times.emplace(remote_id, input_it->second);
        if (input_it->second != std::chrono::steady_clock::time_point{} &&
            now - input_it->second < kCursorInteractiveWindow) {
          recently_interactive = true;
        }
      }
    }
  }
  if (ui_ && !exit_) {
    // Track high-refresh capture rates and active pointer interaction with an
    // 8-12 ms cadence for fast cursor shape transitions without flooding the
    // network (unchanged cursor states transmit nothing until heartbeat).
    const auto poll_interval =
        capture_rate > 60
            ? std::chrono::milliseconds(std::clamp(1000 / capture_rate, 8, 12))
            : (recently_interactive ? 8ms : 16ms);
    if (!ui_->cursor_share_timer.running() ||
        ui_->cursor_share_timer.interval() != poll_interval) {
      ui_->cursor_share_timer.start(slint::TimerMode::Repeated, poll_interval,
                                    [this] { ShareLocalCursorState(); });
    }
  }

  std::unordered_set<std::string> connected_ids;
  for (const auto& controller : connected_controllers) connected_ids.insert(controller.id);
  std::erase_if(cursor_delivery_states_, [&](const auto& entry) {
    return connected_ids.find(entry.first) == connected_ids.end();
  });

  struct CursorRecipient {
    std::string remote_id;
    bool include_position = true;
    uint64_t image_id = 0;
    CursorState sampled{};
    int remote_app_slot = -1;
  };
  const auto& host_displays = devices_.display_info_list();
  std::vector<CursorRecipient> recipients;
  for (const auto& [remote_id, epoch, supports_bitmap] : connected_controllers) {
    auto& delivery = cursor_delivery_states_[remote_id];
    if (delivery.connection_epoch != epoch) {
      delivery = {};
      delivery.connection_epoch = epoch;
    }
    const auto input_it = last_input_times.find(remote_id);
    const bool suppress_position =
        input_it != last_input_times.end() &&
        input_it->second != std::chrono::steady_clock::time_point{} &&
        now - input_it->second < kCursorEchoSuppressionInterval;
    delivery.feedback_pending =
        delivery.feedback_pending || suppress_position;

    CursorState peer_sampled = sampled;
    int peer_remote_app_slot = -1;
    if (sample_ok) {
      RemapCursorStateForController(remote_id, host_displays, &peer_sampled,
                                    &peer_remote_app_slot);
    }

    const auto image_id = supports_bitmap ? peer_sampled.image_id : 0;
    const CursorState& previous = delivery.last_sent;
    const bool shape_changed =
        image_id != previous.image_id ||
        !delivery.has_sent || peer_sampled.render_mode != previous.render_mode ||
        peer_sampled.hidden_reason != previous.hidden_reason ||
        (sample_ok &&
         (peer_sampled.visible != previous.visible || peer_sampled.shape != previous.shape ||
          std::abs(peer_sampled.visual_offset_x - previous.visual_offset_x) >
              kCursorPositionEpsilon ||
          std::abs(peer_sampled.visual_offset_y - previous.visual_offset_y) >
              kCursorPositionEpsilon));
    // Preserve sub-point cursor motion. At 10x client zoom, the old roughly
    // one-logical-pixel threshold became several visible phone points.
    const bool position_changed =
        sample_ok &&
        (!delivery.has_sent || peer_sampled.position_valid != previous.position_valid ||
         peer_sampled.display_id != previous.display_id ||
         peer_remote_app_slot != delivery.last_sent_remote_app_slot ||
         (peer_sampled.position_valid && previous.position_valid &&
          (std::abs(peer_sampled.x - previous.x) > kCursorPositionEpsilon ||
           std::abs(peer_sampled.y - previous.y) > kCursorPositionEpsilon)));
    const bool position_update_due =
        position_changed &&
        (delivery.last_sent_time.time_since_epoch().count() == 0 ||
         now - delivery.last_sent_time >= cursor_position_share_interval);
    const bool heartbeat_due =
        delivery.last_sent_time.time_since_epoch().count() == 0 ||
        now - delivery.last_sent_time >= kCursorStateHeartbeatInterval;
    // Position feedback waits for a good sample and the echo-suppression
    // interval. Appearance changes and heartbeats are independent of both.
    const bool include_position = sample_ok && !suppress_position;
    if (shape_changed || heartbeat_due ||
        (include_position && (delivery.feedback_pending || position_update_due))) {
      recipients.push_back(
          {remote_id, include_position, image_id, peer_sampled, peer_remote_app_slot});
    }
  }
  if (recipients.empty()) return;

  const uint32_t seq = ++cursor_state_sequence_;
  for (const auto& recipient : recipients) {
    auto& delivery = cursor_delivery_states_[recipient.remote_id];
    CursorState outgoing = recipient.sampled;
    outgoing.seq = seq;
    outgoing.image_id = recipient.image_id;
    if (!sample_ok) {
      // Explicitly report unknown to new receivers, but retain the last
      // presentation for peers that only understand visible/shape.
      outgoing = delivery.has_sent ? delivery.last_sent : CursorState{};
      if (!delivery.has_sent) {
        outgoing.visible = true;
        outgoing.shape = RemoteCursorShape::default_cursor;
      }
      outgoing.seq = seq;
      outgoing.image_id = 0;
      outgoing.render_mode = sampled.render_mode;
      outgoing.hidden_reason = sampled.hidden_reason;
    }
    outgoing.position_update = recipient.include_position;
    if (!recipient.include_position) {
      // Keep legacy receivers at their last acknowledged position as well.
      // New receivers honor position_update=false and leave their optimistic
      // local position untouched.
      outgoing.position_valid =
          delivery.has_sent && delivery.last_sent.position_valid;
      outgoing.x = delivery.has_sent ? delivery.last_sent.x : 0.5f;
      outgoing.y = delivery.has_sent ? delivery.last_sent.y : 0.5f;
      outgoing.display_id = delivery.has_sent
                                ? delivery.last_sent.display_id
                                : -1;
    }

    if (outgoing.image_id != 0 && !delivery.sent_images.Find(outgoing.image_id)) {
      const int result = SendControllerData(recipient.remote_id, encoded_image->data(),
                                            encoded_image->size(), kCursorImageStream);
      if (result == 0) {
        delivery.sent_images.Insert(outgoing.image_id, true);
        LOG_DEBUG("Sent cursor image: id={}, bytes={}", outgoing.image_id, encoded_image->size());
      } else {
        LOG_WARN("Send cursor image failed, ret={}", result);
        outgoing.image_id = 0;
      }
    }

    RemoteAction action{};
    action.type = ControlType::cursor_state;
    action.cs = outgoing;
    action.remote_app_slot = recipient.remote_app_slot;
    const std::string message = action.to_json();
    const int result = SendControllerData(recipient.remote_id, message.c_str(),
                                          message.size(), mouse_label_.c_str());
    if (result != 0) {
      LOG_WARN("Send cursor state failed, ret={}", result);
      continue;
    }

    if (!delivery.has_sent ||
        delivery.last_sent.render_mode != outgoing.render_mode ||
        delivery.last_sent.hidden_reason != outgoing.hidden_reason) {
      LOG_INFO("Send cursor presentation: mode={}, reason={}",
               static_cast<int>(outgoing.render_mode),
               static_cast<int>(outgoing.hidden_reason));
    }
    delivery.last_sent = outgoing;
    delivery.last_sent_remote_app_slot = recipient.remote_app_slot;
    delivery.has_sent = true;
    if (recipient.include_position) {
      delivery.feedback_pending = false;
    }
    delivery.last_sent_time = now;
  }
}

void GuiApplication::ManageInvite(bool direct, const std::string& operation, int minutes, int uses) {
  if (operation == "issue" &&
      (!TemporaryPassword::ValidDuration(minutes) || !TemporaryPassword::ValidUses(uses))) return;
  if (operation != "issue" && operation != "revoke" && operation != "status") return;
  if (direct) {
    if (!LanAvailable()) return;
    try {
      if (operation == "revoke") lan_->RevokeInvite();
      else if (operation == "issue") lan_->IssueInvite(minutes, uses);
    } catch (const std::exception&) {
      ui_->main->set_invite_dialog_open(false);
      offline_warning_text_ = localization::Literal("临时密码操作失败，请确认连接正常且服务支持临时密码。",
                                                    localization_language_index_);
      show_offline_warning_window_ = true;
    }
    return;
  }
  if (!IdConnectionsAllowed() || !HasRegistration() || !signal_connected_) return;
  auto& state = cloud_invite_;
  const auto& action = operation;
  nlohmann::json request{{"type", "device_invite"}, {"action", action}};
  {
    std::lock_guard lock(state.mutex);
    if (!state.request.empty() && state.action != "status") return;
    if (state.device != client_id_ || state.host != params_.signal_server_ip ||
        state.port != params_.signal_server_port) return;
    state.action = action;
    state.request = CreatePasswordChangeRequestId(++state.sequence);
    state.sent = TemporaryPassword::Clock::now();
    state.wall_sent = TemporaryPassword::WallClock::now();
    request["request_id"] = state.request;
    if (action == "revoke") request["invite_id"] = state.active.id;
    if (action == "issue") {
      // Older servers already support these two reusable durations.
      if (uses == 1 && minutes == 10) {
        request["mode"] = "once";
      } else if (uses != TemporaryPassword::unlimited) {
        // A distinct mode makes older servers reject unsupported quotas.
        request["mode"] = "limited";
        request["max_uses"] = uses;
        request["duration_minutes"] = minutes;
      } else if (minutes == 5 || minutes == 10)
        request["mode"] = minutes == 5 ? "five" : "ten";
      else {
        request["mode"] = "timed";
        request["duration_minutes"] = minutes;
      }
    }
  }
  const auto wire = request.dump();
  if (SendRegistrationMessage(wire.data(), wire.size()) != 0) {
    std::lock_guard lock(state.mutex);
    state.request.clear();
    state.error = action != "status";
  }
}

void GuiApplication::SyncTemporaryPassword(bool sync_ui) {
  const auto& main = ui_->main;
  const bool online = IdConnectionsAllowed() && HasRegistration() && signal_connected_ && client_id_[0];
  const bool direct = main->get_lan_mode();
  TemporaryPassword invite;
  bool pending = false;
  bool query_status = false;
  if (online && !invite_was_online_) refresh_cloud_invite_ = true;
  invite_was_online_ = online;
  {
    auto& state = cloud_invite_;
    std::lock_guard lock(state.mutex);
    if (state.device != client_id_ || state.host != params_.signal_server_ip ||
        state.port != params_.signal_server_port) {
      state.device = client_id_;
      state.host = params_.signal_server_ip;
      state.port = params_.signal_server_port;
      state.active = {};
      state.request.clear();
      state.error = false;
      refresh_cloud_invite_ = true;
    }
    if (!state.request.empty() && (!online || TemporaryPassword::Clock::now() - state.sent > std::chrono::seconds(10))) {
      state.error = state.action != "status";
      if (state.error) refresh_cloud_invite_ = true;
      state.request.clear();
    }
    if (state.error) {
      main->set_invite_dialog_open(false);
      offline_warning_text_ = localization::Literal("临时密码操作失败，请确认连接正常且服务支持临时密码。",
                                                    localization_language_index_);
      show_offline_warning_window_ = true;
      state.error = false;
    }
    if (!state.active.Remaining()) state.active = {};
    // Keep a reconnect refresh queued until any issue or revoke has finished.
    query_status = online && state.request.empty() && refresh_cloud_invite_.exchange(false);
    if (!online || query_status) state.confirmed = false;
    if (!direct) {
      invite = state.active;
      pending = !state.request.empty() && state.action != "status";
      if (!state.confirmed) invite.code.clear();
    }
  }
  if (query_status) ManageInvite(false, "status");
  if (!sync_ui) return;
  if (direct && lan_) invite = lan_->invite();
  const int seconds = invite.Remaining();
  const bool available = direct ? LanAvailable() && lan_->listening() : online;
  main->set_invite_available(available);
  if (!available) main->set_invite_dialog_open(false);
  main->set_invite_pending(pending);
  main->set_invite_id(UiText(seconds ? invite.id : ""));
  const std::string display = seconds && invite.code.size() == 8
      ? invite.code.substr(0, 4) + "-" + invite.code.substr(4) : "";
  main->set_invite_code(UiText(display));
  if (seconds) {
    const auto tr = [this](const char* key) { return localization::Literal(key, localization_language_index_); };
    auto status = tr("可重复");
    if (invite.remaining_uses > 0) {
      status = tr("剩余 {0} 次");
      const auto placeholder = status.find("{0}");
      if (placeholder != std::string::npos)
        status.replace(placeholder, 3, std::to_string(invite.remaining_uses));
    }
    main->set_invite_status(UiText(status));
    char time[24];
    if (seconds >= 3600)
      std::snprintf(time, sizeof(time), "%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
    else
      std::snprintf(time, sizeof(time), "%02d:%02d", seconds / 60, seconds % 60);
    main->set_invite_countdown(UiText(time));
  }
}

bool GuiApplication::RequestPasswordChange(const std::string &password) {
  if (server_switching_) return false;
  if (!IdConnectionsAllowed()) return false;
#ifdef _WIN32
  if (managed_host_frontend_) {
    if (password.size() != 6 || password.find_first_not_of(
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") != std::string::npos)
      return false;
    if (!SendLocalHostCommand({{"op", "password"}, {"password", password}})) {
      offline_warning_text_ = service_host_in_other_session_
          ? localization::host_other_session[localization_language_index_]
          : localization::signal_disconnected[localization_language_index_];
      show_offline_warning_window_ = true;
    }
    return true;
  }
#endif
  const auto notify = [](const std::string& message) {
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().NotifyKey(message.c_str());
#else
    (void)message;
#endif
  };
  if (password.size() != 6 ||
      password.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") !=
          std::string::npos) {
    notify("console_password_invalid");
    return false;
  }

  if (!HasRegistration() || !signal_connected_) {
#if CROSSDESK_HAS_DEVICE_CLI
    if (device_operation_ == device_cli::Operation::Password) {
      FinishDeviceCommand(device_cli::Code::Offline);
      return true;
    }
#endif
    offline_warning_text_ =
        localization::signal_disconnected[localization_language_index_];
    show_offline_warning_window_ = true;
    notify("console_password_offline");
    return true;
  }

  std::string request_id;
  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    if (password_change_pending_) {
      notify("console_password_pending");
      return true;
    }
    request_id =
        CreatePasswordChangeRequestId(++next_password_change_request_id_);
    password_change_pending_ = true;
    password_change_result_ready_ = false;
    password_change_succeeded_ = false;
    password_change_result_uncertain_ = false;
    password_change_recovery_ = false;
    password_change_requested_at_ = std::chrono::steady_clock::now();
    pending_password_change_request_id_ = request_id;
    pending_local_password_ = password;
    password_change_error_.clear();
  }

  const bool self_hosted = config_center_->IsSelfHosted();
  const std::string server_host =
      self_hosted ? config_center_->GetSignalServerHost()
                  : config_center_->GetDefaultServerHost();
  const int server_port =
      self_hosted ? config_center_->GetSignalServerPort()
                  : config_center_->GetDefaultSignalServerPort();
  const std::string pending_identity = std::string(client_id_) + "@" + password;
  if (!settings_.StagePendingPasswordChange(
          pending_identity, self_hosted, server_host, server_port, request_id)) {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    password_change_pending_ = false;
    pending_password_change_request_id_.clear();
    pending_local_password_.clear();
    password_change_error_.clear();
#if CROSSDESK_HAS_DEVICE_CLI
    if (device_operation_ == device_cli::Operation::Password) {
      FinishDeviceCommand(device_cli::Code::Storage);
      return true;
    }
#endif
    offline_warning_text_ = localization::failed[localization_language_index_];
    show_offline_warning_window_ = true;
    LOG_ERROR("Could not durably stage password change");
    notify("console_password_stage_failed");
    return true;
  }

  const nlohmann::json request = {{"type", "change_password"},
                                {"request_id", request_id},
                                {"new_password", password}};
  const std::string message = request.dump();
  if (SendRegistrationMessage(message.data(), message.size()) != 0) {
    {
      std::lock_guard<std::mutex> lock(password_change_mutex_);
      password_change_pending_ = false;
      pending_password_change_request_id_.clear();
      pending_local_password_.clear();
    }
    const bool cleared = settings_.ClearPendingPasswordChange();
    if (!cleared) {
      LOG_WARN("Could not clear unsent pending password change");
    }
#if CROSSDESK_HAS_DEVICE_CLI
    if (device_operation_ == device_cli::Operation::Password) {
      FinishDeviceCommand(cleared ? device_cli::Code::Offline : device_cli::Code::Storage);
      return true;
    }
#endif
    offline_warning_text_ =
        localization::signal_disconnected[localization_language_index_];
    show_offline_warning_window_ = true;
    notify("console_password_send_failed");
  } else {
    notify("console_password_submitted");
  }
  return true;
}

void GuiApplication::HandlePasswordChangeResult() {
  if (managed_host_frontend_ || !IdConnectionsAllowed()) return;
  bool succeeded = false;
  bool uncertain = false;
  std::string error;

  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    if (password_change_pending_ && !password_change_result_ready_ &&
        std::chrono::steady_clock::now() - password_change_requested_at_ >=
            std::chrono::seconds(10)) {
      password_change_result_ready_ = true;
      password_change_succeeded_ = false;
      password_change_result_uncertain_ = true;
      password_change_error_ = "Server did not respond";
    }

    if (!password_change_result_ready_) {
      return;
    }

    succeeded = password_change_succeeded_;
    uncertain = password_change_result_uncertain_;
    error = password_change_error_;
    password_change_pending_ = false;
    password_change_result_ready_ = false;
    password_change_succeeded_ = false;
    password_change_result_uncertain_ = false;
    password_change_recovery_ = false;
    pending_password_change_request_id_.clear();
    pending_local_password_.clear();
    password_change_error_.clear();
  }

  if (!succeeded) {
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().NotifyKey(
        uncertain ? "console_password_uncertain" : "console_password_rejected");
#endif
    if (uncertain) {
      LOG_WARN("Password change outcome is unknown; re-authenticating");
    } else {
      LOG_WARN("Password change failed");
      if (!settings_.ClearPendingPasswordChange()) {
        LOG_WARN("Could not clear rejected pending password change");
      }
    }
#if CROSSDESK_HAS_DEVICE_CLI
    if (device_operation_ == device_cli::Operation::Password) {
      FinishDeviceCommand(uncertain ? device_cli::Code::Timeout : device_cli::Code::Rejected);
    } else
#endif
    {
      offline_warning_text_ = localization::failed[localization_language_index_];
      if (!error.empty()) {
        offline_warning_text_ += ": " + error;
      }
      show_offline_warning_window_ = true;
    }
    if (uncertain && HasRegistration()) {
      CloseConnectionPeer();
    }
    return;
  }

  const bool promoted = settings_.PromotePendingPasswordChange();
#if CROSSDESK_HAS_DEVICE_CLI
  if (device_operation_ == device_cli::Operation::Password)
    FinishDeviceCommand(promoted ? device_cli::Code::Ok : device_cli::Code::Recovery);
#endif
  if (!promoted) {
    // The pending credential was persisted before the request was sent, so it
    // remains sufficient for recovery even when promotion cannot be written.
    LOG_WARN("Password changed on server; pending recovery record retained");
  }

  LOG_INFO("Password changed successfully");
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().NotifyKey("console_password_confirmed");
#endif
  if (HasRegistration()) {
    CloseConnectionPeer();
  }
}

void GuiApplication::HandleCredentialRecovery() {
  if (managed_host_frontend_ || !IdConnectionsAllowed()) return;
  CredentialRecoveryAction action;
  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    action = std::exchange(credential_recovery_action_, CredentialRecoveryAction::Idle);
    if (action == CredentialRecoveryAction::RetryActive) {
      credential_recovery_attempt_pending_ = false;
    }
  }

  if (action == CredentialRecoveryAction::ResumePending) {
    // Key authentication proves device ownership, not which password committed.
    // Replay the durable request and promote only its successful server reply.
    const bool self_hosted = config_center_->IsSelfHosted();
    std::string request_id;
    const auto identity = settings_.PendingPasswordChangeIdentity(self_hosted,
        self_hosted ? config_center_->GetSignalServerHost() : config_center_->GetDefaultServerHost(),
        self_hosted ? config_center_->GetSignalServerPort() : config_center_->GetDefaultSignalServerPort(),
        &request_id);
    const auto at = identity.find('@');
    if (!HasRegistration() || !signal_connected_ || at == std::string::npos || request_id.empty() ||
        identity.substr(0, at) != client_id_) return;
    const auto password = identity.substr(at + 1);
    {
      std::lock_guard lock(password_change_mutex_);
      if (password_change_pending_) return;
      password_change_pending_ = true;
      password_change_result_ready_ = false;
      password_change_succeeded_ = false;
      password_change_result_uncertain_ = false;
      password_change_recovery_ = true;
      password_change_requested_at_ = std::chrono::steady_clock::now();
      pending_password_change_request_id_ = request_id;
      pending_local_password_ = password;
      password_change_error_.clear();
    }
    const auto message = nlohmann::json{{"type", "change_password"},
        {"request_id", request_id}, {"new_password", password}}.dump();
    if (SendRegistrationMessage(message.data(), message.size()) != 0) {
      std::lock_guard lock(password_change_mutex_);
      password_change_result_ready_ = true;
      password_change_result_uncertain_ = true;
      password_change_error_ = "Password recovery connection unavailable";
    }
    return;
  }

  if (action == CredentialRecoveryAction::RetryActive) {
    LOG_INFO("Pending credential was not accepted; retrying active credential");
    if (HasRegistration()) {
      CloseConnectionPeer();
    }
    return;
  }

  if (action == CredentialRecoveryAction::PromotePending) {
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().NotifyKey("console_password_recovered");
#endif
    if (!settings_.PromotePendingPasswordChange()) {
      LOG_WARN("Recovered credential is active but promotion remains pending");
    } else {
      LOG_INFO("Recovered password change with pending credential");
    }
  } else if (action == CredentialRecoveryAction::ClearPending) {
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().NotifyKey("console_password_retained");
#endif
    if (!settings_.ClearPendingPasswordChange()) {
      LOG_WARN("Active credential recovered but pending record could not be "
               "cleared");
    } else {
      LOG_INFO("Password change was not committed; retained active credential");
    }
  } else {
    return;
  }

  std::lock_guard<std::mutex> lock(password_change_mutex_);
  credential_recovery_in_progress_ = false;
  credential_recovery_attempt_pending_ = false;
}

void GuiApplication::UpdateLocalization() {
  const int language =
      localization::detail::ClampLanguageIndex(localization_language_index_);
  if (!ui_ || ui_->localized_language == language) {
    return;
  }
  const auto& locale = localization::GetSupportedLanguages()[language].code;
#if _WIN32
  ConfigureWindowsSlintFontFallback(locale);
  const bool available = SupportsServiceAutostart();
  ui_->ForEachMainWindow([&](auto& main) {
    main->set_service_autostart_platform(true);
    main->set_autostart_available(available);
    main->set_service_autostart_hint(UiText(localization::Literal(available
        ? "开机后无需登录即可连接；登录后继续使用同一 ID、密码和完整功能。建议为无人值守设备开启“连接断开后锁屏”。"
        : "开机自启需要安装版 Release；便携版和 Debug 不支持无人值守服务。", language)));
  });
#endif
  about::SetInstalledReleaseNotes(ui_->main, locale);
  ui_localization::ApplyMainWindowStrings(ui_->main, language);
  ui_localization::ApplyServerStrings(ui_->main, language);
  ui_localization::ApplyStreamWindowStrings(ui_->main, language);
  SyncFunctionShortcutsUi(false);
  if (ui_->wall) {
    ui_localization::ApplyMainWindowStrings(*ui_->wall, language);
    ui_localization::ApplyStreamWindowStrings(*ui_->wall, language);
    SyncFunctionShortcutsUi(true);
  }
  for (auto& [_, view] : ui_->streams) {
    ui_localization::ApplyStreamWindowStrings(view.window, language);
    ApplyStreamExtraStrings(view.window, language);
    for (auto& [slot, display] : view.display_windows) {
      ui_localization::ApplyStreamWindowStrings(display.window, language);
#if defined(__APPLE__)
      display.titlebar_ready = false;
#endif
    }
    for (auto& [slot, sub] : view.remote_app_windows) {
      ui_localization::ApplyStreamWindowStrings(sub.window, language);
#if defined(__APPLE__)
      sub.titlebar_ready = false;
#endif
    }
  }
  for (auto& [_, browser] : ui_->file_browsers)
    browser->UpdateActionLabels(language);
  for (auto& [_, pf_window] : ui_->port_forwarding_windows)
    pf_window->UpdateLocalization(language);
  ui_->localized_language = language;
  if (ui_->main->get_extended_display_share_open()) {
    RefreshExtendedDisplayShareStatus();
  }
}

void GuiApplication::SyncAnnouncements() {
  if (IdConnectionsAllowed() && signal_connected_) {
    announcements_.Configure(params_.signal_server_ip,
                             params_.signal_server_port, client_id_);
  }
  const auto request = announcements_.TakePendingRequest();
  if (!request.is_null()) {
    const auto payload = request.dump();
    if (!IdConnectionsAllowed() || !HasRegistration() ||
        SendRegistrationMessage(payload.data(), payload.size()) != 0)
      announcements_.Failed(request["request_id"]);
  }
  if (ui_->announcement_version == announcements_.Version()) return;
  const auto state = announcements_.Get();
  ui_->announcement_version = state.version;
  ui_->ForEachMainWindow([&](auto& main) {
    main->set_announcement_unread(state.unread);
    main->set_announcement_total(state.total);
    main->set_announcement_loading(state.loading);
    main->set_announcement_failed(state.failed);
    main->set_announcement_read_save_failed(state.read_save_failed);
    main->set_announcement_delete_failed(state.delete_failed);
    main->set_announcement_loaded(state.loaded);
    std::vector<ui::AnnouncementItem> rows;
    bool selected_found = false;
    for (const auto& item : state.items) {
      ui::AnnouncementItem row;
      const auto id = std::to_string(item["id"].get<int64_t>());
      const auto revision = std::to_string(item["revision"].get<int64_t>());
      row.id = UiText(id);
      row.revision = UiText(revision);
      row.title = UiText(item["title"].get<std::string>());
      row.date = LocalDateTime(item["updated_at"].get<int64_t>());
      row.read = item["read"].get<bool>();
      if (id == ui_->announcement_selected_id &&
          revision == ui_->announcement_selected_revision) {
        selected_found = true;
        main->set_announcement_selected_id(row.id);
        main->set_announcement_selected_revision(row.revision);
        main->set_announcement_selected_title(row.title);
        main->set_announcement_selected_body(
            announcement_text::Format(item["body"].get<std::string>()));
        main->set_announcement_selected_date(row.date);
        main->set_announcement_selected_read(row.read);
      }
      rows.push_back(std::move(row));
    }
    if (!selected_found) {
      ui_->announcement_selected_id.clear();
      main->set_announcement_selected_id("");
      main->set_announcement_selected_revision("");
      main->set_announcement_selected_body(slint::StyledText{});
    }
    main->set_announcements(
        std::make_shared<slint::VectorModel<ui::AnnouncementItem>>(
            std::move(rows)));
  });
}

void GuiApplication::SyncMainWindow(bool force) {
  if (!ui_) {
    return;
  }
  const bool main_visible = ui_->main->window().is_visible();
  const bool wall_visible = ui_->IsWallVisible();
  const bool any_visible = force || main_visible || wall_visible;
  SyncTemporaryPassword(any_visible);
  SyncAnnouncements();
  const bool signal_online = IdConnectionsAllowed() && signal_connected_.load();
  const bool signal_reconnecting = signal_connection_indicator_.Update(signal_online);
  if (!any_visible) {
    return;
  }
#if _WIN32
  ConfigureWindowsWindowIcons(ui_->main->window().win32_hwnd());
  ConfigureWindowsNativeTitlebar(ui_->main);
  if (ui_->wall) ConfigureWindowsNativeTitlebar(*ui_->wall);
#endif
#if defined(__APPLE__)
  if (ui_->main_native_titlebar_attempts > 0) {
    if (ConfigureMainWindowChrome(ui_->main->window().appkit_view())) {
      ui_->main_native_titlebar_attempts = 0;
    } else {
      --ui_->main_native_titlebar_attempts;
    }
  }
  if (ui_->wall && ui_->gallery_native_titlebar_attempts > 0) {
    if (ConfigureMainWindowChrome((*ui_->wall)->window().appkit_view(), true))
      ui_->gallery_native_titlebar_attempts = 0;
    else
      --ui_->gallery_native_titlebar_attempts;
  }
#endif
  if (re_enter_remote_id_) {
    ui_->main->invoke_reset_remote_id();
    re_enter_remote_id_ = false;
  }
  SyncServerControls();
  ui_->main->set_local_id(server_switching_ ? slint::SharedString{} : UiText(FormatPeerId(client_id_)));
  ui_->main->set_local_password(server_switching_ ? "" : password_saved_);
  ui_->main->set_password_visible(show_password_);
  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    ui_->main->set_password_change_pending(password_change_pending_);
  }
  SyncIpOnlyPolicyUi();
  auto time_status = network_time_;
  bool server_restarting = signal_status_ == MiniRtcSignalServerRestarting;
#ifdef _WIN32
  auto host_presence = ui::HostPresence::Unused;
  if (managed_host_frontend_) {
    const bool host_attached = local_host_ && local_host_->Connected() && local_host_status_.values.contains("online");
    const auto online = host_attached ? std::optional<bool>(signal_online) : service_host_online_;
    if (host_attached && !signal_online) {
      const auto host_time = static_cast<NetworkTimeStatus>(local_host_status_.values.value("network_time", 0));
      if (host_time == NetworkTimeStatus::Pending || host_time == NetworkTimeStatus::Retry)
        time_status = host_time;
    }
    if (!host_attached) server_restarting = online && !*online && service_host_restarting_;
    host_presence = !online ? ui::HostPresence::Checking
                            : *online ? ui::HostPresence::Online : ui::HostPresence::Offline;
  }
#endif
  const bool identity_rejected = CanRegisterDevice();
  slint::SharedString time_message;
  if (time_status == NetworkTimeStatus::Pending)
    time_message = UiText(localization::roughtime_pending[localization_language_index_]);
  else if (time_status == NetworkTimeStatus::Retry)
    time_message = UiText(localization::roughtime_retry[localization_language_index_]);
  ui_->ForEachMainWindow([&](auto& main) {
#if defined(__OHOS__)
    // Only the operating system owns this setting. Never bind it to the local
    // saved checkbox or wait for an ArkTS request in this 16 ms GUI tick.
    switch (GetHarmonyAutostartStatus()) {
      case HarmonyAutostartStatus::checking: main->set_autostart_status(ui::AutostartStatus::Checking); break;
      case HarmonyAutostartStatus::enabled: main->set_autostart_status(ui::AutostartStatus::Enabled); break;
      case HarmonyAutostartStatus::disabled: main->set_autostart_status(ui::AutostartStatus::Disabled); break;
      case HarmonyAutostartStatus::unsupported: main->set_autostart_status(ui::AutostartStatus::Unsupported); break;
      case HarmonyAutostartStatus::failed: main->set_autostart_status(ui::AutostartStatus::Failed); break;
    }
#endif
#ifdef _WIN32
    main->set_host_presence(host_presence);
#endif
    main->set_network_time_status(time_message);
    main->set_signal_connected(signal_online);
    main->set_identity_rejected(identity_rejected);
    main->set_signal_reconnecting(signal_reconnecting);
    main->set_server_restarting(IdConnectionsAllowed() && server_restarting);
    main->set_signal_tls_error(signal_status_ ==
                                    MiniRtcSignalTlsCertError);
    main->set_update_available(update_available_);
    main->set_update_server_host(
        UiText(update_checker_->reported_server_host()));
    switch (update_checker_->status()) {
      case UpdateChecker::Status::Idle:
        main->set_update_check_status(ui::UpdateCheckStatus::Idle);
        break;
      case UpdateChecker::Status::Checking:
        main->set_update_check_status(ui::UpdateCheckStatus::Checking);
        break;
      case UpdateChecker::Status::UpToDate:
        main->set_update_check_status(ui::UpdateCheckStatus::UpToDate);
        break;
      case UpdateChecker::Status::Available:
        main->set_update_check_status(ui::UpdateCheckStatus::Available);
        break;
      case UpdateChecker::Status::Failed:
        main->set_update_check_status(ui::UpdateCheckStatus::Failed);
        break;
      case UpdateChecker::Status::CertificateError:
        main->set_update_check_status(ui::UpdateCheckStatus::CertificateError);
        break;
    }
    main->set_current_version(CROSSDESK_VERSION);
    main->set_latest_version(UiText(latest_version_));
    main->set_release_name(UiText(release_name_));
    main->set_release_date(UiText(release_date_));
    main->set_settings_session_active(HasActiveSession() || server_switching_);
  });
  const uint64_t remote_shell_rev = RemoteShellStatusRevision();
  if (force || remote_shell_rev != ui_->last_remote_shell_revision ||
      localization_language_index_ != ui_->last_remote_shell_lang) {
    ui_->last_remote_shell_revision = remote_shell_rev;
    ui_->last_remote_shell_lang = localization_language_index_;
    const int active_shells = static_cast<int>(ActiveRemoteShellSessionCount());
    std::string active_shells_text;
    if (active_shells > 0) {
      active_shells_text = localization::Literal(
          "活跃远程终端：{0}", localization_language_index_);
      if (const auto pos = active_shells_text.find("{0}");
          pos != std::string::npos) {
        active_shells_text.replace(pos, 3, std::to_string(active_shells));
      } else {
        active_shells_text += " " + std::to_string(active_shells);
      }
    }
    ui_->ForEachMainWindow([&](auto& main) {
      main->set_active_remote_shell_count(active_shells);
      main->set_active_remote_shell_text(UiText(active_shells_text));
    });
  }
  if (show_offline_warning_window_) {
    ui_->main->set_offline_warning(UiText(offline_warning_text_));
    show_offline_warning_window_ = false;
  }
  if (password_save_warning_) {
    const auto window = ui_->Window(ui_->IsWallVisible());
    if (window->get_offline_warning().empty() && password_save_warning_.exchange(false))
      window->set_offline_warning(UiText(localization::Literal(
          "无法保存密码，请检查系统凭据库后重试。", localization_language_index_)));
  }

  // Keep this filter separate from DeskHub's current group, keyed by name so
  // adding/removing groups does not silently select a different one by index.
  const auto tr_group = [this](const char* zh) {
    return UiText(localization::Literal(zh, localization_language_index_).c_str());
  };
  std::vector<slint::SharedString> recent_groups{
      tr_group("全部设备"),
      tr_group("未分组")};
  const bool lan_mode = ui_->main->get_lan_mode();
  const bool incoming = ui_->main->get_recent_incoming();
  int recent_group_index = 0;
  if (ui_->recent_group_filter) {
    if (ui_->recent_group_filter->empty()) recent_group_index = 1;
    else {
      const auto found = std::find(ui_->gallery.groups.begin(),
                                  ui_->gallery.groups.end(), *ui_->recent_group_filter);
      if (found == ui_->gallery.groups.end()) ui_->recent_group_filter.reset();
      else recent_group_index = int(found - ui_->gallery.groups.begin()) + 2;
    }
  }
  ui_->recent_filter_groups = ui_->gallery.groups;
  for (const auto& group : ui_->recent_filter_groups)
    recent_groups.push_back(UiText(group));
  const auto old_recent_groups = ui_->main->get_recent_groups();
  bool recent_groups_changed = !old_recent_groups ||
      old_recent_groups->row_count() != recent_groups.size();
  if (!recent_groups_changed)
    for (size_t i = 0; i < recent_groups.size(); ++i)
      recent_groups_changed |= old_recent_groups->row_data(i) != recent_groups[i];
  if (recent_groups_changed) {
    ui_->main->set_recent_groups(
        std::make_shared<slint::VectorModel<slint::SharedString>>(recent_groups));
    ui_->ForEachMainWindow([&](auto& window) {
      if (!window->get_rename_group_open()) return;
      const std::string target(window->get_rename_group_target());
      if (!target.empty() && !ui_->gallery.HasGroup(target)) {
        window->invoke_invalidate_group_rename(tr_group(
            GroupNameErrorMessage(gallery::Workspace::GroupNameError::kNotFound)));
      }
    });
  }
  ui_->main->set_recent_group_index(recent_group_index);
  // Skip decoding recent preview thumbnails while the main window is hidden in
  // the tray; PurgeRecentPreviewCacheForTray() clears the signature so they
  // reload on demand when the window becomes visible again.
  if (!ui_->main->window().is_visible()) {
    return;
  }

  // Derive group labels from the shared workspace, including devices with
  // multiple memberships. No separate grouping metadata is stored in history.
  std::unordered_map<std::string, std::string> group_labels;
  for (const auto& member : ui_->gallery.members) {
    if (member.group.empty()) continue;
    auto& label = group_labels[member.id];
    if (!label.empty()) label += " · ";
    label += member.group;
  }
  const auto is_connected = [this](const std::string& id) {
    const auto props = FindRemoteSession(id);
    return props && props->connection_status_ == MiniRtcConnectionConnected &&
           !props->closing_ && !props->remote_update_only_.load();
  };
  const auto preview_size = ui_->recent_preview_resolution.Update(
      gallery::PreviewResolution::Viewport(
          ui_->main->get_recent_preview_width(),
          ui_->main->get_recent_preview_height(),
          ui_->main->window().scale_factor()),
      gallery::PreviewResolutionDebouncer::Clock::now());
  const bool save_previews = config_center_->IsSaveRemotePreviews();
  if (!(preview_size == ui_->recent_preview_size) || !save_previews) {
    ui_->recent_preview_size = preview_size;
    ui_->recent_preview_images.clear();
  }
  const auto matches_view = [&](const Thumbnail::RecentConnection& connection) {
    const bool is_lan = connection.incoming_lan || !connection.lan.address.empty();
    return lan_mode == is_lan && incoming == !connection.controller_id.empty() &&
           (incoming ||
            ui_->gallery.MatchesGroup(connection.remote_id, ui_->recent_group_filter));
  };
  std::ostringstream signature_builder;
  signature_builder << save_previews << '\n'
                    << preview_size.width << ':' << preview_size.height << '\n'
                    << lan_mode << ':' << incoming << '\n'
                    << bool(ui_->recent_group_filter) << '\0'
                    << ui_->recent_group_filter.value_or("") << '\n';
  for (const auto& [key, connection] : recent_connections_) {
    if (!matches_view(connection)) continue;
    signature_builder << key << '\0' << connection.remote_id << '\0'
                      << connection.lan.address << ':' << connection.lan.port << '\0'
                      << connection.remote_host_name << '\0'
                      << static_cast<int>(connection.platform) << '\0'
                      << settings_.RecentConnectionDisplayName(connection) << '\0';
    if (incoming) {
      signature_builder << connection.controller_id << '\0' << connection.connected_at << '\n';
      continue;
    }
    signature_builder << group_labels[connection.remote_id] << '\0'
                      << device_presence_cache_.IsOnline(connection.remote_id)
                      << '\0' << is_connected(connection.remote_id)
                      << '\n';
  }
  const std::string signature = signature_builder.str();
  if (ui_->recent_model_signature == signature) {
    return;
  }
  ui_->recent_model_signature = signature;

  std::vector<ui::RecentConnection> model;
  model.reserve(recent_connections_.size());
  for (const auto& [_, connection] : recent_connections_) {
    if (!matches_view(connection)) continue;
    // Slint-generated scalar fields have no defaults. With no image,
    // has_thumbnail must remain false so the remote platform is rendered.
    ui::RecentConnection item{};
    item.remote_id = UiText(connection.remote_id);
    item.host_name = UiText(connection.remote_host_name);
    item.display_name = UiText(settings_.RecentConnectionDisplayName(connection));
    // Count UTF-8 leading bytes to keep the last eight code points of a long name.
    const char* const name_begin = item.display_name.begin();
    const char* suffix = item.display_name.end();
    int suffix_length = 0;
    while (suffix != name_begin && suffix_length < 8) {
      --suffix;
      if ((static_cast<unsigned char>(*suffix) & 0xC0) != 0x80) ++suffix_length;
    }
    if (suffix != name_begin) item.name_suffix = suffix;
    item.platform = UiText(HostPlatformName(connection.platform));
    item.lan = lan_mode;
    item.incoming = incoming;
    if (incoming) {
      item.source = UiText(connection.controller_id);
      item.last_connected = LocalDateTime(connection.connected_at);
      model.push_back(std::move(item));
      continue;
    }
    item.group_names = UiText(group_labels[connection.remote_id]);
    if (item.lan)
      item.endpoint = UiText(lan::FormatEndpoint(connection.lan.address,
                                                 connection.lan.port));
    item.online =
        !item.lan && device_presence_cache_.IsOnline(connection.remote_id);
    item.connected = is_connected(connection.remote_id);
    if (save_previews && !connection.image_path.empty()) {
      const auto path = connection.image_path.string();
      auto cached = ui_->recent_preview_images.find(path);
      if (cached == ui_->recent_preview_images.end()) {
        std::vector<unsigned char> rgba;
        int image_width = 0, image_height = 0;
        if (thumbnail_->DecodeImage(connection.image_path, preview_size.width,
                                    preview_size.height, &rgba, &image_width,
                                    &image_height)) {
          slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels(image_width,
                                                           image_height);
          std::memcpy(pixels.begin(), rgba.data(), rgba.size());
          cached = ui_->recent_preview_images.emplace(
              path, slint::Image(std::move(pixels))).first;
        }
      }
      if (cached != ui_->recent_preview_images.end()) {
        item.thumbnail = cached->second;
        item.has_thumbnail = true;
      }
    }
    model.push_back(std::move(item));
  }
  // LoadThumbnail already orders connections by last update time. Keep that
  // order within each presence group while placing online devices first.
  std::stable_partition(
      model.begin(), model.end(),
      [](const ui::RecentConnection& connection) { return connection.online; });
  ui_->recent_model->set_vector(std::move(model));
}

void GuiApplication::SyncConnectionDialog() {
  const bool gallery_dialog = !ui_->gallery_auth_id.empty();
  const auto& id = gallery_dialog ? ui_->gallery_auth_id : connection_dialog_target_;
  const auto props = FindRemoteSession(id);
  const bool waiting_cleanup = pending_reconnects_.count(id);
  const auto cleanup_error = reconnect_errors_.find(id);
  const char* error = cleanup_error != reconnect_errors_.end() ? cleanup_error->second.message
                                                              : props ? props->join_error_ : nullptr;
  const auto status = props ? props->connection_status_.load() : MiniRtcConnectionClosed;
  const auto auth = props ? props->connection_auth_.Get() : ConnectionAuthState::Snapshot{};
  const bool file_browser_dialog =
      props && !props->closing_ &&
      (props->file_browser_auto_open_ || props->file_browser_unsupported_prompt_);
  const bool port_forward_dialog =
      props && !props->closing_ &&
      (props->port_forward_auto_open_ || props->port_forward_unsupported_prompt_);
  const bool remote_update_reconnecting =
      !id.empty() && remote_update_reconnect_.Active() &&
      remote_update_reconnect_.Matches(id);
  const bool password_prompt_active =
      !waiting_cleanup && !error && !file_browser_dialog &&
      !port_forward_dialog &&
      (auth.password_required ||
       (auth.validating && props &&
        (props->rejoin_ || status == MiniRtcConnectionIncorrectPassword)));
  const bool suppress_for_remote_update =
      remote_update_reconnecting && !file_browser_dialog &&
      !port_forward_dialog && !password_prompt_active;
  if (!show_connection_status_window_ || suppress_for_remote_update ||
      (!props && !waiting_cleanup && !error) ||
      (props && status == MiniRtcConnectionConnected &&
       !file_browser_dialog && !port_forward_dialog)) {
    if (props && status == MiniRtcConnectionConnected) ui_->gallery_auth_id.clear();
    show_connection_status_window_ = false;
    ui_->ForEachMainWindow([](auto& window) {
      window->set_connection_pending(false);
      window->set_connection_dialog_open(false);
      window->set_connection_primary_action_label("");
      window->set_connection_secondary_action_label("");
    });
    ui_->connection_password_initialized = false;
    return;
  }

  if (gallery_dialog && !ui_->HasWallWindow()) {
    ui_->gallery_auth_id.clear();
    show_connection_status_window_ = false;
    return;
  }
  if (ui_->connection_dialog_gallery != gallery_dialog || ui_->connection_dialog_remote_id != id)
    ui_->connection_password_initialized = false;
  ui_->connection_dialog_gallery = gallery_dialog;
  ui_->connection_dialog_remote_id = id;
  auto& dialog = ui_->Window(gallery_dialog);
  if (auto* other = ui_->FindWindow(!gallery_dialog)) {
    (*other)->set_connection_pending(false);
    (*other)->set_connection_dialog_open(false);
    (*other)->set_connection_primary_action_label("");
    (*other)->set_connection_secondary_action_label("");
  }
  const bool file_browser_waiting =
      props && status == MiniRtcConnectionConnected && props->file_browser_auto_open_;
  const bool file_browser_unsupported =
      props && status == MiniRtcConnectionConnected && props->file_browser_unsupported_prompt_;
  const bool port_forward_waiting =
      props && status == MiniRtcConnectionConnected && props->port_forward_auto_open_;
  const bool port_forward_unsupported =
      props && status == MiniRtcConnectionConnected && props->port_forward_unsupported_prompt_;
  const bool password_required = !waiting_cleanup && !error && !file_browser_waiting &&
      !file_browser_unsupported && !port_forward_waiting && !port_forward_unsupported &&
      (auth.password_required ||
      (auth.validating && props && (props->rejoin_ || status == MiniRtcConnectionIncorrectPassword)));
  const bool pending = waiting_cleanup || file_browser_waiting || port_forward_waiting ||
      (!error && !password_required && !file_browser_unsupported && !port_forward_unsupported &&
       (status == MiniRtcConnectionConnecting || status == MiniRtcConnectionGathering));
  std::string text;
  std::string primary_action;
  std::string secondary_action;
  if (waiting_cleanup) {
    text = localization::Literal("正在清理上一次连接…", localization_language_index_);
  } else if (error) {
    text = localization::Literal(error, localization_language_index_);
  } else if (file_browser_waiting) {
    text = localization::Literal("正在打开文件传输…", localization_language_index_);
  } else if (port_forward_waiting) {
    text = localization::Literal("正在等待远端设备响应…", localization_language_index_);
  } else if (file_browser_unsupported) {
    text = localization::Literal(
        props->file_browser_legacy_fallback_
            ? "远端版本暂不支持文件浏览，可直接发送文件或打开远程桌面。"
            : "远端设备当前处于锁屏或无桌面会话状态，暂不支持文件浏览，请打开远程桌面解锁。",
        localization_language_index_);
    primary_action = localization::Literal("打开远程桌面", localization_language_index_);
    if (props->file_browser_legacy_fallback_)
      secondary_action = localization::Literal("发送文件", localization_language_index_);
  } else if (port_forward_unsupported) {
    text = localization::Literal(
        "远端版本不支持端口转发，请升级后重试。", localization_language_index_);
    if (!props->stream_window_open_) {
      primary_action = localization::Literal("打开远程桌面", localization_language_index_);
    }
  } else if (password_required) {
    text = auth.validating
               ? localization::validate_password[localization_language_index_]
           : auth.incorrect_password
               ? localization::reinput_password[localization_language_index_]
               : localization::Literal("请输入对方的固定密码或临时密码", localization_language_index_);
  } else if (auth.unresponsive) {
    text = localization::join_unresponsive[localization_language_index_];
  } else if (pending && props->join_handed_off_) {
    text = localization::p2p_connecting[localization_language_index_];
  } else if (pending && auth.checking_delivery) {
    text = localization::join_checking[localization_language_index_];
  } else if (pending && auth.received) {
    text = localization::join_received[localization_language_index_];
  } else if (auth.error == MiniRtcJoinFailureKindThrottled) {
    text = localization::connection_auth_throttled[localization_language_index_];
  } else if (auth.error == MiniRtcJoinFailureKindBusy) {
    text = localization::connection_service_busy[localization_language_index_];
  } else if (auth.error == MiniRtcJoinFailureKindNotAuthenticated) {
    text = localization::connection_not_authenticated[localization_language_index_];
  } else {
    text = props->lan_session_ && !props->lan_session_->error.empty()
               ? props->lan_session_->error
               : ConnectionStatusText(status, localization_language_index_);
  }
  if (auth.retry_after > 0) {
    char retry_text[256];
    std::snprintf(retry_text, sizeof(retry_text),
        localization::connection_retry_after[localization_language_index_].c_str(),
        auth.retry_after);
    text += "\n" + std::string(retry_text);
  }

  dialog->set_connection_dialog_open(true);
  dialog->set_connection_status_text(UiText(text));
  dialog->set_connection_pending(pending);
  dialog->set_connection_password_required(password_required);
  dialog->set_connection_validating(password_required && auth.validating);
  dialog->set_connection_retry_label(error && !waiting_cleanup
      ? UiText(localization::Literal("重试", localization_language_index_)) : slint::SharedString{});
  dialog->set_connection_primary_action_label(UiText(primary_action));
  dialog->set_connection_secondary_action_label(UiText(secondary_action));
  if (password_required && !auth.validating &&
      !ui_->connection_password_initialized) {
    dialog->set_connection_password("");
    dialog->set_connection_remember_password(props->remember_password_);
    ui_->connection_password_initialized = true;
  } else if (!password_required) {
    ui_->connection_password_initialized = false;
  }
}

void GuiApplication::SyncPlatformDialogs() {
#ifdef _WIN32
  bool any_settings_open = false;
  ui_->ForEachMainWindow([&](auto& window) {
    if (window->get_settings_open()) any_settings_open = true;
  });
  if (any_settings_open && !ui_->vb_cable_settings_was_open) {
    if (devices_.AcquireAudioSubsystem()) {
      RefreshVbCableEndpoint();
      devices_.ReleaseAudioSubsystem();
    }
  }
  ui_->vb_cable_settings_was_open = any_settings_open;
  ui_->ForEachMainWindow([this](auto& window) {
    if (!window->get_settings_open()) return;
    const auto state = vb_cable_state_.load();
    const auto& label = state == VbCableSetup::ready ? localization::windows_service_installed :
        state == VbCableSetup::installing ? localization::vb_cable_installing :
        state == VbCableSetup::restart_required ? localization::vb_cable_restart :
        state == VbCableSetup::check_device ? localization::vb_cable_check_device :
        state == VbCableSetup::failed ? localization::vb_cable_retry : localization::install_vb_cable;
    window->set_vb_cable_action(UiText(label[localization_language_index_]));
    window->set_vb_cable_action_enabled(state != VbCableSetup::ready &&
        state != VbCableSetup::installing && state != VbCableSetup::restart_required);
  });
#endif
#if _WIN32
  if (IsPortableBuild()) {
    const bool first_auto_check = !portable_service_prompt_checked_;
    CheckPortableWindowsService();
    if (first_auto_check && !portable_service_needs_repair_) {
      // Do not block first startup of portable builds with a modal service
      // install prompt; users can install on demand from Settings.
      show_portable_service_install_window_ = false;
    }
    const PortableServiceInstallState state =
        portable_service_install_state_.load(std::memory_order_acquire);
    if (state == PortableServiceInstallState::succeeded) {
      portable_service_installed_ = true;
    }
    ui_->main->set_portable_service_settings_visible(true);
    ui_->main->set_portable_service_dialog_open(
        show_portable_service_install_window_);
    ui_->main->set_portable_service_suppressed_notice_open(
        show_portable_service_prompt_suppressed_window_);
    ui_->main->set_portable_service_installed(portable_service_installed_);
    ui_->main->set_portable_service_needs_repair(portable_service_needs_repair_);
    ui_->main->set_portable_service_installing(
        state == PortableServiceInstallState::installing);
    ui_->main->set_portable_service_succeeded(
        state == PortableServiceInstallState::succeeded);
    if (ui_->wall) {
      (*ui_->wall)->set_portable_service_settings_visible(true);
      (*ui_->wall)->set_portable_service_installed(portable_service_installed_);
      (*ui_->wall)->set_portable_service_needs_repair(portable_service_needs_repair_);
      (*ui_->wall)->set_portable_service_installing(
          state == PortableServiceInstallState::installing);
    }
    const std::string* status = nullptr;
    if (state == PortableServiceInstallState::installing) {
      status = &(portable_service_needs_repair_
                     ? localization::windows_service_repairing
                     : localization::installing_windows_service)[localization_language_index_];
    } else if (state == PortableServiceInstallState::succeeded) {
      status = &(portable_service_needs_repair_
                     ? localization::windows_service_repair_success
                     : localization::windows_service_install_success)[localization_language_index_];
    } else if (state == PortableServiceInstallState::failed) {
      status = &(portable_service_needs_repair_
                     ? localization::windows_service_repair_failed
                     : localization::windows_service_install_failed)[localization_language_index_];
    }
    ui_->main->set_portable_service_status(status ? UiText(*status)
                                                  : slint::SharedString{});
    if (show_portable_service_install_window_) {
      if (!ui_->portable_service_dialog_initialized) {
        ui_->main->set_portable_service_do_not_remind(
            portable_service_do_not_remind_);
        ui_->portable_service_dialog_initialized = true;
      }
    } else {
      ui_->portable_service_dialog_initialized = false;
    }
  } else {
    ui_->main->set_portable_service_settings_visible(false);
    ui_->main->set_portable_service_dialog_open(false);
    ui_->main->set_portable_service_suppressed_notice_open(false);
  }
#else
  ui_->main->set_portable_service_settings_visible(false);
  ui_->main->set_portable_service_dialog_open(false);
  ui_->main->set_portable_service_suppressed_notice_open(false);
#endif
#ifdef __APPLE__
  RefreshMacPermissionStatus(false);
  const bool permissions_missing = !mac_screen_recording_permission_granted_ ||
                                   !mac_accessibility_permission_granted_;
  show_request_permission_window_ = !mac_permission_dialog_dismissed_ &&
      (mac_permission_dialog_requested_ || permissions_missing);
  ui_->main->set_microphone_installer_available(mac_microphone_installer_available_);
  ui_->main->set_microphone_installed(mac_microphone_state_ != MacMicrophoneState::missing);
  ui_->main->set_microphone_restart_required(mac_microphone_state_ == MacMicrophoneState::restart_required);
  ui_->main->set_mac_permission_settings_visible(true);
  if (ui_->wall) (*ui_->wall)->set_mac_permission_settings_visible(true);
  ui_->main->set_permission_migration_running(permissions_missing && mac_permission_migration_task_.valid());
  ui_->main->set_permission_migration_failed(permissions_missing && mac_permission_migration_failed_);
  ui_->main->set_permission_dialog_open(show_request_permission_window_);
  ui_->main->set_screen_recording_granted(
      mac_screen_recording_permission_granted_);
  ui_->main->set_accessibility_granted(mac_accessibility_permission_granted_);
#else
  ui_->main->set_permission_dialog_open(false);
#endif
}

#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
void GuiApplication::SyncXWaylandWindowActivation() {
  if (!use_xwayland_gui_) {
    SyncStreamKeyboardFocus();
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  if (now - ui_->last_x11_activation_poll < 100ms) {
    return;
  }
  ui_->last_x11_activation_poll = now;

  if (!ui_->x11_focus_display) {
    ui_->x11_focus_display = XOpenDisplay(nullptr);
  }
  Display* display = ui_->x11_focus_display;
  const ::Window active_window = X11GetActiveWindow(display);
  const auto pid = active_window ? X11GetWindowProcessId(display, active_window) : std::nullopt;
  const auto title = active_window && (!pid || *pid == static_cast<unsigned long>(getpid()))
                         ? X11WindowTitle(display, active_window) : std::string{};
  ui_->main->set_window_active(title == "CrossDeck");
  if (ui_->wall) {
    const bool wall_active = title == std::string((*ui_->wall)->get_window_title());
    (*ui_->wall)->set_window_active(wall_active);
  }
  SyncGalleryInputFocus();
  for (auto& [_, view] : ui_->streams) {
    const bool active = view.Visible() && title == std::string(view.window->get_session_title());
    view.window->set_window_active(active);
    SetStreamKeyboardFocus(view, active);
    for (auto& [slot, display] : view.display_windows) {
      const bool active_display = title == std::string(display.window->get_display_title());
      display.window->set_window_active(active_display);
      SetStreamKeyboardFocus(view, active_display, slot);
    }
    for (auto& [ra_slot, sub] : view.remote_app_windows) {
      const bool active_sub = title == std::string(sub.window->get_display_title());
      sub.window->set_window_active(active_sub);
      SetStreamKeyboardFocus(view, active_sub, -1, ra_slot);
    }
  }
}
#endif

void GuiApplication::SetStreamKeyboardFocus(StreamView& view, bool focused,
                                            int slot, int remote_app_slot) {
  if (ui_->releasing_input) return;
  const auto& props = view.session;
  const auto& id = props->remote_id_;
  ui::DisplayWindow* display = nullptr;
  if (remote_app_slot >= 1) {
    slot = -1;
    const auto it = view.remote_app_windows.find(remote_app_slot);
    if (it == view.remote_app_windows.end()) return;
    display = &*it->second.window;
  } else if (slot >= 0) {
    const auto it = view.display_windows.find(slot);
    if (it == view.display_windows.end()) return;
    display = &*it->second.window;
  }
  auto& window = display ? display->window() : view.window->window();
  const bool visible = window.is_visible() && !window.is_minimized();
  const bool local_ui = !display && view.window->get_local_input_active();
  focused = focused && visible && props->stream_window_open_ && !props->closing_ &&
      !view.waiting_for_peer && !local_ui &&
      props->connection_status_ == MiniRtcConnectionConnected &&
      (!display || (display->get_control_enabled() &&
                    props->control_mouse_ && !props->view_only_));
#if defined(__APPLE__)
  const bool active = visible && IsStreamWindowActive(window.appkit_view());
#elif defined(_WIN32)
  const auto hwnd = visible ? window.win32_hwnd() : nullptr;
  const bool active = hwnd && GetForegroundWindow() == hwnd;
#endif
#if defined(__APPLE__) || defined(_WIN32)
  if (display) display->set_window_active(active);
  else view.window->set_window_active(active);
  focused = focused && active;
#elif defined(__OHOS__)
  focused = focused && IsHarmonyWindowActive(window);
#else
  focused = focused && (display
      ? display->get_window_active() && display->get_video_input_focused()
      : view.window->get_window_active() && view.window->get_video_input_focused());
#endif
  const bool owns_input = ui_->gallery_control_id.empty() && controlled_remote_id_ == id &&
                          ui_->input_display == slot &&
                          ui_->input_remote_app_slot == remote_app_slot;
  if (!focused) {
    if (owns_input) {
      UpdateStreamKeyboardFocus(false, local_ui, focus_on_stream_window_,
          [this](bool preserve_local_ui) { ReleaseControl(preserve_local_ui); });
    }
    SyncLocalImeState();
    view.SyncPresentationModes();
    return;
  }
  if (focus_on_stream_window_ && owns_input) {
    SyncLocalImeState();
    RestoreClipboardFocus(*props);
    return;
  }
  if (!controlled_remote_id_.empty() || !ui_->gallery_control_id.empty()) ReleaseControl();
  if (remote_app_slot < 1 && !props->display_input_supported_ && props->peer_ &&
      (display || props->legacy_display_input_.Target() >= 0) &&
      !props->legacy_display_input_.Select(props->peer_, display ? slot : props->selected_display_.load()))
    return;
  controlled_remote_id_ = id;
  ui_->input_display = slot;
  ui_->input_remote_app_slot = remote_app_slot;
  focus_on_stream_window_ = true;
  if (!props->view_only_.load()) {
    const RemoteAppSnapshot ra = GetRemoteAppSnapshot(id);
    const int target_ra_slot =
        remote_app_slot >= 1 ? remote_app_slot
                             : (slot < 0 && ra.active ? 0 : -1);
    if (target_ra_slot >= 0 && target_ra_slot < kMaxRemoteAppSlots) {
      const auto& st = ra.slots[static_cast<size_t>(target_ra_slot)];
      if (st.active && !st.closed && st.window_id != 0 &&
          (last_focused_remote_app_peer_ != id ||
           last_focused_remote_app_slot_ != target_ra_slot ||
           last_focused_remote_app_window_id_ != st.window_id)) {
        FocusRemoteAppWindow(id, st.window_id, target_ra_slot);
        last_focused_remote_app_peer_ = id;
        last_focused_remote_app_slot_ = target_ra_slot;
        last_focused_remote_app_window_id_ = st.window_id;
      }
    }
  }
#if defined(_WIN32) || defined(__APPLE__)
  // The hook may see the next shortcut before Slint dispatches a pointer leave.
  const std::function<bool()> target =
      (!display && props->extended_display_only_.load())
          ? std::function<bool()>(StreamExtendedKeyboardTarget(window))
          : std::function<bool()>(StreamKeyboardTarget(window));
  devices_.SetKeyboardCaptureFilter(target);
  if (display) display->on_keyboard_pointer_inside(target);
  else view.window->on_keyboard_pointer_inside(target);
#ifdef _WIN32
  // A repeat or release can reach Slint before the first native capture tick.
  const auto inherited = [this](slint::SharedString text) {
    if (keyboard_capturer_is_started_) return false;
    const int key = SlintKeyToWindowsVk(std::string(text));
    return !IsKeyboardModifier(key) && !keyboard_.HasWindowPress(key);
  };
  if (display) display->on_ignore_inherited_key(inherited);
  else view.window->on_ignore_inherited_key(inherited);
#endif
#endif
#if defined(__linux__) && !defined(__OHOS__)
  keyboard_.SetWaylandSurface(window.wayland_surface());
  if (!keyboard_.UsesWaylandWindow() && IsWaylandSession()) {
    if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
    const auto xid = ActiveX11StreamWindow(ui_->x11_focus_display, window);
    if (xid && X11WindowTitle(ui_->x11_focus_display, xid) ==
                   std::string(display ? display->get_display_title() : view.window->get_session_title())) {
      devices_.SetXWaylandKeyboardWindow(xid);
    }
  }
#endif
  UpdateStreamKeyboardCapture(view);
  SyncLocalImeState();
  CaptureClipboard(props, RemoteSession::ClipboardTarget::Stream);
}

void GuiApplication::CaptureClipboard(const std::shared_ptr<RemoteSession>& viewer,
                                      RemoteSession::ClipboardTarget target) {
  {
    std::unique_lock lock(remote_sessions_mutex_);
    for (const auto& [_, session] : remote_sessions_)
      session->clipboard_target_ = session == viewer ? target : RemoteSession::ClipboardTarget::Inactive;
    viewer->clipboard_focused_ = viewer->control_mouse_;
  }
  clipboard_.SetInputCaptured(viewer->control_mouse_ ? viewer : nullptr);
  if (viewer->control_mouse_) clipboard_.HandleLocalUpdate();
}

void GuiApplication::RestoreClipboardFocus(RemoteSession& session) {
  // A disconnect can clear clipboard focus between two UI ticks without
  // changing which window owns input.
  if (!session.control_mouse_ || session.view_only_ || session.clipboard_focused_) return;
  {
    std::unique_lock lock(remote_sessions_mutex_);
    if (session.closing_ || session.connection_status_ != MiniRtcConnectionConnected) return;
    session.clipboard_focused_ = true;
  }
  clipboard_.HandleLocalUpdate();
}

void GuiApplication::SyncKeyboardLocks() {
  if (privacy_.Snapshot().input_blocked) return;
  // Only take a snapshot when acquiring control. A repair heartbeat before
  // a lock key down must not also send the result of that press.
  KeyboardLocks locks;
#ifdef __APPLE__
  // NumericPad describes the key's location, not the state of Num Lock.
  const auto flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
  locks.caps = (flags & kCGEventFlagMaskAlphaShift) != 0;
#elif defined(_WIN32)
  BYTE state[256]{};
  if (!GetKeyboardState(state)) return;
  const auto read = [&](int vk) -> std::optional<bool> {
    if (state[vk] & 0x80) return {};  // A down event may itself start capture.
    return (state[vk] & 1) != 0;
  };
  locks = {read(VK_CAPITAL), read(VK_NUMLOCK), read(VK_SCROLL)};
#elif defined(__linux__) && !defined(__OHOS__)
  if (keyboard_.UsesWaylandWindow()) return;
  if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
  auto* display = ui_->x11_focus_display;
  if (!display) return;
  const auto read = [display](const char* name) -> std::optional<bool> {
    const Atom atom = XInternAtom(display, name, True);
    Bool enabled = False;
    if (!atom || !XkbGetNamedIndicator(display, atom, nullptr, &enabled, nullptr, nullptr))
      return {};
    return enabled != False;
  };
  locks = {read("Caps Lock"), read("Num Lock"), read("Scroll Lock")};
#endif
  if (!locks.Empty()) keyboard_.SendHeartbeat(true, locks);
}

bool GuiApplication::UpdateStreamKeyboardCapture(StreamView& view) {
  if (!focus_on_stream_window_ || controlled_remote_id_ != view.session->remote_id_)
    return false;
  bool inside = false;
  if (ui_->input_remote_app_slot >= 1) {
    if (auto it = view.remote_app_windows.find(ui_->input_remote_app_slot);
        it != view.remote_app_windows.end()) {
      inside = it->second.window->invoke_keyboard_pointer_inside();
    }
  } else if (ui_->input_display >= 0) {
    if (auto it = view.display_windows.find(ui_->input_display);
        it != view.display_windows.end()) {
      inside = it->second.window->invoke_keyboard_pointer_inside();
    }
  } else {
    inside = view.window->invoke_keyboard_pointer_inside();
  }
  const bool capture = view.session->control_mouse_ && inside;
  const bool was_capturing = std::exchange(start_keyboard_capturer_, capture);
  if (was_capturing && !capture) {
    devices_.StopKeyboardCapturer();
    keyboard_.ForceReleasePressedKeys();
  }
  if (capture && !was_capturing) SyncKeyboardLocks();
#ifdef __APPLE__
  if (capture && !keyboard_.MacRelayActive()) devices_.UpdateMacRelayTarget(true);
  const bool allow_uncoalesced =
      capture && !exit_ && ui_ && !ui_->releasing_input &&
      !view.session->view_only_ &&
      view.session->connection_status_ == MiniRtcConnectionConnected &&
      (ui_->input_display >= 0 || ui_->input_remote_app_slot >= 1 ||
       !view.window->get_local_input_active());
  SetMacMouseCoalescingDisabled(allow_uncoalesced);
#endif
  return capture;
}

bool GuiApplication::AcceptStreamInput(StreamView& view, int slot,
                                       int remote_app_slot) {
  SetStreamKeyboardFocus(view, true, slot, remote_app_slot);
  const int expected_display = remote_app_slot >= 1 ? -1 : slot;
  return !view.waiting_for_peer && !ui_->releasing_input && focus_on_stream_window_ &&
         ui_->input_display == expected_display &&
         ui_->input_remote_app_slot == remote_app_slot &&
         view.session->control_mouse_ && !view.session->view_only_ &&
         controlled_remote_id_ == view.session->remote_id_;
}

bool GuiApplication::RequestWindowFullscreen(StreamView& view) {
  // A shortcut can be the first input after switching between session windows.
  SetStreamKeyboardFocus(view, true);
  if (ui_->releasing_input || !focus_on_stream_window_ || ui_->input_display >= 0 ||
      ui_->input_remote_app_slot >= 1 || !ui_->gallery_control_id.empty() ||
      controlled_remote_id_ != view.session->remote_id_ || view.window->get_local_input_active() ||
      !view.window->invoke_keyboard_pointer_inside() ||
      (keyboard_capturer_is_started_ && !keyboard_capturer_uses_window_events_)) return false;
  devices_.RequestFullscreenToggle();
  return true;
}

bool GuiApplication::WindowFullscreenKeyDown() {
#if defined(_WIN32) || defined(__APPLE__)
  auto* view = FindStreamView(controlled_remote_id_);
  if (!view || !ui_->gallery_control_id.empty()) return false;
#if defined(_WIN32)
  return ui_->window_shortcut.InProgress(view->window->window().win32_hwnd());
#else
  return IsStreamWindowFullscreenKeyDown(view->window->window().appkit_view());
#endif
#else
  return false;
#endif
}

bool GuiApplication::SyncGalleryInputFocus() {
  if (ui_->gallery_control_id.empty() || ui_->releasing_input || !ui_->wall) return false;
  bool focused = ui_->gallery_video_focused;
#if defined(__APPLE__)
  focused = focused && IsGalleryWindowActive();
#elif defined(_WIN32)
  focused = focused && GetForegroundWindow() == (*ui_->wall)->window().win32_hwnd();
#elif defined(__OHOS__)
  focused = focused && IsHarmonyWindowActive((*ui_->wall)->window());
#elif defined(__linux__)
  focused = focused && (*ui_->wall)->get_window_active();
#endif
  // The selection survives an app switch. Only the foreground video owns
  // input, and group control always requires an explicit new takeover.
  if (!focused) {
    if (!gallery_group_control_id_.empty()) ReleaseControl();
    else if (!controlled_remote_id_.empty()) ReleaseInput();
    return false;
  }
  if (ui_->gallery_transition.Active()) return false;
  if (controlled_remote_id_.empty()) {
    auto viewer = FindRemoteSession(ui_->gallery_control_id);
    if (!viewer || viewer->closing_ || viewer->view_only_ || !viewer->control_mouse_ ||
        viewer->clipboard_target_ != RemoteSession::ClipboardTarget::Gallery ||
        viewer->connection_status_ != MiniRtcConnectionConnected) {
      ReleaseControl();
      return false;
    }
    controlled_remote_id_ = viewer->remote_id_;
#if defined(__linux__) && !defined(__OHOS__)
    keyboard_.SetWaylandSurface((*ui_->wall)->window().wayland_surface());
#endif
    SyncKeyboardLocks();
    clipboard_.SetInputCaptured(viewer);
    RestoreClipboardFocus(*viewer);
  }
  return !controlled_remote_id_.empty() && controlled_remote_id_ == ui_->gallery_control_id;
}

void GuiApplication::SyncStreamKeyboardFocus() {
#if defined(__OHOS__)
  ui_->main->set_window_active(IsHarmonyWindowActive(ui_->main->window()));
  if (ui_->wall) (*ui_->wall)->set_window_active(IsHarmonyWindowActive((*ui_->wall)->window()));
#endif
  for (auto& [_, view] : ui_->streams) {
#if defined(__OHOS__)
    view.window->set_window_active(IsHarmonyWindowActive(view.window->window()));
#endif
    SetStreamKeyboardFocus(view, true);
    for (auto& [slot, display] : view.display_windows) SetStreamKeyboardFocus(view, true, slot);
    for (auto& [ra_slot, sub] : view.remote_app_windows) {
      (void)sub;
      SetStreamKeyboardFocus(view, true, -1, ra_slot);
    }
  }
}

GuiApplication::StreamView* GuiApplication::FindStreamView(const std::string& id) {
  if (!ui_) return nullptr;
  auto it = ui_->streams.find(id);
  return it == ui_->streams.end() ? nullptr : &it->second;
}

void GuiApplication::SyncStreamCursor(StreamView& view) {
  auto& stream = view.window;
  const auto& props = view.session;
  HostPlatform platform;
  {
    std::lock_guard lock(props->remote_version_mutex_);
    platform = props->remote_platform_;
  }
  const bool use_remote_cursor = config_center_->UseRemoteCursor();
  auto shape = RemoteCursorShape::default_cursor;
  bool active = false;
  bool suppressed = false;
  CursorState state{};
  int cursor_ra_slot = -1;
  uint64_t id = 0;
  std::shared_ptr<const CapturedCursorImage> bitmap;
  {
    std::lock_guard lock(props->remote_cursor_state_mutex_);
    if (props->connection_status_ == MiniRtcConnectionConnected && props->remote_cursor_state_received_) {
      state = props->remote_cursor_state_;
      cursor_ra_slot = props->remote_cursor_remote_app_slot_;
      active = use_remote_cursor;
      if (active) shape = props->cursor_presentation_.Resolve(SDL_GetTicks(), platform);
      suppressed = CursorPresentation::SuppressCursor(state, shape);
      if (active && !suppressed && state.visible &&
          (state.render_mode == CursorRenderMode::separate ||
           state.render_mode == CursorRenderMode::legacy)) {
        id = state.image_id;
        if (const auto* image = props->cursor_images_.Find(id)) bitmap = *image;
      }
    }
  }
  view.native_cursor_bitmap = bitmap;
  view.native_cursor_image_id = id;
  if (props->connection_status_ == MiniRtcConnectionConnected) {
    view.UpdateNativeCursorWindow();
  } else {
    view.DetachNativeCursor();
  }
  stream->set_use_remote_cursor(use_remote_cursor);
  stream->set_remote_cursor_active(active && props->control_mouse_);
  stream->set_remote_cursor_shape(static_cast<int>(shape));
  stream->set_remote_cursor_suppressed(suppressed && props->control_mouse_);
  const bool was_bitmap = stream->get_remote_cursor_use_bitmap();

  int frame_width, frame_height;
  {
    std::lock_guard lock(props->video_frame_mutex_);
    frame_width = props->video_width_;
    frame_height = props->video_height_;
  }
  stream->set_remote_cursor_frame_width(frame_width);
  stream->set_remote_cursor_frame_height(frame_height);

  if (bitmap && bitmap != view.stream_cursor_pixels.lock()) {
    const auto* texture = view.cursor_textures.Find(id);
    if (!texture || texture->pixels.lock() != bitmap) {
      view.cursor_textures.Insert(id, MakeCursorTexture(bitmap));
      texture = view.cursor_textures.Find(id);
    } else {
      view.cursor_textures.Touch(id);
    }
    stream->set_remote_cursor_image(texture->image);
    stream->set_remote_cursor_bitmap_scale(texture->bitmap_scale);
    stream->set_remote_cursor_image_width(bitmap->width);
    stream->set_remote_cursor_image_height(bitmap->height);
    stream->set_remote_cursor_hotspot_x(bitmap->hotspot_x);
    stream->set_remote_cursor_hotspot_y(bitmap->hotspot_y);
    view.stream_cursor_pixels = bitmap;
  } else if (!bitmap && was_bitmap) {
    stream->set_remote_cursor_image({});
    view.stream_cursor_pixels.reset();
  }
  stream->set_remote_cursor_use_bitmap(bool(bitmap));
  const auto host = HostCursorPositionFor(state, bool(bitmap));
  const auto host_position = [&](int slot, bool separate) {
    ui::HostCursorPosition position{};
    position.valid = separate && !suppressed && slot >= 0 && host.display_id == slot;
    position.x = host.x;
    position.y = host.y;
    return position;
  };
  const auto& legacy = props->legacy_display_input_;
  const int main_slot = props->selected_display_.load();
  stream->set_host_cursor(
      cursor_ra_slot >= 1
          ? ui::HostCursorPosition{}
          : host_position(main_slot,
                          legacy.Target() < 0 || legacy.Target() == main_slot));
  view.SyncNativeCursor();

  for (auto& [slot, display] : view.display_windows) {
    auto& window = display.window;
    const bool legacy_primary = legacy.Target() == slot && legacy.Ready();
    const bool separate = props->separate_display_cursor_supported_ || legacy_primary;
    // Old hosts compose the independent stream. A focus-driven legacy primary
    // instead follows the cursor mode reported on the session's mouse channel.
    window->set_suppress_local_cursor(separate ? suppressed : props->display_input_supported_.load());
    window->set_remote_cursor_shape(separate ? static_cast<int>(shape) : 0);
    window->set_host_cursor(cursor_ra_slot >= 1 ? ui::HostCursorPosition{}
                                                : host_position(slot, separate));
    if (separate && bitmap) {
      if (display.cursor_pixels.lock() != bitmap) {
        window->set_remote_cursor_image(stream->get_remote_cursor_image());
        window->set_remote_cursor_bitmap_scale(stream->get_remote_cursor_bitmap_scale());
        window->set_remote_cursor_hotspot_x(bitmap->hotspot_x);
        window->set_remote_cursor_hotspot_y(bitmap->hotspot_y);
        display.cursor_pixels = bitmap;
      }
    } else if (window->get_remote_cursor_image().size().width > 0) {
      window->set_remote_cursor_image({});
      display.cursor_pixels.reset();
    }
    SyncWindowCursor(window, display.native_cursor_window, bitmap.get(), id);
  }
  for (auto& [ra_slot, sub] : view.remote_app_windows) {
    auto& window = sub.window;
    const bool cursor_here = cursor_ra_slot == ra_slot;
    const bool owns_sub_input =
        controlled_remote_id_ == props->remote_id_ &&
        ui_->gallery_control_id.empty() &&
        ui_->input_remote_app_slot == ra_slot;
    const bool apply_shape = cursor_here || owns_sub_input;
    window->set_suppress_local_cursor(apply_shape && suppressed);
    window->set_remote_cursor_shape(apply_shape ? static_cast<int>(shape) : 0);
    ui::HostCursorPosition sub_pos{};
    sub_pos.valid = cursor_here && !suppressed && state.position_valid;
    sub_pos.x = host.x;
    sub_pos.y = host.y;
    window->set_host_cursor(sub_pos);
    if (apply_shape && bitmap) {
      if (sub.cursor_pixels.lock() != bitmap) {
        window->set_remote_cursor_image(stream->get_remote_cursor_image());
        window->set_remote_cursor_bitmap_scale(stream->get_remote_cursor_bitmap_scale());
        window->set_remote_cursor_hotspot_x(bitmap->hotspot_x);
        window->set_remote_cursor_hotspot_y(bitmap->hotspot_y);
        sub.cursor_pixels = bitmap;
      }
    } else if (window->get_remote_cursor_image().size().width > 0) {
      window->set_remote_cursor_image({});
      sub.cursor_pixels.reset();
    }
    SyncWindowCursor(window, sub.native_cursor_window,
                     apply_shape ? bitmap.get() : nullptr, id);
  }
  SyncSmartGameMouse(view);
  SyncGameCursorPosition(view);
  view.SyncPresentationModes();
}

void GuiApplication::SyncGameCursorPosition(StreamView& view) {
  auto& stream = view.window;
  const auto& props = view.session;
  std::optional<VideoPoint> game_cursor;
  if (stream->get_game_mouse_active() &&
      config_center_->IsGameMouseAlwaysLockEnabled()) {
    const auto status = props->connection_status_.load();
    std::lock_guard lock(props->remote_cursor_state_mutex_);
    const bool remote_cursor_active =
        status == MiniRtcConnectionConnected && props->control_mouse_ &&
        props->remote_cursor_state_received_;
    if (remote_cursor_active) {
      const auto& cursor = props->remote_cursor_state_;
      if (cursor.position_valid &&
          cursor.display_id == props->selected_display_ && cursor.visible &&
          (cursor.render_mode == CursorRenderMode::separate ||
           cursor.render_mode == CursorRenderMode::legacy) &&
          cursor.shape != RemoteCursorShape::none) {
        game_cursor = VideoPoint{cursor.x + cursor.visual_offset_x,
                                 cursor.y + cursor.visual_offset_y};
      }
    }
  }
  float game_cursor_x = -1;
  if (game_cursor) {
    std::lock_guard lock(props->video_frame_mutex_);
    if (props->video_width_ > 0 && props->video_height_ > 0) {
      const float width = stream->get_video_area_width();
      const float height = stream->get_video_area_height();
      const float scale =
          std::min(width / props->video_width_, height / props->video_height_);
      game_cursor_x =
          width * 0.5f + (game_cursor->x - 0.5f) * props->video_width_ * scale;
      stream->set_game_cursor_y(
          height * 0.5f + (game_cursor->y - 0.5f) * props->video_height_ * scale);
    }
  }
  stream->set_game_cursor_x(game_cursor_x);
}

void GuiApplication::SyncStreamWindows() {
  std::map<std::string, std::shared_ptr<RemoteSession>> open;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, session] : remote_sessions_)
      if (!session->closing_ && session->stream_window_open_ &&
          !session->remote_update_only_.load() && session->was_connected_)
        open.emplace(id, session);
  }
  // First rebind any existing StreamView waiting in in-session auto-reconnect
  // to its newly connected replacement session without destroying the window.
  std::vector<std::pair<std::string, std::string>> rekey_streams;
  for (auto& [old_id, view] : ui_->streams) {
    if (!view.in_session_reconnect.Active()) continue;
    auto match = open.find(old_id);
    if (match == open.end() && !view.reconnect_target.pending_session_id.empty()) {
      match = open.find(view.reconnect_target.pending_session_id);
    }
    if (match == open.end() && view.reconnect_target.is_lan &&
        !view.reconnect_target.lan_address.empty()) {
      for (auto candidate = open.begin(); candidate != open.end(); ++candidate) {
        if (candidate->second && candidate->second->lan_session_ &&
            candidate->second->lan_session_->target.address ==
                view.reconnect_target.lan_address &&
            candidate->second->lan_session_->target.port ==
                view.reconnect_target.lan_port) {
          match = candidate;
          break;
        }
      }
    }
    if (match != open.end() && match->second &&
        match->second->connection_status_.load() == MiniRtcConnectionConnected) {
      view.session = match->second;
      view.waiting_for_peer = false;
      view.in_session_reconnect.Reset();
      view.reconnect_target.attempt_in_flight = false;
      view.reconnect_target.pending_session_id.clear();
      view.window->set_recovery_text("");
      view.window->set_recovery_detail("");
      {
        std::lock_guard lock(view.session->remote_cursor_state_mutex_);
        auto cursor_sync_queued = std::make_shared<std::atomic<bool>>(false);
        const std::string new_id = view.session->remote_id_;
        view.session->refresh_cursor_image_ =
            [this, weak = slint::ComponentWeakHandle(view.window), id = new_id,
             queued = std::move(cursor_sync_queued)] {
              if (queued->exchange(true, std::memory_order_acq_rel)) return;
              slint::invoke_from_event_loop([this, weak, id, queued] {
                queued->store(false, std::memory_order_release);
                if (auto handle = weak.lock()) {
                  if (auto* stream_view = FindStreamView(id);
                      stream_view && &*stream_view->window == &**handle)
                    SyncStreamCursor(*stream_view);
                }
              });
            };
      }
      ShowStreamActionToast(
          view, localization::Literal("已自动恢复连接", localization_language_index_));
      if (match->first != old_id) {
        rekey_streams.emplace_back(old_id, match->first);
      }
    }
  }
  for (const auto& [old_id, new_id] : rekey_streams) {
    if (auto node = ui_->streams.extract(old_id)) {
      node.key() = new_id;
      ui_->streams.insert(std::move(node));
    }
  }

  for (auto it = ui_->streams.begin(); it != ui_->streams.end();) {
    if (it->second.in_session_reconnect.Active()) {
      TickInSessionReconnect(it->second);
      ++it;
      continue;
    }
    auto session = open.find(it->first);
    if (session != open.end() && session->second == it->second.session) {
      ++it;
      continue;
    }
    if (ui_->gallery_control_id.empty() && controlled_remote_id_ == it->first)
      ReleaseControl();
    it->second.ResetPresentationModes();
    if (!it->second.display_windows.empty()) {
      for (auto& [_, display] : it->second.display_windows) display.Hide();
      SyncDisplayWindows(it->second);
    }
    if (!it->second.remote_app_windows.empty()) {
      for (auto& [_, sub] : it->second.remote_app_windows) sub.Hide();
      it->second.remote_app_windows.clear();
      it->second.session->display_windows_.CloseAllRemoteApps();
    }
    if (last_focused_remote_app_peer_ == it->first) {
      last_focused_remote_app_peer_.clear();
      last_focused_remote_app_slot_ = -1;
      last_focused_remote_app_window_id_ = 0;
    }
    it->second.SaveSize(*config_center_);
    ui_->pending_remote_app_picker_ids.erase(it->first);
    ui_->pending_cli_remote_app_names.erase(it->first);
    it = ui_->streams.erase(it);
  }
  for (const auto& [id, session] : open) {
    auto [it, created] = ui_->streams.try_emplace(id, session);
    auto& view = it->second;
    if (created) InitializeStreamWindow(view);
    else SyncStreamLiveness(view);
    if (!session->closing_) SyncStreamWindow(view);
  }
  SyncActiveSessionPills();
#ifndef __OHOS__
  UpdateRelativeMouseTimer();
#endif
}

void GuiApplication::SyncStreamLiveness(StreamView& view) {
  if (view.in_session_reconnect.Active()) {
    TickInSessionReconnect(view);
    return;
  }
  const auto& props = view.session;
  const auto& id = props->remote_id_;
  const auto now = std::chrono::steady_clock::now();
  const auto language = localization_language_index_;
  auto& stream = view.window;

  using State = gui_detail::StreamLiveness::State;
  const bool paused = props->preview_subscription_supported_ &&
      props->preview_requested_.request_id && props->preview_requested_.fps == 0;
  const bool monitor = !paused && !props->closing_ &&
      props->connection_status_ == MiniRtcConnectionConnected;
  const auto state = props->stream_liveness_.Poll(monitor, now);
  if (state == State::Waiting) {
    if (!view.waiting_for_peer) {
      view.waiting_for_peer = true;
      view.ResetPresentationModes();
      if (controlled_remote_id_ == id) ReleaseControl();
      // Keep the last decoded frame dimmed underneath the translucent reconnect card
      // instead of blanking to black, while re-arming keyframe requests.
      props->received_display_ = -1;
      if (props->primary_video_expected_) RequestDisplayKeyFrame(*props, props->selected_display_);
    }
    const int silence_sec = props->stream_liveness_.SilenceSeconds(now);
    stream->set_recovery_can_retry(true);
    stream->set_recovery_text(UiText(localization::Literal("网络波动，正在等待远端响应…", language)));
    std::string detail = localization::Literal("已等待 {0} 秒 · 正在尝试自动恢复画面", language);
    if (const auto pos = detail.find("{0}"); pos != std::string::npos) {
      detail.replace(pos, 3, std::to_string((std::max)(1, silence_sec)));
    }
    stream->set_recovery_detail(UiText(detail));
    return;
  }
  if (view.waiting_for_peer) {
    if (state == State::Active && monitor && props->primary_video_expected_ &&
        props->received_display_ < 0) {
      stream->set_recovery_text(UiText(localization::receiving_screen[language]));
      stream->set_recovery_detail("");
      return;
    }
    view.waiting_for_peer = false;
    stream->set_recovery_text("");
    stream->set_recovery_detail("");
  }
  if (state == State::TimedOut) {
    LOG_WARN("Remote stream timed out; starting in-session automatic reconnect for {}", id);
    StartInSessionReconnect(view, /*immediate=*/true);
  }
}

void GuiApplication::InitializeStreamWindow(StreamView& view) {
  auto& stream = view.window;
  ui_theme::Apply(stream, config_center_->GetThemePreference());
  // A DeskHub preview starts without input. Opening its control window
  // promotes it to interactive use unless the user chose view-only mode.
  if (view.session->wall_managed_ && !view.session->view_only_) {
    view.session->control_mouse_ = true;
    view.session->enable_mouse_control_ = true;
    if (ui_->gallery_control_id == view.session->remote_id_)
      ui_->gallery_previous_mouse_control = true;
  }
  if (const auto& direct = view.session->lan_session_) {
    view.endpoint = lan::FormatEndpoint(direct->target.address, direct->target.port);
    // LAN permits simultaneous connections to the same address. Give each
    // window a stable title even when the other connection closes first.
    for (const auto& [_, other] : ui_->streams)
      if (&view != &other && other.endpoint == view.endpoint)
        view.endpoint_window_number = std::max(view.endpoint_window_number,
                                               other.endpoint_window_number + 1);
  } else {
    view.endpoint = FormatPeerId(view.session->remote_id_.c_str());
  }
#if defined(__linux__) && !defined(__OHOS__)
  stream->window().set_xdg_app_id("crossdeck-remote-control");
  ui_->ConfigureLinuxTitlebar(stream, use_x11_custom_titlebar_);
  stream->set_x11_resize_supported(use_x11_custom_titlebar_ &&
                                   ui_->x11_window_resize);
#endif
#if defined(_WIN32)
  InitializeWindowsStreamTitlebar(stream);
  stream->set_fullscreen_shortcut_label("Ctrl+Alt+F");
#elif defined(__APPLE__)
  stream->set_fullscreen_shortcut_label("Globe+F");
#endif
  stream->set_control_hand_cursor_supported(SupportsControlHandCursor(ui_->main->window()));
  RegisterFontAwesome(stream->window());
  ui_localization::ApplyStreamWindowStrings(stream, localization_language_index_);
  ApplyStreamExtraStrings(stream, localization_language_index_);
#if defined(__APPLE__)
  stream->set_mini_window_shortcut_label("Control+Option+O");
#else
  stream->set_mini_window_shortcut_label("Ctrl+Alt+O");
#endif
  stream->set_display_full_names(view.display_model);
  stream->set_displays(view.display_tab_model);
  stream->set_active_session_ids(view.active_session_ids_model);
  stream->set_active_session_labels(view.active_session_labels_model);
  stream->set_remote_resolutions(view.resolution_model);
  stream->set_remote_dpi_options(view.dpi_model);
  stream->set_stats_rows(view.stats_model);
  stream->set_remote_app_windows(view.remote_app_model);
  stream->set_game_hud_style(config_center_->GetGameModeHudStyle());
  stream->set_hide_floating_ball_in_fullscreen(
      config_center_->IsHideFloatingBallInFullscreen());
  if (const auto saved_preset =
          remote_display_settings_.GetQualityPreset(view.session->device_preference_key_)) {
    const int normalized = static_cast<int>(NormalizeVideoQualityPreset(*saved_preset));
    view.applied_quality_preset = normalized;
    stream->set_quality_preset_index(normalized);
  } else {
    view.applied_quality_preset = static_cast<int>(VideoQualityPreset::SmartBalanced);
    stream->set_quality_preset_index(view.applied_quality_preset);
  }
  const int initial_sharpness = config_center_->GetRenderSharpnessMode();
  const int initial_scale_mode = config_center_->GetRenderScaleMode();
  stream->set_render_sharpness_mode(initial_sharpness);
  stream->set_render_scale_mode(initial_scale_mode);
  stream->set_display_scale_factor(
      (std::max)(1.0f, stream->window().scale_factor()));
  view.presenter.SetRenderSharpnessMode(
      NormalizeRenderSharpnessMode(initial_sharpness));
  view.presenter.SetRenderScaleMode(
      NormalizeRenderScaleMode(initial_scale_mode));
  stream->set_native_cursor_supported(kHasNativeStreamCursor);
  BindStreamCallbacks(view);
  {
    std::lock_guard lock(view.session->remote_cursor_state_mutex_);
    auto cursor_sync_queued = std::make_shared<std::atomic<bool>>(false);
    view.session->refresh_cursor_image_ =
        [this, weak = slint::ComponentWeakHandle(stream),
         id = view.session->remote_id_,
         queued = std::move(cursor_sync_queued)] {
          if (queued->exchange(true, std::memory_order_acq_rel)) return;
          slint::invoke_from_event_loop([this, weak, id, queued] {
            // Clear before syncing so updates arriving during SyncStreamCursor
            // schedule one follow-up wakeup without dropping the latest state.
            queued->store(false, std::memory_order_release);
            if (auto handle = weak.lock()) {
              if (auto* stream_view = FindStreamView(id);
                  stream_view && &*stream_view->window == &**handle)
                SyncStreamCursor(*stream_view);
            }
          });
        };
  }
  view.presenter.PrepareWindow(
      stream, [weak_session = std::weak_ptr<RemoteSession>(view.session),
               wakeup = std::atomic_load_explicit(
                   &video_frame_wakeup_, std::memory_order_acquire)] {
        if (auto session = weak_session.lock()) {
          session->frame_dirty_ = true;
          if (wakeup) (*wakeup)();
        }
      });
  view.session->SetVideoRenderer(view.renderer);
  if (stream->get_custom_titlebar()) view.normal_size.height += kStreamTitlebarLogicalHeight;
  if (auto saved = config_center_->GetStreamWindowSize(view.session->device_preference_key_))
    view.normal_size = *saved;
  // Windows waits for the native frame to fit the saved size to the monitor's work area.
#if !defined(_WIN32)
  stream->window().set_size(slint::LogicalSize({
      static_cast<float>(view.normal_size.width), static_cast<float>(view.normal_size.height)}));
#endif
}

void GuiApplication::SetStreamFullscreen(StreamView& view, bool fullscreen,
                                         bool activate_window) {
  (void)activate_window;
  auto& stream = view.window;
#if defined(__APPLE__)
  view.presenter.SetControlHandleOverlay({});
  view.presenter.SetDirectScanoutAllowed(false);
#else
#if defined(_WIN32)
  view.presenter.SetControlHandleOverlay({});
  view.presenter.SetDirectScanoutAllowed(false);
  view.presenter.SetWindowedD3D11Allowed(false);
#endif
  stream->set_fullscreen_enabled(fullscreen);
#endif
  if (!fullscreen && !view.session->net_traffic_stats_button_pressed_) {
    view.presenter.UpdateDirectScanoutStatsOverlay({});
    stream->set_direct_scanout_active(false);
  }
  auto& window = stream->window();
  window.request_redraw();
#if defined(_WIN32)
  view.windows_fullscreen.Set(*stream, fullscreen,
                              /*direct_scanout_active=*/false, activate_window);
  if (fullscreen && activate_window) {
    WindowsStreamFullscreen::ActivateWindow(window.win32_hwnd());
  }
#else
  window.set_fullscreen(fullscreen);
#if defined(__APPLE__)
  if (fullscreen && activate_window) {
    MacActivateWindow(window.appkit_view());
  }
#elif defined(__linux__) && !defined(__OHOS__)
  if (fullscreen && activate_window && window.wayland_surface()) {
    platform::ActivateWaylandWindow(window.wayland_display(),
                                    window.wayland_surface(), {});
  }
#endif
#endif
#if defined(__APPLE__)
  NotifyVideoFrameReady(*view.session);
#endif
}

void GuiApplication::SyncSessionUnlock(StreamView& view) {
  using unlock::Step;
  auto& state = view.session->unlock_;
  const RemoteScreenLockSnapshot lock_snap =
      GetRemoteScreenLockSnapshot(view.session->remote_id_);
  const bool connected = !view.session->closing_ &&
      view.session->connection_status_.load() == MiniRtcConnectionConnected;
  std::shared_ptr<unlock::Password> automatic;
  bool prompt = false, linux_host = false, macos_host = false, allow_blank = false, confirm_blank = false;
  bool confirm_is_pin = false;
  bool unlock_just_accepted = false;
  std::string confirm_account, notice, prompt_nonce, result_reason;
  {
    std::lock_guard lock(state.mutex);
    linux_host = state.offer.IsLinux();
    macos_host = state.offer.IsMacos();
    allow_blank = state.offer.allow_blank && !linux_host && !macos_host;
    if (lock_snap.received && !lock_snap.locked &&
        (!lock_snap.fallback_from_service_status || view.remote_lock_was_locked)) {
      if (state.step == Step::offered || state.step == Step::loading ||
          state.step == Step::prompt) {
        state.step = Step::done;
        state.to_save.reset();
        state.saved.reset();
        state.notice.clear();
        state.result_reason.clear();
      } else if (state.step == Step::done && !state.notice.empty()) {
        state.notice.clear();
        state.result_reason.clear();
      }
    }
    if (!view.session->CanPromptForSessionUnlock() ||
        ((state.step == Step::loading || state.step == Step::prompt || state.step == Step::submitted) &&
          unlock::Clock::now() >= state.deadline)) {
      if (state.step != Step::idle) state.step = Step::done;
      state.to_save.reset();
    }
    if (state.step == Step::offered && !view.unlock_lookup.valid()) {
      state.step = Step::loading;
      view.lookup_nonce = state.offer.nonce;
      const auto history = view.session->history_store_->UnlockHistoryKey(view.session->DeviceRecordId());
      const bool allow_pin = state.offer.IsWindows() && state.offer.pin_supported;
      const bool allow_password = !state.offer.IsWindows() || state.offer.password_supported;
      const std::string preferred_mode =
          (allow_pin && state.offer.default_mode == unlock::kPinMode)
              ? std::string(unlock::kPinMode)
              : std::string(unlock::kPasswordMode);
      std::packaged_task<std::shared_ptr<unlock::SavedPassword>()> task(
          [history, target = state.target, allow_blank, allow_pin, allow_password, preferred_mode] {
            if (preferred_mode == unlock::kPinMode && allow_pin) {
              auto pin_saved = unlock::LookupPasswordForMode(
                  history, target, /*allow_blank=*/false, unlock::kPinMode);
              if (pin_saved && pin_saved->password.HasValue()) return pin_saved;
              if (allow_password) {
                auto pwd_saved = unlock::LookupPasswordForMode(
                    history, target, allow_blank, unlock::kPasswordMode);
                if (pwd_saved && pwd_saved->password.HasValue()) return pwd_saved;
              }
              return pin_saved;
            }
            if (allow_password) {
              auto pwd_saved = unlock::LookupPasswordForMode(
                  history, target, allow_blank, unlock::kPasswordMode);
              if (pwd_saved && pwd_saved->password.HasValue()) return pwd_saved;
              if (allow_pin) {
                auto pin_saved = unlock::LookupPasswordForMode(
                    history, target, /*allow_blank=*/false, unlock::kPinMode);
                if (pin_saved && pin_saved->password.HasValue()) return pin_saved;
              }
              return pwd_saved;
            }
            return unlock::LookupPassword(history, target, allow_blank, allow_pin);
          });
      view.unlock_lookup = task.get_future();
      std::thread(std::move(task)).detach();
    }
    if (view.unlock_lookup.valid() && view.unlock_lookup.wait_for(0ms) == std::future_status::ready) {
      auto value = view.unlock_lookup.get();
      if (state.step == Step::loading && state.offer.nonce == view.lookup_nonce) {
        state.step = Step::prompt;
        state.saved = std::move(value);
        const bool allow_auto_submit =
            (state.manual_trigger || view.session->CanAutoSessionUnlock()) &&
            !state.credentials_rejected_this_lock;
        if (allow_auto_submit && state.saved && !state.saved->confirm &&
            state.saved->password.HasValue() &&
            (!macos_host || !state.saved->password.blank)) {
          const std::string saved_mode = unlock::NormalizeMode(state.saved->password.mode);
          const bool mode_supported =
              saved_mode == unlock::kPinMode
                  ? (state.offer.IsWindows() && state.offer.pin_supported)
                  : (!state.offer.IsWindows() || state.offer.password_supported);
          const bool pin_in_cooldown =
              saved_mode == unlock::kPinMode && state.offer.cooldown_remaining_ms > 0;
          if (mode_supported && !pin_in_cooldown) {
            automatic = std::make_shared<unlock::Password>();
            automatic->text = state.saved->password.text;
            automatic->blank = state.saved->password.blank;
            automatic->mode = saved_mode;
          }
        }
      }
    }
    if (state.step == Step::accepted || state.step == Step::rejected) {
      const bool accepted = state.step == Step::accepted;
      unlock_just_accepted = accepted;
      const bool is_cooldown = !accepted && state.result_reason == "pin_unlock_cooldown";
      const bool mode_matches_saved =
          state.saved &&
          unlock::NormalizeMode(state.submitted_mode) ==
              unlock::NormalizeMode(state.saved->password.mode);
      const bool should_delete_saved =
          unlock::ShouldDeleteSavedCredentialOnRejection(accepted, state.result_reason);
      const bool should_finish_saved =
          state.saved &&
          (accepted ? (state.to_save || (state.saved->confirm && mode_matches_saved))
                    : (should_delete_saved && state.saved->password.HasValue() &&
                       mode_matches_saved));
      if (should_finish_saved) {
        std::packaged_task<bool()> task([saved = state.saved, value = std::move(state.to_save), accepted] {
          return unlock::FinishPassword(*saved, accepted, value.get());
        });
        view.unlock_saved = task.get_future();
        std::thread(std::move(task)).detach();
      }
      state.to_save.reset();
      if (!accepted) {
        if (is_cooldown) {
          state.notice = "PIN 验证冷却中，请稍后再试。";
        } else if (state.result_reason == "pin_unlock_unsupported" ||
                   state.result_reason == "pin_unlock_unavailable") {
          state.notice =
              "当前被控端不支持远程输入 Windows Hello PIN，请改用账号密码或在远端登录界面解锁。";
        } else if (state.result_reason == "password_unlock_unsupported" ||
                   state.result_reason == "password_unlock_unavailable") {
          state.notice = "请在远端登录界面完成解锁。";
        } else if (!state.result_reason.empty() &&
                   !unlock::IsCredentialRejectionReason(state.result_reason)) {
          state.notice = "自动解锁未完成，已保留保存的凭据，请重试。";
        } else if (macos_host) {
          state.notice = "macOS 拒绝了密码，请在远端登录界面重试。";
        } else if (linux_host) {
          state.notice = "Linux 拒绝了密码，请在远端登录界面重试。";
        } else if (state.result_reason == "pin_rejected" ||
                   state.submitted_mode == unlock::kPinMode) {
          state.notice =
              "Windows 拒绝了 Windows Hello PIN。请重试、切换账号密码或在远端登录界面输入。";
        } else if (state.result_reason == "password_rejected" ||
                   state.offer.pin_supported) {
          state.notice =
              "Windows 拒绝了账号密码。请重试、切换 Windows Hello PIN 或在远端登录界面解锁。";
        } else {
          state.notice =
              "Windows 拒绝了账号密码。请关闭此提示，在远端登录界面重试或选择 PIN。";
        }
      }
      state.step = Step::done;
    }
    if (view.unlock_saved.valid() && view.unlock_saved.wait_for(0ms) == std::future_status::ready &&
        !view.unlock_saved.get()) state.notice = "无法保存密码，请检查系统凭据库后重试。";
    prompt = state.step == Step::prompt && !automatic;
    prompt_nonce = state.offer.nonce;
    result_reason = state.result_reason;
    if (prompt && state.saved && state.saved->confirm) {
      const bool saved_mode_supported =
          state.saved->password.IsPin()
              ? (state.offer.IsWindows() && state.offer.pin_supported)
              : (!state.offer.IsWindows() || state.offer.password_supported);
      if (saved_mode_supported) {
        confirm_is_pin = state.offer.IsWindows() && state.offer.pin_supported &&
                         state.saved->password.IsPin();
        confirm_blank = !confirm_is_pin && allow_blank && state.saved->password.blank;
        const auto& account = state.offer.account;
        if (linux_host || macos_host) {
          const auto sep = account.find(':', 6);
          confirm_account = sep != std::string::npos ? account.substr(sep + 1) : account;
        } else {
          confirm_account = account;
        }
      }
    }
    if (state.step == Step::done) state.saved.reset();
    notice = state.notice;
  }
  if (automatic) SubmitSessionUnlock(view.session, std::move(automatic), false);

  const SessionUnlockSnapshot snap = GetSessionUnlockSnapshot(view.session->remote_id_);
  const int lang = localization_language_index_;
  const bool windows_host = snap.is_windows && !linux_host && !macos_host;
  const bool pin_supported = windows_host && snap.pin_supported;
  const bool password_supported = !windows_host || snap.password_supported;
  const uint64_t cooldown_secs_u64 =
      snap.cooldown_remaining_ms > 0 ? (snap.cooldown_remaining_ms + 999) / 1000 : 0;
  const int cooldown_seconds = static_cast<int>(
      (std::min)(cooldown_secs_u64, static_cast<uint64_t>(86400)));
  const bool default_pin =
      pin_supported &&
      (!password_supported || confirm_is_pin ||
       (confirm_account.empty() && snap.default_mode == unlock::kPinMode));

  auto format_cooldown = [&](int seconds) -> std::string {
    if (seconds > 0) {
      std::string text = localization::Literal("PIN 验证冷却中，请 {0} 秒后重试。", lang);
      if (const auto pos = text.find("{0}"); pos != std::string::npos) {
        text.replace(pos, 3, std::to_string(seconds));
      }
      return text;
    }
    return localization::Literal("PIN 验证冷却中，请稍后再试。", lang);
  };

  auto window = view.window;
  if (prompt) {
    if (view.last_unlock_prompt_nonce != prompt_nonce) {
      view.last_unlock_prompt_nonce = prompt_nonce;
      window->set_session_unlock_use_pin(default_pin);
    } else if (!pin_supported && window->get_session_unlock_use_pin()) {
      window->set_session_unlock_use_pin(false);
    } else if (pin_supported && !password_supported &&
               !window->get_session_unlock_use_pin()) {
      window->set_session_unlock_use_pin(true);
    }
  } else {
    view.last_unlock_prompt_nonce.clear();
  }

  std::string rendered_notice;
  if (result_reason == "pin_unlock_cooldown" ||
      notice == "PIN 验证冷却中，请稍后再试。") {
    if (!notice.empty() || cooldown_seconds > 0) {
      rendered_notice = format_cooldown(cooldown_seconds);
    }
  } else if (!notice.empty()) {
    rendered_notice = localization::Literal(notice.c_str(), lang);
  }

  std::string mode_hint;
  if (prompt && windows_host) {
    if (!pin_supported && !password_supported) {
      mode_hint = localization::Literal("请在远端登录界面完成解锁。", lang);
    } else if (!pin_supported) {
      mode_hint = localization::Literal(
          "当前被控端不支持远程输入 Windows Hello PIN，请改用账号密码或在远端登录界面解锁。",
          lang);
    } else if (cooldown_seconds > 0 &&
               (window->get_session_unlock_use_pin() || !password_supported)) {
      mode_hint = format_cooldown(cooldown_seconds);
    }
  }

  if (prompt || !rendered_notice.empty()) {
    window->set_session_unlock_confirm_label(UiText(localization::Literal(
        macos_host ? "确认使用已填写的密码解锁此 macOS 账号"
        : linux_host ? "确认使用已填写的密码解锁此 Linux 账号"
        : confirm_is_pin ? "确认使用已填写的 Windows Hello PIN 解锁此 Windows 账号"
                         : "确认使用已填写的密码解锁此 Windows 账号",
        lang)));
    window->set_session_unlock_password_label(UiText(localization::Literal(
        macos_host ? "macOS 账号密码"
        : linux_host ? "Linux 账号密码"
                     : "Windows 账号密码",
        lang)));
    window->set_session_unlock_blank_label(allow_blank ?
        UiText(localization::Literal("此账号未设置密码", lang)) : slint::SharedString{});
    window->set_session_unlock_pin_label((linux_host || macos_host) ? slint::SharedString{} :
        UiText(localization::Literal("在 Windows 登录界面使用 PIN", lang)));
    window->set_session_unlock_title(UiText(localization::Literal(
        macos_host ? "远端 macOS 已锁屏"
        : linux_host ? "远端 Linux 已锁屏"
                     : "远端 Windows 已锁屏",
        lang)));
    window->set_session_unlock_remember_label(UiText(localization::Literal("下次直接登录", lang)));
    window->set_session_unlock_submit_label(UiText(localization::Literal("解锁", lang)));
    window->set_session_unlock_mode_pin_label(
        UiText(localization::Literal("Windows Hello PIN", lang)));
    window->set_session_unlock_mode_password_label(
        UiText(localization::Literal("Windows 账号密码", lang)));
    window->set_session_unlock_pin_placeholder(
        UiText(localization::Literal("Windows Hello PIN", lang)));
  }
  window->set_session_unlock_is_windows(windows_host);
  window->set_session_unlock_pin_supported(pin_supported);
  window->set_session_unlock_password_supported(password_supported);
  window->set_session_unlock_default_pin(default_pin);
  window->set_session_unlock_cooldown_seconds(cooldown_seconds);
  window->set_session_unlock_mode_hint(UiText(mode_hint));
  window->set_session_unlock_notice(UiText(rendered_notice));
  window->set_session_unlock_confirm_account(UiText(confirm_account));
  window->set_session_unlock_confirm_blank(confirm_blank);
  window->set_session_unlock_prompt(prompt);

  // Sync top-center non-blocking remote lock-screen banner (2A fallback capsule).
  if (!connected || !lock_snap.locked) {
    view.remote_lock_was_locked = false;
    view.remote_lock_banner_dismissed = false;
    view.remote_lock_dismissed_revision = 0;
  } else {
    if (!view.remote_lock_was_locked) {
      view.remote_lock_was_locked = true;
      view.remote_lock_banner_dismissed = false;
    } else if (view.remote_lock_banner_dismissed && lock_snap.revision != 0 &&
               lock_snap.revision != view.remote_lock_dismissed_revision) {
      view.remote_lock_banner_dismissed = false;
    }
    if (unlock_just_accepted) {
      view.remote_lock_banner_dismissed = true;
      view.remote_lock_dismissed_revision = lock_snap.revision;
    }
  }
  const bool lock_banner_visible =
      connected && !view.session->view_only_.load() &&
      !view.session->wall_managed_.load() &&
      !view.session->IsExtendedDisplayOnly() &&
      lock_snap.locked && !view.remote_lock_banner_dismissed;
  const bool lock_unlocking =
      snap.request_in_flight || snap.step == Step::offered ||
      snap.step == Step::loading || snap.step == Step::submitted;
  const uint64_t banner_cooldown_ms = (std::max)(
      static_cast<uint64_t>(lock_snap.cooldown_remaining_ms),
      snap.cooldown_remaining_ms);
  const int banner_cooldown_secs =
      banner_cooldown_ms > 0
          ? static_cast<int>((std::min)((banner_cooldown_ms + 999) / 1000,
                                        static_cast<uint64_t>(86400)))
          : 0;
  const bool button_in_cooldown =
      banner_cooldown_secs > 0 &&
      (lock_snap.reason == "cooldown" || !lock_snap.password_supported);
  const int button_cooldown_secs = button_in_cooldown ? banner_cooldown_secs : 0;

  std::string banner_detail;
  if (lock_snap.reason == "no_accessibility") {
    banner_detail = localization::Literal(
        "请在被控端授予辅助功能权限以启用一键解锁", lang);
  } else if (lock_snap.reason == "unsupported_desktop") {
    banner_detail = localization::Literal(
        "当前桌面环境暂不支持自动解锁", lang);
  } else if (lock_snap.reason == "provider_unavailable") {
    banner_detail = localization::Literal(
        "被控端锁屏服务暂不可用，请手动解锁", lang);
  } else if (lock_snap.reason == "password_auth_disabled") {
    banner_detail = localization::Literal(
        "被控端未启用自动解锁，请手动解锁", lang);
  } else if (banner_cooldown_secs > 0) {
    banner_detail = format_cooldown(banner_cooldown_secs);
  } else if (!lock_snap.unlockable) {
    banner_detail = localization::Literal(
        "暂不支持自动解锁，请手动解锁", lang);
  }

  std::string unlock_btn_label;
  if (button_cooldown_secs > 0) {
    unlock_btn_label = localization::Literal("冷却中 ({0}s)", lang);
    if (const auto pos = unlock_btn_label.find("{0}"); pos != std::string::npos) {
      unlock_btn_label.replace(pos, 3, std::to_string(button_cooldown_secs));
    }
  } else if (lock_unlocking) {
    unlock_btn_label = localization::Literal("解锁中…", lang);
  } else {
    unlock_btn_label = localization::Literal("一键解锁", lang);
  }

  window->set_remote_lock_banner_visible(lock_banner_visible);
  window->set_remote_lock_unlockable(lock_snap.unlockable);
  window->set_remote_lock_unlocking(lock_unlocking);
  window->set_remote_lock_cooldown_seconds(button_cooldown_secs);
  window->set_remote_lock_platform(UiText(lock_snap.platform));
  window->set_remote_lock_title(UiText(localization::Literal("检测到远端已锁屏", lang)));
  window->set_remote_lock_detail(UiText(banner_detail));
  window->set_remote_lock_unlock_label(UiText(unlock_btn_label));
}

void GuiApplication::BindDisplayWindowInput(StreamView& view, int slot) {
  auto& display = view.display_windows.at(slot);
  auto& window = display.window;
  ui_theme::Apply(window, config_center_->GetThemePreference());
  RegisterFontAwesome(window->window());
  window->set_show_display_tab(true);
  const int initial_sharpness = config_center_->GetRenderSharpnessMode();
  const int initial_scale_mode = config_center_->GetRenderScaleMode();
  window->set_render_scale_mode(initial_scale_mode);
  window->set_display_scale_factor(
      (std::max)(1.0f, window->window().scale_factor()));
  display.presenter.SetRenderSharpnessMode(
      NormalizeRenderSharpnessMode(initial_sharpness));
  display.presenter.SetRenderScaleMode(
      NormalizeRenderScaleMode(initial_scale_mode));
  ui_localization::ApplyStreamWindowStrings(window, localization_language_index_);
  window->on_toggle_fullscreen([&display] {
    auto& native = display.window->window();
#if defined(__APPLE__)
    display.presenter.SetControlHandleOverlay({});
    display.presenter.SetDirectScanoutAllowed(false);
    ToggleMacDisplayWindowFullscreen(native.appkit_view());
#else
#if defined(_WIN32)
    display.presenter.SetControlHandleOverlay({});
    display.presenter.SetDirectScanoutAllowed(false);
    display.presenter.SetWindowedD3D11Allowed(false);
#endif
    native.set_fullscreen(!native.is_fullscreen());
#endif
  });
#if defined(_WIN32)
  InitializeWindowsStreamTitlebar(window);
#elif defined(__linux__) && !defined(__OHOS__)
  window->window().set_xdg_app_id("crossdeck-remote-control");
  ui_->ConfigureLinuxTitlebar(window, use_x11_custom_titlebar_);
  window->on_stream_title_drag([&display](int phase, float x, float y) {
    DragWindow(display.window, phase, x, y, display.drag);
  });
#endif
#if defined(_WIN32) || (defined(__linux__) && !defined(__OHOS__))
  window->on_minimize_stream_window([&display] { display.window->window().set_minimized(true); });
  window->on_toggle_maximize_stream_window([&display] {
    auto& native = display.window->window();
    native.set_maximized(!native.is_maximized());
  });
  window->on_close_stream_window([&display] { display.Hide(); });
#endif
  window->window().on_close_requested([&display] {
    display.presenter.SetControlHandleOverlay({});
    display.presenter.SetDirectScanoutAllowed(false);
    display.presenter.SetWindowedD3D11Allowed(false);
    display.presenter.SetLowLatencyMode(false);
    display.DetachCursor();
    return slint::CloseRequestResponse::HideWindow;
  });
  window->on_presentation_overlay_changed([&view] {
    view.SyncPresentationModes();
  });
  window->on_native_cursor_changed([&view, &display] {
    SyncWindowCursor(display.window, display.native_cursor_window,
                     view.native_cursor_bitmap.get(), view.native_cursor_image_id);
    view.SyncPresentationModes();
  });
  window->on_keyboard_focus_changed([this, &view, slot](bool focused) {
    SetStreamKeyboardFocus(view, focused, slot);
  });
  window->on_pointer_input([this, &view, slot](slint::PointerEventButton button,
      slint::PointerEventKind kind, float x, float y, bool shift) {
#if defined(__APPLE__) || defined(_WIN32)
    if (auto it = view.display_windows.find(slot);
        it != view.display_windows.end() &&
        y <= DisplayDirectScanoutPolicy::kTopWakeGuardPoints) {
      it->second.direct_scanout_policy.TriggerTopWake(
          std::chrono::steady_clock::now());
      it->second.presenter.SetControlHandleOverlay({});
      it->second.presenter.SetDirectScanoutAllowed(false);
    }
#endif
#if defined(_WIN32)
    if (auto it = view.display_windows.find(slot);
        it != view.display_windows.end() &&
        !it->second.window->get_fullscreen_enabled() &&
        it->second.window->get_video_area_top() > 0.5f &&
        y <= DisplayWindowedD3D11Policy::kTitlebarHoverMarginPoints) {
      it->second.presenter.SetControlHandleOverlay({});
      it->second.presenter.SetWindowedD3D11Allowed(false);
    }
#endif
    if (kind == slint::PointerEventKind::Cancel) {
      if (controlled_remote_id_ == view.session->remote_id_ && ui_->input_display == slot)
        ReleasePressedMouseButtons();
    } else if (AcceptStreamInput(view, slot)) {
#if defined(_WIN32)
      if (kind == slint::PointerEventKind::Down &&
          button == slint::PointerEventButton::Left) {
        if (auto it = view.display_windows.find(slot);
            it != view.display_windows.end()) {
          if (HWND hwnd = it->second.window->window().win32_hwnd()) {
            const float scale = (std::max)(1.0f, it->second.window->window().scale_factor());
            const int px = static_cast<int>(std::lround(x * scale));
            const int py = static_cast<int>(
                std::lround((it->second.window->get_video_area_top() + y) * scale));
            SetLocalImeAnchorPoint(hwnd, px, py);
          }
        }
      }
#endif
      SendPointerInput(static_cast<int>(button), static_cast<int>(kind), x, y, shift);
    }
  });
  window->on_scroll_input([this, &view, slot](float dx, float dy, float x, float y, bool shift) {
    if (AcceptStreamInput(view, slot))
      SendScrollInput(dx, dy, x, y, shift,
                      IsPreciseScrollEvent(view.display_windows.at(slot).window->window()));
  });
  window->on_key_input([this, &view, slot](slint::SharedString text, bool pressed,
      bool control, bool alt, bool shift, bool meta) {
    if (AcceptStreamInput(view, slot) && UpdateStreamKeyboardCapture(view))
      SendKeyInput(std::string(text), pressed, control, alt, shift, meta);
  });
}

bool GuiApplication::SwitchStreamDisplay(StreamView& view, int slot) {
  const auto& props = view.session;
  if (!props->peer_ || props->closing_ ||
      props->connection_status_ != MiniRtcConnectionConnected || slot < 0) return false;
  bool reliable;
  {
    std::lock_guard lock(props->remote_version_mutex_);
    if (slot >= static_cast<int>(props->display_info_list_.size()) || view.display_windows.contains(slot)) return false;
    // Legacy hosts announce their displays and receive display_id on "data".
    reliable = props->remote_host_info_received_;
  }
  if (controlled_remote_id_ == props->remote_id_) ReleasePressedInput();
  if (IsRemoteAppActive(props->remote_id_)) {
    while (!view.remote_app_windows.empty()) {
      CloseRemoteAppSubWindow(view, view.remote_app_windows.begin()->first,
                              /*notify_host=*/false);
    }
    ExitRemoteApp(props->remote_id_, 0, /*exit_all=*/true);
  }
  RemoteAction action{};
  action.type = ControlType::display_id;
  action.d = slot;
  const auto& channel = reliable ? props->control_data_label_ : props->data_label_;
  const auto send = reliable ? MiniRtcSendReliableDataFrame : MiniRtcSendDataFrame;
  if (!props->display_input_supported_ && props->legacy_display_input_.Target() >= 0) {
    if (!props->legacy_display_input_.Select(props->peer_, slot)) return false;
  } else {
    const auto message = action.to_json();
    if (send(props->peer_, message.data(), message.size(), channel.c_str()) != 0) return false;
  }
  LOG_DEBUG("Requested display {} for {} on {}", slot + 1, props->remote_id_, channel);
  view.detach_after_switch.reset();
  props->display_windows_.Request(slot);
  props->first_frame_retry_ = {};
  return true;
}

void GuiApplication::SyncDisplayWindows(StreamView& view) {
  auto& session = *view.session;
  const bool available = session.display_windows_supported_ && !session.closing_ &&
      session.connection_status_ == MiniRtcConnectionConnected;
  auto& legacy_input = session.legacy_display_input_;
  const bool reset = session.display_subscription_reset_.exchange(false);
  if (legacy_input.Target() >= 0 && (!available || session.display_input_supported_ || reset))
    legacy_input.Reset();
  if (reset) {
    view.subscribed_displays.clear();
    view.detach_after_switch.reset();
    if (view.display_windows.empty()) session.display_windows_.Reset();
  }
  const auto now = std::chrono::steady_clock::now();
  const auto selection = session.display_windows_.Poll(now);
  if (session.selected_display_ != selection.current) {
    if (controlled_remote_id_ == session.remote_id_ && ui_->input_display < 0)
      ReleasePressedInput();
    session.selected_display_ = selection.current;
    view.resolution_choices = {};
    view.window->global<ui::RemoteCursor>().invoke_reset();
    std::lock_guard lock(session.remote_cursor_state_mutex_);
    session.cursor_presentation_ = {};
  }
  if (view.detach_after_switch && selection.pending < 0) {
    const auto [slot, replacement] = *view.detach_after_switch;
    view.detach_after_switch.reset();
    const auto tab = std::find(view.tab_displays.begin(), view.tab_displays.end(), slot);
    if (available && replacement == selection.current && tab != view.tab_displays.end())
      view.window->invoke_open_display_window(int(tab - view.tab_displays.begin()));
  }
  if (view.display_windows.empty() && view.subscribed_displays.empty() && legacy_input.Target() < 0) return;
  bool physical_displays_off;
  {
    std::lock_guard lock(session.privacy_status_mutex_);
    physical_displays_off = session.privacy_status_received_ &&
        session.privacy_status_.supported &&
        session.privacy_status_.state != PrivacyState::failed &&
        session.privacy_status_.physical_displays_off;
  }
  size_t count;
  {
    std::lock_guard lock(session.remote_version_mutex_);
    count = session.display_info_list_.size();
  }
  const int active = session.selected_display_.load();
  const int selected = active < int(count) ? active : 0;
  std::vector<int> requested;
  for (auto it = view.display_windows.begin(); it != view.display_windows.end();) {
    const auto slot = it->first;
    auto& display = it->second;
    if (!available || size_t(slot) >= count || slot == selected ||
        !display.window->window().is_visible()) {
      if (controlled_remote_id_ == session.remote_id_ && ui_->input_display == slot)
        ReleaseControl();
      display.Hide();
      session.display_windows_.Close(slot);
      it = view.display_windows.erase(it);
      continue;
    }
    ++it;
    auto& native = display.window->window();
#if defined(__APPLE__)
    display.window->set_fullscreen_enabled(IsStreamWindowFullscreen(native.appkit_view()));
#else
    display.window->set_fullscreen_enabled(native.is_fullscreen());
    display.window->set_window_maximized(native.is_maximized());
#endif
#if defined(_WIN32)
    if (display.window->get_windows_titlebar() && native.win32_hwnd() &&
        !ConfigureWindowsStreamTitlebar(display.window))
      display.window->set_windows_titlebar(false);
    if (!display.window->get_windows_titlebar()) ConfigureWindowsNativeTitlebar(display.window);
#endif
    auto& frame = *display.frame;
    const bool visible = !native.is_minimized();
    if (visible && !display.window->get_fullscreen_enabled() && !native.is_maximized()) {
      UpdateStreamWindowFit(display.window, display.fit);
    }
    const bool was_visible = frame.visible.exchange(visible);
    if (visible != was_visible) display.presenter.OnVisibilityChanged(visible);
    if (visible && !was_visible) {
      display.visible_since = now;
      display.first_frame_retry = {};
    }
    if (visible && (display.presenter.EnsureAttached() || !was_visible)) frame.MarkDirty();
    if (!physical_displays_off && !display.window->get_display_off_text().empty()) {
      display.visible_since = now;
      display.first_frame_retry = {};
      display.window->set_status(UiText(localization::receiving_screen[localization_language_index_]));
    }
    display.window->set_display_off_text(physical_displays_off
        ? UiText(localization::Literal("隐私屏已关闭实体显示器，请在主窗口查看桌面。", localization_language_index_))
        : slint::SharedString{});
    display.window->set_control_enabled(visible &&
        session.control_mouse_ && !session.view_only_ && display.window->get_display_status().empty() &&
        display.window->get_has_frame());
    const bool owns_input = controlled_remote_id_ == session.remote_id_ &&
        ui_->gallery_control_id.empty() && ui_->input_display == slot && focus_on_stream_window_;
    display.window->set_owns_pointer(owns_input);
    auto handle = visible ? NativeCursorWindow(display.window->window()) : nullptr;
    if (handle != display.native_cursor_window) {
      if (display.native_cursor_window) ClearNativeStreamCursor(display.native_cursor_window);
      display.native_cursor_window = handle;
      display.window->set_native_cursor_active(false);
      display.window->set_native_cursor_transparent(false);
    }
    if (!visible) {
      display.presenter.SetControlHandleOverlay({});
      display.presenter.SetDirectScanoutAllowed(false);
      display.presenter.SetWindowedD3D11Allowed(false);
      display.presenter.SetLowLatencyMode(false);
      continue;
    }
    requested.push_back(slot);
    std::unique_lock lock(frame.mutex, std::try_to_lock);
    if (!lock) continue;
    const auto updated = frame.updated;
    lock.unlock();
    const bool stalled = now - updated > std::chrono::seconds(4);
    const bool waiting = updated < display.visible_since || !display.window->get_has_frame() || stalled;
    const bool paused = session.preview_subscription_supported_ && session.preview_requested_.fps == 0;
    if (display.first_frame_retry.Due(waiting && !physical_displays_off && !paused, now))
      RequestDisplayKeyFrame(session, slot);
    if (stalled) {
      display.window->set_status(UiText(localization::receiving_screen[localization_language_index_]));
    }
  }
  if (legacy_input.Target() >= 0 && session.peer_) {
    const bool owns_input = controlled_remote_id_ == session.remote_id_ && ui_->gallery_control_id.empty();
    const int target = owns_input && ui_->input_display >= 0 && session.control_mouse_ && !session.view_only_
        ? ui_->input_display : selection.pending >= 0 ? selection.pending : selected;
    legacy_input.Select(session.peer_, target);
    if (!session.control_mouse_ || session.view_only_) legacy_input.DiscardPending();
    legacy_input.Flush(session.peer_);
    if (view.display_windows.empty() && legacy_input.Ready()) legacy_input.Reset();
  }
  // Another controller can move the shared capture at any time. Pin our
  // visible main view even if every detached window is minimized. The host
  // skips independent capture of whichever slot it is already broadcasting.
  if (!view.display_windows.empty() && view.Visible() &&
      selected >= 0 && selected < int(count) && selected < kMaxResolutionDisplays)
    requested.insert(std::lower_bound(requested.begin(), requested.end(), selected), selected);
  if (!available) {
    view.subscribed_displays.clear();
    session.display_windows_.Reset();
  } else if (requested != view.subscribed_displays && session.peer_ &&
             now >= view.retry_display_subscription) {
    RemoteAction action{};
    action.type = ControlType::display_windows;
    action.window_displays = requested;
    action.separate_display_cursor = true;
    const auto message = action.to_json();
    if (MiniRtcSendReliableDataFrame(session.peer_, message.data(), message.size(),
                                     session.control_data_label_.c_str()) == 0)
      view.subscribed_displays = std::move(requested);
    else
      view.retry_display_subscription = now + std::chrono::milliseconds(250);
  }
  if (view.display_windows.empty() && view.subscribed_displays.empty())
    session.display_windows_.Unsubscribed();
}

void GuiApplication::SyncStreamDisplayTabs(StreamView& view, bool connected) {
  auto& stream = view.window;
  const auto& props = view.session;
  std::vector<slint::SharedString> displays;
  std::vector<slint::SharedString> tab_labels;
  view.tab_displays.clear();
  if (props->extended_display_only_.load()) {
    stream->set_display_windows_supported(false);
#if defined(__APPLE__)
    stream->set_native_display_hint_x(-1.0f);
    stream->set_native_display_hint_y(-1.0f);
    stream->set_native_display_hint_label(-1);
    stream->set_native_display_tabs(false);
#endif
    ui::UpdateModelRows(*view.display_model, std::move(displays));
    ui::UpdateModelRows(*view.display_tab_model, std::move(tab_labels));
    stream->set_selected_display(-1);
    return;
  }
  int selected = -1;
  std::vector<DisplayInfo> display_info;
  {
    std::lock_guard lock(props->remote_version_mutex_);
    const char* reason = props->display_windows_reported_ ? "设备不支持" : "被控端版本过低，请升级到最新版本。";
    if (!connected || props->closing_) reason = "未连接";
    stream->set_display_window_disabled_hint(UiText(localization::Literal(reason, localization_language_index_)));
    display_info = props->display_info_list_;
  }
  displays.reserve(display_info.size());
  tab_labels.reserve(display_info.size());
  for (size_t index = 0; index < display_info.size(); ++index) {
    const auto& name = display_info[index].name;
    auto full_name = UiText(localization::FormatDisplayLabel(index, name, localization_language_index_));
    const auto& type = name == kCrossDeskVirtualDisplayName
        ? localization::Literal("虚拟屏", localization_language_index_)
        : localization::display_screen[localization_language_index_];
    auto tab_label = UiText(type + " " + std::to_string(index + 1));
    if (auto detached = view.display_windows.find(int(index)); detached != view.display_windows.end()) {
      auto& window = detached->second.window;
      auto title = full_name + " — " + stream->get_session_title();
      if (!props->control_mouse_ || props->view_only_)
        title = title + " · " + stream->global<ui::StreamStrings>().get_view_only();
#if defined(__APPLE__)
      if (!detached->second.titlebar_ready || window->get_display_title() != title) {
        detached->second.titlebar_ready = ConfigureDetachedDisplayTab(
            window->window().appkit_view(), std::string(tab_label), std::string(full_name),
            std::string(window->global<ui::StreamStrings>().get_fullscreen_window()));
        window->set_show_display_tab(!detached->second.titlebar_ready);
      }
#endif
      window->set_display_label(tab_label);
      window->set_display_full_name(full_name);
      window->set_display_title(title);
      continue;
    }
    if (props->selected_display_ == int(index)) selected = int(view.tab_displays.size());
    view.tab_displays.push_back(int(index));
    tab_labels.emplace_back(std::move(tab_label));
    displays.emplace_back(std::move(full_name));
  }
  const bool can_open = connected && !props->closing_ && props->display_windows_supported_ &&
                        view.tab_displays.size() > 1;
  stream->set_display_windows_supported(can_open);
#if defined(__APPLE__)
  auto* metal = dynamic_cast<MacMetalVideoRenderer*>(view.renderer.get());
  const bool seamless_remote_app =
      stream->get_remote_app_active() && stream->get_remote_app_seamless();
  const bool native_tabs = metal && metal->IsAttached() && !seamless_remote_app;
  const auto& strings = stream->global<ui::StreamStrings>();
  const auto open_label = strings.get_open_display_window();
  const auto open_help = can_open ? strings.get_display_window_quality_hint() : stream->get_display_window_tooltip();
  if (native_tabs &&
      (stream->get_native_display_tabs() != native_tabs || view.titlebar_labels != tab_labels ||
       view.titlebar_full_names != displays ||
       view.titlebar_open_label != open_label ||
       view.titlebar_open_help != open_help || view.titlebar_can_open != can_open)) {
    view.titlebar_labels = tab_labels;
    view.titlebar_full_names = displays;
    view.titlebar_selection = selected;
    view.titlebar_open_label = open_label;
    view.titlebar_open_help = open_help;
    view.titlebar_can_open = can_open;
    metal->SetDisplayTabs(std::vector<std::string>(tab_labels.begin(), tab_labels.end()),
        std::vector<std::string>(displays.begin(), displays.end()),
        selected, can_open, std::string(open_label), std::string(open_help),
        [weak = slint::ComponentWeakHandle(stream)](int index, bool open) {
          if (auto window = weak.lock()) (*window)->invoke_activate_display_tab(index, open);
        });
  } else if (native_tabs && view.titlebar_selection != selected) {
    view.titlebar_selection = selected;
    metal->SetSelectedDisplayTab(selected);
  }
  const auto hover = native_tabs && view.Visible() && !stream->get_fullscreen_transitioning()
      ? metal->HoveredDisplayTab() : MacMetalVideoRenderer::DisplayTabHover{};
  stream->set_native_display_hint_x(hover.x);
  stream->set_native_display_hint_y(hover.y);
  stream->set_native_display_hint_label(hover.label_index);
  stream->set_native_display_tabs(native_tabs);
#endif
  ui::UpdateModelRows(*view.display_model, std::move(displays));
  ui::UpdateModelRows(*view.display_tab_model, std::move(tab_labels));
  stream->set_selected_display(selected);
}

void GuiApplication::ApplyRemoteAppSeamlessMode(StreamView& view, bool enabled) {
  auto& stream = view.window;
  stream->set_remote_app_seamless(enabled);
  view.remote_app_seamless_applied = enabled;
#if defined(_WIN32)
  if (HWND hwnd = stream->window().win32_hwnd()) {
    SetWindowsStreamSeamless(stream, enabled);
    if (!enabled) {
      ClearSeamlessFloatingBallRect(hwnd);
    }
  }
#elif defined(__APPLE__)
  if (void* appkit_view = stream->window().appkit_view()) {
    SetMacStreamWindowSeamless(appkit_view, enabled);
  }
#endif
  // Force exact refit on next tick for the changed titlebar/chrome inset.
  view.remote_app_adapted_width = 0;
  view.remote_app_adapted_height = 0;
  view.SyncPresentationModes();
}

void GuiApplication::AdaptStreamWindowForRemoteApp(StreamView& view,
                                                   int target_width,
                                                   int target_height,
                                                   bool force_after_restore) {
  auto& stream = view.window;
  auto& native = stream->window();
  if (view.position_attempts > 0 || !view.Visible() || view.Fullscreen() ||
      view.mini_window_active ||
      (!force_after_restore && native.is_maximized()) || target_width <= 0 ||
      target_height <= 0) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (now < view.remote_app_suppress_remote_adapt_until) {
    return;
  }
  const bool offset_changed =
      (view.remote_app_frame_offset_x != view.remote_app_applied_offset_x) ||
      (view.remote_app_frame_offset_y != view.remote_app_applied_offset_y);
  if (!offset_changed && view.remote_app_adapted_width > 0 &&
      view.remote_app_adapted_height > 0 &&
      std::abs(target_width - view.remote_app_adapted_width) <= 2 &&
      std::abs(target_height - view.remote_app_adapted_height) <= 2) {
    return;
  }
  const bool seamless =
      stream->get_remote_app_active() && stream->get_remote_app_seamless();
  const float titlebar_h =
      seamless ? 0.0f : (std::max)(0.0f, stream->get_video_area_top());
  const float scale = (std::max)(native.scale_factor(), 1.0f);
  const auto display = window_work_area::DisplayOf(native);
  const auto area = window_work_area::Query(display, scale);
  const bool undecorated =
      seamless || stream->get_custom_titlebar() || stream->get_windows_titlebar();
  const auto frame = window_work_area::NativeFrame(native, undecorated);
  const auto limit =
      area ? area->ClientLimit(frame) : window_work_area::Size{1600.0f, 900.0f};
  const float min_w = seamless ? float(kRemoteAppSafeMinWidth) : 640.0f;
  const float min_h = seamless ? float(kRemoteAppSafeMinHeight) : 360.0f;
  const float max_w = (std::max)(min_w, limit.width * 0.94f);
  const float max_video_h = (std::max)(min_h, limit.height * 0.94f - titlebar_h);
  // Remote capture dimensions are physical pixels; convert to local logical units.
  float w = float(target_width) / scale;
  float h = float(target_height) / scale;
  float effective_scale = scale;
  if (w > max_w || h > max_video_h) {
    const float shrink = (std::min)(max_w / w, max_video_h / h);
    w *= shrink;
    h *= shrink;
    if (shrink > 1e-4f) {
      effective_scale = scale / shrink;
    }
  }
  if (w < min_w) {
    const float grow = min_w / w;
    w = min_w;
    h = (std::min)(max_video_h, h * grow);
  }
  if (h < min_h) {
    const float grow = min_h / h;
    h = min_h;
    w = (std::min)(max_w, w * grow);
  }
  w = std::clamp(std::round(w), min_w, max_w);
  h = std::clamp(std::round(h), min_h, max_video_h);
  const float total_h = h + titlebar_h;
  const auto current = window_work_area::CurrentSize(native);
  const auto raw_pos = native.position();
  const bool size_changed = std::abs(current.width - w) > 1.5f ||
                            std::abs(current.height - total_h) > 1.5f;
  if (size_changed) {
    view.fit.preferred.NoteHostResize(current, {w, total_h});
    native.set_size(slint::LogicalSize(slint::Size<float>{w, total_h}));
    view.remote_app_last_programmatic_resize = now;
    view.remote_app_last_observed_size = slint::PhysicalSize({
        static_cast<uint32_t>((std::max)(1L, std::lround(w * scale))),
        static_cast<uint32_t>((std::max)(1L, std::lround(total_h * scale)))});
  }
  if (offset_changed) {
    if (window_work_area::CanPosition(native)) {
#if defined(__APPLE__)
      const double pos_scale = static_cast<double>(scale);
      const double desktop_scale =
          area ? static_cast<double>(area->scale) : 1.0;
#else
      const double pos_scale = 1.0;
      const double desktop_scale =
          area ? static_cast<double>(area->scale) : static_cast<double>(scale);
#endif
      const double cur_x = static_cast<double>(raw_pos.x) / pos_scale;
      const double cur_y = static_cast<double>(raw_pos.y) / pos_scale;
      const RemoteAppRect work_bounds =
          area ? RemoteAppRect{area->bounds.x, area->bounds.y,
                               area->bounds.width, area->bounds.height}
               : RemoteAppRect{};
      const double outer_w_desktop =
          static_cast<double>(w + frame.width) * desktop_scale;
      const double outer_h_desktop =
          static_cast<double>(total_h + frame.height) * desktop_scale;
      const auto anchored = ComputeRemoteAppAnchoredPosition(
          cur_x, cur_y, view.remote_app_applied_offset_x,
          view.remote_app_applied_offset_y, view.remote_app_frame_offset_x,
          view.remote_app_frame_offset_y, view.remote_app_anchor_shift_x,
          view.remote_app_anchor_shift_y, static_cast<double>(effective_scale),
          desktop_scale, work_bounds, outer_w_desktop, outer_h_desktop);
      window_work_area::SetPosition(
          native, window_work_area::PhysicalPosition{anchored.pos_x,
                                                     anchored.pos_y});
      view.remote_app_anchor_shift_x = anchored.next_anchor_shift_x;
      view.remote_app_anchor_shift_y = anchored.next_anchor_shift_y;
    }
    view.remote_app_applied_offset_x = view.remote_app_frame_offset_x;
    view.remote_app_applied_offset_y = view.remote_app_frame_offset_y;
    view.remote_app_last_programmatic_resize = now;
  }
  view.remote_app_adapted_width = target_width;
  view.remote_app_adapted_height = target_height;
}

bool GuiApplication::OpenRemoteAppSubWindow(StreamView& view, int slot,
                                            uint64_t target_window_id) {
  if (slot < 1 || slot >= kMaxRemoteAppSlots || !view.session) return false;
  if (auto existing = view.remote_app_windows.find(slot);
      existing != view.remote_app_windows.end()) {
    if (target_window_id != 0) existing->second.window_id = target_window_id;
    existing->second.window->window().set_minimized(false);
    existing->second.window->show();
    return true;
  }
  auto frame = view.session->display_windows_.OpenRemoteApp(
      slot, std::atomic_load_explicit(&video_frame_wakeup_,
                                      std::memory_order_acquire));
  if (!frame) return false;
  auto [it, inserted] =
      view.remote_app_windows.try_emplace(slot, slot, std::move(frame));
  if (!inserted) return false;
  auto& sub = it->second;
  sub.window_id = target_window_id;
  sub.seamless_pref = view.remote_app_seamless_pref;
  sub.window->set_remote_app_mode(true);
  sub.window->set_remote_app_seamless(sub.seamless_pref);
  sub.window->set_show_display_tab(false);
  sub.window->set_status(
      UiText(localization::receiving_screen[localization_language_index_]));
  BindRemoteAppSubWindowInput(view, slot);
  PositionWindowAtCenter(
      sub.window, view.window->window(), sub.fit, 800.0f,
      560.0f + (!sub.seamless_pref && sub.window->get_custom_titlebar()
                    ? float(kStreamTitlebarLogicalHeight)
                    : 0.0f));
  sub.window->window().set_minimized(false);
  sub.window->show();
#if defined(_WIN32)
  ConfigureWindowsWindowIcons(sub.window->window().win32_hwnd());
  if (sub.window->window().win32_hwnd()) {
    SetWindowsStreamSeamless(sub.window, sub.seamless_pref);
    sub.seamless_applied = sub.seamless_pref;
  }
  SetForegroundWindow(sub.window->window().win32_hwnd());
#elif defined(__APPLE__)
  if (void* appkit_view = sub.window->window().appkit_view()) {
    SetMacStreamWindowSeamless(appkit_view, sub.seamless_pref);
    sub.seamless_applied = sub.seamless_pref;
    MacActivateWindow(appkit_view);
  }
#elif defined(__linux__) && !defined(__OHOS__)
  sub.seamless_applied = sub.seamless_pref;
  auto& native = sub.window->window();
  if (native.wayland_surface()) {
    platform::ActivateWaylandWindow(native.wayland_display(),
                                    native.wayland_surface(), {});
  }
#else
  sub.seamless_applied = sub.seamless_pref;
#endif
  sub.last_observed_size = sub.window->window().size();
  sub.last_programmatic_resize = std::chrono::steady_clock::now();
  return true;
}

void GuiApplication::CloseRemoteAppSubWindow(StreamView& view, int slot,
                                             bool notify_host) {
  auto it = view.remote_app_windows.find(slot);
  if (it == view.remote_app_windows.end()) return;
  const std::string id = view.session ? view.session->remote_id_ : std::string{};
  if (controlled_remote_id_ == id && ui_->input_remote_app_slot == slot) {
    ReleaseControl();
  }
#if defined(_WIN32)
  if (HWND hwnd = it->second.window->window().win32_hwnd()) {
    if (local_ime_hwnd_ == static_cast<void*>(hwnd)) {
      CancelLocalImeComposition(hwnd);
      SetLocalImeConfig(hwnd, false, {}, {});
      local_ime_hwnd_ = nullptr;
      local_ime_hwnd_enabled_ = false;
      local_ime_remote_id_.clear();
      SetLocalImeEnabled(false);
      SetLocalImeComposing(false);
    }
  }
#endif
  if (last_focused_remote_app_peer_ == id &&
      last_focused_remote_app_slot_ == slot) {
    last_focused_remote_app_peer_.clear();
    last_focused_remote_app_slot_ = -1;
    last_focused_remote_app_window_id_ = 0;
  }
  it->second.Hide();
  if (view.session) {
    view.session->display_windows_.CloseRemoteApp(slot);
  }
  view.remote_app_windows.erase(it);
  if (notify_host && view.session && !view.session->closing_ &&
      view.session->connection_status_.load() == MiniRtcConnectionConnected &&
      IsRemoteAppSupported(id)) {
    ExitRemoteApp(id, slot, /*exit_all=*/false);
  }
}

void GuiApplication::BindRemoteAppSubWindowInput(StreamView& view, int slot) {
  auto& sub = view.remote_app_windows.at(slot);
  auto& window = sub.window;
  ui_theme::Apply(window, config_center_->GetThemePreference());
  RegisterFontAwesome(window->window());
  window->set_render_scale_mode(ConfigCenter::kRenderScaleModeFit);
  window->set_display_scale_factor(
      (std::max)(1.0f, window->window().scale_factor()));
  sub.presenter.SetRenderSharpnessMode(
      NormalizeRenderSharpnessMode(config_center_->GetRenderSharpnessMode()));
  sub.presenter.SetRenderScaleMode(RenderScaleMode::Fit);
  ui_localization::ApplyStreamWindowStrings(window, localization_language_index_);
  window->on_toggle_fullscreen([&sub] {
    auto& native = sub.window->window();
#if defined(__APPLE__)
    sub.presenter.SetControlHandleOverlay({});
    sub.presenter.SetDirectScanoutAllowed(false);
    ToggleMacDisplayWindowFullscreen(native.appkit_view());
#else
#if defined(_WIN32)
    sub.presenter.SetControlHandleOverlay({});
    sub.presenter.SetDirectScanoutAllowed(false);
    sub.presenter.SetWindowedD3D11Allowed(false);
#endif
    native.set_fullscreen(!native.is_fullscreen());
#endif
  });
#if defined(_WIN32)
  InitializeWindowsStreamTitlebar(window);
#elif defined(__linux__) && !defined(__OHOS__)
  window->window().set_xdg_app_id("crossdeck-remote-control");
  ui_->ConfigureLinuxTitlebar(window, use_x11_custom_titlebar_);
  window->set_x11_resize_supported(use_x11_custom_titlebar_ &&
                                   ui_->x11_window_resize);
  window->on_stream_title_drag([&sub](int phase, float x, float y) {
    DragWindow(sub.window, phase, x, y, sub.drag);
  });
#endif
  window->on_request_window_resize([this, &sub](int direction) {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    (void)sub;
    if (!ui_ || !ui_->x11_window_resize) return;
    if (!IsValidX11ResizeDirection(direction)) return;
    if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
    StartX11WindowResize(direction, ui_->x11_focus_display, 0);
#else
    (void)this;
    (void)sub;
    (void)direction;
#endif
  });
  window->on_start_seamless_window_move([&sub](int phase, float x, float y) {
#if defined(_WIN32)
    (void)x;
    (void)y;
    if (phase == 1) {
      if (HWND hwnd = sub.window->window().win32_hwnd()) {
        ReleaseCapture();
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
      }
    }
#elif defined(__APPLE__)
    (void)sub;
    (void)x;
    (void)y;
    if (phase == 1) StartNativeWindowDrag();
#elif defined(__linux__) && !defined(__OHOS__)
    DragWindow(sub.window, phase, x, y, sub.drag);
#else
    (void)sub;
    (void)phase;
    (void)x;
    (void)y;
#endif
  });
  window->on_open_remote_app_picker([this, &view] {
    const auto& props = view.session;
    if (!props || props->closing_) return;
    view.window->window().set_minimized(false);
    view.window->show();
#if defined(__APPLE__)
    MacActivateWindow(view.window->window().appkit_view());
#elif defined(_WIN32)
    SetForegroundWindow(view.window->window().win32_hwnd());
#endif
    view.window->set_remote_app_picker_open(true);
    RequestRemoteAppList(props->remote_id_);
  });
  window->on_toggle_remote_app_seamless([&view, &sub] {
    sub.seamless_pref = !sub.seamless_pref;
    sub.window->set_remote_app_seamless(sub.seamless_pref);
    sub.seamless_applied = sub.seamless_pref;
#if defined(_WIN32)
    if (HWND hwnd = sub.window->window().win32_hwnd()) {
      SetWindowsStreamSeamless(sub.window, sub.seamless_pref);
      if (!sub.seamless_pref) {
        ClearSeamlessFloatingBallRect(hwnd);
      }
    }
#elif defined(__APPLE__)
    if (void* appkit_view = sub.window->window().appkit_view()) {
      SetMacStreamWindowSeamless(appkit_view, sub.seamless_pref);
    }
#endif
    sub.adapted_width = 0;
    sub.adapted_height = 0;
    view.SyncPresentationModes();
  });
  window->on_presentation_overlay_changed([&view] {
    view.SyncPresentationModes();
  });
  window->on_minimize_stream_window([&sub] {
    sub.window->window().set_minimized(true);
  });
  window->on_toggle_maximize_stream_window([&sub] {
    auto& native = sub.window->window();
    native.set_maximized(!native.is_maximized());
  });
  // Defer erasing the sub-window until SyncRemoteAppSubWindows so we never
  // destroy a Slint component from inside its own callback stack.
  window->on_close_stream_window([&sub] { sub.Hide(); });
  window->window().on_close_requested([&sub] {
    sub.frame->visible = false;
    sub.presenter.SetControlHandleOverlay({});
    sub.presenter.SetDirectScanoutAllowed(false);
    sub.presenter.SetWindowedD3D11Allowed(false);
    sub.presenter.SetLowLatencyMode(false);
    sub.DetachCursor();
    return slint::CloseRequestResponse::HideWindow;
  });
  window->on_native_cursor_changed([&view, &sub] {
    SyncWindowCursor(sub.window, sub.native_cursor_window,
                     view.native_cursor_bitmap.get(),
                     view.native_cursor_image_id);
    view.SyncPresentationModes();
  });
  window->on_keyboard_focus_changed([this, &view, slot](bool focused) {
    SetStreamKeyboardFocus(view, focused, -1, slot);
  });
  window->on_pointer_input([this, &view, slot](slint::PointerEventButton button,
                                               slint::PointerEventKind kind,
                                               float x, float y, bool shift) {
#if defined(__APPLE__) || defined(_WIN32)
    if (auto it = view.remote_app_windows.find(slot);
        it != view.remote_app_windows.end() &&
        it->second.window->get_fullscreen_enabled() &&
        y <= DisplayDirectScanoutPolicy::kTopWakeGuardPoints) {
      it->second.direct_scanout_policy.TriggerTopWake(
          std::chrono::steady_clock::now());
      it->second.presenter.SetControlHandleOverlay({});
      it->second.presenter.SetDirectScanoutAllowed(false);
    }
#endif
#if defined(_WIN32)
    if (auto it = view.remote_app_windows.find(slot);
        it != view.remote_app_windows.end() &&
        !it->second.window->get_fullscreen_enabled() &&
        it->second.window->get_video_area_top() > 0.5f &&
        y <= DisplayWindowedD3D11Policy::kTitlebarHoverMarginPoints) {
      it->second.presenter.SetControlHandleOverlay({});
      it->second.presenter.SetWindowedD3D11Allowed(false);
    }
#endif
    if (kind == slint::PointerEventKind::Cancel) {
      if (controlled_remote_id_ == view.session->remote_id_ &&
          ui_->input_remote_app_slot == slot) {
        ReleasePressedMouseButtons();
      }
    } else if (AcceptStreamInput(view, -1, slot)) {
#if defined(_WIN32)
      if (kind == slint::PointerEventKind::Down &&
          button == slint::PointerEventButton::Left) {
        if (auto it = view.remote_app_windows.find(slot);
            it != view.remote_app_windows.end()) {
          if (HWND hwnd = it->second.window->window().win32_hwnd()) {
            const float scale = (std::max)(1.0f, it->second.window->window().scale_factor());
            const int px = static_cast<int>(std::lround(x * scale));
            const int py = static_cast<int>(
                std::lround((it->second.window->get_video_area_top() + y) * scale));
            SetLocalImeAnchorPoint(hwnd, px, py);
          }
        }
      }
#endif
      SendPointerInput(static_cast<int>(button), static_cast<int>(kind), x, y,
                       shift);
    }
  });
  window->on_scroll_input(
      [this, &view, slot](float dx, float dy, float x, float y, bool shift) {
        if (AcceptStreamInput(view, -1, slot)) {
          if (auto it = view.remote_app_windows.find(slot);
              it != view.remote_app_windows.end()) {
            SendScrollInput(dx, dy, x, y, shift,
                            IsPreciseScrollEvent(it->second.window->window()));
          }
        }
      });
  window->on_key_input([this, &view, slot](slint::SharedString text,
                                           bool pressed, bool control, bool alt,
                                           bool shift, bool meta) {
    if (AcceptStreamInput(view, -1, slot) && UpdateStreamKeyboardCapture(view)) {
      SendKeyInput(std::string(text), pressed, control, alt, shift, meta);
    }
  });
}

void GuiApplication::AdaptRemoteAppSubWindowSize(StreamView& view, int slot,
                                                 int target_width,
                                                 int target_height,
                                                 bool force_after_restore) {
  auto it = view.remote_app_windows.find(slot);
  if (it == view.remote_app_windows.end() || target_width <= 0 ||
      target_height <= 0) {
    return;
  }
  auto& sub = it->second;
  auto& native = sub.window->window();
  if (!native.is_visible() || native.is_minimized() ||
      sub.window->get_fullscreen_enabled() ||
      (!force_after_restore && native.is_maximized())) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (now < sub.suppress_remote_adapt_until) return;
  const bool offset_changed =
      (sub.remote_app_frame_offset_x != sub.remote_app_applied_offset_x) ||
      (sub.remote_app_frame_offset_y != sub.remote_app_applied_offset_y);
  if (!offset_changed && sub.adapted_width > 0 && sub.adapted_height > 0 &&
      std::abs(target_width - sub.adapted_width) <= 2 &&
      std::abs(target_height - sub.adapted_height) <= 2) {
    return;
  }
  const bool seamless = sub.window->get_remote_app_seamless();
  const float titlebar_h =
      seamless ? 0.0f : (std::max)(0.0f, sub.window->get_video_area_top());
  const float scale = (std::max)(native.scale_factor(), 1.0f);
  const auto display = window_work_area::DisplayOf(native);
  const auto area = window_work_area::Query(display, scale);
  const bool undecorated = seamless || sub.window->get_custom_titlebar() ||
                           sub.window->get_windows_titlebar();
  const auto frame = window_work_area::NativeFrame(native, undecorated);
  const auto limit =
      area ? area->ClientLimit(frame) : window_work_area::Size{1600.0f, 900.0f};
  const float min_w = seamless ? float(kRemoteAppSafeMinWidth) : 480.0f;
  const float min_h = seamless ? float(kRemoteAppSafeMinHeight) : 270.0f;
  const float max_w = (std::max)(min_w, limit.width * 0.94f);
  const float max_video_h = (std::max)(min_h, limit.height * 0.94f - titlebar_h);
  float w = float(target_width) / scale;
  float h = float(target_height) / scale;
  float effective_scale = scale;
  if (w > max_w || h > max_video_h) {
    const float shrink = (std::min)(max_w / w, max_video_h / h);
    w *= shrink;
    h *= shrink;
    if (shrink > 1e-4f) {
      effective_scale = scale / shrink;
    }
  }
  if (w < min_w) {
    const float grow = min_w / w;
    w = min_w;
    h = (std::min)(max_video_h, h * grow);
  }
  if (h < min_h) {
    const float grow = min_h / h;
    h = min_h;
    w = (std::min)(max_w, w * grow);
  }
  w = std::clamp(std::round(w), min_w, max_w);
  h = std::clamp(std::round(h), min_h, max_video_h);
  const float total_h = h + titlebar_h;
  const auto current = window_work_area::CurrentSize(native);
  const auto raw_pos = native.position();
  const bool size_changed = std::abs(current.width - w) > 1.5f ||
                            std::abs(current.height - total_h) > 1.5f;
  if (size_changed) {
    sub.fit.preferred.NoteHostResize(current, {w, total_h});
    native.set_size(slint::LogicalSize(slint::Size<float>{w, total_h}));
    sub.last_programmatic_resize = now;
    sub.last_observed_size = slint::PhysicalSize({
        static_cast<uint32_t>((std::max)(1L, std::lround(w * scale))),
        static_cast<uint32_t>((std::max)(1L, std::lround(total_h * scale)))});
  }
  if (offset_changed) {
    if (window_work_area::CanPosition(native)) {
#if defined(__APPLE__)
      const double pos_scale = static_cast<double>(scale);
      const double desktop_scale =
          area ? static_cast<double>(area->scale) : 1.0;
#else
      const double pos_scale = 1.0;
      const double desktop_scale =
          area ? static_cast<double>(area->scale) : static_cast<double>(scale);
#endif
      const double cur_x = static_cast<double>(raw_pos.x) / pos_scale;
      const double cur_y = static_cast<double>(raw_pos.y) / pos_scale;
      const RemoteAppRect work_bounds =
          area ? RemoteAppRect{area->bounds.x, area->bounds.y,
                               area->bounds.width, area->bounds.height}
               : RemoteAppRect{};
      const double outer_w_desktop =
          static_cast<double>(w + frame.width) * desktop_scale;
      const double outer_h_desktop =
          static_cast<double>(total_h + frame.height) * desktop_scale;
      const auto anchored = ComputeRemoteAppAnchoredPosition(
          cur_x, cur_y, sub.remote_app_applied_offset_x,
          sub.remote_app_applied_offset_y, sub.remote_app_frame_offset_x,
          sub.remote_app_frame_offset_y, sub.remote_app_anchor_shift_x,
          sub.remote_app_anchor_shift_y, static_cast<double>(effective_scale),
          desktop_scale, work_bounds, outer_w_desktop, outer_h_desktop);
      window_work_area::SetPosition(
          native, window_work_area::PhysicalPosition{anchored.pos_x,
                                                     anchored.pos_y});
      sub.remote_app_anchor_shift_x = anchored.next_anchor_shift_x;
      sub.remote_app_anchor_shift_y = anchored.next_anchor_shift_y;
    }
    sub.remote_app_applied_offset_x = sub.remote_app_frame_offset_x;
    sub.remote_app_applied_offset_y = sub.remote_app_frame_offset_y;
    sub.last_programmatic_resize = now;
  }
  sub.adapted_width = target_width;
  sub.adapted_height = target_height;
}

void GuiApplication::HandleRemoteAppLocalResize(StreamView& view,
                                                const RemoteAppSnapshot& ra) {
  const auto& props = view.session;
  if (!props || props->closing_ || props->view_only_.load() ||
      !ra.resize_supported ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const auto process_window = [&](auto& window_handle, int slot,
                                  uint64_t window_id, bool active,
                                  bool minimized, bool fullscreen,
                                  bool has_popup,
                                  std::chrono::steady_clock::time_point popup_exited_at,
                                  slint::PhysicalSize& last_observed,
                                  std::chrono::steady_clock::time_point& last_prog,
                                  std::chrono::steady_clock::time_point& last_sent,
                                  std::chrono::steady_clock::time_point& suppress_until,
                                  int& pending_w, int& pending_h) {
    if (!active || minimized || window_id == 0 || fullscreen) {
      pending_w = 0;
      pending_h = 0;
      return;
    }
    auto& native = window_handle->window();
    if (!native.is_visible() || native.is_minimized() || native.is_maximized()) {
      pending_w = 0;
      pending_h = 0;
      return;
    }
    const auto sz = native.size();
    if (sz.width == 0 || sz.height == 0) return;
    const bool has_popup_exit =
        (popup_exited_at != std::chrono::steady_clock::time_point{});
    const int64_t ms_since_popup_exit =
        has_popup_exit
            ? std::chrono::duration_cast<std::chrono::milliseconds>(
                  now - popup_exited_at)
                  .count()
            : 0;
    // Never reflect temporary composite popup/dialog canvas dimensions back to
    // the remote host as a permanent main-window ResizeWindow request.
    if (ShouldSuppressRemoteAppLocalResize(has_popup, has_popup_exit,
                                           ms_since_popup_exit)) {
      last_observed = sz;
      pending_w = 0;
      pending_h = 0;
      return;
    }
    if (last_observed.width == 0 || last_observed.height == 0) {
      last_observed = sz;
      return;
    }
    if (sz.width != last_observed.width || sz.height != last_observed.height) {
      last_observed = sz;
      if (now - last_prog < 400ms) {
        pending_w = 0;
        pending_h = 0;
        return;
      }
      const float scale = (std::max)(native.scale_factor(), 1.0f);
      const bool seamless = window_handle->get_remote_app_seamless();
      const int top_phys = seamless
                               ? 0
                               : static_cast<int>(std::lround(
                                     (std::max)(0.0f, window_handle->get_video_area_top()) *
                                     scale));
      const int target_w = static_cast<int>(sz.width);
      const int target_h = static_cast<int>(sz.height) - top_phys;
      if (target_w >= kMinRemoteAppResizeWidth &&
          target_h >= kMinRemoteAppResizeHeight) {
        pending_w = target_w;
        pending_h = target_h;
        suppress_until = now + 500ms;
      }
    }
    if (pending_w >= kMinRemoteAppResizeWidth &&
        pending_h >= kMinRemoteAppResizeHeight &&
        now - last_sent >= 120ms) {
      ResizeRemoteAppWindow(props->remote_id_, window_id, pending_w, pending_h,
                            slot);
      pending_w = 0;
      pending_h = 0;
      last_sent = now;
    }
  };

  if (ra.active && view.position_attempts == 0) {
    process_window(view.window, 0, ra.state.window_id, ra.active,
                   ra.state.minimized, view.Fullscreen(),
                   view.remote_app_has_popup || ra.state.has_popup,
                   view.remote_app_popup_exited_at,
                   view.remote_app_last_observed_size,
                   view.remote_app_last_programmatic_resize,
                   view.remote_app_last_local_resize_sent,
                   view.remote_app_suppress_remote_adapt_until,
                   view.remote_app_pending_resize_w,
                   view.remote_app_pending_resize_h);
  }
  for (auto& [slot, sub] : view.remote_app_windows) {
    if (slot < 1 || slot >= kMaxRemoteAppSlots) continue;
    const auto& st = ra.slots[static_cast<size_t>(slot)];
    process_window(sub.window, slot, st.window_id, st.active && !st.closed,
                   st.minimized, sub.window->get_fullscreen_enabled(),
                   sub.remote_app_has_popup || st.has_popup,
                   sub.remote_app_popup_exited_at,
                   sub.last_observed_size, sub.last_programmatic_resize,
                   sub.last_local_resize_sent, sub.suppress_remote_adapt_until,
                   sub.pending_resize_w, sub.pending_resize_h);
  }
}

void GuiApplication::SyncRemoteAppSubWindows(StreamView& view,
                                             const RemoteAppSnapshot& ra,
                                             bool connected) {
  auto& session = *view.session;
  const auto now = std::chrono::steady_clock::now();
  const int lang = localization_language_index_;
  const auto peer_name = SessionDisplayName(session.remote_id_);
  const std::string peer_label = peer_name.empty() ? view.endpoint : peer_name;

  // Auto-open local sub-windows for any active remote secondary slots (e.g.
  // after reconnect or external state sync) when multi-app is active.
  if (connected && !session.closing_ && !session.view_only_.load() &&
      ra.multi_app_supported) {
    const int limit = (std::clamp)(ra.max_slots, 1, kMaxRemoteAppSlots);
    for (int s = 1; s < limit; ++s) {
      const auto& st = ra.slots[static_cast<size_t>(s)];
      if (st.active && !st.closed && !view.remote_app_windows.contains(s)) {
        OpenRemoteAppSubWindow(view, s, st.window_id);
      }
    }
  }

  std::vector<int> slots_to_close_notify;
  std::vector<int> slots_to_close_local;
  for (auto& [slot, sub] : view.remote_app_windows) {
    const bool valid_slot = slot >= 1 && slot < kMaxRemoteAppSlots;
    const auto& st =
        valid_slot ? ra.slots[static_cast<size_t>(slot)] : RemoteAppState{};
    if (!connected || session.closing_ || !valid_slot) {
      slots_to_close_local.push_back(slot);
      continue;
    }
    if (!sub.window->window().is_visible()) {
      slots_to_close_notify.push_back(slot);
      continue;
    }
    if (st.closed || (!st.active && now - sub.opened_at > 4s)) {
      slots_to_close_local.push_back(slot);
      continue;
    }
    if (st.active && st.window_id != 0) {
      if (sub.window_id != st.window_id) {
        sub.last_remote_maximized.reset();
        sub.suppress_remote_maximize_sync_until = {};
        sub.remote_app_has_popup = false;
        sub.remote_app_popup_exited_at = {};
        sub.remote_app_frame_offset_x = 0;
        sub.remote_app_frame_offset_y = 0;
        sub.remote_app_applied_offset_x = 0;
        sub.remote_app_applied_offset_y = 0;
        sub.remote_app_anchor_shift_x = 0;
        sub.remote_app_anchor_shift_y = 0;
      }
      sub.window_id = st.window_id;
    }
    auto& native = sub.window->window();
#if defined(__APPLE__)
    sub.window->set_fullscreen_enabled(
        IsStreamWindowFullscreen(native.appkit_view()));
    if (void* appkit_view = native.appkit_view();
        appkit_view && sub.seamless_applied != sub.seamless_pref) {
      SetMacStreamWindowSeamless(appkit_view, sub.seamless_pref);
      sub.seamless_applied = sub.seamless_pref;
    }
#else
    sub.window->set_fullscreen_enabled(native.is_fullscreen());
    sub.window->set_window_maximized(native.is_maximized());
#endif
#if defined(_WIN32)
    if (native.win32_hwnd()) {
      if (sub.seamless_pref) {
        SetWindowsStreamSeamless(sub.window, true);
        sub.seamless_applied = true;
      } else {
        if (sub.seamless_applied) {
          SetWindowsStreamSeamless(sub.window, false);
          sub.seamless_applied = false;
        }
        if (sub.window->get_windows_titlebar() &&
            !ConfigureWindowsStreamTitlebar(sub.window))
          sub.window->set_windows_titlebar(false);
        if (!sub.window->get_windows_titlebar())
          ConfigureWindowsNativeTitlebar(sub.window);
      }
    }
#endif
    const std::string app_label =
        !st.title.empty() ? st.title : st.app_name;
    const std::string title =
        app_label.empty()
            ? ("RemoteApp #" + std::to_string(slot + 1) + " — " + peer_label +
               " · CrossDeck")
            : (app_label + " — " + peer_label + " · CrossDeck");
    sub.window->set_display_title(UiText(title));
    sub.window->set_display_label(UiText(app_label));
    sub.window->set_display_full_name(UiText(app_label));

    auto& frame = *sub.frame;
    const bool visible = !native.is_minimized();
    if (visible && !sub.window->get_fullscreen_enabled() &&
        !native.is_maximized()) {
      UpdateStreamWindowFit(sub.window, sub.fit);
    }
    const bool was_visible = frame.visible.exchange(visible);
    if (visible != was_visible) sub.presenter.OnVisibilityChanged(visible);
    if (visible && !was_visible) {
      sub.visible_since = now;
      sub.first_frame_retry = {};
    }
    if (visible && (sub.presenter.EnsureAttached() || !was_visible)) {
      frame.MarkDirty();
    }
    if (st.active && st.minimized) {
      sub.window->set_status(UiText(localization::Literal(
          "远端应用窗口已最小化，可恢复窗口、切换其他应用或切回全桌面。", lang)));
    } else if (sub.window->get_has_frame()) {
      sub.window->set_status("");
    }
    sub.window->set_control_enabled(
        visible && session.control_mouse_ && !session.view_only_ &&
        sub.window->get_display_status().empty() &&
        sub.window->get_has_frame());
    const bool owns_input =
        controlled_remote_id_ == session.remote_id_ &&
        ui_->gallery_control_id.empty() &&
        ui_->input_remote_app_slot == slot && focus_on_stream_window_;
    sub.window->set_owns_pointer(owns_input);
    auto handle = visible ? NativeCursorWindow(native) : nullptr;
    if (handle != sub.native_cursor_window) {
      if (sub.native_cursor_window)
        ClearNativeStreamCursor(sub.native_cursor_window);
      sub.native_cursor_window = handle;
      sub.window->set_native_cursor_active(false);
      sub.window->set_native_cursor_transparent(false);
    }
    if (!visible) {
      sub.presenter.SetControlHandleOverlay({});
      sub.presenter.SetDirectScanoutAllowed(false);
      sub.presenter.SetWindowedD3D11Allowed(false);
      sub.presenter.SetLowLatencyMode(false);
      continue;
    }
    if (st.active && !st.minimized && !st.closed) {
      constexpr auto kMaximizeSyncSuppress = std::chrono::milliseconds(700);
      bool restored_from_remote = false;
      if (!sub.window->get_fullscreen_enabled()) {
        const bool remote_max = st.maximized;
        if ((!sub.last_remote_maximized.has_value() ||
             *sub.last_remote_maximized != remote_max) &&
            now >= sub.suppress_remote_maximize_sync_until) {
          sub.last_remote_maximized = remote_max;
          const bool local_max = native.is_maximized();
          if (remote_max && !local_max) {
            sub.suppress_local_maximize_sync_until = now + kMaximizeSyncSuppress;
            sub.last_local_maximized = true;
            native.set_maximized(true);
#if defined(_WIN32)
            if (HWND hwnd = native.win32_hwnd()) {
              ShowWindow(hwnd, SW_MAXIMIZE);
            }
#endif
            sub.window->set_window_maximized(true);
          } else if (!remote_max && local_max) {
            sub.suppress_local_maximize_sync_until = now + kMaximizeSyncSuppress;
            sub.last_local_maximized = false;
            native.set_maximized(false);
#if defined(_WIN32)
            if (HWND hwnd = native.win32_hwnd()) {
              ShowWindow(hwnd, SW_RESTORE);
            }
#endif
            sub.window->set_window_maximized(false);
            sub.adapted_width = 0;
            sub.adapted_height = 0;
            sub.suppress_remote_adapt_until = {};
            restored_from_remote = true;
          }
        }
        const bool current_local_max = native.is_maximized();
        if (!sub.last_local_maximized.has_value()) {
          sub.last_local_maximized = current_local_max;
        } else if (*sub.last_local_maximized != current_local_max) {
          sub.last_local_maximized = current_local_max;
          if (now >= sub.suppress_local_maximize_sync_until &&
              !session.view_only_.load()) {
            sub.suppress_remote_maximize_sync_until = now + kMaximizeSyncSuppress;
            sub.last_remote_maximized = current_local_max;
            if (current_local_max) {
              SendRemoteAppMaximizeWindow(session.remote_id_, slot);
            } else {
              SendRemoteAppRestoreWindow(session.remote_id_, slot);
              sub.suppress_remote_adapt_until = now + 400ms;
            }
          }
        }
      }
      const bool prev_sub_popup = sub.remote_app_has_popup;
      sub.remote_app_has_popup = st.has_popup;
      if (prev_sub_popup && !sub.remote_app_has_popup) {
        sub.remote_app_popup_exited_at = now;
      }
      if (prev_sub_popup != sub.remote_app_has_popup) {
        sub.suppress_remote_adapt_until = {};
      }
      sub.remote_app_frame_offset_x = (std::max)(0, st.frame_offset_x);
      sub.remote_app_frame_offset_y = (std::max)(0, st.frame_offset_y);
      int target_w = sub.window->get_source_width();
      int target_h = sub.window->get_source_height();
      if (target_w <= 0 || target_h <= 0) {
        target_w = st.width;
        target_h = st.height;
      }
      AdaptRemoteAppSubWindowSize(view, slot, target_w, target_h,
                                  restored_from_remote);
    }
  }
  for (int slot : slots_to_close_notify) {
    CloseRemoteAppSubWindow(view, slot, /*notify_host=*/true);
  }
  for (int slot : slots_to_close_local) {
    CloseRemoteAppSubWindow(view, slot, /*notify_host=*/false);
  }
}

void GuiApplication::SyncStreamRemoteApp(StreamView& view, bool connected,
                                         HostPlatform remote_platform,
                                         bool host_info_received) {
  auto& stream = view.window;
  const auto& props = view.session;
  const auto& id = props->remote_id_;
  const RemoteAppSnapshot ra = GetRemoteAppSnapshot(id);
  const int lang = localization_language_index_;

  if (!connected) {
    stream->set_remote_app_supported(false);
    stream->set_remote_app_active(false);
    stream->set_remote_app_minimized(false);
    stream->set_remote_app_loading(false);
    stream->set_remote_app_picker_open(false);
    stream->set_remote_app_multi_supported(false);
    stream->set_remote_app_max_slots(1);
    stream->set_remote_app_open_count(0);
    stream->set_remote_app_title("");
    stream->set_remote_app_name("");
    stream->set_remote_app_status_message("");
    if (view.remote_app_seamless_applied) {
      ApplyRemoteAppSeamlessMode(view, false);
    }
    while (!view.remote_app_windows.empty()) {
      CloseRemoteAppSubWindow(view, view.remote_app_windows.begin()->first,
                              /*notify_host=*/false);
    }
    view.remote_app_auto_picker_opened = false;
    view.remote_app_was_active = false;
    view.remote_app_closed_dismissed = false;
    view.remote_app_unsupported_dismissed = false;
    view.remote_app_error_dismissed_revision = UINT64_MAX;
    view.remote_app_window_id = 0;
    view.remote_app_adapted_width = 0;
    view.remote_app_adapted_height = 0;
    view.remote_app_last_observed_size = slint::PhysicalSize({0u, 0u});
    view.remote_app_pending_resize_w = 0;
    view.remote_app_pending_resize_h = 0;
    view.remote_app_has_popup = false;
    view.remote_app_popup_exited_at = {};
    view.remote_app_frame_offset_x = 0;
    view.remote_app_frame_offset_y = 0;
    view.remote_app_applied_offset_x = 0;
    view.remote_app_applied_offset_y = 0;
    view.remote_app_anchor_shift_x = 0;
    view.remote_app_anchor_shift_y = 0;
    view.last_remote_app_maximized.reset();
    view.last_local_app_maximized.reset();
    view.suppress_local_maximize_sync_until = {};
    view.suppress_remote_maximize_sync_until = {};
    view.pre_remote_app_size.reset();
    return;
  }

  const bool ra_supported = !props->view_only_.load() && ra.supported;
  const bool multi_supported =
      ra_supported && ra.multi_app_supported && ra.max_slots > 1;
  int open_count = 0;
  for (int s = 0; s < kMaxRemoteAppSlots; ++s) {
    if (ra.slots[static_cast<size_t>(s)].active &&
        !ra.slots[static_cast<size_t>(s)].closed) {
      ++open_count;
    }
  }
  stream->set_remote_app_supported(ra_supported);
  stream->set_remote_app_active(ra.active);
  stream->set_remote_app_minimized(ra.active && ra.state.minimized);
  stream->set_remote_app_loading(ra.loading);
  stream->set_remote_app_multi_supported(multi_supported);
  stream->set_remote_app_max_slots(
      multi_supported ? (std::clamp)(ra.max_slots, 1, kMaxRemoteAppSlots) : 1);
  stream->set_remote_app_open_count(open_count);

  if (ra.active) {
    view.remote_app_closed_dismissed = false;
    view.remote_app_unsupported_dismissed = false;
    view.remote_app_error_dismissed_revision = UINT64_MAX;
  }

  if (ui_->pending_remote_app_picker_ids.contains(id)) {
    if (ra_supported) {
      ui_->pending_remote_app_picker_ids.erase(id);
      view.remote_app_auto_picker_opened = true;
      view.remote_app_error_dismissed_revision = UINT64_MAX;
      stream->set_remote_app_picker_open(true);
      RequestRemoteAppList(id);
    } else if (host_info_received || props->view_only_.load()) {
      ui_->pending_remote_app_picker_ids.erase(id);
    }
  } else if (ra.remote_app_only && ra_supported && !ra.active &&
             !ra.state.closed && !view.remote_app_auto_picker_opened) {
    view.remote_app_auto_picker_opened = true;
    stream->set_remote_app_picker_open(true);
    if (!ra.loading && ra.windows.empty()) {
      RequestRemoteAppList(id);
    }
  }

  const std::string ra_title =
      (ra.active || ra.state.closed) ? ra.state.title : std::string{};
  const std::string ra_name =
      (ra.active || ra.state.closed) ? ra.state.app_name : std::string{};
  stream->set_remote_app_title(UiText(ra_title));
  stream->set_remote_app_name(UiText(ra_name));

  std::string status_message;
  if (ra.active && ra.state.minimized) {
    status_message = localization::Literal(
        "远端应用窗口已最小化，可恢复窗口、切换其他应用或切回全桌面。", lang);
  } else if (!ra.active && ra.state.closed &&
             !view.remote_app_closed_dismissed) {
    status_message = localization::Literal(
        "远端应用窗口已关闭，请选择其他应用或切回全桌面。", lang);
  } else if (ra.remote_app_only && host_info_received && !ra.supported &&
             !view.remote_app_unsupported_dismissed) {
    status_message = RemoteAppUnsupportedText(remote_platform, lang);
  } else if (!ra.last_error.empty() &&
             view.remote_app_error_dismissed_revision != ra.revision) {
    status_message =
        RemoteAppErrorMessage(ra.last_error, remote_platform, lang);
  }
  stream->set_remote_app_status_message(UiText(status_message));

  if (view.remote_app_revision != ra.revision) {
    view.remote_app_revision = ra.revision;
    const std::string slot_tmpl = localization::Literal("窗口 {0}", lang);
    std::vector<ui::RemoteAppWindowItem> items;
    items.reserve(ra.windows.size());
    for (const auto& w : ra.windows) {
      ui::RemoteAppWindowItem item{};
      item.window_id = UiText(std::to_string(w.window_id));
      item.title = UiText(w.title);
      item.app_name = UiText(w.app_name);
      item.width = w.width;
      item.height = w.height;
      item.minimized = w.minimized;
      const int open_slot = ra.FindActiveSlotForWindow(w.window_id);
      item.active = open_slot >= 0;
      item.open_slot = open_slot;
      if (open_slot >= 0) {
        std::string badge = slot_tmpl;
        if (const auto pos = badge.find("{0}"); pos != std::string::npos) {
          badge.replace(pos, 3, std::to_string(open_slot + 1));
        } else {
          badge += " " + std::to_string(open_slot + 1);
        }
        item.open_slot_label = UiText(badge);
      }
      items.push_back(std::move(item));
    }
    ui::UpdateModelRows(*view.remote_app_model, std::move(items));
  }

  if (ra_supported && !ra.active && !ra.windows.empty()) {
    if (const auto target_it = ui_->pending_cli_remote_app_names.find(id);
        target_it != ui_->pending_cli_remote_app_names.end()) {
      auto to_lower_ascii = [](std::string text) {
        for (char& ch : text) {
          if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        return text;
      };
      const std::string needle = to_lower_ascii(target_it->second);
      uint64_t matched_window_id = 0;
      for (const auto& w : ra.windows) {
        const std::string app_lower = to_lower_ascii(w.app_name);
        const std::string title_lower = to_lower_ascii(w.title);
        if (app_lower == needle || title_lower == needle ||
            app_lower.find(needle) != std::string::npos ||
            title_lower.find(needle) != std::string::npos) {
          matched_window_id = w.window_id;
          break;
        }
      }
      ui_->pending_cli_remote_app_names.erase(target_it);
      if (matched_window_id != 0) {
        stream->set_remote_app_picker_open(false);
        SelectRemoteAppWindow(id, matched_window_id, 0);
      }
    }
  }

  if (ra.active) {
    if (!view.remote_app_was_active) {
      if (!view.pre_remote_app_size) {
        view.pre_remote_app_size = view.normal_size;
      }
#ifndef __OHOS__
      view.file_drag.reset();
#endif
      view.remote_app_was_active = true;
      view.remote_app_adapted_width = 0;
      view.remote_app_adapted_height = 0;
      view.remote_app_has_popup = false;
      view.remote_app_popup_exited_at = {};
      view.remote_app_frame_offset_x = 0;
      view.remote_app_frame_offset_y = 0;
      view.remote_app_applied_offset_x = 0;
      view.remote_app_applied_offset_y = 0;
      view.remote_app_anchor_shift_x = 0;
      view.remote_app_anchor_shift_y = 0;
      view.remote_app_last_observed_size = stream->window().size();
      view.last_remote_app_maximized.reset();
      view.last_local_app_maximized = stream->window().is_maximized();
      view.suppress_local_maximize_sync_until = {};
      view.suppress_remote_maximize_sync_until = {};
      ApplyRemoteAppSeamlessMode(view, view.remote_app_seamless_pref);
    } else if (view.remote_app_seamless_applied != view.remote_app_seamless_pref) {
      ApplyRemoteAppSeamlessMode(view, view.remote_app_seamless_pref);
    }
    if (view.remote_app_window_id != ra.state.window_id) {
      view.remote_app_window_id = ra.state.window_id;
      view.remote_app_adapted_width = 0;
      view.remote_app_adapted_height = 0;
      view.remote_app_pending_resize_w = 0;
      view.remote_app_pending_resize_h = 0;
      view.remote_app_has_popup = false;
      view.remote_app_popup_exited_at = {};
      view.remote_app_frame_offset_x = 0;
      view.remote_app_frame_offset_y = 0;
      view.remote_app_applied_offset_x = 0;
      view.remote_app_applied_offset_y = 0;
      view.remote_app_anchor_shift_x = 0;
      view.remote_app_anchor_shift_y = 0;
      view.last_remote_app_maximized.reset();
      view.suppress_remote_maximize_sync_until = {};
    }
    if (!ra.state.minimized && !ra.state.closed) {
      constexpr auto kMaximizeSyncSuppress = std::chrono::milliseconds(700);
      const auto now = std::chrono::steady_clock::now();
      bool restored_from_remote = false;
      auto& native = stream->window();
      if (view.position_attempts == 0 && view.Visible() && !view.Fullscreen()) {
        const bool remote_max = ra.state.maximized;
        if ((!view.last_remote_app_maximized.has_value() ||
             *view.last_remote_app_maximized != remote_max) &&
            now >= view.suppress_remote_maximize_sync_until) {
          view.last_remote_app_maximized = remote_max;
          const bool local_max = native.is_maximized();
          if (remote_max && !local_max) {
            view.suppress_local_maximize_sync_until = now + kMaximizeSyncSuppress;
            view.last_local_app_maximized = true;
            native.set_maximized(true);
#if defined(_WIN32)
            if (HWND hwnd = native.win32_hwnd()) {
              ShowWindow(hwnd, SW_MAXIMIZE);
            }
#endif
            stream->set_window_maximized(true);
          } else if (!remote_max && local_max) {
            view.suppress_local_maximize_sync_until = now + kMaximizeSyncSuppress;
            view.last_local_app_maximized = false;
            native.set_maximized(false);
#if defined(_WIN32)
            if (HWND hwnd = native.win32_hwnd()) {
              ShowWindow(hwnd, SW_RESTORE);
            }
#endif
            stream->set_window_maximized(false);
            view.remote_app_adapted_width = 0;
            view.remote_app_adapted_height = 0;
            view.remote_app_suppress_remote_adapt_until = {};
            restored_from_remote = true;
          }
        }
        const bool current_local_max = native.is_maximized();
        if (!view.last_local_app_maximized.has_value()) {
          view.last_local_app_maximized = current_local_max;
        } else if (*view.last_local_app_maximized != current_local_max) {
          view.last_local_app_maximized = current_local_max;
          if (now >= view.suppress_local_maximize_sync_until &&
              !props->view_only_.load()) {
            view.suppress_remote_maximize_sync_until = now + kMaximizeSyncSuppress;
            view.last_remote_app_maximized = current_local_max;
            if (current_local_max) {
              SendRemoteAppMaximizeWindow(props->remote_id_, 0);
            } else {
              SendRemoteAppRestoreWindow(props->remote_id_, 0);
              view.remote_app_suppress_remote_adapt_until = now + 400ms;
            }
          }
        }
      }
      const bool prev_popup = view.remote_app_has_popup;
      view.remote_app_has_popup = ra.state.has_popup;
      if (prev_popup && !view.remote_app_has_popup) {
        view.remote_app_popup_exited_at = now;
      }
      if (prev_popup != view.remote_app_has_popup) {
        view.remote_app_suppress_remote_adapt_until = {};
      }
      view.remote_app_frame_offset_x = (std::max)(0, ra.state.frame_offset_x);
      view.remote_app_frame_offset_y = (std::max)(0, ra.state.frame_offset_y);
      // Prefer the actual decoded frame dimensions so ImageFit::contain fills
      // the window 1:1 with zero letterbox bars; fall back to reported bounds
      // only before the first frame arrives.
      int target_w = 0;
      int target_h = 0;
      {
        std::lock_guard lock(props->video_frame_mutex_);
        if (props->video_width_ > 0 && props->video_height_ > 0) {
          target_w = props->video_width_;
          target_h = props->video_height_;
        }
      }
      if (target_w <= 0 || target_h <= 0) {
        target_w = ra.state.width;
        target_h = ra.state.height;
      }
      AdaptStreamWindowForRemoteApp(view, target_w, target_h,
                                    restored_from_remote);
    }
  } else if (view.remote_app_was_active && !ra.state.closed) {
    view.remote_app_was_active = false;
    view.remote_app_window_id = 0;
    view.remote_app_adapted_width = 0;
    view.remote_app_adapted_height = 0;
    view.remote_app_pending_resize_w = 0;
    view.remote_app_pending_resize_h = 0;
    view.remote_app_has_popup = false;
    view.remote_app_popup_exited_at = {};
    view.remote_app_frame_offset_x = 0;
    view.remote_app_frame_offset_y = 0;
    view.remote_app_applied_offset_x = 0;
    view.remote_app_applied_offset_y = 0;
    view.remote_app_anchor_shift_x = 0;
    view.remote_app_anchor_shift_y = 0;
    view.last_remote_app_maximized.reset();
    view.last_local_app_maximized.reset();
    view.suppress_local_maximize_sync_until = {};
    view.suppress_remote_maximize_sync_until = {};
    if (view.remote_app_seamless_applied) {
      ApplyRemoteAppSeamlessMode(view, false);
    }
    if (view.pre_remote_app_size && view.position_attempts == 0 &&
        view.Visible() && !view.Fullscreen() &&
        !stream->window().is_maximized()) {
      const float restore_w = float(view.pre_remote_app_size->width);
      const float restore_h = float(view.pre_remote_app_size->height);
      const auto current = window_work_area::CurrentSize(stream->window());
      view.fit.preferred.NoteHostResize(current, {restore_w, restore_h});
      stream->window().set_size(
          slint::LogicalSize(slint::Size<float>{restore_w, restore_h}));
    }
    view.pre_remote_app_size.reset();
  }

  SyncRemoteAppSubWindows(view, ra, connected);
  HandleRemoteAppLocalResize(view, ra);
}

void GuiApplication::HandleRemoteAppBeginLocalMove(
    const std::string& remote_id, int slot, uint64_t window_id) {
  if (exit_ || !ui_) return;
  auto* view = FindStreamView(remote_id);
  if (!view || !view->session || view->session->closing_) return;
  const int left_btn = static_cast<int>(slint::PointerEventButton::Left);
  if (controlled_remote_id_ != remote_id || !ui_->gallery_control_id.empty() ||
      ui_->pressed_mouse_buttons.count(left_btn) == 0) {
    return;
  }
  if (slot == 0) {
    if (ui_->input_display >= 0 || ui_->input_remote_app_slot >= 1) return;
    if (!view->window->get_remote_app_active() ||
        !view->window->get_remote_app_seamless() || view->Fullscreen()) {
      return;
    }
    if (window_id != 0 && view->remote_app_window_id != 0 &&
        view->remote_app_window_id != window_id) {
      return;
    }
    ui_->pressed_mouse_buttons.erase(left_btn);
    view->window->invoke_set_remote_button(slint::PointerEventButton::Left, false);
#ifndef __OHOS__
    view->file_drag.reset();
#endif
#if defined(_WIN32)
    if (HWND hwnd = view->window->window().win32_hwnd()) {
      if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
        ReleaseCapture();
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
      }
    }
#elif defined(__APPLE__)
    StartNativeWindowDrag();
#endif
    return;
  }
  if (slot >= 1 && ui_->input_remote_app_slot == slot) {
    auto it = view->remote_app_windows.find(slot);
    if (it == view->remote_app_windows.end()) return;
    auto& sub = it->second;
    if (!sub.window->get_remote_app_seamless() ||
        sub.window->get_fullscreen_enabled()) {
      return;
    }
    if (window_id != 0 && sub.window_id != 0 && sub.window_id != window_id) {
      return;
    }
    ui_->pressed_mouse_buttons.erase(left_btn);
#if defined(_WIN32)
    if (HWND hwnd = sub.window->window().win32_hwnd()) {
      if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
        ReleaseCapture();
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
      }
    }
#elif defined(__APPLE__)
    StartNativeWindowDrag();
#endif
  }
}

void GuiApplication::SyncStreamLocalImeUi(StreamView& view, bool connected,
                                          bool remote_app_active) {
#if defined(_WIN32)
  const auto& props = view.session;
  bool supports_text_input = false;
  {
    std::lock_guard lock(props->remote_version_mutex_);
    supports_text_input = props->supports_text_input_;
  }
  const int lang = localization_language_index_;
  const bool view_only = props->view_only_.load() || !props->control_mouse_;
  const bool game_blocked = view.window->get_game_mode_enabled() ||
                            view.window->get_game_mouse_active();
  const bool desired = config_center_->HasLocalImePreference()
                           ? config_center_->IsLocalImeEnabled()
                           : (remote_app_active && supports_text_input);
  const bool available = connected && supports_text_input && !view_only && !game_blocked;
  std::string feedback;
  if (connected && !view_only) {
    if (game_blocked) {
      feedback = localization::Literal("游戏模式下自动暂停本机输入法。", lang);
    } else if (!supports_text_input) {
      feedback = localization::Literal("当前被控端不支持文本输入通道。", lang);
    }
  }
  view.window->set_local_ime_visible(true);
  view.window->set_local_ime_available(available);
  view.window->set_local_ime_enabled(available ? desired : false);
  view.window->set_local_ime_feedback(UiText(feedback));
#else
  (void)view;
  (void)connected;
  (void)remote_app_active;
#endif
}

void GuiApplication::SyncLocalImeState() {
#if defined(_WIN32)
  HWND target_hwnd = nullptr;
  bool effective = false;
  std::string target_remote_id;

  if (!exit_ && ui_ && focus_on_stream_window_ && ui_->gallery_control_id.empty() &&
      !controlled_remote_id_.empty()) {
    if (auto* view = FindStreamView(controlled_remote_id_)) {
      const auto& props = view->session;
      const bool connected =
          props && !props->closing_ &&
          props->connection_status_.load() == MiniRtcConnectionConnected;
      bool supports_text_input = false;
      if (connected) {
        std::lock_guard lock(props->remote_version_mutex_);
        supports_text_input = props->supports_text_input_;
      }
      const bool view_only = !props || props->view_only_.load() || !props->control_mouse_;
      const bool game_blocked = view->window->get_game_mode_enabled() ||
                                view->window->get_game_mouse_active();
      bool is_remote_app = false;
      if (ui_->input_remote_app_slot >= 1) {
        if (auto it = view->remote_app_windows.find(ui_->input_remote_app_slot);
            it != view->remote_app_windows.end()) {
          target_hwnd = it->second.window->window().win32_hwnd();
          is_remote_app = true;
        }
      } else if (ui_->input_display >= 0) {
        if (auto it = view->display_windows.find(ui_->input_display);
            it != view->display_windows.end()) {
          target_hwnd = it->second.window->window().win32_hwnd();
        }
      } else if (!view->window->get_local_input_active()) {
        target_hwnd = view->window->window().win32_hwnd();
        is_remote_app = view->window->get_remote_app_active();
      }
      const bool desired = config_center_->HasLocalImePreference()
                               ? config_center_->IsLocalImeEnabled()
                               : (is_remote_app && supports_text_input);
      if (target_hwnd != nullptr && connected && supports_text_input &&
          !view_only && !game_blocked && desired) {
        effective = true;
        target_remote_id = controlled_remote_id_;
      }
    }
  }

  HWND current_hwnd = static_cast<HWND>(local_ime_hwnd_);
  if (current_hwnd != nullptr && (current_hwnd != target_hwnd || !effective)) {
    if (IsWindow(current_hwnd)) {
      CancelLocalImeComposition(current_hwnd);
      SetLocalImeConfig(current_hwnd, false, {}, {});
    }
    local_ime_hwnd_ = nullptr;
    local_ime_hwnd_enabled_ = false;
    local_ime_remote_id_.clear();
  }
  if (!effective && ui_) {
    ui_->local_ime_suppressed_window_keys.reset();
  }

  if (effective && target_hwnd != nullptr) {
    if (local_ime_hwnd_ != static_cast<void*>(target_hwnd) ||
        !local_ime_hwnd_enabled_ || local_ime_remote_id_ != target_remote_id) {
      auto text_cb = [this, remote_id = target_remote_id](const std::string& utf8) {
        if (exit_ || !ui_ || utf8.empty()) return;
        if (!focus_on_stream_window_ || !ui_->gallery_control_id.empty() ||
            controlled_remote_id_ != remote_id) {
          return;
        }
        auto props = FindRemoteSession(remote_id);
        if (!props || props->closing_ || props->view_only_.load() ||
            !props->control_mouse_ ||
            props->connection_status_.load() != MiniRtcConnectionConnected) {
          return;
        }
        if (auto* v = FindStreamView(remote_id)) {
          if (v->window->get_game_mode_enabled() ||
              v->window->get_game_mouse_active() ||
              (ui_->input_display < 0 && ui_->input_remote_app_slot < 1 &&
               v->window->get_local_input_active())) {
            return;
          }
        }
        keyboard_.SendText(utf8);
      };
      auto composing_cb = [this](bool composing) {
        if (exit_) return;
        SetLocalImeComposing(composing);
      };
      SetLocalImeConfig(target_hwnd, true, std::move(text_cb),
                        std::move(composing_cb));
      local_ime_hwnd_ = static_cast<void*>(target_hwnd);
      local_ime_hwnd_enabled_ = true;
      local_ime_remote_id_ = target_remote_id;
    }
  }

  if (IsLocalImeEnabled() != effective) {
    SetLocalImeEnabled(effective);
  }
  if (!effective && IsLocalImeComposing()) {
    SetLocalImeComposing(false);
  }
#endif
}

void GuiApplication::SyncStreamWindow(StreamView& view) {
  SyncSessionUnlock(view);
  auto& stream = view.window;
  const auto& props = view.session;
  const MiniRtcConnectionStatus status = props->connection_status_.load();
  const bool connected = status == MiniRtcConnectionConnected;
  const RemoteAppSnapshot ra_snap = GetRemoteAppSnapshot(props->remote_id_);
  const auto name = SessionDisplayName(props->remote_id_);
  const bool extended_display_only = props->extended_display_only_.load();
  auto title = "CrossDeck — " + (name.empty() ? view.endpoint : name + " (" + view.endpoint + ")");
  if (extended_display_only) {
    const std::string peer_label = name.empty() ? view.endpoint : name;
    title = "CrossDeck — " + peer_label + " · " +
            localization::Literal("拓展屏", localization_language_index_);
  } else if (connected && ra_snap.active) {
    const std::string& app_label =
        !ra_snap.state.title.empty() ? ra_snap.state.title : ra_snap.state.app_name;
    if (!app_label.empty()) {
      const std::string peer_label = name.empty() ? view.endpoint : name;
      title = app_label + " — " + peer_label + " · CrossDeck";
    }
  }
  if (view.endpoint_window_number > 1) title += " #" + std::to_string(view.endpoint_window_number);
  stream->set_session_title(UiText(title));
#if _WIN32
  ConfigureWindowsStreamTaskbar(stream->window().win32_hwnd());
  ConfigureWindowsFileDrop(stream->window().win32_hwnd(), view.windows_file_drop);
  ConfigureWindowsWindowIcons(stream->window().win32_hwnd());
#elif defined(__APPLE__)
  if (view.chrome_attempts > 0) {
    if (ConfigureStreamWindowLiveResize(stream->window().appkit_view(),
            [this, weak = slint::ComponentWeakHandle(stream), session = std::weak_ptr(props)](bool active) {
              if (auto handle = weak.lock()) {
                (*handle)->set_fullscreen_transitioning(active);
                if (active) {
                  if (!exit_) {
                    if (auto props = session.lock()) {
                      if (auto* stream_view = FindStreamView(props->remote_id_);
                          stream_view && &*stream_view->window == &**handle) {
                        stream_view->presenter.SetControlHandleOverlay({});
                        stream_view->presenter.SetDirectScanoutAllowed(false);
                      }
                    }
                  }
                } else {
                  StreamView::ApplyMacWindowState(**handle);
                  if (auto props = session.lock()) {
                    props->frame_dirty_.store(true);
                    if (!exit_) {
                      if (auto* stream_view = FindStreamView(props->remote_id_);
                          stream_view && &*stream_view->window == &**handle)
                        stream_view->SyncPresentationModes();
                    }
                  }
                }
                return (*handle)->get_native_video_enabled();
              }
              return false;
            }, [this, id = props->remote_id_] {
              auto* view = FindStreamView(id);
              return view && RequestWindowFullscreen(*view);
            })) {
      view.chrome_attempts = 0;
    } else {
      --view.chrome_attempts;
    }
  }
#endif
  const bool attached_now = view.presenter.EnsureAttached();
#if defined(__APPLE__)
  if (attached_now) stream->set_native_display_tabs(false);
#endif
  SyncDisplayWindows(view);
  SyncStreamDisplayTabs(view, connected);
  if (view.position_attempts > 0 && NativeWindowReady(stream->window())) {
    if (PositionWindowAtCenter(stream, ui_->main->window(), view.fit,
            view.normal_size.width, view.normal_size.height))
      --view.position_attempts;
    else
      view.position_attempts = 0;
    if (view.position_attempts == 0) {
      stream->show();
      if (!extended_display_only &&
          remote_display_settings_.GetToolbarPreferences(props->device_preference_key_).fullscreen &&
          !view.Fullscreen())
        SetStreamFullscreen(view, true);
    }
  }
  const bool visible = view.Visible();
  const bool became_visible = visible && !view.was_visible;
  if (visible != view.was_visible) view.presenter.OnVisibilityChanged(visible);
  if (attached_now || became_visible) {
    NotifyVideoFrameReady(*props);
  }
  view.was_visible = visible;
  std::optional<bool> lock_result;
  std::optional<bool> lock_policy;
  bool other_controllers = false;
  bool lock_pending = false;
  bool remote_update_available = false;
  std::optional<bool> remote_service_available;
  bool wayland_share_ended = false;
  bool host_info_received = false;
  std::string remote_version;
  HostPlatform remote_platform = HostPlatform::Unknown;
  if (status == MiniRtcConnectionConnected) {
    std::lock_guard lock(props->remote_version_mutex_);
    lock_policy = props->lock_on_disconnect_;
    other_controllers = props->other_controllers_connected_;
    lock_result = props->disconnect_lock_request_.TakeResult();
    lock_pending = props->disconnect_lock_request_.id != 0;
    remote_platform = props->remote_platform_;
    remote_service_available = props->remote_service_available_;
    host_info_received = props->remote_host_info_received_;
    if (props->net_traffic_stats_button_pressed_) remote_version = props->remote_app_version_;
    wayland_share_ended = props->wayland_share_ended_;
    // Wait for host_info: a version still in transit is not a legacy peer.
    if (props->remote_host_info_received_ && !props->remote_update_dismissed_) {
      remote_update_available = props->remote_app_version_.empty() ||
          (update_checker_->latest() &&
           AvailableAppUpdate(props->remote_app_version_,
                              *update_checker_->latest()).has_value());
    }
  }
  SyncStreamRemoteApp(view, connected, remote_platform, host_info_received);
  SyncStreamExtendedDisplay(view);
  SyncStreamFileConflict(view);
  stream->set_automatic_disconnect_lock(!extended_display_only && lock_policy == true);
  stream->set_manual_disconnect_lock(!extended_display_only && lock_policy == false && !props->view_only_);
  stream->set_other_controllers_connected(other_controllers);
  stream->set_disconnect_lock_pending(lock_pending);
  if (lock_result == true) {
    view.ResetPresentationModes();
    DisconnectSession(props->remote_id_);
    return;
  }
  if (lock_result == false) {
    stream->set_disconnect_lock_failed(true);
    stream->invoke_open_disconnect_menu();
  }
  stream->set_remote_update_visible(!extended_display_only && remote_update_available);
  {
    const auto now_tp = std::chrono::steady_clock::now();
    bool ru_supported = false;
    bool ru_silent = false;
    bool ru_requires_auth = false;
    RemoteUpdateStage ru_stage = RemoteUpdateStage::idle;
    std::string ru_current_ver;
    std::string ru_latest_ver;
    int ru_progress = 0;
    int ru_restart_secs = 0;
    std::string ru_reason;
    bool trigger_reconnect_now = false;
    {
      std::lock_guard lock(props->remote_update_mutex_);
      ru_supported = props->remote_update_supported_;
      ru_silent = props->remote_update_silent_capable_;
      ru_requires_auth = props->remote_update_requires_local_auth_;
      ru_stage = props->remote_update_stage_;
      ru_current_ver = props->remote_update_current_version_;
      ru_latest_ver = props->remote_update_latest_version_;
      ru_progress = props->remote_update_download_percent_;
      ru_restart_secs = props->remote_update_estimated_restart_seconds_;
      ru_reason = props->remote_update_reason_;
      if (props->remote_update_restarting_pending_) {
        props->remote_update_restarting_pending_ = false;
        trigger_reconnect_now = true;
      }
    }
    if (trigger_reconnect_now && !props->view_only_.load()) {
      RemoteUpdateReconnectTracker::Target target{};
      target.remote_id = props->remote_id_;
      if (props->lan_session_) {
        target.is_lan = true;
        target.lan_address = props->lan_session_->target.address;
        target.lan_port = props->lan_session_->target.port;
      }
      target.password = props->remote_password_;
      target.remember_password = props->remember_password_.load();
      target.background = props->wall_managed_.load();
      target.view_only = props->view_only_.load();
      target.remote_app = props->remote_app_only_.load();
      target.previous_version = ru_current_ver;
      if (target.previous_version.empty()) {
        std::lock_guard vlock(props->remote_version_mutex_);
        target.previous_version = props->remote_app_version_;
      }
      target.expected_version = ru_latest_ver;
      target.estimated_restart_seconds = ru_restart_secs > 0 ? ru_restart_secs : 30;
      remote_update_reconnect_.Begin(std::move(target), now_tp);
      view.remote_update_toast_dismissed = false;
    }

    const bool can_control_update =
        connected && ru_supported && !props->view_only_.load() &&
        !props->used_temporary_password_;
    stream->set_remote_update_banner_can_upgrade(can_control_update);
    stream->set_remote_update_action_visible(can_control_update);

    const bool ru_busy =
        ru_stage == RemoteUpdateStage::checking ||
        ru_stage == RemoteUpdateStage::downloading ||
        ru_stage == RemoteUpdateStage::verifying ||
        ru_stage == RemoteUpdateStage::installing ||
        ru_stage == RemoteUpdateStage::restarting;
    stream->set_remote_update_action_enabled(can_control_update && !ru_busy);

    const int lang = localization_language_index_;
    auto replace_placeholder = [](std::string text, const char* token,
                                  const std::string& val) {
      if (const auto pos = text.find(token); pos != std::string::npos) {
        text.replace(pos, std::strlen(token), val);
      }
      return text;
    };

    bool known_outdated = (ru_stage == RemoteUpdateStage::available);
    std::string target_ver_hint = ru_latest_ver;
    if (!known_outdated && update_checker_ && update_checker_->latest()) {
      std::string host_ver = ru_current_ver;
      if (host_ver.empty()) {
        std::lock_guard vlock(props->remote_version_mutex_);
        host_ver = props->remote_app_version_;
      }
      if (!host_ver.empty() &&
          AvailableAppUpdate(host_ver, *update_checker_->latest()).has_value()) {
        known_outdated = true;
        if (target_ver_hint.empty()) {
          target_ver_hint = update_checker_->latest()->version;
        }
      }
    }

    std::string btn_text;
    std::string status_text;
    int progress_bar = -1;
    bool is_failed = false;
    bool is_succeeded = false;
    bool show_toast = false;
    std::string toast_text;
    bool reconnecting_here =
        remote_update_reconnect_.Active() &&
        remote_update_reconnect_.Matches(props->remote_id_);

    if (ru_stage != view.remote_update_toast_stage) {
      view.remote_update_toast_stage = ru_stage;
      view.remote_update_toast_dismissed = false;
    }

    switch (ru_stage) {
      case RemoteUpdateStage::checking:
        btn_text = localization::Literal("正在检查更新…", lang);
        status_text = localization::Literal("正在检查被控端可用更新…", lang);
        break;
      case RemoteUpdateStage::up_to_date:
        btn_text = localization::Literal("检查被控端更新", lang);
        status_text = !ru_current_ver.empty()
            ? replace_placeholder(
                  localization::Literal("被控端已是最新版本 (v{0})。", lang),
                  "{0}", ru_current_ver)
            : localization::Literal("被控端已是最新版本。", lang);
        is_succeeded = true;
        break;
      case RemoteUpdateStage::available:
        btn_text = !target_ver_hint.empty()
            ? replace_placeholder(
                  localization::Literal("升级至 v{0}", lang),
                  "{0}", target_ver_hint)
            : localization::Literal("立即远程升级", lang);
        status_text = !target_ver_hint.empty()
            ? replace_placeholder(
                  localization::Literal("发现新版本 v{0}，点击即可开始升级。", lang),
                  "{0}", target_ver_hint)
            : localization::Literal("发现可用新版本，点击即可开始升级。", lang);
        show_toast = !view.remote_update_toast_dismissed;
        toast_text = status_text;
        break;
      case RemoteUpdateStage::downloading:
        btn_text = replace_placeholder(
            localization::Literal("下载中 {0}%", lang),
            "{0}", std::to_string(ru_progress));
        status_text = replace_placeholder(
            localization::Literal("正在下载被控端更新包… {0}%", lang),
            "{0}", std::to_string(ru_progress));
        progress_bar = (std::clamp)(ru_progress, 0, 100);
        show_toast = !view.remote_update_toast_dismissed;
        toast_text = status_text;
        break;
      case RemoteUpdateStage::verifying:
        btn_text = localization::Literal("正在验签…", lang);
        status_text = localization::Literal("正在校验更新包签名与完整性…", lang);
        progress_bar = 100;
        show_toast = !view.remote_update_toast_dismissed;
        toast_text = status_text;
        break;
      case RemoteUpdateStage::ready_for_auth:
        btn_text = localization::Literal("等待远端授权", lang);
        status_text = localization::Literal(
            "更新包已验签就绪，请在远端桌面确认系统管理员授权以继续安装。",
            lang);
        show_toast = !view.remote_update_toast_dismissed;
        toast_text = status_text;
        break;
      case RemoteUpdateStage::installing:
        btn_text = localization::Literal("正在安装…", lang);
        status_text = localization::Literal("被控端正在静默安装更新…", lang);
        show_toast = !view.remote_update_toast_dismissed;
        toast_text = status_text;
        break;
      case RemoteUpdateStage::restarting:
        btn_text = localization::Literal("正在重启…", lang);
        status_text = localization::Literal(
            "被控端正在升级并重启，等待自动重连…", lang);
        show_toast = true;
        toast_text = status_text;
        break;
      case RemoteUpdateStage::failed:
        btn_text = localization::Literal("重试远程升级", lang);
        status_text = FormatHomeRemoteUpdateReason(ru_reason, lang);
        is_failed = true;
        show_toast = !view.remote_update_toast_dismissed;
        toast_text = status_text;
        break;
      case RemoteUpdateStage::idle:
      default:
        if (known_outdated && !target_ver_hint.empty()) {
          btn_text = replace_placeholder(
              localization::Literal("升级至 v{0}", lang),
              "{0}", target_ver_hint);
        } else {
          btn_text = localization::Literal("检查被控端更新", lang);
        }
        if (ru_silent && !ru_requires_auth) {
          status_text = localization::Literal("支持后台静默升级并自动重连。", lang);
        } else if (ru_requires_auth) {
          status_text = localization::Literal("支持后台下载验签，安装时需远端授权。", lang);
        }
        break;
    }

    if (reconnecting_here) {
      const auto rsnap = remote_update_reconnect_.GetSnapshot(now_tp);
      toast_text = replace_placeholder(
          localization::Literal(
              "被控端正在升级并重启，等待自动重连… ({0}s)", lang),
          "{0}", std::to_string(rsnap.remaining_seconds));
      show_toast = true;
    } else if (remote_update_completed_remote_id_ == props->remote_id_ &&
               !remote_update_completed_message_.empty()) {
      if (remote_update_completed_until_ != std::chrono::steady_clock::time_point{} &&
          now_tp >= remote_update_completed_until_) {
        remote_update_completed_remote_id_.clear();
        remote_update_completed_message_.clear();
        remote_update_completed_succeeded_ = false;
        remote_update_completed_failed_ = false;
        remote_update_completed_until_ = {};
      } else {
        show_toast = true;
        toast_text = remote_update_completed_message_;
        is_succeeded = remote_update_completed_succeeded_;
        is_failed = remote_update_completed_failed_;
        if (status_text.empty() || ru_stage == RemoteUpdateStage::idle) {
          status_text = remote_update_completed_message_;
        }
      }
    }

    stream->set_remote_update_button_text(UiText(btn_text));
    stream->set_remote_update_status_text(UiText(status_text));
    stream->set_remote_update_progress(progress_bar);
    stream->set_remote_update_requires_auth(ru_requires_auth);
    stream->set_remote_update_failed(is_failed);
    stream->set_remote_update_succeeded(is_succeeded);
    stream->set_remote_update_reconnecting(reconnecting_here);
    stream->set_remote_update_toast_visible(!extended_display_only && show_toast && !toast_text.empty());
    stream->set_remote_update_toast_text(UiText(toast_text));
  }
#ifndef __OHOS__
  const bool game_mouse_available = visible && props->relative_mouse_supported_ &&
      props->control_mouse_ && !props->view_only_ &&
      status == MiniRtcConnectionConnected;
  stream->set_game_mouse_available(game_mouse_available);
  if (stream->get_game_mode_enabled()) {
    SyncSmartGameMouse(view);
  }
  if (view.sensitivity_capture == StreamView::SensitivityCapture::Active) {
    if (visible && focus_on_stream_window_ && ui_->input_display < 0 && controlled_remote_id_ == props->remote_id_ &&
        ui_->gallery_control_id.empty() && props->control_mouse_ && !props->view_only_ &&
        status == MiniRtcConnectionConnected &&
        !stream->get_local_input_active() && !stream->get_fullscreen_transitioning()) {
      FlushSensitivityCapture(view);
    } else {
      EndSensitivityCapture(view);
    }
  }
#endif
  stream->set_mapping_platform(remote_platform == HostPlatform::Unknown ? "" :
      UiText(std::string(PlatformLabel(ClientPlatform())) + "  →  " + PlatformLabel(remote_platform)));
  const bool windows_host = remote_platform == HostPlatform::Windows;
  stream->set_shortcuts_visible(windows_host);
  stream->set_secure_attention_available(windows_host && remote_service_available == true);
  stream->set_service_warning(UiText(
      windows_host && remote_service_available == false
          ? localization::remote_service_unavailable_message[localization_language_index_]
          : std::string{}));
  const auto codecs = props->net_traffic_stats_.LoadVideoCodecs();
  const bool hevc_timeout = status == MiniRtcConnectionConnected &&
      !codecs.hevc_timeout_stream.empty() &&
      codecs.hevc_timeout_stream == MakeDisplayStreamId(props->selected_display_);
  stream->set_video_warning(UiText(wayland_share_ended
      ? localization::wayland_share_ended[localization_language_index_]
      : hevc_timeout ? localization::remote_hevc_timeout[localization_language_index_]
                     : std::string{}));
  const bool remote_app_suppressing_video =
      (ra_snap.remote_app_only && !ra_snap.active) ||
      (ra_snap.active && ra_snap.state.minimized) ||
      (!ra_snap.active && ra_snap.state.closed &&
       !view.remote_app_closed_dismissed);
  const bool extended_display_suppressing_video =
      extended_display_only &&
      stream->get_extended_display_state() !=
          static_cast<int>(ExtendedDisplayState::active);
  const bool waiting_for_frame =
      status == MiniRtcConnectionConnected &&
      !hevc_timeout && !wayland_share_ended && !stream->get_has_frame() &&
      !remote_app_suppressing_video && !extended_display_suppressing_video;
  // Once the peer is connected, the frame-waiting hint replaces the
  // connection status. Keeping these states mutually exclusive also avoids a
  // transient overlap when both properties are synchronized in one tick.
  stream->set_status_text(UiText(
          status == MiniRtcConnectionConnected
              ? std::string{}
              : ConnectionStatusText(status, localization_language_index_)));
  stream->set_receiving_text(UiText(
          waiting_for_frame
              ? localization::receiving_screen[localization_language_index_]
              : std::string{}));
  stream->set_mouse_control_enabled(props->control_mouse_);
  stream->set_view_only(props->view_only_);
  if (props->toolbar_save_failed_.exchange(false))
    view.ShowDropError(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
  if (visible && props->password_save_failed_ && !props->password_save_warning_shown_) {
    view.ShowDropError(UiText(localization::Literal(
        "无法保存密码，请检查系统凭据库后重试。", localization_language_index_)));
    props->password_save_warning_shown_ = true;
  }
  if (visible || status != MiniRtcConnectionConnected)
    stream->set_session_connected(status == MiniRtcConnectionConnected);
  bool restore_privacy = false;
  bool query_privacy = false;
  std::string privacy_toast;
  bool auto_match_privacy_active = false;
  bool auto_match_privacy_off = false;
  {
    std::lock_guard lock(props->privacy_status_mutex_);
    const auto& status = props->privacy_status_;
    const auto& command = props->privacy_request_;
    const uint64_t now = SDL_GetTicks();
    const bool connected =
        props->connection_status_.load() == MiniRtcConnectionConnected;
    const bool window_active = stream->get_window_active();
    const bool regains_active = window_active && !view.privacy_window_was_active;
    view.privacy_window_was_active = window_active;
    if (!connected) {
      view.privacy_query_last_status_tick = 0;
      view.privacy_query_consecutive_retries = 0;
      view.privacy_last_confirmed_enabled = false;
      view.privacy_has_toast_revision = false;
      view.privacy_last_toast_revision = 0;
    } else {
      if (props->privacy_status_received_ &&
          props->privacy_status_tick_ != view.privacy_query_last_status_tick) {
        view.privacy_query_last_status_tick = props->privacy_status_tick_;
        view.privacy_query_consecutive_retries = 0;
      }
      if (props->privacy_query_requested_ || regains_active) {
        view.privacy_query_consecutive_retries = 0;
      }
    }
    const auto controls = GetPrivacyControlState(
        status, props->privacy_status_received_, command.pending,
        now - props->privacy_status_tick_, now - command.tick);
    if (props->privacy_status_received_) {
      const auto st = status.state;
      auto_match_privacy_active =
          status.physical_displays_off || st == PrivacyState::on ||
          st == PrivacyState::starting || st == PrivacyState::stopping;
      auto_match_privacy_off =
          !status.physical_displays_off &&
          (st == PrivacyState::off || st == PrivacyState::unsupported ||
           st == PrivacyState::failed);
    }
    if (connected && props->peer_ && !props->closing_ && !command.pending) {
      const bool want_query =
          props->privacy_query_requested_ ||
          (controls.needs_query && props->PrivacyAvailable());
      const bool throttle_ok =
          props->privacy_last_query_tick_ == 0 ||
          (now >= props->privacy_last_query_tick_ &&
           now - props->privacy_last_query_tick_ >= kPrivacyQueryThrottleMs);
      if (want_query && throttle_ok &&
          view.privacy_query_consecutive_retries <
              StreamView::kMaxPrivacyQueryConsecutiveRetries) {
        props->privacy_last_query_tick_ = now;
        props->privacy_query_requested_ = false;
        ++view.privacy_query_consecutive_retries;
        query_privacy = true;
      }
    }
    // The host needs an active capture before it can accept an enable command.
    if (props->view_only_ || props->wall_managed_) props->privacy_restore_pending_ = false;
    restore_privacy = props->privacy_restore_pending_ && connected && controls.can_restore &&
        props->control_mouse_ && props->PrivacyAvailable() && stream->get_has_frame();
    stream->set_privacy_unlock_visible(connected && props->privacy_unlock_notice_);
    stream->set_privacy_can_lock(connected && !props->view_only_ &&
                                 props->PrivacyAvailable() && controls.can_lock);
    stream->set_privacy_active(controls.active);
    stream->set_privacy_off(connected && controls.off);
    stream->set_privacy_unsupported(controls.unsupported);
    stream->set_privacy_visible(props->PrivacyAvailable());
    stream->set_privacy_can_toggle(
        props->PrivacyAvailable() && props->control_mouse_ &&
        connected && controls.can_toggle);
    const int language = localization_language_index_;
    std::string text = !connected || !props->privacy_status_received_
        ? localization::privacy_screen[language]
        : controls.unsupported ? localization::privacy_unsupported[language]
        : controls.enabled ? localization::privacy_on[language]
        : controls.off ? localization::privacy_off[language]
        : localization::privacy_screen[language];
    stream->set_privacy_status_text(UiText(text));
    if (connected && props->privacy_status_received_) {
      if (controls.enabled) {
        view.privacy_last_confirmed_enabled = true;
      } else {
        if (!view.privacy_has_toast_revision ||
            status.revision != view.privacy_last_toast_revision) {
          const bool user_requested_off =
              command.preference.has_value() && !*command.preference;
          if (status.state == PrivacyState::failed) {
            privacy_toast = localization::Literal("隐私屏异常", language);
            view.privacy_has_toast_revision = true;
            view.privacy_last_toast_revision = status.revision;
          } else if (view.privacy_last_confirmed_enabled && !status.supported) {
            privacy_toast = localization::privacy_unsupported[language];
            view.privacy_has_toast_revision = true;
            view.privacy_last_toast_revision = status.revision;
          } else if (view.privacy_last_confirmed_enabled && controls.off &&
                     !props->privacy_unlock_notice_ && !user_requested_off) {
            privacy_toast = localization::privacy_off[language];
            view.privacy_has_toast_revision = true;
            view.privacy_last_toast_revision = status.revision;
          }
        }
        if (controls.off || controls.unsupported) {
          view.privacy_last_confirmed_enabled = false;
        }
      }
    }
  }
  if (query_privacy && props->peer_) {
    PeerSendPrivacyQuery(props->peer_);
  }
  if (!privacy_toast.empty()) {
    ShowStreamActionToast(view, privacy_toast);
  }
  if (restore_privacy) view.SendPrivacy(StreamView::PrivacyAction::Restore);
  stream->set_audio_enabled(props->audio_capture_button_pressed_);
  {
    std::lock_guard lock(props->host_audio_status_mutex_);
    const bool connected = status == MiniRtcConnectionConnected;
    stream->set_host_audio_mute_supported(connected && props->host_audio_mute_supported_);
    stream->set_host_audio_muted(connected && props->host_audio_mute_supported_ &&
                                 props->host_audio_muted_);
    stream->set_host_audio_mute_failed(connected && props->host_audio_mute_failed_);
  }
  stream->set_port_forward_visible(
      status == MiniRtcConnectionConnected && !props->view_only_.load() &&
      props->port_forward_supported_.load());
#ifndef __OHOS__
  const bool microphone_available = status == MiniRtcConnectionConnected && props->microphone_supported_;
  stream->set_microphone_visible(microphone_available);
  // Consume the restore once, even if another window already owns the microphone.
  if (visible && microphone_available && props->microphone_restore_pending_ &&
      props->microphone_restore_pending_.exchange(false) && !props->wall_managed_ &&
      !props->view_only_ && !microphone_target_ && microphone_capture_.CanRestore()) {
    if (!viewer_audio_subsystem_acquired_ && devices_.AcquireAudioSubsystem()) {
      viewer_audio_subsystem_acquired_ = true;
    }
    ToggleMicrophone(props);
  }
#endif
  using MicUi = RemoteSession::MicrophoneUi;
  const auto mic = props->microphone_ui_;
  stream->set_microphone_active(mic == MicUi::sending);
  stream->set_microphone_pending(mic == MicUi::waiting);
  stream->set_microphone_error(mic == MicUi::busy || mic == MicUi::remote_error ||
                               mic == MicUi::local_error || mic == MicUi::connection_error);
  const int mic_language = localization_language_index_;
  const auto mic_tooltip = [&] {
    switch (mic) {
      case MicUi::sending: return localization::microphone_disable[mic_language];
      case MicUi::waiting: return localization::microphone_pending[mic_language];
      case MicUi::busy: return localization::microphone_busy[mic_language];
      case MicUi::remote_error:
        if (windows_host) return localization::microphone_windows_remote_error[mic_language];
        return remote_platform == HostPlatform::MacOS
            ? localization::microphone_mac_remote_error[mic_language]
            : localization::microphone_remote_error[mic_language];
      case MicUi::local_error: return localization::microphone_local_error[mic_language];
      case MicUi::connection_error: return localization::microphone_connection_error[mic_language];
      default: return windows_host ? localization::microphone_windows_enable[mic_language]
                                   : localization::microphone_enable[mic_language];
    }
  };
  stream->set_microphone_tooltip(UiText(mic_tooltip()));
  stream->set_microphone_setup_needed(windows_host && mic == MicUi::remote_error &&
                                     stream->get_microphone_visible() && !props->view_only_);
  bool hdr_badge_active = false;
  {
    std::lock_guard lock(props->video_settings_mutex_);
    // Preview subscriptions share the requested settings. Reverting on a
    // delayed reply would send the previous frame rate back to the host.
    const bool waiting_for_reply = props->video_settings_pending_ &&
        SDL_GetTicks() - props->video_settings_request_tick_ > 5000;
    stream->set_video_settings_enabled(status == MiniRtcConnectionConnected &&
                                     props->video_settings_supported_);
    stream->set_video_settings_feedback(UiText(
        props->video_settings_failed_
            ? localization::video_settings_failed[localization_language_index_]
            : waiting_for_reply ? localization::video_settings_pending[localization_language_index_]
            : props->video_settings_save_failed_
                ? localization::Literal("保存失败，请重试", localization_language_index_) : ""));
    view.confirmed_frame_rate = props->confirmed_frame_rate_.Get();
    const int clamped_quality =
        props->ClampVideoQualityLocked(props->video_settings_.quality);
    stream->set_video_quality_index(clamped_quality);
    if (!connected || !props->video_settings_supported_ ||
        props->host_supports_extended_video_quality_) {
      view.video_quality_legacy_clamped = false;
    }
    stream->set_video_quality_feedback(UiText(
        view.video_quality_legacy_clamped
            ? localization::Literal(
                  "当前被控端版本不支持超清/原画，已自动按高 (20M) 发送。",
                  localization_language_index_)
            : std::string{}));
    stream->set_high_frame_rate_supported(props->high_frame_rate_supported_);
    stream->set_frame_rate_index(int(std::find(kVideoFrameRates.begin(), kVideoFrameRates.end(),
        props->video_settings_.frame_rate) - kVideoFrameRates.begin()));
    stream->set_adaptation_policy_index(props->video_settings_.preference);
    const bool local_444 = props->local_hevc_444_decode_supported_;
    const bool remote_444 = props->remote_hevc_444_encode_supported_;
    const bool tc_available = connected && props->video_settings_supported_ &&
                              local_444 && remote_444;
    stream->set_true_color_444_available(tc_available);
    stream->set_true_color_444_enabled(
        tc_available ? props->true_color_444_requested_ : false);
    const int lang = localization_language_index_;
    std::string tc_feedback;
    if (props->true_color_444_save_failed_) {
      tc_feedback = localization::Literal("保存失败，请重试", lang);
    } else if (!connected || !props->video_settings_supported_) {
      tc_feedback = "";
    } else if (!local_444 && !remote_444) {
      tc_feedback = localization::Literal(
          "需要双端支持 H.265 4:4:4 硬件编解码，暂保持 4:2:0。", lang);
    } else if (!local_444) {
      tc_feedback = localization::Literal(
          "本机不支持 H.265 4:4:4 硬件解码，保持 4:2:0。", lang);
    } else if (!remote_444) {
      tc_feedback = localization::Literal(
          "被控端不支持 H.265 4:4:4 硬件编码，保持 4:2:0。", lang);
    } else if (props->true_color_444_fallback_) {
      tc_feedback = localization::Literal(
          "当前编码未启用 H.265 4:4:4，已回退 4:2:0。", lang);
    } else if (props->true_color_444_switched_from_hdr_ &&
               (props->true_color_444_active_ || props->true_color_444_requested_)) {
      tc_feedback = localization::Literal(
          "已自动关闭 HDR 10-bit 并切换至真彩 4:4:4。", lang);
    } else if (props->true_color_444_active_) {
      tc_feedback = localization::Literal("已启用 H.265 4:4:4 真彩输出。", lang);
    }
    stream->set_true_color_444_feedback(UiText(tc_feedback));

    const bool local_hdr10 = props->local_hdr10_decode_supported_;
    const bool remote_hdr10 = props->remote_hdr10_encode_supported_;
    const bool host_display_hdr = props->remote_host_display_hdr_active_;
    const bool local_display_hdr = view.presenter.IsLocalDisplayHdrCapable();
    const bool hdr_output_active = view.presenter.IsHdrOutputActive();
    const bool renderer_receiving_hdr = view.presenter.IsReceivingHdrContent();
    const bool hdr_available = connected && props->video_settings_supported_ &&
                               local_hdr10 && remote_hdr10 && host_display_hdr;
    const bool hdr_active =
        connected &&
        (props->hdr_10bit_active_ ||
         (props->hdr_10bit_requested_ &&
          (renderer_receiving_hdr ||
           props->receiving_hdr_10bit_frame_.load(std::memory_order_relaxed))));
    const bool hdr_tone_mapped =
        hdr_active && (!local_display_hdr || !hdr_output_active);
    hdr_badge_active = hdr_active;
    stream->set_hdr_10bit_available(hdr_available);
    stream->set_hdr_10bit_enabled(
        hdr_available ? props->hdr_10bit_requested_ : false);
    stream->set_hdr_10bit_active(hdr_active);
    stream->set_hdr_10bit_tone_mapped(hdr_tone_mapped);
    std::string hdr_feedback;
    if (props->hdr_10bit_save_failed_) {
      hdr_feedback = localization::Literal("保存失败，请重试", lang);
    } else if (!connected || !props->video_settings_supported_) {
      hdr_feedback = "";
    } else if (!local_hdr10 && !remote_hdr10) {
      hdr_feedback = localization::Literal(
          "需要双端支持 10-bit 硬件编解码（HEVC Main10 / AV1），暂保持 8-bit SDR。",
          lang);
    } else if (!local_hdr10) {
      hdr_feedback = localization::Literal(
          "本机不支持 10-bit 硬件解码，暂保持 8-bit SDR。", lang);
    } else if (!remote_hdr10) {
      hdr_feedback = localization::Literal(
          "被控端不支持 10-bit 硬件编码，暂保持 8-bit SDR。", lang);
    } else if (!host_display_hdr) {
      if (props->hdr_10bit_reason_ == kHdrReasonHostDisplaySdr ||
          props->hdr_10bit_fallback_) {
        hdr_feedback = localization::Literal(
            "被控端显示器未开启 HDR，已自动回退至 8-bit SDR。", lang);
      } else {
        hdr_feedback = localization::Literal(
            "被控端当前显示器未开启 HDR，开启后可用。", lang);
      }
    } else if (props->hdr_10bit_reason_ == kHdrReasonChroma444Conflict) {
      hdr_feedback = localization::Literal(
          "HDR 10-bit 与真彩 4:4:4 互斥，已保持 8-bit SDR。", lang);
    } else if (props->hdr_10bit_fallback_) {
      hdr_feedback = localization::Literal(
          "当前编码未启用 HDR 10-bit，已回退至 8-bit SDR。", lang);
    } else if (hdr_active ||
               (props->hdr_10bit_requested_ && props->hdr_10bit_switched_from_444_)) {
      if (props->hdr_10bit_switched_from_444_) {
        hdr_feedback = !local_display_hdr
            ? localization::Literal(
                  "已自动关闭真彩 4:4:4 并切换至 HDR 10-bit（本机为 SDR 屏，已自动启用色调映射）。",
                  lang)
            : localization::Literal(
                  "已自动关闭真彩 4:4:4 并切换至 HDR 10-bit。", lang);
      } else if (hdr_tone_mapped) {
        hdr_feedback = localization::Literal(
            "已启用 HDR 10-bit（本机为 SDR 屏，已自动启用色调映射）。", lang);
      } else {
        hdr_feedback = localization::Literal(
            "已启用 HDR 10-bit 原生高动态范围输出。", lang);
      }
    }
    stream->set_hdr_10bit_feedback(UiText(hdr_feedback));
  }
  view.ObserveWindowState();
  stream->set_stats_visible(props->net_traffic_stats_button_pressed_);

  bool trigger_initial_auto_match = false;
  bool need_dpi_query = false;
  int dpi_query_slot = -1;
  {
    std::lock_guard lock(props->display_resolution_mutex_);
    auto& state = props->display_resolution_;
    if (state.Expire(SDL_GetTicks())) {
      const auto& request = state.requested;
      LOG_WARN("Display resolution: request={} slot={} requested={}x{} timed out waiting for {}",
               request.request_id, request.display_id, request.resolution.width,
               request.resolution.height, request.accepted ? "matching mode" : "host reply");
    }
    view.resolution_choices = {};
    int selected = -1;
    std::vector<slint::SharedString> resolutions;
    for (const auto& display : state.displays) {
      if (display.display_id != props->selected_display_) continue;
      view.resolution_choices = display;
      for (const auto& mode : display.modes) {
        if (mode == display.current) selected = int(resolutions.size());
        resolutions.emplace_back(UiText(FormatResolution(mode.width, mode.height)));
      }
      break;
    }
    const bool visible = status == MiniRtcConnectionConnected &&
                         !resolutions.empty();
    ui::UpdateModelRows(*view.resolution_model, std::move(resolutions));
    stream->set_remote_resolution_visible(visible);
    stream->set_remote_resolution_enabled(visible && !props->view_only_ && !state.pending);
    stream->set_remote_resolution_index(selected);
    stream->set_remote_resolution_feedback(UiText(
        state.failed ? localization::video_settings_failed[localization_language_index_] : ""));

    const uint64_t amr_now = SDL_GetTicks();
    if (props->auto_match_resolution_retry_.CheckPendingTimeout(
            props->auto_match_resolution_pending_,
            props->auto_match_resolution_failed_,
            props->auto_match_resolution_reason_,
            props->auto_match_resolution_request_tick_,
            props->auto_match_resolution_host_info_gen_,
            auto_match_privacy_active, amr_now)) {
      props->auto_match_resolution_request_tick_ = 0;
      LOG_WARN("Auto-match resolution: request={} timed out after {} ms",
               props->auto_match_resolution_request_id_,
               AutoMatchClientRetryState::kPendingTimeoutMs);
    }

    const bool auto_match_available =
        connected && !props->view_only_.load() &&
        props->auto_match_resolution_supported_ &&
        !props->auto_match_resolution_pending_;
    stream->set_auto_match_resolution_available(auto_match_available);
    stream->set_auto_match_resolution_enabled(
        props->auto_match_resolution_enabled_);
    const int lang = localization_language_index_;
    std::string amr_feedback;
    if (props->auto_match_resolution_save_failed_) {
      amr_feedback = localization::Literal("保存失败，请重试", lang);
    } else if (connected && host_info_received &&
               !props->auto_match_resolution_supported_) {
      amr_feedback = localization::Literal(
          "当前被控端版本不支持自动匹配分辨率。", lang);
    } else if (props->auto_match_resolution_failed_) {
      const std::string& reason = props->auto_match_resolution_reason_;
      if (reason == "privacy_display_active" ||
          reason == "privacy_display_transitioning" ||
          reason == "display_publication_deferred") {
        amr_feedback = localization::Literal(
            "隐私屏已开启，暂无法切换自动匹配分辨率，关闭隐私屏后可重试。", lang);
      } else if (reason == "elevation_required") {
        amr_feedback = localization::Literal(
            "被控端缺少管理员权限或未运行系统服务，无法按需启用虚拟屏。", lang);
      } else if (reason == "usbmmidd_driver_not_installed") {
        amr_feedback = localization::Literal(
            "被控端未安装虚拟屏驱动，物理屏不支持该分辨率时无法自动切换。", lang);
      } else if (reason == "usbmmidd_package_missing") {
        amr_feedback = localization::Literal(
            "被控端缺少虚拟屏驱动组件，请重新安装最新版被控端。", lang);
      } else if (reason == "physical_unsupported" ||
                 reason == "physical_mode_unsupported") {
        amr_feedback = localization::Literal(
            "被控端物理显示器不支持本机分辨率，且当前无法启用虚拟屏。", lang);
      } else if (reason == "user_desktop_inactive") {
        amr_feedback = localization::Literal(
            "远端处于锁屏或非活动桌面，暂无法自动匹配分辨率。", lang);
      } else if (reason == "local_display_unavailable") {
        amr_feedback = localization::Literal(
            "未能获取本机显示器分辨率，暂无法自动匹配。", lang);
      } else {
        amr_feedback = localization::Literal(
            "未能切换到本机分辨率，已保留当前分辨率。", lang);
      }
    } else if (props->auto_match_resolution_active_ &&
               props->auto_match_resolution_mode_ ==
                   AutoMatchResolutionMode::virtual_display) {
      amr_feedback = localization::Literal(
          "已通过虚拟屏匹配本机分辨率，断开后自动恢复。", lang);
    } else {
      amr_feedback = localization::Literal(
          "物理屏不支持时按需使用虚拟屏，断开自动恢复。", lang);
    }
    stream->set_auto_match_resolution_feedback(UiText(amr_feedback));

    if (connected && !props->view_only_.load() && !props->wall_managed_.load() &&
        !props->remote_app_only_.load() &&
        props->auto_match_resolution_supported_ &&
        props->auto_match_resolution_enabled_ &&
        view.position_attempts == 0) {
      if (!props->auto_match_resolution_initial_sent_) {
        props->auto_match_resolution_initial_sent_ = true;
        trigger_initial_auto_match = true;
      } else if (props->auto_match_resolution_retry_.ShouldRetry(
                     props->auto_match_resolution_pending_,
                     props->auto_match_resolution_active_,
                     props->auto_match_resolution_failed_,
                     props->auto_match_resolution_reason_,
                     props->auto_match_resolution_host_info_gen_,
                     auto_match_privacy_active, auto_match_privacy_off,
                     amr_now)) {
        trigger_initial_auto_match = true;
      }
    }

    // Remote display DPI scaling options for the selected display.
    const int selected_slot = props->selected_display_.load();
    view.dpi_choices.clear();
    view.dpi_choice_key.clear();
    view.dpi_choice_display_id = -1;
    std::vector<slint::SharedString> dpi_options;
    int selected_dpi_idx = -1;
    bool dpi_visible = false;
    bool dpi_enabled = false;
    std::string dpi_feedback;
    if (connected && props->remote_dpi_supported_) {
      auto dpi_it = props->remote_dpi_by_display_.find(selected_slot);
      if (dpi_it == props->remote_dpi_by_display_.end()) {
        if (view.dpi_last_queried_display != selected_slot) {
          view.dpi_last_queried_display = selected_slot;
          need_dpi_query = true;
          dpi_query_slot = selected_slot;
        }
      } else {
        auto& entry = dpi_it->second;
        if (entry.pending_request_id != 0 &&
            SDL_GetTicks() - entry.pending_request_tick >= 10000) {
          entry.pending_request_id = 0;
          entry.pending_request_tick = 0;
          entry.failed = true;
          entry.reason = "timeout";
        }
        if (entry.supported && !entry.supported_dpi_scales.empty()) {
          dpi_visible = true;
          dpi_enabled =
              !props->view_only_.load() && entry.pending_request_id == 0;
          view.dpi_choice_display_id = entry.display_id;
          view.dpi_choice_key = entry.display_key;
          const std::string rec_suffix =
              " (" + localization::Literal("推荐", lang) + ")";
          for (int scale : entry.supported_dpi_scales) {
            if (scale == entry.current_dpi_percent) {
              selected_dpi_idx = static_cast<int>(dpi_options.size());
            }
            view.dpi_choices.push_back(scale);
            std::string label = std::to_string(scale) + "%";
            if (scale == entry.recommended_dpi_percent) {
              label += rec_suffix;
            }
            dpi_options.emplace_back(UiText(label));
          }
          if (entry.pending_request_id != 0) {
            dpi_feedback = localization::Literal("正在应用缩放比例…", lang);
          } else if (entry.failed) {
            if (entry.reason == "desktop_inactive") {
              dpi_feedback = localization::Literal(
                  "远端处于锁屏或非活动桌面，无法修改缩放比例。", lang);
            } else if (entry.reason == "custom_dpi_active") {
              dpi_feedback = localization::Literal(
                  "远端已启用自定义缩放，无法自动调节。", lang);
            } else {
              dpi_feedback = localization::Literal(
                  "切换缩放比例失败，请重试。", lang);
            }
          }
        }
      }
    } else {
      view.dpi_last_queried_display = -1;
    }
    ui::UpdateModelRows(*view.dpi_model, std::move(dpi_options));
    stream->set_remote_dpi_visible(dpi_visible);
    stream->set_remote_dpi_enabled(dpi_enabled);
    stream->set_remote_dpi_index(selected_dpi_idx);
    stream->set_remote_dpi_feedback(UiText(dpi_feedback));
  }
  if (need_dpi_query && dpi_query_slot >= 0) {
    SendDisplayDpiQuery(props, dpi_query_slot);
  }
  if (trigger_initial_auto_match) {
    SendAutoMatchResolution(view, true);
  }
  SyncStreamLocalImeUi(view, connected, ra_snap.active);
  if (controlled_remote_id_ == props->remote_id_) {
    SyncLocalImeState();
  }

  {
    const int lang = localization_language_index_;
    const bool passthrough_on = config_center_->IsGamepadPassthroughEnabled();
    const bool rumble_on = config_center_->IsGamepadRumbleEnabled();
#ifndef __OHOS__
    stream->set_gamepad_passthrough_available(true);
    stream->set_gamepad_rumble_available(true);
#else
    stream->set_gamepad_passthrough_available(false);
    stream->set_gamepad_rumble_available(false);
#endif
    stream->set_gamepad_passthrough_enabled(passthrough_on);
    stream->set_gamepad_rumble_enabled(rumble_on);

    std::string connected_text;
#ifndef __OHOS__
    std::size_t local_gamepad_count = 0;
    if (gamepad_capture_) {
      if (stream->get_video_menu_open() && !gamepad_capture_->IsActive()) {
        const auto refresh_now = std::chrono::steady_clock::now();
        if (last_gamepad_menu_refresh_ == std::chrono::steady_clock::time_point{} ||
            refresh_now - last_gamepad_menu_refresh_ >= 500ms) {
          last_gamepad_menu_refresh_ = refresh_now;
          gamepad_capture_->RefreshDevices(refresh_now);
        }
      }
      local_gamepad_count = gamepad_capture_->ConnectedCount();
    }
    if (local_gamepad_count > 0) {
      connected_text = localization::Literal("已连接 {0} 个手柄", lang);
      if (const auto pos = connected_text.find("{0}");
          pos != std::string::npos) {
        connected_text.replace(pos, 3, std::to_string(local_gamepad_count));
      }
    } else if (passthrough_on) {
      connected_text = localization::Literal("未检测到本地手柄", lang);
    }
#endif
    stream->set_gamepad_connected_text(UiText(connected_text));

    bool remote_supported = false;
    std::string remote_driver_status;
    {
      std::lock_guard lock(props->gamepad_mutex_);
      remote_supported = props->remote_supports_gamepad_;
      remote_driver_status = props->remote_gamepad_driver_status_;
    }

    std::string gp_hint;
    bool gp_warning = false;
    if (view.gamepad_save_failed) {
      gp_hint = localization::Literal("保存失败，请重试", lang);
      gp_warning = true;
    } else if (connected && passthrough_on) {
      if (props->view_only_.load()) {
        gp_hint = localization::Literal(
            "当前为仅观看模式，游戏手柄输入已暂停。", lang);
      } else if (remote_driver_status == kGamepadDriverStatusMissing) {
        gp_hint = localization::Literal(
            "被控端未安装 ViGEmBus 虚拟手柄驱动，请在被控端安装开源 ViGEmBus 驱动后重试。",
            lang);
        gp_warning = true;
      } else if (remote_driver_status == kGamepadDriverStatusPermissionDenied) {
        gp_hint = localization::Literal(
            "被控端缺少 /dev/uinput 写权限，请在被控端配置 uinput 权限后重试。",
            lang);
        gp_warning = true;
      } else if (remote_driver_status == kGamepadDriverStatusUnsupported) {
        gp_hint = localization::Literal(
            "当前被控端系统暂不支持虚拟游戏手柄注入。", lang);
      } else if (host_info_received && !remote_supported) {
        gp_hint = localization::Literal(
            remote_platform == HostPlatform::MacOS
                ? "当前被控端系统暂不支持虚拟游戏手柄注入。"
                : "当前被控端版本暂不支持游戏手柄透传。",
            lang);
      }
    }
    stream->set_gamepad_status_hint(UiText(gp_hint));
    stream->set_gamepad_status_warning(gp_warning);
  }

  SyncStreamCursor(view);

  const auto net = props->net_traffic_stats_.Load();
  if (props->net_traffic_stats_button_pressed_) {
    static const auto local_system = UiText(PlatformVersion(ClientPlatform(), CROSSDESK_VERSION));
    stream->set_stats_controller(local_system);
    stream->set_stats_host(UiText(PlatformVersion(remote_platform, remote_version)));
    stream->set_stats_capture(UiText(status == MiniRtcConnectionConnected && !codecs.capture_method.empty()
                                        ? codecs.capture_method : "—"));
  }
  const std::string encoder_text =
      status == MiniRtcConnectionConnected && !codecs.remote_encoder.empty()
          ? codecs.remote_encoder : "—";
  const std::string decoder_text =
      status == MiniRtcConnectionConnected && !codecs.local_decoder.empty()
          ? codecs.local_decoder : "—";
  stream->set_stats_encoder(UiText(encoder_text));
  stream->set_stats_decoder(UiText(decoder_text));
  stream->set_stats_encryption_enabled(
      status == MiniRtcConnectionConnected && net.srtp_active);
  std::vector<ui::NetworkStatsRow> stats_rows;
  stats_rows.reserve(4);
  const auto append_stats_row = [&](const std::string& label,
                                    const auto& inbound, const auto& outbound) {
    ui::NetworkStatsRow row;
    row.label = UiText(label);
    row.inbound = UiText(FormatBitrate(inbound.bitrate));
    row.outbound = UiText(FormatBitrate(outbound.bitrate));
    row.loss_rate = UiText(FormatLossRate(inbound.loss_rate));
    stats_rows.push_back(std::move(row));
  };
  append_stats_row(localization::video[localization_language_index_],
                   net.video_inbound_stats, net.video_outbound_stats);
  append_stats_row(localization::audio[localization_language_index_],
                   net.audio_inbound_stats, net.audio_outbound_stats);
  append_stats_row(localization::data[localization_language_index_],
                   net.data_inbound_stats, net.data_outbound_stats);
  append_stats_row(localization::total[localization_language_index_],
                   net.total_inbound_stats, net.total_outbound_stats);
  ui::UpdateModelRows(*view.stats_model, std::move(stats_rows));
  std::string resolution_text;
  {
    std::lock_guard lock(props->video_frame_mutex_);
    resolution_text = FormatResolution(props->video_width_, props->video_height_);
    stream->set_stats_resolution(UiText(resolution_text));
  }
  const auto mode_kind = connected
      ? ClassifySessionConnectionMode(*props, net)
      : gui_detail::ConnectionModeKind::Unknown;
  const bool direct = connected && gui_detail::IsDirectConnectionMode(mode_kind);
  const bool relay = connected && gui_detail::IsRelayConnectionMode(mode_kind);
  const std::string connection_mode_text =
      mode_kind == gui_detail::ConnectionModeKind::Unknown
          ? std::string("—")
          : ui_localization::ConnectionModeLabel(mode_kind,
                                                 localization_language_index_);
  stream->set_stats_connection_mode(UiText(connection_mode_text));
  stream->set_stats_local_endpoint(UiText(direct ? net.local_endpoint : ""));
  std::string remote_endpoint = direct ? net.remote_endpoint : "";
  const auto& session = props->lan_session_;
  if (!remote_endpoint.empty() && session &&
      lan::IsDnsName(session->target.address))
    remote_endpoint =
        lan::FormatEndpoint(session->target.address, session->target.port) +
        " → " + remote_endpoint;
  stream->set_stats_remote_endpoint(UiText(remote_endpoint));
  const bool is_lan_session = static_cast<bool>(session);
  const bool force_relay_mode = config_center_ && config_center_->IsForceRelay();
  stream->set_stats_auto_optimizing(!is_lan_session && relay && !force_relay_mode);
  if (is_lan_session) {
    stream->set_stats_nat_summary(UiText(""));
    stream->set_stats_punch_summary(UiText(""));
    stream->set_stats_punch_firewall_blocked(false);
    stream->set_stats_port_mapping(UiText(""));
    stream->set_stats_degrade_summary(UiText(""));
  } else {
    stream->set_stats_nat_summary(UiText(FormatNatSummary(net)));
    stream->set_stats_punch_summary(UiText(FormatPunchSummary(net)));
    stream->set_stats_punch_firewall_blocked(net.punch_firewall_blocked);
    stream->set_stats_port_mapping(UiText(FormatPortMapping(net)));
    stream->set_stats_degrade_summary(
        UiText(FormatDegradeSummary(net, localization_language_index_)));
  }

  const std::string fps_text = std::to_string(props->fps_);
  stream->set_stats_fps(UiText(fps_text));
  if (props->net_traffic_stats_button_pressed_) {
    const auto decoded = props->received_video_stats_.Get();
    stream->set_stats_decode_fps(UiText(decoded.fps ? std::to_string(*decoded.fps) : "—"));
    stream->set_stats_target_fps(UiText(view.confirmed_frame_rate ? std::to_string(*view.confirmed_frame_rate) : "—"));
  }
  const auto now = std::chrono::steady_clock::now();
#if defined(__APPLE__) || defined(_WIN32)
  // Drain asynchronously presented Metal / Windows D3D11 Flip DirectScanout
  // frame counts at 4 Hz so Display FPS stays exact while avoiding per-frame
  // UI main-thread wakeups.
  if (connected && visible && props->streaming_ &&
      (view.last_metal_stats_sync == std::chrono::steady_clock::time_point{} ||
       now - view.last_metal_stats_sync >= 250ms)) {
    view.last_metal_stats_sync = now;
    SyncStreamVideoFrame(view, std::nullopt);
  }
#endif
  const int game_hud_style =
      ConfigCenter::NormalizeGameModeHudStyle(stream->get_game_hud_style());
  const bool game_hud_enabled =
      connected && stream->get_fullscreen_enabled() &&
      !extended_display_only &&
      (stream->get_game_mode_enabled() ||
       game_hud_style != ConfigCenter::kGameModeHudStyleOff) &&
      !stream->get_fullscreen_transitioning();
  const bool show_stats_panel =
      props->net_traffic_stats_button_pressed_ && connected;
  const bool show_conn_tab =
      connected && stream->get_video_menu_open() && stream->get_settings_active_tab() == 2;
  const bool collect_latency = show_stats_panel || show_conn_tab || game_hud_enabled;
  const bool refresh_latency = collect_latency &&
      (props->last_latency_refresh_ == std::chrono::steady_clock::time_point{} ||
       now - props->last_latency_refresh_ >= 1s);
  if (!collect_latency) {
    props->last_latency_refresh_ = {};
    props->video_latency_snapshot_.reset();
  } else if (refresh_latency) {
    props->last_latency_refresh_ = now;
    props->video_latency_snapshot_ = props->video_latency_->Get(now);
  }
  view.SyncPresentationModes();
  const bool direct_scanout = view.presenter.IsDirectScanoutActive();
  stream->set_direct_scanout_active(direct_scanout);
  const auto& latency = props->video_latency_snapshot_;
  const std::string video_latency_text =
      latency ? FormatVideoLatencyText(*latency, direct_scanout) : "—";
  stream->set_stats_video_latency(UiText(video_latency_text));
  const auto display_rtt = props->net_traffic_stats_.SmoothedRttMs(now);
  std::string connection_latency = "—";
  if (collect_latency && display_rtt) {
    connection_latency =
        *display_rtt < 1
            ? "<1 ms"
            : std::to_string(static_cast<int>(std::lround(*display_rtt))) + " ms";
  }
  stream->set_stats_connection_latency(UiText(connection_latency));

  if (!view.quality_preset_initialized && connected &&
      props->video_settings_supported_) {
    view.quality_preset_initialized = true;
    if (const auto saved_preset =
            remote_display_settings_.GetQualityPreset(props->device_preference_key_)) {
      const auto normalized = NormalizeVideoQualityPreset(*saved_preset);
      if (normalized != VideoQualityPreset::Custom) {
        ApplyQualityPresetToSession(view, static_cast<int>(normalized), /*show_toast=*/false);
      } else {
        RefreshStreamQualityPresetUi(view);
      }
    } else {
      RefreshStreamQualityPresetUi(view);
    }
  }

  const auto hud_mode_tone = GameHudModeTone(mode_kind, net, display_rtt);
  const std::string hud_video_text =
      latency ? FormatVideoLatencyText(*latency, false) : "—";
  const std::string hud_bitrate_loss = FormatGameHudBitrateLoss(net);
  if (game_hud_enabled) {
    const auto& hud_strings = stream->global<ui::StreamStrings>();
    const std::string hud_mode_text =
        mode_kind == gui_detail::ConnectionModeKind::Unknown
            ? (stream->get_game_mode_enabled()
                   ? std::string(hud_strings.get_game_mode())
                   : std::string(hud_strings.get_fullscreen()))
            : connection_mode_text;
    stream->set_game_hud_mode_text(UiText(hud_mode_text));
    stream->set_game_hud_mode_tone(static_cast<int>(hud_mode_tone));
    stream->set_game_hud_video_latency(UiText(hud_video_text));
    stream->set_game_hud_net_rtt(UiText(connection_latency));
    stream->set_game_hud_fps(UiText(fps_text));
    stream->set_game_hud_bitrate_loss(UiText(hud_bitrate_loss));
    stream->set_game_hud_direct_badge(direct_scanout);
  }

  if (show_stats_panel) {
    const auto& strings = stream->global<ui::StreamStrings>();
    VideoRenderer::DirectScanoutStatsOverlay overlay;
    overlay.visible = true;
    if (hdr_badge_active) {
      overlay.header_badge = "HDR10";
    }
    overlay.rows.reserve(7);
    overlay.rows.emplace_back(
        std::string(strings.get_stats_video_latency()), video_latency_text);
    overlay.rows.emplace_back(
        std::string(strings.get_stats_connection_latency()), connection_latency);
    overlay.rows.emplace_back(
        std::string(strings.get_display_fps_label()), fps_text);
    overlay.rows.emplace_back(
        std::string(strings.get_stats_resolution()),
        resolution_text.empty() ? std::string("—") : resolution_text);
    overlay.rows.emplace_back(
        std::string(strings.get_stats_connection_mode()), connection_mode_text);
    overlay.rows.emplace_back(
        std::string(strings.get_stats_encoder()), encoder_text);
    overlay.rows.emplace_back(
        std::string(strings.get_stats_decoder()), decoder_text);
    view.presenter.UpdateDirectScanoutStatsOverlay(overlay);
  } else if (game_hud_enabled) {
    const auto& strings = stream->global<ui::StreamStrings>();
    VideoRenderer::DirectScanoutStatsOverlay overlay;
    overlay.visible = true;
    overlay.compact = true;
    overlay.style =
        game_hud_style == ConfigCenter::kGameModeHudStyleTransparent
            ? VideoRenderer::DirectScanoutStatsOverlay::Style::Transparent
            : VideoRenderer::DirectScanoutStatsOverlay::Style::Translucent;
    overlay.header_text =
        mode_kind == gui_detail::ConnectionModeKind::Unknown
            ? (stream->get_game_mode_enabled()
                   ? std::string(strings.get_game_mode())
                   : std::string(strings.get_fullscreen()))
            : connection_mode_text;
    overlay.header_tone = hud_mode_tone;
    overlay.header_badge =
        (direct_scanout && hdr_badge_active)
            ? "Direct · HDR10"
            : direct_scanout ? "Direct" : hdr_badge_active ? "HDR10" : "";
    overlay.rows.reserve(4);
    overlay.row_tones.reserve(4);
    overlay.rows.emplace_back(
        std::string(strings.get_game_hud_video_label()), hud_video_text);
    overlay.row_tones.push_back(GameHudVideoLatencyTone(latency));
    overlay.rows.emplace_back(
        std::string(strings.get_game_hud_rtt_label()), connection_latency);
    overlay.row_tones.push_back(GameHudRttTone(display_rtt));
    overlay.rows.emplace_back(
        std::string(strings.get_game_hud_fps_label()), fps_text);
    overlay.row_tones.push_back(
        GameHudFpsTone(props->fps_, view.confirmed_frame_rate));
    overlay.rows.emplace_back(
        std::string(strings.get_game_hud_bitrate_label()), hud_bitrate_loss);
    overlay.row_tones.push_back(GameHudBitrateLossTone(net));
    view.presenter.UpdateDirectScanoutStatsOverlay(overlay);
  } else {
    view.presenter.UpdateDirectScanoutStatsOverlay({});
  }
  if (refresh_latency) {
    LOG_DEBUG("Latency stats: remote={} video_p50_ms={} video_avg_ms={} "
              "processing_p50_ms={} present_p50_ms={} "
              "processing_ms={} present_ms={} commit_to_present_ms={} "
              "video_samples={} video_endpoint={} direct_scanout={} "
              "rtt_raw_ms={} rtt_display_ms={}",
              props->remote_id_,
              latency ? latency->MedianE2eMs() : -1.0,
              latency ? latency->TotalE2eMs() : -1.0,
              (latency && latency->HasPresentBreakdown()) ? latency->ProcessingMedianMs() : -1.0,
              (latency && latency->HasPresentBreakdown()) ? latency->PresentMedianMs() : -1.0,
              (latency && latency->HasPresentBreakdown()) ? latency->ProcessingMs() : -1.0,
              (latency && latency->HasPresentBreakdown()) ? latency->PresentMs() : -1.0,
              (latency && latency->HasCommitToPresentBreakdown())
                  ? latency->CommitToPresentMs()
                  : -1.0,
              latency ? latency->samples : 0,
              !latency ? "unavailable" : latency->estimated ? "estimated" : "presented",
              direct_scanout,
              net.rtt_ms,
              display_rtt.value_or(-1));
  }
}

void GuiApplication::SyncSessionVideoStats() {
  const auto now = VideoLatencyFrame::Clock::now();
  const bool log = last_video_frame_gap_log_time_ ==
                       VideoLatencyFrame::Clock::time_point{} ||
      now - last_video_frame_gap_log_time_ >= std::chrono::seconds(5);
  if (log) last_video_frame_gap_log_time_ = now;
  std::shared_lock lock(remote_sessions_mutex_);
  for (const auto& [id, props] : remote_sessions_) {
    if (!props) continue;
    const bool connected = props->connection_status_ == MiniRtcConnectionConnected;
    props->UpdatePresentationFps(connected, now);
    const bool paused = props->preview_subscription_supported_ &&
                        props->preview_requested_.fps == 0;
    const auto* view = FindStreamView(id);
    const bool active = connected && view && view->Visible() && !props->closing_ && !paused;
    LogVideoFrameDiagnostics(id,
        props->video_latency_->SetFrameGapTrackingEnabled(
            active, props->selected_display_, now));
    if (active && log) {
      LogVideoFrameDiagnostics(id, props->video_latency_->TakeDiagnostics(now));
    }
  }
}

void GuiApplication::SyncStreamVideoFrame(
    StreamView& view, std::optional<double> timer_lateness_ms) {
  const auto& props = view.session;
  props->video_latency_->RecordRenderTick(timer_lateness_ms);

  SlintVideoPresenter<>::Frame frame;
  {
    std::lock_guard lock(props->video_frame_mutex_);
    frame.nv12 = props->front_frame_;
    frame.width = props->video_width_;
    frame.height = props->video_height_;
    frame.sequence = props->video_frame_sequence_;
    frame.timing = props->video_frame_timing_;
  }

  const auto result = view.presenter.Present(frame);
  const float scale_factor =
      (std::max)(1.0f, view.window->window().scale_factor());
  if (view.window->get_display_scale_factor() != scale_factor) {
    view.window->set_display_scale_factor(scale_factor);
  }
  if (result.width > 0 && result.height > 0) {
    if (view.window->get_remote_cursor_frame_width() != result.width) {
      view.window->set_remote_cursor_frame_width(result.width);
    }
    if (view.window->get_remote_cursor_frame_height() != result.height) {
      view.window->set_remote_cursor_frame_height(result.height);
    }
    view.window
        ->set_stats_resolution(UiText(FormatResolution(result.width, result.height)));
  }
  props->frame_count_ += result.new_frames;
}

void GuiApplication::PresentPendingVideoFrame(std::optional<double> timer_lateness_ms) {
  for (auto& [_, view] : ui_->streams) {
    if (view.Visible() && (view.session->frame_dirty_.exchange(false) || view.presenter.NeedsRedraw()))
      SyncStreamVideoFrame(view, timer_lateness_ms);
    for (auto& [slot, display] : view.display_windows) {
      auto& frame = *display.frame;
      if (!frame.visible || !(frame.dirty.exchange(false) || display.presenter.NeedsRedraw())) continue;
      gui_detail::DisplayWindowFrame::Presenter::Frame latest;
      {
        std::lock_guard lock(frame.mutex);
        latest = frame.latest;
      }
      const auto result = display.presenter.Present(latest);
      const float display_scale =
          (std::max)(1.0f, display.window->window().scale_factor());
      if (display.window->get_display_scale_factor() != display_scale) {
        display.window->set_display_scale_factor(display_scale);
      }
      if (result.width > 0 && result.height > 0) {
        display.window->set_source_width(result.width);
        display.window->set_source_height(result.height);
      }
    }
    for (auto& [ra_slot, sub] : view.remote_app_windows) {
      (void)ra_slot;
      auto& frame = *sub.frame;
      if (!frame.visible || !(frame.dirty.exchange(false) || sub.presenter.NeedsRedraw())) continue;
      gui_detail::DisplayWindowFrame::Presenter::Frame latest;
      {
        std::lock_guard lock(frame.mutex);
        latest = frame.latest;
      }
      const auto result = sub.presenter.Present(latest);
      if (result.width > 0 && result.height > 0) {
        sub.window->set_source_width(result.width);
        sub.window->set_source_height(result.height);
      }
    }
  }
}

void GuiApplication::RequestVideoPresent() {
  if (!video_present_enabled_.load(std::memory_order_relaxed)) return;
  // A decoder thread can produce frames faster than the UI drains wakeups, and
  // the post itself allocates on the event queue. Coalesce to one in-flight
  // task; the newest frame is picked up when it runs because presentation reads
  // the session's latest frame, not a queued copy.
  if (video_present_queued_.exchange(true, std::memory_order_acq_rel)) return;
  const auto queued_at = std::chrono::steady_clock::now();
  // Safe to capture this: the task only runs while the event loop is running,
  // and Cleanup() (which resets ui_) runs after run_event_loop() returns.
  slint::invoke_from_event_loop([this, queued_at] {
    video_present_queued_.store(false, std::memory_order_release);
    if (exit_ || !ui_) return;
    const double queued_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - queued_at).count();
    for (auto& [_, view] : ui_->streams) {
      if (view.Visible() && view.session->frame_dirty_)
        view.session->video_latency_->RecordFrameWake(queued_ms);
    }
    PresentPendingVideoFrame();
  });
}

void GuiApplication::UpdateVideoFrameScheduler() {
#if defined(__APPLE__)
  if (ui_->video_scheduler.IsRunning()) {
    bool visible = false, pending = false;
    for (auto& [_, view] : ui_->streams) {
      if (view.Visible()) {
        visible = true;
        pending |= view.session->frame_dirty_ || view.presenter.NeedsRedraw();
      }
      for (auto& [slot, display] : view.display_windows) {
        if (!display.frame->visible) continue;
        visible = true;
        pending |= display.frame->dirty || display.presenter.NeedsRedraw();
      }
      for (auto& [ra_slot, sub] : view.remote_app_windows) {
        (void)ra_slot;
        if (!sub.frame->visible) continue;
        visible = true;
        pending |= sub.frame->dirty || sub.presenter.NeedsRedraw();
      }
    }
    ui_->video_scheduler.SetEnabled(visible);
    if (pending) ui_->video_scheduler.Request();
    return;
  }
#endif
  const bool visible = std::any_of(ui_->streams.begin(), ui_->streams.end(),
      [](const auto& entry) { return entry.second.HasVisibleVideo(); });
#if _WIN32
  if (visible) {
    ui_->SetViewerTimerPeriodActive(true);
  }
#endif
  video_present_enabled_.store(visible, std::memory_order_relaxed);
  if (!visible) {
    if (ui_->video_timer.running()) ui_->video_timer.stop();
    next_video_frame_time_ = {};
  } else if (!ui_->video_timer.running()) {
    ScheduleNextVideoFrame();
  }
}

void GuiApplication::ScheduleNextVideoFrame() {
  // Frame arrival can already wake the UI immediately. This timer picks up
  // pending work between wakeups and is shared by all visible stream windows.
  // Use the fastest confirmed target; legacy peers start at the previous 60 Hz.
  int refresh_rate = 0;
  for (const auto& [_, view] : ui_->streams) {
    if (view.HasVisibleVideo())
      refresh_rate = std::max(refresh_rate, view.confirmed_frame_rate.value_or(60));
  }
  if (refresh_rate == 0) refresh_rate = 60;  // All streams are paused or hidden.
  const auto frame_interval = std::chrono::nanoseconds(1'000'000'000 / refresh_rate);
  const auto now = std::chrono::steady_clock::now();
  if (next_video_frame_time_ == std::chrono::steady_clock::time_point{}) {
    next_video_frame_time_ = now;
  }

  if (now >= next_video_frame_time_) {
    const double lateness_ms = std::chrono::duration<double, std::milli>(
        now - next_video_frame_time_).count();
    for (auto& [_, view] : ui_->streams) {
      if (!view.Visible()) continue;
      view.session->video_latency_->RecordSchedulerTick(
          lateness_ms, (now - next_video_frame_time_) / frame_interval);
    }
    // Measure a long stall before resynchronizing, without replaying missed
    // frames. Otherwise the most important scheduler delays appear as zero.
    if (now - next_video_frame_time_ > 250ms) next_video_frame_time_ = now;
    PresentPendingVideoFrame(lateness_ms);
    do {
      next_video_frame_time_ += frame_interval;
    } while (next_video_frame_time_ <= now);
  }

  const auto after_render = std::chrono::steady_clock::now();
  const auto remaining = std::max(next_video_frame_time_ - after_render,
                                  std::chrono::steady_clock::duration::zero());
  const auto delay_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count();
  const auto delay_ms = std::max<int64_t>(1, (delay_ns + 999'999) / 1'000'000);
  ui_->video_timer.start(slint::TimerMode::SingleShot,
                         std::chrono::milliseconds(delay_ms),
                         [this] { ScheduleNextVideoFrame(); });
}

void GuiApplication::BindTrustedDeviceCallbacks(bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return;
  const auto main = ui_->Window(gallery_window);
  main->on_trust_action([this, main](
      slint::SharedString action, slint::SharedString id, slint::SharedString key) {
    const auto message = [this](const char* text) {
      return UiText(localization::Literal(text, localization_language_index_));
    };
    const bool copying = action == "copy";
    const auto set_error = [&](const char* text) {
      if (copying) main->set_trust_copy_error(message(text));
      else main->set_trusted_devices_error(message(text));
    };
    if (copying || action == "open" || action == "close") {
      main->set_trust_copy_error("");
      main->set_trust_copy_notice("");
    }
    if (!copying) {
      main->set_trusted_devices_error("");
      main->set_trusted_devices_notice("");
    }
    if (action == "open" || action == "close") {
      main->set_trust_pairing_input("");
      SyncTrustedDevices();
      return;
    }
    if (!trusted_devices_) {
      set_error("无法读取设备身份或可信列表，请修复后再启用。");
      return;
    }
    if (action == "edit") return;
    try {
      if (copying) {
        const auto text = trusted_devices_->PairingInfo(client_id_, GetHostName());
        if (SDL_SetClipboardText(text.c_str()))
          main->set_trust_copy_notice(message("配对信息已复制。"));
        else set_error("无法访问剪贴板，请重试。");
      } else if (action == "import") {
        const auto input = std::string(main->get_trust_pairing_input());
        if (input.empty()) return;
        const auto device = TrustedDevices::ParsePairingInfo(input);
        if (!device) {
          set_error("配对信息无效，请从控制端重新复制。");
          return;
        }
        // The Add action approves the current input. Import only updates the
        // list; a live connection must still complete its own authentication.
        const bool existing = trusted_devices_->Contains(device->public_key);
        if (existing ? PublishSharedIdentity() : AddTrustedDevice(*device)) {
          main->set_trusted_devices_notice(message(existing
              ? "已在可信列表中" : "已加入可信设备。"));
          main->set_trust_pairing_input("");
        } else set_error("无法更新可信设备，请检查列表容量和存储权限后重试。");
      } else if ((action == "add" && !TrustController(std::string(id), std::string(key))) ||
                 (action == "remove" && !RemoveTrustedDevice(std::string(key)))) {
        set_error("无法更新可信设备，请检查列表容量和存储权限后重试。");
      }
    } catch (const std::exception&) {
      set_error(copying ? "无法复制配对信息，请重试。"
                        : "无法更新可信设备，请检查列表容量和存储权限后重试。");
    }
    SyncTrustedDevices();
  });
}

void GuiApplication::SyncTrustedDevices() {
  if (!ui_->main->get_trusted_devices_open() &&
      !(ui_->wall && (*ui_->wall)->get_trusted_devices_open())) return;
  std::vector<ui::TrustedDeviceEntry> saved, candidates;
  if (trusted_devices_) {
    for (const auto& device : trusted_devices_->List()) saved.push_back(TrustRow(device));
    for (const auto& id : ConnectedControllers())
      if (const auto device = VerifiedController(id);
          device && !trusted_devices_->Contains(device->public_key))
        candidates.push_back(TrustRow(*device, id));
  }
  std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
    return std::string(a.remote_id) < std::string(b.remote_id);
  });
  std::string signature = trusted_devices_ ? "ready" : "unavailable";
  for (const auto* rows : {&saved, &candidates}) {
    signature += "|";
    for (const auto& device : *rows)
      signature += std::string(device.remote_id) + '\0' + std::string(device.public_key) + '\0' +
          std::string(device.display_name) + '\0' + std::string(device.device_id) + '\0';
  }
  if (signature != ui_->trusted_device_signature) {
    // Tick runs frequently. Hash keys and update Slint only when the rows change.
    for (auto* rows : {&saved, &candidates})
      for (auto& device : *rows)
        device.fingerprint = TrustFingerprint(TrustedDevices::Fingerprint(std::string(device.public_key)));
    ui_->trusted_device_model->set_vector(std::move(saved));
    ui_->trust_candidate_model->set_vector(std::move(candidates));
    ui_->trusted_device_signature = std::move(signature);
    const auto fingerprint = TrustFingerprint(trusted_devices_ ? trusted_devices_->Fingerprint() : "");
    ui_->ForEachMainWindow([&](auto& window) {
      window->set_trusted_devices(ui_->trusted_device_model);
      window->set_trust_candidates(ui_->trust_candidate_model);
      window->set_device_fingerprint(fingerprint);
    });
  }
  if (!trusted_devices_) {
    ui_->ForEachMainWindow([this](auto& window) {
      window->set_trusted_devices_error(UiText(localization::Literal(
          "无法读取设备身份或可信列表，请修复后再启用。", localization_language_index_)));
    });
  }
}

void GuiApplication::SyncIncomingControllers() {
  if (!incoming_controllers_changed_.exchange(false)) return;
  std::vector<ui::ControllerEntry> controllers;
  {
    std::shared_lock lock(connection_status_mutex_);
    controllers.reserve(connection_status_.size());
    for (const auto& [id, status] : connection_status_) {
      if (status != MiniRtcConnectionConnected) continue;
      const auto host = controller_hosts_.find(id);
      const std::string name =
          host != controller_hosts_.end() && !host->second.name.empty()
              ? host->second.name : id;
      controllers.push_back({UiText(id), UiText(name)});
    }
  }
  // Stable ordering and model identity preserve radio selection, hover and
  // scrolling while the 16 ms UI timer reconciles asynchronous peer events.
  std::sort(controllers.begin(), controllers.end(), [](const auto& a, const auto& b) {
    return std::string(a.remote_id) < std::string(b.remote_id);
  });
  std::vector<std::string> ids;
  ids.reserve(controllers.size());
  for (const auto& controller : controllers) ids.emplace_back(controller.remote_id);
  if (ids != ui_->controller_ids) ui_->main->set_confirming_disconnect(false);
  if (ids.empty()) ui_->main->set_controller_panel_open(false);
  ui_->controller_ids = std::move(ids);
  ui::UpdateModelRows(*ui_->controller_model, std::move(controllers));
  const int selected = server_window_state::ReconcileSelectedController(
      ui_->controller_ids, &selected_server_remote_id_);
  ui_->main->set_selected_controller(selected);
}

void GuiApplication::CancelFileTransfer(uint32_t file_id) {
  using Status = RemoteSession::FileTransferStatus;
  const auto found = ui_->transfer_notifications.find(file_id);
  if (found == ui_->transfer_notifications.end()) return;
  auto& info = found->second.info;
  if (info.receiving || (info.status != Status::Queued && info.status != Status::Sending))
    return;
  // DeskHub tasks waiting for a concurrency slot have no sender yet.
  for (auto& operation : ui_->batch_operations) {
    if (operation.file_id == file_id &&
        operation.state == SlintUi::BatchOperation::State::Queued) {
      operation.state = SlintUi::BatchOperation::State::Finished;
      info.status = Status::Cancelled;
      info.rate_bps = 0;
      return;
    }
  }
  if (transfers_.CancelSend(file_id)) {
    info.status = Status::Cancelling;
    info.rate_bps = 0;
  }
}

std::string GuiApplication::SessionDisplayName(const std::string& remote) {
  Thumbnail::RecentConnection device{};
  device.remote_id = remote;
  if (const auto props = FindRemoteSession(remote)) {
    device.remote_id = props->DeviceRecordId();
    std::lock_guard lock(props->remote_version_mutex_);
    device.remote_host_name = props->remote_host_name_;
  } else {
    std::shared_lock lock(connection_status_mutex_);
    if (const auto host = controller_hosts_.find(remote);
        host != controller_hosts_.end())
      device.remote_host_name = host->second.name;
  }
  if (device.remote_host_name.empty() || device.remote_host_name == "unknown") {
    for (const auto& [_, recent] : recent_connections_) {
      if (recent.remote_id == device.remote_id) {
        device.remote_host_name = recent.remote_host_name;
        break;
      }
    }
  }
  const auto name = settings_.RecentConnectionDisplayName(device);
  // Keep transport IDs out of the header while peer information is arriving.
  return name == device.remote_id ? std::string{} : name;
}

void GuiApplication::OpenFileManager(const std::string& remote, bool expand_tasks) {
  if (!transfers_.OpenBrowser(remote)) return;
  const auto props = FindRemoteSession(remote);
  if (props) props->disconnect_when_transfers_finish_ = false;
  if (!transfers_.BrowserSupported(remote)) {
    // Host information from older clients omits the capability. Use their
    // existing file protocol and picker directly, without a directory RPC.
    if (props) {
      OpenLegacyFileSendDialog(props);
      return;
    }
    const auto generation = transfers_.browser().Generation(remote);
    OpenFileDialog(std::string(localization::select_file[localization_language_index_]),
        [this, remote, generation](std::string path) {
          if (path.empty() || !transfers_.BrowserConnected(remote) ||
              transfers_.browser().Generation(remote) != generation) return;
          const auto session = FindRemoteSession(remote);
          transfers_.ProcessSelectedFile(path, session,
              session ? session->file_label_ : file_label_, remote);
        });
    return;
  }
  auto& browser = ui_->file_browsers[remote];
  if (browser && !browser->Tick()) browser.reset();
  if (!browser) {
    const bool controller = static_cast<bool>(props);
    browser = std::make_unique<FileBrowserWindow>(transfers_, remote, controller,
        localization_language_index_);
    browser->SetTheme(config_center_->GetThemePreference());
    if (controller) {
      browser->SetOpenDesktopCallback([this, remote] {
        if (auto session = FindRemoteSession(remote); session && !session->closing_)
          PromoteSessionToDesktop(session);
      });
      browser->SetOpenPortForwardCallback([this, remote] {
        if (auto session = FindRemoteSession(remote);
            session && !session->closing_ && !session->view_only_.load())
          OpenPortForwardingOrPrompt(session);
      });
      browser->SetClosedCallback([this, remote] {
        auto session = FindRemoteSession(remote);
        if (!session || session->closing_ || session->stream_window_open_ ||
            session->wall_managed_ || HasVisiblePortForwardingWindow(remote) ||
            port_forward_.HasActiveClientRules(remote))
          return;
        session->disconnect_when_transfers_finish_ = true;
      });
    }
  }
  browser->SetCanOpenDesktop(props && !props->closing_ && !props->stream_window_open_);
  browser->SetCanOpenPortForward(
      props && !props->closing_ && !props->view_only_.load() &&
      props->connection_status_.load() == MiniRtcConnectionConnected &&
      props->port_forward_supported_.load());
  browser->SetPeerName(SessionDisplayName(remote));
  browser->Show(expand_tasks);
  ui_->next_transfer_sync = {};
  SyncFileTransferNotifications();
}

void GuiApplication::OpenLegacyFileSendDialog(const std::shared_ptr<RemoteSession>& session) {
  if (!session || session->closing_) return;
  const std::string remote = session->remote_id_;
  if (!transfers_.OpenBrowser(remote)) return;
  const auto generation = transfers_.browser().Generation(remote);
  OpenFileDialog(std::string(localization::select_file[localization_language_index_]),
      [this, remote, generation](std::string path) {
        const auto props = FindRemoteSession(remote);
        if (!props || props->closing_) return;
        if (path.empty()) {
          if (!props->stream_window_open_ && !props->wall_managed_)
            props->disconnect_when_transfers_finish_ = true;
          return;
        }
        if (!transfers_.BrowserConnected(remote) ||
            transfers_.browser().Generation(remote) != generation) return;
        transfers_.ProcessSelectedFile(path, props, props->file_label_, remote);
        if (!props->stream_window_open_ && !props->wall_managed_)
          props->disconnect_when_transfers_finish_ = true;
      });
}

void GuiApplication::OpenFileManagerOrPrompt(const std::shared_ptr<RemoteSession>& session) {
  if (!session || session->closing_) return;
  if (transfers_.BrowserSupported(session->remote_id_)) {
    session->file_browser_auto_open_ = false;
    session->file_browser_unsupported_prompt_ = false;
    session->file_browser_legacy_fallback_ = false;
    if (connection_dialog_target_ == session->remote_id_) {
      show_connection_status_window_ = false;
    }
    OpenFileManager(session->remote_id_);
    return;
  }
  bool host_info_received = false;
  {
    std::lock_guard lock(session->remote_version_mutex_);
    host_info_received = session->remote_host_info_received_;
  }
  if (!host_info_received) {
    session->file_browser_auto_open_ = true;
    session->file_browser_connected_at_ = std::chrono::steady_clock::now();
    connection_dialog_target_ = session->remote_id_;
    show_connection_status_window_ = true;
    return;
  }
  session->file_browser_auto_open_ = false;
  session->file_browser_unsupported_prompt_ = true;
  session->file_browser_legacy_fallback_ = !session->preview_subscription_supported_.load();
  connection_dialog_target_ = session->remote_id_;
  show_connection_status_window_ = true;
}

bool GuiApplication::HasActiveFileTransfers(const std::string& remote) {
  using Status = RemoteSession::FileTransferStatus;
  for (const auto& info : transfers_.TransferTasks(remote)) {
    if (info.status == Status::Queued || info.status == Status::Sending ||
        info.status == Status::Receiving || info.status == Status::Cancelling)
      return true;
  }
  return false;
}

void GuiApplication::SyncFileTransferSessions() {
  constexpr auto kHostInfoWaitTimeout = std::chrono::milliseconds(2500);
  const auto now = std::chrono::steady_clock::now();
  std::vector<std::shared_ptr<RemoteSession>> sessions;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    sessions.reserve(remote_sessions_.size());
    for (const auto& [_, props] : remote_sessions_) {
      if (props && !props->closing_ && !props->remote_update_only_.load() &&
          !props->extended_display_only_.load()) {
        sessions.push_back(props);
      }
    }
  }
  std::vector<std::string> to_disconnect;
  for (const auto& props : sessions) {
    const bool connected =
        props->connection_established_.load(std::memory_order_acquire) &&
        props->connection_status_.load(std::memory_order_acquire) ==
            MiniRtcConnectionConnected;
    if (!connected) {
      props->file_browser_connected_at_ = {};
      props->file_browser_unsupported_prompt_ = false;
      props->file_browser_legacy_fallback_ = false;
      continue;
    }
    if (props->file_browser_auto_open_) {
      if (props->file_browser_connected_at_ == std::chrono::steady_clock::time_point{}) {
        props->file_browser_connected_at_ = now;
        // Flush deskhub_preview(fps=0, audio=false) without waiting for the 200ms gallery cadence.
        if (props->preview_subscription_supported_) ui_->gallery_synced = {};
      }
      bool host_info_received = false;
      {
        std::lock_guard lock(props->remote_version_mutex_);
        host_info_received = props->remote_host_info_received_;
      }
      if (transfers_.BrowserSupported(props->remote_id_)) {
        if (props->preview_subscription_supported_) ui_->gallery_synced = {};
        props->file_browser_auto_open_ = false;
        props->file_browser_unsupported_prompt_ = false;
        props->file_browser_legacy_fallback_ = false;
        if (connection_dialog_target_ == props->remote_id_) {
          show_connection_status_window_ = false;
        }
        OpenFileManager(props->remote_id_);
      } else if (host_info_received ||
                 now - props->file_browser_connected_at_ >= kHostInfoWaitTimeout) {
        if (props->preview_subscription_supported_) ui_->gallery_synced = {};
        props->file_browser_auto_open_ = false;
        props->file_browser_unsupported_prompt_ = true;
        props->file_browser_legacy_fallback_ = !props->preview_subscription_supported_.load();
        connection_dialog_target_ = props->remote_id_;
        show_connection_status_window_ = true;
      }
    }
    if (props->disconnect_when_transfers_finish_ && !props->stream_window_open_ &&
        !props->wall_managed_) {
      const auto browser = ui_->file_browsers.find(props->remote_id_);
      if ((browser != ui_->file_browsers.end() && browser->second->Visible()) ||
          HasVisiblePortForwardingWindow(props->remote_id_) ||
          port_forward_.HasActiveClientRules(props->remote_id_)) {
        props->disconnect_when_transfers_finish_ = false;
      } else if (!ui_->file_dialog_open && !HasActiveFileTransfers(props->remote_id_)) {
        props->disconnect_when_transfers_finish_ = false;
        to_disconnect.push_back(props->remote_id_);
      }
    }
  }
  for (const auto& id : to_disconnect) DisconnectSession(id);
}

bool GuiApplication::HasVisiblePortForwardingWindow(
    const std::string& remote) const {
  if (!ui_) return false;
  const auto it = ui_->port_forwarding_windows.find(remote);
  return it != ui_->port_forwarding_windows.end() && it->second &&
         it->second->Visible();
}

void GuiApplication::OpenPortForwardingWindow(const std::string& remote) {
  if (!ui_) return;
  const auto props = FindRemoteSession(remote);
  if (!props || props->closing_ || props->view_only_.load() ||
      props->connection_status_.load() != MiniRtcConnectionConnected ||
      !props->port_forward_supported_.load()) {
    return;
  }
  props->disconnect_when_transfers_finish_ = false;
  if (props->port_forward_allowed_.load()) {
    port_forward_.EnsureClientSession(remote, props->device_preference_key_);
    if (!props->port_forward_auto_started_) {
      props->port_forward_auto_started_ = true;
      port_forward_.AutoStartSavedRules(
          remote, props->device_preference_key_,
          props->port_forward_lan_allowed_.load());
    }
  }

  auto& pf_window = ui_->port_forwarding_windows[remote];
  if (!pf_window) {
    pf_window = std::make_unique<PortForwardingWindow>(
        port_forward_, remote, props->device_preference_key_,
        localization_language_index_);
    pf_window->SetTheme(config_center_->GetThemePreference());
    pf_window->SetCopyWithoutSyncCallback([this](std::string text) {
      return clipboard_.SetLocalTextWithoutSync(std::move(text));
    });
    pf_window->SetOpenDesktopCallback([this, remote] {
      if (auto session = FindRemoteSession(remote);
          session && !session->closing_) {
        PromoteSessionToDesktop(session);
      }
    });
    pf_window->SetOpenFileTransferCallback([this, remote] {
      if (auto session = FindRemoteSession(remote);
          session && !session->closing_ && !session->view_only_.load()) {
        OpenFileManagerOrPrompt(session);
      }
    });
    pf_window->SetClosedCallback([this, remote] {
      const auto session = FindRemoteSession(remote);
      if (!session || session->closing_) return;
      const bool has_desktop =
          session->stream_window_open_.load() || session->wall_managed_.load();
      const bool has_file_browser =
          ui_ && ui_->file_browsers.count(remote) &&
          ui_->file_browsers.at(remote)->Visible();
      const bool has_transfers = HasActiveFileTransfers(remote);
      if (has_desktop || has_file_browser || has_transfers) {
        // Coexisting with desktop or file transfer: close only the window.
        return;
      }
      // Pure tunnel connection: disconnect immediately and release local ports.
      DisconnectSession(remote);
    });
  }

  PortForwardWindowSnapshot snapshot{};
  snapshot.exists = true;
  snapshot.connected =
      props->connection_established_.load(std::memory_order_acquire) &&
      props->connection_status_.load(std::memory_order_acquire) ==
          MiniRtcConnectionConnected;
  snapshot.host_supported = props->port_forward_supported_.load();
  snapshot.host_policy_allowed = props->port_forward_allowed_.load();
  snapshot.allow_lan_targets = props->port_forward_lan_allowed_.load();
  snapshot.can_open_desktop =
      snapshot.connected && !props->stream_window_open_.load();
  snapshot.can_open_file_transfer =
      snapshot.connected && transfers_.BrowserSupported(remote);
  const auto mode = props->traversal_mode_.load();
  snapshot.link_direct =
      props->lan_session_ != nullptr || mode != MiniRtcTraversalRelay;
  if (props->lan_session_ != nullptr || mode == MiniRtcTraversalP2P) {
    snapshot.link_badge =
        localization::connection_mode_direct[localization_language_index_];
  } else if (mode == MiniRtcTraversalRelay) {
    snapshot.link_badge =
        localization::connection_mode_relay[localization_language_index_];
  }
  const std::string display_name = SessionDisplayName(remote);
  snapshot.peer_name =
      display_name.empty()
          ? (props->lan_session_
                 ? lan::FormatEndpoint(props->lan_session_->target.address,
                                       props->lan_session_->target.port)
                 : FormatPeerId(props->remote_id_.c_str()))
          : display_name;

  pf_window->Tick(snapshot);
  pf_window->Show();
}

void GuiApplication::OpenPortForwardingOrPrompt(
    const std::shared_ptr<RemoteSession>& session) {
  if (!session || session->closing_ || session->view_only_.load()) return;
  if (session->port_forward_supported_.load()) {
    session->port_forward_auto_open_ = false;
    session->port_forward_unsupported_prompt_ = false;
    if (connection_dialog_target_ == session->remote_id_) {
      show_connection_status_window_ = false;
    }
    OpenPortForwardingWindow(session->remote_id_);
    return;
  }
  bool host_info_received = false;
  {
    std::lock_guard lock(session->remote_version_mutex_);
    host_info_received = session->remote_host_info_received_;
  }
  if (!host_info_received) {
    session->port_forward_auto_open_ = true;
    session->port_forward_connected_at_ = std::chrono::steady_clock::now();
    connection_dialog_target_ = session->remote_id_;
    show_connection_status_window_ = true;
    return;
  }
  session->port_forward_auto_open_ = false;
  session->port_forward_unsupported_prompt_ = true;
  connection_dialog_target_ = session->remote_id_;
  show_connection_status_window_ = true;
}

void GuiApplication::SyncPortForwardingSessions() {
  if (!ui_) return;
  constexpr auto kHostInfoWaitTimeout = std::chrono::milliseconds(2500);
  const auto now = std::chrono::steady_clock::now();
  std::vector<std::shared_ptr<RemoteSession>> sessions;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    sessions.reserve(remote_sessions_.size());
    for (const auto& [_, props] : remote_sessions_) {
      if (props && !props->closing_ && !props->remote_update_only_.load() &&
          !props->extended_display_only_.load()) {
        sessions.push_back(props);
      }
    }
  }
  for (const auto& props : sessions) {
    const bool connected =
        props->connection_established_.load(std::memory_order_acquire) &&
        props->connection_status_.load(std::memory_order_acquire) ==
            MiniRtcConnectionConnected;
    if (!connected) {
      props->port_forward_connected_at_ = {};
      props->port_forward_unsupported_prompt_ = false;
      props->port_forward_auto_started_ = false;
      continue;
    }
    bool host_info_received = false;
    {
      std::lock_guard lock(props->remote_version_mutex_);
      host_info_received = props->remote_host_info_received_;
    }
    const bool supported = props->port_forward_supported_.load();
    const bool allowed = props->port_forward_allowed_.load();
    const bool allow_lan = props->port_forward_lan_allowed_.load();

    if (host_info_received && (!supported || !allowed) &&
        port_forward_.HasActiveClientRules(props->remote_id_)) {
      port_forward_.StopAllClientRules(props->remote_id_);
    }

    if (host_info_received && supported && allowed &&
        !props->view_only_.load() && !props->wall_managed_.load() &&
        !props->port_forward_auto_started_ &&
        port_forward_.HasSavedAutoStartRules(props->device_preference_key_)) {
      props->port_forward_auto_started_ = true;
      port_forward_.AutoStartSavedRules(
          props->remote_id_, props->device_preference_key_, allow_lan);
    }

    if (props->port_forward_auto_open_) {
      if (props->port_forward_connected_at_ ==
          std::chrono::steady_clock::time_point{}) {
        props->port_forward_connected_at_ = now;
        if (props->preview_subscription_supported_) ui_->gallery_synced = {};
      }
      if (supported) {
        if (props->preview_subscription_supported_) ui_->gallery_synced = {};
        props->port_forward_auto_open_ = false;
        props->port_forward_unsupported_prompt_ = false;
        if (connection_dialog_target_ == props->remote_id_) {
          show_connection_status_window_ = false;
        }
        OpenPortForwardingWindow(props->remote_id_);
      } else if (host_info_received ||
                 now - props->port_forward_connected_at_ >=
                     kHostInfoWaitTimeout) {
        if (props->preview_subscription_supported_) ui_->gallery_synced = {};
        props->port_forward_auto_open_ = false;
        props->port_forward_unsupported_prompt_ = true;
        connection_dialog_target_ = props->remote_id_;
        show_connection_status_window_ = true;
      }
    }
  }

  for (auto it = ui_->port_forwarding_windows.begin();
       it != ui_->port_forwarding_windows.end();) {
    const auto props = FindRemoteSession(it->first);
    PortForwardWindowSnapshot snapshot{};
    snapshot.exists = props && !props->closing_ && !props->view_only_.load();
    if (snapshot.exists) {
      snapshot.connected =
          props->connection_established_.load(std::memory_order_acquire) &&
          props->connection_status_.load(std::memory_order_acquire) ==
              MiniRtcConnectionConnected;
      snapshot.host_supported = props->port_forward_supported_.load();
      snapshot.host_policy_allowed = props->port_forward_allowed_.load();
      snapshot.allow_lan_targets = props->port_forward_lan_allowed_.load();
      snapshot.can_open_desktop =
          snapshot.connected && !props->stream_window_open_.load();
      snapshot.can_open_file_transfer =
          snapshot.connected && transfers_.BrowserSupported(it->first);
      const auto net = props->net_traffic_stats_.Load();
      const auto mode_kind = snapshot.connected
          ? ClassifySessionConnectionMode(*props, net)
          : gui_detail::ConnectionModeKind::Unknown;
      snapshot.link_direct = !gui_detail::IsRelayConnectionMode(mode_kind);
      if (mode_kind != gui_detail::ConnectionModeKind::Unknown) {
        snapshot.link_badge = ui_localization::ConnectionModeLabel(
            mode_kind, localization_language_index_);
      }
      const std::string display_name = SessionDisplayName(it->first);
      snapshot.peer_name =
          display_name.empty()
              ? (props->lan_session_
                     ? lan::FormatEndpoint(props->lan_session_->target.address,
                                           props->lan_session_->target.port)
                     : FormatPeerId(props->remote_id_.c_str()))
              : display_name;
    }
    if (!it->second || !it->second->Tick(snapshot)) {
      it = ui_->port_forwarding_windows.erase(it);
    } else {
      ++it;
    }
  }
}

void GuiApplication::PromoteSessionToDesktop(const std::shared_ptr<RemoteSession>& session) {
  if (!session || session->closing_) return;
  const bool was_file_only = session->file_transfer_only_.exchange(false);
  const bool was_tunnel_only = session->tunnel_only_.exchange(false);
  const bool was_remote_update_only = session->remote_update_only_.exchange(false);
  const bool was_no_screen_only =
      was_file_only || was_tunnel_only || was_remote_update_only;
  session->file_browser_auto_open_ = false;
  session->file_browser_unsupported_prompt_ = false;
  session->file_browser_legacy_fallback_ = false;
  session->port_forward_auto_open_ = false;
  session->port_forward_unsupported_prompt_ = false;
  session->disconnect_when_transfers_finish_ = false;
  if (connection_dialog_target_ == session->remote_id_) {
    show_connection_status_window_ = false;
  }
  if (was_no_screen_only) {
    const bool interactive = !session->view_only_;
    session->control_mouse_ = interactive;
    session->enable_mouse_control_ = interactive;
    session->audio_capture_button_pressed_ =
        remote_display_settings_.GetToolbarPreferences(session->device_preference_key_).audio;
    session->preview_needs_sync_ = true;
    session->received_display_ = -1;
    ui_->gallery_synced = {};
    if (session->peer_ &&
        session->connection_established_.load(std::memory_order_acquire)) {
      bool auto_match_enabled = false;
      {
        std::lock_guard lock(session->display_resolution_mutex_);
        auto_match_enabled = session->auto_match_resolution_enabled_;
      }
      auto info = BuildHostInformation(
          true,
          auto_match_enabled
              ? std::vector<DisplayResolutionPreference>{}
              : remote_display_settings_.GetResolutions(
                    session->device_preference_key_));
      info["host_info"]["file_transfer_only"] = false;
      info["host_info"]["tunnel_only"] = false;
      info["host_info"]["remote_update_only"] = false;
      const auto msg = info.dump();
      if (MiniRtcSendReliableDataFrame(session->peer_, msg.data(), msg.size(),
                                       session->control_data_label_.c_str()) != 0) {
        LOG_WARN("Failed to send upgraded host information");
      }
    }
  }
  ShowStreamWindow(session);
  SyncAudioPlayback();
  if (auto it = ui_->file_browsers.find(session->remote_id_);
      it != ui_->file_browsers.end()) {
    it->second->SetCanOpenDesktop(false);
  }
}

void GuiApplication::SyncClipboardNotification() {
  using Status = file_transfer::ReceiveStatus;
  const auto snapshot = clipboard_.NotificationSnapshot();
  const auto hide = [this] {
    if (ui_->clipboard_notification) (*ui_->clipboard_notification)->hide();
    ui_->clipboard_notification.reset();
    ui_->clipboard_notification_id = 0;
    ui_->clipboard_notification_display = 0;
  };
  if (!snapshot) { hide(); return; }
  const auto& progress = snapshot->transfer;
  const bool active = progress.status == Status::Receiving;
  const bool completed = progress.status == Status::Completed;
  const bool failed = progress.status == Status::Failed;
  using OfferError = Clipboard::FileOfferError;
  const bool unavailable = snapshot->paste_failed || snapshot->offer_error != OfferError::NoError;
  const auto now = std::chrono::steady_clock::now();
  if (!active && now - snapshot->updated > (failed ? 6s : 3s)) {
    clipboard_.DismissNotification(snapshot->id); hide(); return;
  }
  if (ui_->clipboard_notification_id != snapshot->id) {
    hide();
    // Avoid flashing a progress window for tiny selections; they go straight
    // to the short completion confirmation on the receiving computer.
    if (active && now - snapshot->started < 250ms) return;
    ui_->clipboard_notification.emplace(ui::ClipboardFileNotification::create());
    ui_->clipboard_notification_id = snapshot->id;
    auto& component = *ui_->clipboard_notification;
    ui_theme::Apply(component, config_center_->GetThemePreference());
    RegisterFontAwesome(component->window());
    const auto action = [this, id = snapshot->id] {
      const auto current = clipboard_.NotificationSnapshot();
      if (!current || current->id != id) return;
      if (current->transfer.status == Status::Receiving) clipboard_.CancelFileReceive(id);
      else clipboard_.DismissNotification(id);
    };
    component->on_action_requested(action);
    component->window().on_close_requested([action] {
      action(); return slint::CloseRequestResponse::KeepWindowShown;
    });
    if (CanUseGlobalPointerPosition()) {
      float x = 0, y = 0;
      SDL_GetGlobalMouseState(&x, &y);
      const SDL_Point point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))};
      ui_->clipboard_notification_display = SDL_GetDisplayForPoint(&point);
    }
  }
  auto& component = *ui_->clipboard_notification;
  const auto text = [this](const char* key) {
    return UiText(localization::Literal(key, localization_language_index_));
  };
  component->set_unavailable(unavailable);
  if (snapshot->paste_failed) {
    component->set_heading(text("剪贴板文件粘贴失败"));
    component->set_detail(UiText(progress.name));
    component->set_summary(text("可使用文件传输窗口发送文件。"));
  } else if (unavailable) {
    const bool fuse_error = snapshot->offer_error == OfferError::UnavailableRuntime ||
                            snapshot->offer_error == OfferError::MountFailed;
    component->set_heading(text("文件粘贴暂不可用"));
    component->set_detail(fuse_error ? text("请检查 FUSE 安装和挂载权限。")
                                     : text("剪贴板文件接收失败"));
    component->set_summary(text("可使用文件传输窗口发送文件。"));
  } else {
    component->set_heading(text(active ? "正在接收剪贴板文件" : completed ? "剪贴板文件接收完成"
                                  : failed ? "剪贴板文件接收失败" : "已取消文件接收"));
    component->set_detail(UiText(progress.name));
    auto count = localization::Literal("{0} / {1} 个文件", localization_language_index_);
    for (const auto& [key, value] : {std::pair{"{0}", std::to_string(progress.completed_files)},
                                    std::pair{"{1}", std::to_string(progress.files)}})
      if (const auto pos = count.find(key); pos != std::string::npos) count.replace(pos, 3, value);
    component->set_summary(UiText(count + " · " + FormatFileSize(progress.received) +
                                  " / " + FormatFileSize(progress.total)));
  }
  const float fraction = completed ? 1.0f : progress.total
      ? static_cast<float>(static_cast<double>(progress.received) / progress.total)
      : progress.files ? static_cast<float>(progress.completed_files) / progress.files : 0.0f;
  component->set_progress(std::clamp(fraction, 0.0f, 1.0f));
  component->set_active(active); component->set_completed(completed); component->set_failed(failed);
  component->set_action_label(active ? UiText(localization::cancel[localization_language_index_])
                                     : text("关闭"));
  SDL_Rect bounds{};
  if (!SDL_GetDisplayUsableBounds(ui_->clipboard_notification_display, &bounds)) {
    ui_->clipboard_notification_display = SDL_GetPrimaryDisplay();
    if (!SDL_GetDisplayUsableBounds(ui_->clipboard_notification_display, &bounds)) return;
  }
#if defined(__APPLE__)
  const float scale = 1;
#else
  const float scale = std::max(0.01f, SDL_GetDisplayContentScale(ui_->clipboard_notification_display));
#endif
  auto& window = component->window();
  const float width = std::min(344.0f, std::max(1.0f, bounds.w / scale - 32));
  const float window_scale = std::max(0.01f, window.scale_factor());
  const auto size = window.size();
  if (std::abs(size.width / window_scale - width) > 0.5f ||
      std::abs(size.height / window_scale - 112) > 0.5f)
    window.set_size(slint::LogicalSize({width, 112}));
  if (CanUseGlobalPointerPosition()) {
    const float x = bounds.x / scale + std::max(0.0f, bounds.w / scale - width - 16);
    const float y = bounds.y / scale + std::max(0.0f, bounds.h / scale - 128);
#if defined(__APPLE__)
    const auto position = window.position();
    if (std::abs(position.x / window_scale - x) > 0.5f ||
        std::abs(position.y / window_scale - y) > 0.5f)
      window.set_position(slint::LogicalPosition({x, y}));
#else
    const slint::PhysicalPosition target({static_cast<int32_t>(std::lround(x * scale)),
                                         static_cast<int32_t>(std::lround(y * scale))});
    const auto position = window.position();
    if (position.x != target.x || position.y != target.y) window.set_position(target);
#endif
  }
  if (window.is_visible() || !NativeWindowReady(window)) return;
#if _WIN32
  const auto configure = [&] {
    if (const HWND hwnd = window.win32_hwnd()) {
      SetWindowLongPtr(hwnd, GWL_EXSTYLE,
          (GetWindowLongPtr(hwnd, GWL_EXSTYLE) | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~WS_EX_APPWINDOW);
      SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
          SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
    }
  };
  configure();
#endif
#if defined(__APPLE__)
  ShowFileTransferNotification(window.appkit_view(), [&window] { window.show(); });
#else
  component->show();
#endif
#if _WIN32
  configure();
#endif
}

void GuiApplication::SyncFileTransferNotifications() {
  using Status = RemoteSession::FileTransferStatus;
  using namespace transfer_notification;
  const auto now = std::chrono::steady_clock::now();
  if (now < ui_->next_transfer_sync) return;
  ui_->next_transfer_sync = now + std::chrono::milliseconds(150);
  std::set<uint32_t> live;
  ui_->transfers_pending = false;
  for (auto& info : transfers_.TransferTasks()) {
    // Include hidden tasks and individual files within a batch.
    if (info.status != Status::Completed && info.status != Status::Failed &&
        info.status != Status::Cancelled) ui_->transfers_pending = true;
    if (info.parent_id || !info.notify_locally) continue;
    live.insert(info.file_id);
    ui_->transfer_notifications[info.file_id].info = std::move(info);
  }
  for (const auto& operation : ui_->batch_operations)
    if (operation.file_id && operation.state != SlintUi::BatchOperation::State::Finished)
      live.insert(operation.file_id);

  auto& ids = ui_->visible_transfer_ids;
  ids.clear();
  uint64_t bytes = 0, total = 0, rate = 0;
  size_t active = 0, failed = 0, cancelled = 0, done_files = 0, file_count = 0;
  bool receiver_at_limit = false;
  ui_->transfer_details_peer.clear();
  std::erase_if(ui_->transfer_notifications, [&](const auto& item) {
    const auto& notification = item.second;
    return !live.count(item.first) && (notification.info.batch ||
        notification.presentation.dismissed || notification.presentation.result_seen);
  });
  for (auto& [id, notification] : ui_->transfer_notifications) {
    auto& info = notification.info;
    if (!live.count(id) && info.status != Status::Completed &&
        info.status != Status::Failed && info.status != Status::Cancelled)
      info.status = Status::Failed;
    const auto browser = ui_->file_browsers.find(info.remote_id);
    const bool in_browser = browser != ui_->file_browsers.end() && browser->second->PresentsTransfers();
    const bool presented = in_browser && browser->second->PresentsResult(id, info.status);
    if (!notification.presentation.ShowNotification(in_browser, presented)) continue;
    if (info.status == Status::Completed) {
      if (notification.completed_at == std::chrono::steady_clock::time_point{})
        notification.completed_at = now;
      if (now - notification.completed_at >= std::chrono::seconds(4)) {
        notification.presentation.dismissed = true;
        continue;
      }
    }
    ids.push_back(id);
    receiver_at_limit |= info.receiver_at_limit;
    failed += info.batch ? std::max(size_t(info.status == Status::Failed), info.batch->failed)
                         : size_t(info.status == Status::Failed);
    cancelled += info.batch ? info.batch->cancelled : size_t(info.status == Status::Cancelled);
    if (info.status != Status::Failed && info.status != Status::Cancelled && info.status != Status::Completed)
      ++active;
    total += info.file_size;
    bytes += info.sent_bytes;
    rate += info.rate_bps;
    done_files += info.batch ? info.batch->completed : size_t(info.status == Status::Completed);
    file_count += info.batch ? info.batch->files : 1;
    if (ui_->transfer_details_peer.empty() && transfers_.BrowserSupported(info.remote_id) &&
        transfers_.BrowserConnected(info.remote_id))
      ui_->transfer_details_peer = info.remote_id;
  }
  if (ids.empty()) {
    if (ui_->transfer_window && (*ui_->transfer_window)->window().is_visible())
      (*ui_->transfer_window)->hide();
    ui_->transfer_display = 0;
    return;
  }
  const auto& first = ui_->transfer_notifications.at(ids.front()).info;
  if (!ui_->transfer_display) {
    const auto* view = FindStreamView(first.remote_id);
    const auto& anchor = view && view->Visible()
        ? view->window->window()
        : (ui_->gallery_shown && ui_->HasWallWindow())
              ? (*ui_->wall)->window()
              : ui_->main->window();
    ui_->transfer_display = window_work_area::DisplayOf(anchor);
  }
  SDL_Rect bounds{};
  if (!SDL_GetDisplayUsableBounds(ui_->transfer_display, &bounds)) {
    ui_->transfer_display = SDL_GetPrimaryDisplay();
    if (!SDL_GetDisplayUsableBounds(ui_->transfer_display, &bounds)) return;
  }
#if defined(__APPLE__)
  const float desktop_scale = 1;
#else
  const float desktop_scale = std::max(0.01f, SDL_GetDisplayContentScale(ui_->transfer_display));
#endif
  const float screen_x = bounds.x / desktop_scale;
  const float screen_y = bounds.y / desktop_scale;
  const float screen_width = bounds.w / desktop_scale;
  const bool clipboard_visible = ui_->clipboard_notification &&
      (*ui_->clipboard_notification)->window().is_visible() &&
      ui_->clipboard_notification_display == ui_->transfer_display;
  const float screen_height = bounds.h / desktop_scale - (clipboard_visible ? 122.0f : 0.0f);
  const auto layout = Fit(screen_width, screen_height);
  const bool created = !ui_->transfer_window;
  if (created) {
    ui_->transfer_window.emplace(ui::FileTransferNotification::create());
    auto& window = *ui_->transfer_window;
    ui_theme::Apply(window, config_center_->GetThemePreference());
    RegisterFontAwesome(window->window());
    const auto dismiss = [this] {
      for (const auto id : ui_->visible_transfer_ids)
        ui_->transfer_notifications.at(id).presentation.dismissed = true;
      (*ui_->transfer_window)->hide();
    };
    window->on_dismissed(dismiss);
    window->on_open_requested([this] {
      const auto peer = ui_->transfer_details_peer;
      if (!peer.empty()) OpenFileManager(peer, true);
    });
    window->on_cancel_requested([this] {
      if (ui_->visible_transfer_ids.size() == 1) CancelFileTransfer(ui_->visible_transfer_ids.front());
    });
    window->window().on_close_requested([dismiss] {
      dismiss();
      return slint::CloseRequestResponse::KeepWindowShown;
    });
  }
  auto& component = *ui_->transfer_window;
  const bool completed = !active && !failed && !cancelled;
  ui::FileTransferEntry entry;
  auto count = localization::Literal("{0} / {1} 个文件", localization_language_index_);
  for (const auto& [key, value] : {std::pair{"{0}", done_files}, std::pair{"{1}", file_count}})
    if (const auto pos = count.find(key); pos != std::string::npos) count.replace(pos, 3, std::to_string(value));
  entry.name = UiText(first.file_name + (ids.size() > 1 ? " +" + std::to_string(ids.size() - 1) : ""));
  auto status = ids.size() == 1 && first.status == Status::Queued
      ? std::string(localization::queued[localization_language_index_]) : count;
  if (failed) status += " · " + std::to_string(failed) + " " + localization::failed[localization_language_index_];
  if (cancelled) status += " · " + std::to_string(cancelled) + " " + localization::cancelled[localization_language_index_];
  entry.status = UiText(status);
  entry.progress = completed ? 1.f : total ? std::clamp(float(bytes) / total, 0.f, 1.f) : 0.f;
  entry.speed = UiText(FormatTransferRate(static_cast<uint32_t>(std::min<uint64_t>(rate, UINT32_MAX))));
  entry.size = UiText(FormatFileSize(bytes) + " / " + FormatFileSize(total));
  component->set_entry(entry);
  component->set_failure_reason(receiver_at_limit
      ? UiText(localization::file_receive_limit_reached[localization_language_index_])
      : slint::SharedString{});
  auto device = ids.size() == 1 ? first.remote_id : ui_->transfer_details_peer;
  if (!device.empty()) {
    const auto name = SessionDisplayName(device);
    if (!name.empty()) device = name;
  }
  component->set_remote_id(UiText(device));
  component->set_heading(UiText(localization::file_transfer_progress[localization_language_index_]));
  component->set_transferring(active > 0);
  component->set_completed(completed);
  component->set_failed(failed > 0);
  component->set_cancelled(cancelled && !active);
  component->set_can_open(!ui_->transfer_details_peer.empty());
  component->set_can_cancel(ids.size() == 1 && !first.batch && !first.receiving &&
      (first.status == Status::Queued || first.status == Status::Sending));
  component->set_cancel_text(UiText(localization::cancel[localization_language_index_]));
  auto& window = component->window();
  const auto size = window.size();
  const float scale = std::max(window.scale_factor(), 0.01f);
  if (created || std::abs(size.width / scale - layout.width) > 0.5f ||
      std::abs(size.height / scale - layout.height) > 0.5f) {
    window.set_size(slint::LogicalSize({layout.width, layout.height}));
  }
  const auto position = Place(layout, screen_x, screen_y, screen_width, screen_height, 0);
  if (CanUseGlobalPointerPosition()) {
    const auto current = window.position();
#if defined(__APPLE__)
    if (created || std::abs(current.x / scale - position.x) > 0.5f ||
        std::abs(current.y / scale - position.y) > 0.5f)
      window.set_position(slint::LogicalPosition({position.x, position.y}));
#else
    const auto x = static_cast<int32_t>(std::lround(position.x * desktop_scale));
    const auto y = static_cast<int32_t>(std::lround(position.y * desktop_scale));
    if (created || current.x != x || current.y != y)
      window.set_position(slint::PhysicalPosition({x, y}));
#endif
  }
  if (!window.is_visible()) {
    // Wait until native placement and focus restoration can be synchronous.
    if (!NativeWindowReady(window)) return;
#if _WIN32
    // Tool windows stay out of Alt-Tab and must not interrupt remote input.
    const auto configure = [&] {
      const HWND hwnd = window.win32_hwnd();
      if (!hwnd) return;
      SetWindowLongPtr(hwnd, GWL_EXSTYLE,
          (GetWindowLongPtr(hwnd, GWL_EXSTYLE) | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~WS_EX_APPWINDOW);
      SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
          SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
    };
    configure();
#endif
#if defined(__APPLE__)
    ShowFileTransferNotification(window.appkit_view(), [&window] { window.show(); });
#else
    component->show();
#endif
#if _WIN32
    configure();
#endif
  }

}

namespace {
int ServerIndex(const std::vector<SignalServer>& servers, const std::string& key) {
  for (size_t i = 0; i < servers.size(); ++i)
    if (servers[i].Key() == key) return static_cast<int>(i);
  return -1;
}

std::vector<SignalServer> ServerOptions(const ConfigCenter& config) {
  auto servers = config.SavedServers();
  servers.insert(servers.begin(), SignalServer{});
  const auto active = config.ActiveServer();
  if (ServerIndex(servers, active.Key()) < 0) servers.push_back(active);
  return servers;
}

auto ServerLabels(const std::vector<SignalServer>& servers, int language) {
  auto model = std::make_shared<slint::VectorModel<slint::SharedString>>();
  for (const auto& server : servers) {
    std::string label = server.Public() ? localization::server_public[language] : server.Key();
    if (!server.name.empty()) label = server.name + " · " + label;
    model->push_back(UiText(label));
  }
  return model;
}
}  // namespace

void GuiApplication::ResetServerDraft(bool gallery) {
  server_draft_dirty_[gallery] = false;
  draft_server_key_[gallery] = config_center_->ActiveServer().Key();
  server_drafts_[gallery] = ServerOptions(*config_center_);
  RefreshServerDraft(gallery, -1);
}

void GuiApplication::RefreshServerDraft(bool gallery, int index) {
  if (!ui_ || (gallery && !ui_->HasWallWindow())) return;
  auto& window = ui_->Window(gallery);
  const auto& draft = server_drafts_[gallery];
  const int active = ServerIndex(draft, draft_server_key_[gallery]);
  window->set_server_options(ServerLabels(draft, localization_language_index_));
  window->set_server_active_index(active);
  SelectDraftServer(gallery, index < 0 ? active : index);
}

void GuiApplication::SelectDraftServer(bool gallery, int index) {
  if (!ui_ || (gallery && !ui_->HasWallWindow())) return;
  if (index < 0 || index >= static_cast<int>(server_drafts_[gallery].size())) return;
  auto& window = ui_->Window(gallery);
  window->set_server_index(index);
  window->set_self_hosted_enabled(index > 0);
  EditDraftServer(gallery, index);
}

void GuiApplication::EditDraftServer(bool gallery, int index) {
  if (!ui_ || (gallery && !ui_->HasWallWindow())) return;
  auto& window = ui_->Window(gallery);
  const auto& draft = server_drafts_[gallery];
  if (index < -1 || index >= static_cast<int>(draft.size())) return;
  const auto server = index < 0 ? SignalServer{} : draft[index];
  window->set_server_edit_index(index);
  window->set_server_nickname(UiText(server.name));
  window->set_server_host(UiText(server.host));
  window->set_server_port(server.port ? UiText(std::to_string(server.port)) : slint::SharedString{});
  window->set_self_host_settings_error("");
}

bool GuiApplication::ValidateSelfHostedSettingsFromUi(bool gallery) {
  if (!ui_ || (gallery && !ui_->HasWallWindow())) return false;
  auto& window = ui_->Window(gallery);
  auto& draft = server_drafts_[gallery];
  const int index = window->get_server_edit_index();
  auto parsed = SignalServer::Parse(std::string(window->get_server_host()),
      ParsePort(window->get_server_port()).value_or(0), std::string(window->get_server_nickname()));
  if (!parsed || index < -1 || index == 0 || index >= static_cast<int>(draft.size())) {
    window->set_self_host_settings_error(UiText(
        localization::self_hosted_address_invalid[localization_language_index_]));
    return false;
  }
  const int duplicate = ServerIndex(draft, parsed->Key());
  if (duplicate >= 0 && duplicate != index) {
    EditDraftServer(gallery, duplicate);
    return false;
  }
  // Editing the active address keeps the previous shortcut until a successful
  // switch. Adding a bookmark never changes the outer selection.
  if (index < 0 || (index == window->get_server_active_index() && duplicate < 0))
    draft.push_back(*parsed);
  else draft[index] = *parsed;
  server_draft_dirty_[gallery] = true;
  RefreshServerDraft(gallery, window->get_server_index());
  return true;
}

void GuiApplication::SyncServerControls() {
  const auto language = localization_language_index_;
  const auto& change = server_switch_;
  std::string notice;
  switch (change.state) {
    case SwitchState::Idle: break;
    case SwitchState::Connecting: notice = localization::server_connecting[language]; break;
    case SwitchState::Confirm: notice = localization::server_legacy[language]; break;
    case SwitchState::Rejected:
      notice = localization::identity_rejected[language];
      if (!change.target.Public()) notice += "\n" + std::string(localization::confirm_register_device[language]);
      break;
    case SwitchState::Tls: notice = localization::server_tls[language]; break;
    case SwitchState::Busy: notice = localization::server_busy[language]; break;
    case SwitchState::Recovery: notice = localization::server_recovery[language]; break;
    case SwitchState::Storage: notice = localization::self_hosted_save_failed[language]; break;
    case SwitchState::Failed: notice = localization::server_switch_failed[language]; break;
  }
  if (!notice.empty()) {
    notice += "\n";
    if (!change.target.name.empty()) notice += change.target.name + " · ";
    notice += change.target.Public() ? localization::server_public[language] : change.target.Key();
    if (!change.expected_id.empty()) notice += "\nID " + change.expected_id;
  }
  ui_->ForEachMainWindow([&](auto& window) {
    window->set_server_switching(server_switching_);
    window->set_server_notice(UiText(notice));
    window->set_server_confirm(change.state == SwitchState::Confirm);
    window->set_server_rejected(change.state == SwitchState::Rejected && !change.target.Public());
  });
}

bool GuiApplication::SaveSettingsFromUi(bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return false;
  auto& window = ui_->Window(gallery_window);
  const auto& draft = server_drafts_[gallery_window];
  const int index = window->get_server_index();
  if (index < 0 || index >= static_cast<int>(draft.size())) return false;
  const auto target = draft[index];
  const bool switching = target.Key() != config_center_->ActiveServer().Key();
  auto* other_settings = ui_->FindWindow(!gallery_window);
  if (server_switching_ || draft_server_key_[gallery_window] != config_center_->ActiveServer().Key() ||
      ((switching || server_draft_dirty_[gallery_window]) &&
       other_settings && (*other_settings)->get_settings_open()) ||
      (switching && (ServerBusy() || (!managed_host_frontend_ && settings_.HasPendingPasswordChange())))) {
    window->set_settings_save_error(UiText(localization::server_busy[localization_language_index_]));
    return false;
  }
#if _WIN32
  if (window->get_receive_folder_pending() || host_proxy_save_request_) return false;
  const auto previous_host_config = config_center_->ExportSharedHostConfig();
#endif
  const auto previous_route = GetSignalingRoute(*config_center_);
  const bool previous_roughtime = config_center_->IsRoughtimeEnabled();
  const bool saved = PersistSettingsFromUi(gallery_window);
#ifdef _WIN32
  const bool network_changed = previous_route.second != config_center_->GetProxySettings() ||
                               previous_roughtime != config_center_->IsRoughtimeEnabled();
  if (!saved && network_changed)
    config_center_->RestoreNetworkFromHostConfig(previous_host_config);
  if (saved && managed_host_frontend_ && network_changed &&
      !pending_local_config_.is_null()) {
    previous_host_proxy_ = previous_host_config;
    host_proxy_save_request_ = pending_local_config_.at("request").get<uint64_t>();
    host_proxy_save_gallery_ = gallery_window;
    host_proxy_draft_version_ = window->get_proxy_draft_version();
    ui_->ForEachMainWindow([](auto& w) { w->set_host_proxy_save_pending(true); });
    return false;
  }
#endif
  const bool route_changed = previous_route != GetSignalingRoute(*config_center_);
  if (auto* other_ptr = ui_->FindWindow(!gallery_window)) {
    auto& other = *other_ptr;
    if (other->get_roughtime_enabled() == previous_roughtime)
      other->set_roughtime_enabled(config_center_->IsRoughtimeEnabled());
    const auto current_proxy = config_center_->GetProxySettings();
    const auto& old = previous_route.second;
    if (old != current_proxy && other->get_proxy_mode_index() == static_cast<int>(old.mode) &&
        std::string(other->get_signaling_proxy()) == old.url &&
        std::string(other->get_proxy_username()) == old.username && other->get_proxy_password().empty()) {
      other->set_proxy_mode_index(static_cast<int>(current_proxy.mode));
      other->set_legacy_proxy_available(current_proxy.mode == ProxyMode::SignalingOnly);
      other->set_signaling_proxy(UiText(current_proxy.url));
      other->set_proxy_username(UiText(current_proxy.username));
      other->set_proxy_has_password(!current_proxy.credential.empty());
    }
  }
  // Individual settings are committed separately. Even if a later setter
  // fails, the saved endpoint and preview preference already apply.
  if (saved || route_changed || ui_->main->get_ip_direct_enabled() != config_center_->IsIpDirectEnabled())
    ApplySettingsFromConfig(route_changed);
  else settings_.ApplyPreviewPreference();
  if (saved) {
    ResetSettingsUi(gallery_window);
    if (switching) SwitchServer(target);
    ui_->gallery_synced = {};
  }
  return saved;
}

#ifdef _WIN32
void GuiApplication::FinishHostProxySave(uint64_t request, bool accepted) {
  // TickLocalHost has matched the reply to the latest outgoing snapshot.
  // That snapshot may also include preferences saved while the host was reconnecting.
  if (!host_proxy_save_request_ || request < host_proxy_save_request_) return;
  host_proxy_save_request_ = 0;
  ui_->ForEachMainWindow([](auto& w) { w->set_host_proxy_save_pending(false); });
  auto* window_ptr = ui_->FindWindow(host_proxy_save_gallery_);
  if (!window_ptr) {
    previous_host_proxy_.clear();
    return;
  }
  auto& window = *window_ptr;
  if (accepted) {
    const auto target = server_drafts_[host_proxy_save_gallery_].at(window->get_server_index());
    ApplySettingsFromConfig(true);
    if (target.Key() != config_center_->ActiveServer().Key()) SwitchServer(target);
    if (window->get_proxy_draft_version() == host_proxy_draft_version_) {
      ResetSettingsUi(host_proxy_save_gallery_);
      window->set_settings_open(false);
      window->set_self_host_settings_open(false);
    }
    ui_->gallery_synced = {};
  } else {
    if (!config_center_->RestoreNetworkFromHostConfig(previous_host_proxy_))
      LOG_ERROR("Could not restore the previous host network configuration");
    window->set_settings_save_error(UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
  }
  previous_host_proxy_.clear();
}
#endif

void GuiApplication::StopIdConnections() {
  // Never close or recreate the LAN manager, its sessions, or the local host
  // IPC proxy. The Windows SYSTEM process closes its own network peer.
  if (!managed_host_frontend_) CloseConnectionPeer();
  else announcements_.Reset();
#ifdef _WIN32
  local_reconnect_deadline_ = 0;
  local_reconnect_on_attach_ = false;
#endif
  pending_reconnects_.clear();
  reconnect_errors_.clear();
  need_to_rejoin_ = false;
  {
    std::lock_guard lock(pending_presence_probe_mutex_);
    pending_presence_probe_ = pending_presence_result_ready_ = pending_presence_online_ = false;
    pending_presence_remote_id_.clear();
    pending_presence_password_.clear();
    pending_presence_remember_password_ = false;
  }
  {
    std::lock_guard lock(password_change_mutex_);
    // The ID password journal remains on disk for recovery when ID is restored.
    password_change_pending_ = password_change_result_ready_ = false;
    credential_recovery_in_progress_ = credential_recovery_attempt_pending_ = false;
    credential_recovery_action_ = CredentialRecoveryAction::Idle;
    pending_password_change_request_id_.clear();
    pending_local_password_.clear();
  }
  if (connection_dialog_target_.rfind("lan/", 0) != 0) {
    connection_dialog_target_.clear();
    show_connection_status_window_ = false;
  }
  RetryFailedIdPeerCloses();
  // The unattended host owns incoming controllers only.
  if (!ui_) return;
  std::vector<std::string> viewers;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, session] : remote_sessions_)
      if (!session->lan_session_) viewers.push_back(id);
  }
  for (const auto& id : viewers) DisconnectSession(id);
}

bool GuiApplication::CanChangeIpOnlyPolicy() const {
#if defined(__OHOS__)
  return false;
#elif defined(_WIN32)
  if (managed_host_frontend_)
    return local_host_ && local_host_->Connected() && host_ip_policy_.Ready() &&
           local_host_status_.values.contains("ip_direct_enabled");
  if (shared_identity_ && shared_identity_->OwnsRegistration()) return true;
  // A separate persistent installation cannot be controlled from a portable
  // or alternate frontend. Do not claim that a per-user switch stopped it.
  bool enabled = false;
  return QueryUnattendedEnabled(enabled) && !enabled &&
      !SharedHostIdentity::Configured() && !IsSharedIdentityServiceConfigured();
#elif defined(__linux__)
  return !HeadlessConsole::Instance().active() && !std::getenv("CROSSDESK_HEADLESS_ACTIVE");
#else
  return true;
#endif
}

bool GuiApplication::SaveNetworkAccess(bool enable_ip, bool only) {
  const bool previous_only = config_center_->IsIpDirectOnly();
  if (only == previous_only && enable_ip == config_center_->IsIpDirectEnabled()) return true;
  if (only != previous_only && !CanChangeIpOnlyPolicy()) return false;
#ifdef _WIN32
  if (managed_host_frontend_) {
    if (!CanChangeIpOnlyPolicy() || (enable_ip && !PrepareUnattendedLan())) return false;
    const auto request = host_ip_policy_.Begin(only, enable_ip);
    if (!request) return false;
    if (!SendLocalHostCommand({{"op", "ip_policy"}, {"request", *request},
                               {"only", only}, {"enable_ip", enable_ip}})) {
      host_ip_policy_.Reject(*request);
      return false;
    }
    reconcile_host_lan_policy_ = true;
    host_ip_policy_deadline_ = GetTickCount64() + 15000;
    return true;
  }
#endif
  if (config_center_->SetNetworkAccess(enable_ip, only) != 0) return false;
  if (only && !previous_only) StopIdConnections();
  return true;
}

void GuiApplication::SyncIpOnlyPolicyUi() {
  const bool id_blocked = !IdConnectionsAllowed();
  bool confirmed_only = IdConnectionsStopped();
  bool cleanup_failed = IdPeerCleanupFailed();
  bool host_unconfirmed = false;
#ifdef _WIN32
  if (managed_host_frontend_) {
    const bool attached = local_host_ && local_host_->Connected();
    confirmed_only &= attached && host_ip_policy_.ConfirmedOnly();
    host_unconfirmed = id_blocked && (!attached || !host_ip_policy_.HasReport());
    cleanup_failed |= attached && local_host_status_.values.value("ip_cleanup_failed", false);
  } else if (id_blocked) {
    // The existence of an independently configured host is not evidence it
    // applied this profile's policy (e.g. when launching a portable copy).
    const auto now = GetTickCount64();
    if (now >= next_ip_only_conflict_check_) {
      ip_only_conflict_ = !CanChangeIpOnlyPolicy();
      next_ip_only_conflict_check_ = now + 2000;
    }
    host_unconfirmed = ip_only_conflict_;
    confirmed_only &= !host_unconfirmed;
  }
#endif
  auto& main = ui_->main;
  if (main->get_id_connections_blocked() != id_blocked) {
    main->set_id_connections_blocked(id_blocked);
    main->invoke_set_connection_mode(id_blocked || config_center_->GetConnectionMode() ==
                                                    ConfigCenter::CONNECTION_MODE::DIRECT_IP);
  }
  if (ui_->wall) (*ui_->wall)->set_id_connections_blocked(id_blocked);
  ui_->ForEachMainWindow([&](auto& window) {
    const int saved = config_center_->IsIpDirectOnly() ? 1 : config_center_->IsIpDirectEnabled() ? 2 : 0;
    if (saved != window->get_network_mode_saved()) {
      // A reply can arrive after settings were reopened or in the other
      // window. Never turn a stale draft into an implicit restore-ID action.
      window->set_network_mode_saved(saved);
      window->set_network_mode_index(saved);
    }
#ifdef _WIN32
    if (managed_host_frontend_) {
      const bool ready = CanChangeIpOnlyPolicy();
      window->set_can_change_ip_only(ready);
      window->set_network_mode_editable(ready);
    }
#endif
    window->set_ip_only_status(id_blocked && (cleanup_failed || !confirmed_only)
        ? UiText((cleanup_failed ? localization::ip_only_apply_failed : host_unconfirmed
        ? localization::ip_only_host_unconfirmed : localization::ip_only_applying)
            [localization_language_index_]) : slint::SharedString{});
  });
}

bool GuiApplication::PersistSettingsFromUi(bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return false;
#ifdef _WIN32
  // A later setter can fail after earlier values were persisted. Reconcile
  // with the host on the next status even when no config request was sent.
  if (managed_host_frontend_)
    local_host_status_.config_dirty = local_host_status_.identity_dirty = true;
#endif
  auto& main = ui_->Window(gallery_window);
  main->set_settings_save_error("");
  const bool ip_only = main->get_ip_only_draft();
  const bool saved_ip_only = config_center_->IsIpDirectOnly();
  const bool change_ip_only = ip_only != saved_ip_only;
  if (change_ip_only && !CanChangeIpOnlyPolicy()) {
    main->set_settings_save_error(UiText(localization::ip_only_unavailable[localization_language_index_]));
    return false;
  }
  if (main->get_trusted_devices_only() && !trusted_devices_) {
    main->set_settings_save_error(UiText(localization::Literal(
        "无法读取设备身份或可信列表，请修复后再启用。", localization_language_index_)));
    return false;
  }
  const auto previous_proxy = config_center_->GetProxySettings();
  ProxySettings proxy;
  proxy.mode = static_cast<ProxyMode>(main->get_proxy_mode_index());
  const std::string address(main->get_signaling_proxy());
  auto url = proxy.mode == ProxyMode::System ? FixedSystemProxy() :
      proxy.mode == ProxyMode::SignalingOnly ? ConfigCenter::NormalizeSignalingProxy(address) :
      ConfigCenter::NormalizeNetworkProxy(proxy.mode == ProxyMode::Off ? "" : address);
  if (!url || (proxy.mode != ProxyMode::Off && url->empty())) {
    main->set_settings_tab(3);
    main->set_settings_save_error(UiText((proxy.mode == ProxyMode::System ? localization::proxy_system_missing :
        localization::network_proxy_invalid)[localization_language_index_]));
    return false;
  }
  proxy.url = *url;
  std::optional<std::string> new_password;
  if (proxy.mode == ProxyMode::Manual) {
    proxy.username = std::string(main->get_proxy_username());
    const auto entered = std::string(main->get_proxy_password());
    if (proxy.url == previous_proxy.url && proxy.username == previous_proxy.username)
      proxy.credential = previous_proxy.credential;
    if (!entered.empty() || (!proxy.username.empty() && proxy.credential.empty())) new_password = entered;
  }
  const bool proxy_changed = new_password.has_value() || proxy != previous_proxy;
  if (proxy_changed || main->get_roughtime_enabled() != config_center_->IsRoughtimeEnabled()) {
#ifdef _WIN32
    if (managed_host_frontend_ && (!local_host_ || !local_host_->Connected() || !pending_local_config_.is_null())) {
      main->set_settings_save_error(UiText(localization::proxy_host_pending[localization_language_index_]));
      return false;
    }
#endif
    std::lock_guard lock(password_change_mutex_);
    if (HasActiveSession() || password_change_pending_ || credential_recovery_in_progress_) {
      main->set_settings_save_error(UiText(localization::console_settings_busy[localization_language_index_]));
      return false;
    }
  }
  const auto& servers = server_drafts_[gallery_window];
  if (change_ip_only && (proxy_changed || servers.at(main->get_server_index()).Key() !=
                                         config_center_->ActiveServer().Key())) {
    main->set_settings_save_error(UiText(localization::ip_only_save_separately[localization_language_index_]));
    return false;
  }
  const auto wall_settings = gallery::StreamSettings::FromIndices(
      main->get_gallery_resolution_draft(), main->get_gallery_frame_rate_draft(),
      main->get_gallery_bandwidth_draft());
  const bool wall_changed = wall_settings &&
      (wall_settings->resolution != ui_->gallery.stream_settings.resolution ||
       wall_settings->frame_rate != ui_->gallery.stream_settings.frame_rate ||
       wall_settings->bandwidth_mbps != ui_->gallery.stream_settings.bandwidth_mbps);
  const auto shared_wall_path = std::filesystem::path(cache_path_) / "deskhub.json";
  gallery::Workspace previous_wall;
  const bool wall_readable = !wall_changed || previous_wall.Load(shared_wall_path);
  auto updated_wall = previous_wall;
  if (wall_settings) updated_wall.stream_settings = *wall_settings;
  // Persist the draft first, but leave live sessions unchanged until the
  // common save succeeds. Restore the previous wall file if it fails.
  if (!wall_settings || (wall_changed && (!wall_readable || !updated_wall.Save(shared_wall_path)))) {
    main->set_gallery_settings_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    main->set_settings_tab(1);
    return false;
  }
  if (server_draft_dirty_[gallery_window]) {
    if (!config_center_->SaveServers({servers.begin() + 1, servers.end()})) {
      if (wall_changed) previous_wall.Save(shared_wall_path);
      main->set_settings_save_error(UiText(localization::self_hosted_save_failed[localization_language_index_]));
      return false;
    }
  }
  if (proxy_changed && config_center_->SetProxySettings(proxy, new_password) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  const auto keep_awake = static_cast<KeepAwakeMode>(main->get_keep_awake_index());
  if (config_center_->SetKeepAwakeMode(keep_awake) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (config_center_->SetLockOnDisconnect(main->get_lock_on_disconnect_enabled()) != 0) {
    if (wall_changed && !previous_wall.Save(shared_wall_path))
      LOG_ERROR("Failed to restore DeskHub settings after lock preference save failure");
    main->set_settings_save_error(UiText(
        localization::Literal("无法保存断开后锁屏设置，请重试。", localization_language_index_)));
    return false;
  }
#endif
  const int port_forward_mode = std::clamp(
      main->get_port_forward_mode(), ConfigCenter::kPortForwardModeDisabled,
      ConfigCenter::kPortForwardModeLan);
  if (config_center_->SetPortForwardMode(port_forward_mode) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (auto* other_pf = ui_->FindWindow(!gallery_window))
    (*other_pf)->set_port_forward_mode(port_forward_mode);
  SyncHostPortForwardPolicy(/*announce_capabilities=*/true);
  const int remote_shell_mode =
      ConfigCenter::NormalizeRemoteShellMode(main->get_remote_shell_mode());
  if (config_center_->SetRemoteShellMode(remote_shell_mode) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (auto* other_rs = ui_->FindWindow(!gallery_window))
    (*other_rs)->set_remote_shell_mode(remote_shell_mode);
  if (remote_shell_mode == ConfigCenter::kRemoteShellModeDisabled) {
    DisconnectAllRemoteShellSessions("policy_disabled");
  }
  SyncHostRemoteShellPolicy(/*announce_capabilities=*/true);
  if (config_center_->SetPrivacyLocalUnlock(main->get_privacy_local_unlock_allowed()) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(
        localization::Literal("无法保存隐私屏解锁设置，请重试。", localization_language_index_)));
    return false;
  }
#ifdef __APPLE__
  if (config_center_->SetAutoVirtualDisplay(main->get_auto_virtual_display()) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  const bool immersive = main->get_immersive_fullscreen();
  if (immersive != config_center_->IsMacosImmersiveFullscreenEnabled()) {
    if (config_center_->SetMacosImmersiveFullscreen(immersive) != 0) {
      if (wall_changed) previous_wall.Save(shared_wall_path);
      main->set_settings_save_error(UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
      return false;
    }
    SetMacStreamImmersiveFullscreen(immersive);
    if (auto* other_imm = ui_->FindWindow(!gallery_window))
      (*other_imm)->set_immersive_fullscreen(immersive);
  }
#endif
  if (!SaveClipboardSyncSetting(main->get_clipboard_sync_enabled())) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
#if defined(_WIN32) || defined(__APPLE__)
  const int unified_privacy = main->get_privacy_unified_index();
  const bool privacy_enabled_from_ui = unified_privacy > 0;
  main->set_privacy_on_connect_enabled(privacy_enabled_from_ui);
  if (privacy_enabled_from_ui) {
    const int mode_index = std::clamp(
        unified_privacy - 1, 0, static_cast<int>(std::size(kPrivacyScreenModes)) - 1);
    main->set_privacy_mode_index(mode_index);
    if (config_center_->SetPrivacyScreenMode(kPrivacyScreenModes[mode_index]) != 0) {
      if (wall_changed) previous_wall.Save(shared_wall_path);
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return false;
    }
  }
#else
  main->set_privacy_on_connect_enabled(main->get_privacy_unified_index() > 0);
#endif
  if (config_center_->SetAllowRemoteUpdate(main->get_allow_remote_update()) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  {
    const int km_preset = std::clamp(main->get_key_mapping_preset_index(), 0, 2);
    KeyboardMappingDraft km_draft;
    km_draft.local_mac = ClientPlatform() == HostPlatform::MacOS;
    km_draft.remote_mac = !km_draft.local_mac;
    km_draft.default_swap = config_center_->IsSwapMacosCtrlCmd();
    if (km_draft.SelectPreset(km_preset)) {
      const std::string encoded = km_draft.profile.Encode();
      const std::vector<std::string> scopes =
          km_draft.local_mac ? std::vector<std::string>{"windows", "linux"}
                             : std::vector<std::string>{"macos"};
      for (const auto& scope : scopes) {
        config_center_->SetKeyboardMapping(scope, encoded);
      }
      std::shared_lock sessions(remote_sessions_mutex_);
      for (const auto& [_, session] : remote_sessions_) {
        if (!session) continue;
        std::lock_guard lock(session->remote_version_mutex_);
        const std::string s = session->MappingScope(false);
        if (std::find(scopes.begin(), scopes.end(), s) != scopes.end()) {
          session->LoadKeyboardMapping(*config_center_);
        }
      }
    }
  }
  if (config_center_->SetDesktopRealtimeRateControl(main->get_desktop_realtime_rate_control()) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(localization::Literal(
        "保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (config_center_->SetPauseVideoWhenMinimized(main->get_pause_video_when_minimized()) != 0) {
    if (wall_changed && !previous_wall.Save(shared_wall_path))
      LOG_ERROR("Failed to restore DeskHub settings after video pause preference save failure");
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  try {
    const bool listen_all = main->get_lan_listen_all_draft();
    if (LanAvailable() && main->get_ip_direct_enabled_draft()) {
      lan_->SetListenAll(listen_all);
    } else if (lan_) {
      // Persist the preference without rebinding a disabled/stopping listener.
      if (listen_all != lan_->identity().listen_all())
        lan_->identity().SaveListenerMode(listen_all, {});
    } else if (listen_all != main->get_lan_listen_all()) {
      // Do not open/create an inactive identity when this preference is unchanged.
      lan::Identity identity(LanDirectory());
      identity.Load();
      if (listen_all != identity.listen_all())
        identity.SaveListenerMode(listen_all, {});
    }
  } catch (const std::exception& error) {
    if (wall_changed && !previous_wall.Save(shared_wall_path))
      LOG_ERROR("Failed to restore DeskHub settings after listener settings failure");
    main->set_settings_tab(3);
    main->set_settings_save_error(
        main->global<ui::LanStrings>().invoke_error_message(UiText(error.what())));
    return false;
  }
  language_button_value_ =
      std::clamp(main->get_language_index(), 0, localization::kSystemLanguage);
  video_encode_format_button_value_ = std::clamp(
      main->get_codec_index(), 0, static_cast<int>(ConfigCenter::kUiVideoEncodeFormats.size()) - 1);
  enable_self_hosted_ = config_center_->IsSelfHosted();
#if !defined(__OHOS__)
  enable_autostart_ = main->get_autostart_enabled();
#endif
  enable_daemon_ = main->get_daemon_enabled();

  localization_language_ =
      static_cast<ConfigCenter::LANGUAGE>(language_button_value_);
  localization_language_index_ = localization::detail::ClampLanguageIndex(language_button_value_);
  config_center_->SetLanguage(localization_language_);
  SyncPrivacyScreenSettings();
  if (config_center_->SetVideoEncodeFormat(
          ConfigCenter::kUiVideoEncodeFormats[video_encode_format_button_value_]) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  const auto turn_mode_from_ui = [](int ui_idx) {
    switch (ui_idx) {
      case 1: return ConfigCenter::TURN_MODE::DISABLED;
      case 2: return ConfigCenter::TURN_MODE::FORCE_UDP_TCP;
      case 3: return ConfigCenter::TURN_MODE::FORCE_UDP;
      case 4: return ConfigCenter::TURN_MODE::FORCE_TCP;
      case 0:
      default: return ConfigCenter::TURN_MODE::AUTO_UDP_TCP;
    }
  };
  const bool proxy_forces_relay =
      proxy.mode == ProxyMode::System || proxy.mode == ProxyMode::Manual;
  const ConfigCenter::TURN_MODE selected_turn_mode =
      proxy_forces_relay ? ConfigCenter::TURN_MODE::FORCE_UDP_TCP
                         : turn_mode_from_ui(main->get_turn_mode_index());
  if (config_center_->SetTurnMode(selected_turn_mode) != 0 ||
      config_center_->SetRoughtimeEnabled(main->get_roughtime_enabled()) != 0) {
    if (wall_changed) previous_wall.Save(shared_wall_path);
    main->set_settings_save_error(UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  main->set_force_relay_enabled(config_center_->IsForceRelay());
  if (config_center_->SetTrustedDevicesOnly(main->get_trusted_devices_only()) != 0) {
    main->set_settings_save_error(UiText(localization::Literal(
        "无法保存可信设备设置，请重试。", localization_language_index_)));
    return false;
  }
  TickControllerTrust();
  if (!SaveNetworkAccess(main->get_ip_direct_enabled_draft(), ip_only)) {
    main->set_settings_save_error(UiText(localization::ip_only_save_failed[localization_language_index_]));
    return false;
  }
#if !defined(__OHOS__)
#ifdef _WIN32
  std::string autostart_error;
  const bool autostart_saved = SetGuiAutostart(enable_autostart_, autostart_error);
#else
  const bool autostart_saved = config_center_->SetAutostart(enable_autostart_) == 0;
#endif
  if (!autostart_saved) {
    enable_autostart_ = config_center_->IsEnableAutostart();
    main->set_autostart_enabled(enable_autostart_);
#ifdef _WIN32
    const auto& translated = localization::Literal(autostart_error, localization_language_index_);
    main->set_settings_save_error(UiText(translated.empty() ? autostart_error : translated));
#else
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
#endif
    return false;
  }
#endif
  if (config_center_->SetDaemon(enable_daemon_) != 0) {
    enable_daemon_ = config_center_->IsEnableDaemon();
    main->set_daemon_enabled(enable_daemon_);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (config_center_->SetSaveRemotePreviews(main->get_save_remote_previews()) != 0) {
    LOG_ERROR("Failed to save remote preview preference");
  }
  reload_recent_connections_ = true;
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  const bool previous_mute_local_audio = config_center_->IsMuteLocalAudio();
  if (main->get_mute_local_audio_available() &&
      config_center_->SetMuteLocalAudio(main->get_mute_local_audio()) != 0) {
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (main->get_mute_local_audio_available() &&
      previous_mute_local_audio != config_center_->IsMuteLocalAudio()) {
    SyncHostAudioAfterLocalSettingChange();
  }
  if (config_center_->SetPrivacyScreen(main->get_privacy_on_connect_enabled()) !=
      0) {
    main->set_privacy_on_connect_enabled(
        config_center_->IsEnablePrivacyScreen());
  }
#endif

  const std::string path(main->get_file_save_path());
  std::memset(file_transfer_save_path_buf_, 0,
              sizeof(file_transfer_save_path_buf_));
  std::strncpy(file_transfer_save_path_buf_, path.c_str(),
               sizeof(file_transfer_save_path_buf_) - 1);
  config_center_->SetFileTransferSavePath(path);

  if (wall_changed) {
    ui_->gallery.stream_settings = *wall_settings;
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, props] : remote_sessions_)
      if (props && !props->closing_ && props->wall_managed_)
        props->preview_needs_sync_ = true;
    ui_->gallery_synced = {};
  }
  if (!PublishSharedIdentity(true)) {
    main->set_settings_save_error(UiText(localization::Literal(
        "保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (config_center_->SetUseRemoteCursor(main->get_use_remote_cursor()) != 0) {
    main->set_settings_save_error(UiText(localization::Literal(
        "保存失败，请重试", localization_language_index_)));
    return false;
  }
  const auto previous_backend = config_center_->GetSlintBackend();
  const auto backend = static_cast<SlintBackendPreference>(main->get_slint_backend_index());
  if (config_center_->SetSlintBackend(backend) != 0) {
    main->set_settings_save_error(UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  auto* other_window_ptr = ui_->FindWindow(!gallery_window);
  if (other_window_ptr &&
      (*other_window_ptr)->get_slint_backend_index() == static_cast<int>(previous_backend))
    (*other_window_ptr)->set_slint_backend_index(static_cast<int>(backend));
  const auto previous_theme = config_center_->GetThemePreference();
  const auto theme = static_cast<ThemePreference>(main->get_theme_index());
  if (config_center_->SetThemePreference(theme) != 0) {
    main->set_settings_save_error(UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (other_window_ptr &&
      (*other_window_ptr)->get_theme_index() == static_cast<int>(previous_theme))
    (*other_window_ptr)->set_theme_index(static_cast<int>(theme));
  if (theme != previous_theme) ApplyWindowThemes();
#ifdef _WIN32
  const bool all_outputs = main->get_capture_all_audio_outputs();
  if (main->get_capture_all_audio_outputs_available() &&
      all_outputs != config_center_->IsCaptureAllAudioOutputsEnabled()) {
    if (config_center_->SetCaptureAllAudioOutputs(all_outputs) != 0) {
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return false;
    }
    // A second open settings window must not restore the previous capture scope.
    if (other_window_ptr) (*other_window_ptr)->set_capture_all_audio_outputs(all_outputs);
  }
#endif
#if CROSSDESK_HAS_UPDATER
  if (!IsPortableBuild() && main->get_auto_download_updates_supported()) {
    const int update_mode = std::clamp(main->get_update_mode_index(), 0, 2);
    const bool download = update_mode != 2;
    const bool install =
        main->get_auto_install_updates_supported() && update_mode == 1;
    main->set_auto_download_updates(download);
    main->set_auto_install_updates(install);
    if (config_center_->SetUpdatePreferences(download, install) != 0) {
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return false;
    }
    if (other_window_ptr) {
      (*other_window_ptr)->set_auto_download_updates(download);
      (*other_window_ptr)->set_auto_install_updates(install);
      (*other_window_ptr)->set_update_mode_index(!download ? 2 : (install ? 1 : 0));
    }
  }
#endif
  const auto selected_mirror =
      updater::UpdateMirrorFromIndex(main->get_update_mirror_index());
  if (selected_mirror != config_center_->GetUpdateMirror()) {
    if (config_center_->SetUpdateMirror(selected_mirror) != 0) {
      main->set_settings_save_error(UiText(
          localization::Literal("保存失败，请重试", localization_language_index_)));
      return false;
    }
    const int mirror_index = updater::UpdateMirrorToIndex(selected_mirror);
    if (other_window_ptr) (*other_window_ptr)->set_update_mirror_index(mirror_index);
    if (update_checker_) {
      update_checker_->NotifyMirrorChanged();
    }
  }
  return true;
}

void GuiApplication::LoadHistoryWorkspace() {
  ui_->gallery = {};
  ui_->gallery_path = settings_.HistoryDirectory() / "deskhub.json";
  if (!ui_->gallery.Load(ui_->gallery_path))
    LOG_WARN("Could not load DeskHub workspace; original file retained");
  gallery::Workspace shared;
  if (shared.Load(std::filesystem::path(cache_path_) / "deskhub.json"))
    ui_->gallery.stream_settings = shared.stream_settings;
}

void GuiApplication::ApplySettingsFromConfig(bool reconnect) {
  const bool changed_history = settings_.SelectHistoryServer();
  settings_.ApplyPreviewPreference();
  if (changed_history) {
    if (ui_) ReleaseControl();
    CloseAllRemoteSessions();
    ReloadRecentConnections();
    device_presence_cache_.SetSignalConnected(false);
    gallery_presence_ids_.clear();
    {
      std::lock_guard lock(pending_presence_probe_mutex_);
      pending_presence_probe_ = false;
      pending_presence_result_ready_ = false;
      pending_presence_remote_id_.clear();
      pending_presence_password_.clear();
      pending_presence_remember_password_ = false;
    }
    connection_dialog_target_.clear();
    show_connection_status_window_ = false;
    if (ui_) {
      ui_->recent_group_filter.reset();
      ui_->recent_preview_images.clear();
      ui_->recent_model_signature.clear();
      ui_->recent_model->set_vector({});
      ui_->gallery_previews.clear();
      ui_->gallery_pending_previews.clear();
      ui_->gallery_ids.clear();
      ui_->gallery_focus.clear();
      ui_->gallery_auth_id.clear();
      ui_->gallery_requested_auth.clear();
      ui_->batch_operations.clear();
      ui_->gallery_hidden_active_ids.clear();
      ui_->gallery_recent_model->set_vector({});
      ui_->gallery_network_model->set_vector({});
      ui_->gallery_model->set_vector({});
      ui_->gallery_selected_model->set_vector({});
      ui_->pending_remote_app_picker_ids.clear();
      if (ui_->wall) {
        (*ui_->wall)->set_gallery_group_index(0);
        (*ui_->wall)->invoke_reset_gallery_transient();
      }
      ui_->ForEachMainWindow([](auto& window) {
        window->invoke_reset_history_view();
      });
      LoadHistoryWorkspace();
      ui_->gallery_synced = {};
      SyncMainWindow();
    }
  }
  language_button_value_ = static_cast<int>(config_center_->GetLanguage());
  localization_language_index_ = localization::detail::ClampLanguageIndex(language_button_value_);
  localization_language_ = config_center_->GetLanguage();
  video_encode_format_button_value_ = config_center_->GetUiVideoEncodeFormatIndex();
  enable_self_hosted_ = config_center_->IsSelfHosted();
  enable_autostart_ = config_center_->IsEnableAutostart();
  enable_daemon_ = config_center_->IsEnableDaemon();
  SyncPrivacyScreenSettings();
  SyncHostPortForwardPolicy(/*announce_capabilities=*/true);
  SyncHostRemoteShellPolicy(/*announce_capabilities=*/true);
  const bool current_mute_local_audio = config_center_->IsMuteLocalAudio();
  if (!last_local_mute_audio_initialized_) {
    last_local_mute_audio_setting_ = current_mute_local_audio;
    last_local_mute_audio_initialized_ = true;
  } else if (last_local_mute_audio_setting_ != current_mute_local_audio) {
    SyncHostAudioAfterLocalSettingChange();
  }
  const auto path = config_center_->GetFileTransferSavePath();
  std::snprintf(file_transfer_save_path_buf_, sizeof(file_transfer_save_path_buf_), "%s", path.c_str());
  const auto host = config_center_->GetSignalServerHost();
  std::snprintf(signal_server_ip_self_, sizeof(signal_server_ip_self_), "%s", host.c_str());
  const int port = config_center_->GetSignalServerPort();
  const auto port_text = port > 0 ? std::to_string(port) : std::string{};
  std::snprintf(signal_server_port_self_, sizeof(signal_server_port_self_), "%s", port_text.c_str());
  language_button_value_last_ = language_button_value_;
  video_encode_format_button_value_last_ = video_encode_format_button_value_;
  enable_self_hosted_last_ = enable_self_hosted_;
  enable_autostart_last_ = enable_autostart_;
  enable_daemon_last_ = enable_daemon_;
  file_transfer_save_path_last_ = path;
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().SetLanguage(localization_language_index_);
#endif
  if (ui_) {
    ApplyWindowThemes();
    ui_->localized_language = -1;
    ui_->ForEachMainWindow([this](auto& window) {
      window->set_ip_direct_enabled(config_center_->IsIpDirectEnabled());
    });
    if (!ui_->main->get_settings_open()) ResetSettingsUi();
    if (ui_->wall && !(*ui_->wall)->get_settings_open()) ResetSettingsUi(true);
  }
  ApplyLanSettings();
  if (changed_history) return;
  if (reconnect && !HasActiveSession()) {
    // Tick recreates the peer after asynchronous cleanup, using the committed
    // configuration. Keep the application and its console running throughout.
    CloseAllRemoteSessions();
  } else {
    MiniRtcConnectionParams params{};
    params.video_codec = ResolvedPreferredVideoCodec();
    params.hardware_acceleration = true;
    params.turn_mode = static_cast<MiniRtcTurnMode>(config_center_->GetTurnMode());
    params.desktop_encoding_mode = config_center_->GetDesktopEncodingMode();
    if (params.video_codec != preferred_video_codec_ || params.turn_mode != params_.turn_mode ||
        params.desktop_encoding_mode != params_.desktop_encoding_mode) {
      if (!ApplyConnectionParams(params)) {
        LOG_ERROR("Failed to apply connection settings without reconnecting");
      }
    }
  }
}

void GuiApplication::ConnectFromUi(const std::string& input, bool view_only,
                                   bool file_transfer, bool port_forward,
                                   bool remote_app) {
  if (server_switching_) return;
  if (file_transfer || port_forward || remote_app) view_only = false;
  ui_->gallery_auth_id.clear();
  if (input.rfind("lan-", 0) == 0) {
    if (!LanAvailable()) return;
    if (auto existing = FindRemoteSession(input);
        existing && !existing->closing_ &&
        existing->connection_established_.load(std::memory_order_acquire)) {
      if (port_forward) {
        if (!existing->stream_window_open_ && existing->view_only_)
          SetSessionViewOnly(existing, false);
        existing->disconnect_when_transfers_finish_ = false;
        OpenPortForwardingOrPrompt(existing);
      } else if (file_transfer) {
        if (!existing->stream_window_open_ && existing->view_only_)
          SetSessionViewOnly(existing, false);
        existing->disconnect_when_transfers_finish_ = false;
        OpenFileManagerOrPrompt(existing);
      } else if (remote_app) {
        if (existing->view_only_) SetSessionViewOnly(existing, false);
        existing->disconnect_when_transfers_finish_ = false;
        ui_->pending_remote_app_picker_ids.insert(existing->remote_id_);
        PromoteSessionToDesktop(existing);
      } else {
        if (view_only && !existing->view_only_) SetSessionViewOnly(existing, true);
        PromoteSessionToDesktop(existing);
      }
      return;
    }
    for (const auto& [_, recent] : recent_connections_)
      if (recent.remote_id == input && !recent.lan.address.empty()) {
        if (remote_app) {
          ui_->main->invoke_request_lan_remote_app(
              UiText(lan::FormatEndpoint(recent.lan.address, recent.lan.port)),
              "", false);
        } else if (port_forward) {
          ui_->main->invoke_request_lan_port_forward(
              UiText(lan::FormatEndpoint(recent.lan.address, recent.lan.port)),
              "", false);
        } else {
          ui_->main->invoke_request_lan_connection(
              UiText(lan::FormatEndpoint(recent.lan.address, recent.lan.port)), "",
              false, view_only, file_transfer);
        }
        return;
      }
    return;
  }
  if (!IdConnectionsAllowed()) {
    ui_->main->set_connection_input_error(UiText(localization::ip_only_id_disabled[localization_language_index_]));
    return;
  }
  const std::string remote_id = CompactPeerId(input);
  if (!gallery::Workspace::ValidId(remote_id)) {
    ui_->main->set_connection_input_error(
        UiText(localization::Literal("请输入有效的 9 位设备 ID", localization_language_index_)));
    return;
  }
  ui_->main->set_connection_input_error("");
  if (auto existing = FindRemoteSession(remote_id); existing && !existing->closing_) {
    if (existing->connection_established_.load(std::memory_order_acquire)) {
      if (port_forward) {
        if (!existing->stream_window_open_ && existing->view_only_)
          SetSessionViewOnly(existing, false);
        existing->disconnect_when_transfers_finish_ = false;
        OpenPortForwardingOrPrompt(existing);
      } else if (file_transfer) {
        if (!existing->stream_window_open_ && existing->view_only_)
          SetSessionViewOnly(existing, false);
        existing->disconnect_when_transfers_finish_ = false;
        OpenFileManagerOrPrompt(existing);
      } else if (remote_app) {
        if (existing->view_only_) SetSessionViewOnly(existing, false);
        existing->disconnect_when_transfers_finish_ = false;
        ui_->pending_remote_app_picker_ids.insert(existing->remote_id_);
        PromoteSessionToDesktop(existing);
      } else {
        if (view_only && !existing->view_only_) SetSessionViewOnly(existing, true);
        PromoteSessionToDesktop(existing);
      }
      return;
    }
    if (view_only && !existing->view_only_) SetSessionViewOnly(existing, true);
  }

  ConnectTo(remote_id, "", false, false,
            {.view_only = view_only,
             .load_saved_password = true,
             .file_transfer = file_transfer,
             .port_forward = port_forward,
             .remote_app = remote_app});
}

#ifndef __OHOS__
void GuiApplication::EnqueueCliConnectRequest(
    platform::InstanceActivationRequest request) {
  if (!ui_ || !request.HasConnectRequest()) {
    request.ClearSensitive();
    return;
  }
  if (ui_->pending_cli_connects.size() >=
      platform::kMaxQueuedActivationRequests) {
    ui_->pending_cli_connects.front().request.ClearSensitive();
    ui_->pending_cli_connects.pop_front();
  }
  ui_->pending_cli_connects.push_back(
      SlintUi::PendingCliConnect{std::move(request),
                                 std::chrono::steady_clock::now()});
}

void GuiApplication::ProcessPendingCliConnects() {
  if (!ui_ || ui_->pending_cli_connects.empty() || exit_) return;
  const auto now = std::chrono::steady_clock::now();

  while (!ui_->pending_cli_connects.empty()) {
    auto& front = ui_->pending_cli_connects.front();
    if (server_switching_) {
      if (now - front.enqueued_at < 20s) return;
      LOG_WARN("Timed out waiting for server switch before CLI connect");
      front.request.ClearSensitive();
      ui_->pending_cli_connects.pop_front();
      continue;
    }

    std::string compact_id;
    const bool is_device_id = platform::IsNineDigitDeviceIdTarget(
        front.request.connect_target, &compact_id);

    if (is_device_id) {
      if (IdConnectionsAllowed() &&
          (!HasRegistration() || !signal_connected_.load())) {
        if (now - front.enqueued_at < 20s) return;
        LOG_WARN("Timed out waiting for signaling login before CLI connect to {}",
                 compact_id);
        ui_->main->set_connection_input_error(UiText(
            localization::signal_disconnected[localization_language_index_]));
        front.request.ClearSensitive();
        ui_->pending_cli_connects.pop_front();
        continue;
      }
    } else {
      const bool ip_enabled = config_center_ && config_center_->IsIpDirectEnabled();
      if (ip_enabled &&
          (!LanAvailable() || (lan_connecting_ && !lan_connecting_->closing))) {
        if (now - front.enqueued_at < 15s) return;
        LOG_WARN("Timed out waiting for LAN readiness before CLI connect");
        front.request.ClearSensitive();
        ui_->pending_cli_connects.pop_front();
        continue;
      }
    }

    platform::InstanceActivationRequest request = std::move(front.request);
    ui_->pending_cli_connects.pop_front();
    DispatchCliConnectRequest(std::move(request));
  }
}

void GuiApplication::DispatchCliConnectRequest(
    platform::InstanceActivationRequest request) {
  if (!ui_ || !request.HasConnectRequest()) {
    request.ClearSensitive();
    return;
  }

  const bool remote_app =
      request.remote_app_mode || !request.remote_app.empty();
  const bool effective_view_only = request.view_only &&
                                   !request.file_transfer &&
                                   !request.port_forward && !remote_app;

  std::string compact_id;
  if (platform::IsNineDigitDeviceIdTarget(request.connect_target, &compact_id)) {
    LOG_INFO(
        "Dispatching CLI connect to device {} (view_only={}, file_transfer={}, "
        "port_forward={}, remote_app={})",
        compact_id, effective_view_only, request.file_transfer,
        request.port_forward, remote_app);
    if (!IdConnectionsAllowed()) {
      ui_->main->set_connection_input_error(UiText(
          localization::ip_only_id_disabled[localization_language_index_]));
      request.ClearSensitive();
      return;
    }
    ui_->main->set_connection_input_error("");
    if (remote_app && !request.remote_app.empty()) {
      ui_->pending_cli_remote_app_names[compact_id] = request.remote_app;
    }

    auto existing = FindRemoteSession(compact_id);
    if ((existing && !existing->closing_ &&
         existing->connection_established_.load(std::memory_order_acquire)) ||
        request.connect_password.empty()) {
      ConnectFromUi(compact_id, effective_view_only, request.file_transfer,
                    request.port_forward, remote_app);
    } else {
      if (existing && !existing->closing_ && effective_view_only &&
          !existing->view_only_) {
        SetSessionViewOnly(existing, true);
      }
      ConnectTo(compact_id, request.connect_password.c_str(),
                /*remember_password=*/false, /*bypass_presence_check=*/false,
                {.view_only = effective_view_only,
                 .load_saved_password = false,
                 .file_transfer = request.file_transfer,
                 .port_forward = request.port_forward,
                 .remote_app = remote_app});
    }
    request.ClearSensitive();
    return;
  }

  std::string host;
  unsigned port = 52888;
  try {
    const auto parsed = lan::ParseEndpoint(request.connect_target, 52888);
    host = parsed.first;
    port = parsed.second;
  } catch (const std::exception& error) {
    LOG_WARN("Invalid CLI direct connect target: {}", error.what());
    ui_->main->set_connection_input_error(UiText(error.what()));
    request.ClearSensitive();
    return;
  }

  LOG_INFO(
      "Dispatching CLI direct connect to {}:{} (view_only={}, file_transfer={}, "
      "port_forward={}, remote_app={})",
      host, port, effective_view_only, request.file_transfer,
      request.port_forward, remote_app);

  if (!LanAvailable()) {
    ui_->main->set_lan_message(
        UiText(lan_error_.empty() ? "Busy" : lan_error_));
    request.ClearSensitive();
    return;
  }

  ui_->main->set_connection_input_error("");
  if (auto existing = FindActiveSessionForDevice("", host, port);
      existing && !existing->closing_ &&
      existing->connection_established_.load(std::memory_order_acquire)) {
    if (request.port_forward) {
      if (!existing->stream_window_open_ && existing->view_only_)
        SetSessionViewOnly(existing, false);
      existing->disconnect_when_transfers_finish_ = false;
      OpenPortForwardingOrPrompt(existing);
    } else if (request.file_transfer) {
      if (!existing->stream_window_open_ && existing->view_only_)
        SetSessionViewOnly(existing, false);
      existing->disconnect_when_transfers_finish_ = false;
      OpenFileManagerOrPrompt(existing);
    } else if (remote_app) {
      if (existing->view_only_) SetSessionViewOnly(existing, false);
      existing->disconnect_when_transfers_finish_ = false;
      if (!request.remote_app.empty()) {
        ui_->pending_cli_remote_app_names[existing->remote_id_] =
            request.remote_app;
      }
      ui_->pending_remote_app_picker_ids.insert(existing->remote_id_);
      PromoteSessionToDesktop(existing);
    } else {
      if (effective_view_only && !existing->view_only_)
        SetSessionViewOnly(existing, true);
      PromoteSessionToDesktop(existing);
    }
    request.ClearSensitive();
    return;
  }

  const std::string endpoint = lan::FormatEndpoint(host, port);
  if (request.connect_password.empty()) {
    if (remote_app) {
      ui_->main->invoke_request_lan_remote_app(UiText(endpoint), "", false);
    } else if (request.port_forward) {
      ui_->main->invoke_request_lan_port_forward(UiText(endpoint), "", false);
    } else {
      ui_->main->invoke_request_lan_connection(UiText(endpoint), "", false,
                                               effective_view_only,
                                               request.file_transfer);
    }
  } else {
    try {
      ConnectLan(host, port, request.connect_password,
                 /*remember_password=*/false,
                 {.background = false,
                  .view_only = effective_view_only,
                  .file_transfer = request.file_transfer,
                  .port_forward = request.port_forward,
                  .remote_app = remote_app});
      if (lan_connecting_) {
        ui_->main->set_lan_key_change("");
        if (remote_app && !request.remote_app.empty()) {
          ui_->pending_cli_remote_app_names[lan_connecting_->key] =
              request.remote_app;
        }
      }
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    ui_->main->set_lan_connecting(lan_connecting_ != nullptr);
    ui_->main->set_lan_message(UiText(lan_error_));
  }
  request.ClearSensitive();
}
#endif

void GuiApplication::SetSessionViewOnly(const std::shared_ptr<RemoteSession>& session, bool view_only) {
  if (controlled_remote_id_ == session->remote_id_ || ui_->gallery_control_id == session->remote_id_ ||
      !gallery_group_control_id_.empty())
    ReleaseControl();
  if (view_only) {
    ReleaseGamepadForSession(session->remote_id_, /*emit_disconnect=*/true);
    session->microphone_restore_pending_ = false;
    if (microphone_target_ == session) StopMicrophone();
    session->clipboard_focused_ = false;
    session->legacy_display_input_.DiscardPending();
    session->port_forward_auto_open_ = false;
    session->port_forward_unsupported_prompt_ = false;
    port_forward_.DetachClientSession(session->remote_id_, /*async_stop=*/false);
    if (ui_) {
      if (auto it = ui_->port_forwarding_windows.find(session->remote_id_);
          it != ui_->port_forwarding_windows.end()) {
        it->second->Hide();
        ui_->port_forwarding_windows.erase(it);
      }
    }
  }
  session->view_only_ = view_only;
  if (view_only) clipboard_.RevokeSessionFileOffers(session->remote_id_);
  session->control_mouse_ = !view_only;
  session->enable_mouse_control_ = !view_only;
  SyncLocalImeState();
}

void GuiApplication::ShowStreamWindow(const std::shared_ptr<RemoteSession>& session) {
  if (!session || session->remote_update_only_.load()) return;
  session->stream_window_open_ = true;
  if (auto* view = FindStreamView(session->remote_id_)) {
    // Let the initial presentation install the display tabs and position the window.
    if (view->position_attempts > 0) return;
    auto& window = view->window->window();
    window.set_minimized(false);
    view->window->show();
#if defined(__APPLE__)
    MacActivateWindow(window.appkit_view());
#elif defined(_WIN32)
    SetForegroundWindow(window.win32_hwnd());
#elif defined(__linux__) && !defined(__OHOS__)
    if (window.wayland_surface()) {
      platform::ActivateWaylandWindow(window.wayland_display(), window.wayland_surface(), {});
    } else {
      if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
      X11ActivateWindow(ui_->x11_focus_display, std::string(view->window->get_session_title()));
    }
#endif
  }
}

#if defined(__APPLE__)
void GuiApplication::ShowWindowForDockReopen() {
  const StreamView* target = nullptr;
  std::uint64_t latest_order = 0;
  for (const auto& [_, view] : ui_->streams) {
    const auto& window = view.window->window();
    if (view.session->closing_ || !view.session->stream_window_open_ ||
        !NativeWindowReady(window) ||
        (!window.is_visible() && !window.is_minimized()))
      continue;

    const auto order = StreamWindowActivationOrder(window.appkit_view());
    if (!target || order > latest_order ||
        (order == latest_order && view.Visible() && !target->Visible())) {
      target = &view;
      latest_order = order;
    }
  }

  if (target) ShowStreamWindow(target->session);
  else ShowMainWindow();
}
#endif

void GuiApplication::CloseDisconnectedSessions() {
  std::vector<std::shared_ptr<RemoteSession>> closed;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, props] : remote_sessions_) {
      if (props && props->remote_close_pending_.exchange(false)) {
        closed.push_back(props);
      }
    }
  }
  // CloseRemoteSession drains transport callbacks and takes the session map
  // lock. Do this on the UI thread, outside both the callback and map lock.
  for (const auto& props : closed) {
    if (props->polling_join_) PollIdJoin(props);
    if (props->join_error_) continue;
    if (props->remote_trust_rejected_) {
      const auto target = props->lan_session_
          ? lan::FormatEndpoint(props->lan_session_->target.address, props->lan_session_->target.port)
          : FormatPeerId(props->remote_id_.c_str());
      if (auto* target_window = ui_->FindWindow(props->wall_managed_))
        (*target_window)->set_untrusted_target(UiText(target));
    }
    const bool preserve_reconnect =
        remote_update_reconnect_.Active() &&
        remote_update_reconnect_.Matches(props->remote_id_);
    if (preserve_reconnect) {
      remote_update_reconnect_.OnDisconnected(std::chrono::steady_clock::now());
    }
    DisconnectSession(props->remote_id_, preserve_reconnect);
  }
}

bool GuiApplication::TryRequestDisconnectLock(StreamView& view) {
  const auto& session = view.session;
  if (!session->peer_ || session->closing_ || session->view_only_ ||
      session->connection_status_ != MiniRtcConnectionConnected ||
      FindRemoteSession(session->remote_id_) != session) return false;
  RemoteAction action{};
  action.type = ControlType::disconnect_lock_request;
  {
    std::lock_guard lock(session->remote_version_mutex_);
    if (session->disconnect_lock_request_.id) return true;
    if (session->lock_on_disconnect_ != false || session->other_controllers_connected_) return false;
    if (++next_disconnect_lock_request_ == 0) ++next_disconnect_lock_request_;
    action.lock_request_id = next_disconnect_lock_request_;
    session->disconnect_lock_request_.Begin(action.lock_request_id);
  }
  view.window->set_disconnect_lock_failed(false);
  view.window->set_disconnect_lock_pending(true);
  const auto message = action.to_json();
  if (MiniRtcSendReliableDataFrame(session->peer_, message.data(), message.size(),
                                   session->control_data_label_.c_str()) != 0) {
    std::lock_guard lock(session->remote_version_mutex_);
    session->disconnect_lock_request_.Complete(action.lock_request_id, false);
  }
  return true;
}

void GuiApplication::DisconnectSession(const std::string& id,
                                       bool preserve_remote_update_reconnect) {
  const auto props = FindRemoteSession(id);
  const std::string remote_id = props ? props->remote_id_ : id;
  if (!preserve_remote_update_reconnect &&
      remote_update_reconnect_.Matches(remote_id)) {
    remote_update_reconnect_.Cancel();
    if (remote_update_reconnect_banner_active_) {
      remote_update_reconnect_banner_active_ = false;
      ui_->main->set_offline_warning("");
    }
  }
  // A user disconnect also cancels work that could reconnect this device.
  // Mark in place: this can run while SyncGallery is iterating the queue.
  for (auto& operation : ui_->batch_operations) {
    if (operation.id == id || (props && operation.id == props->DeviceRecordId())) {
      operation.state = SlintUi::BatchOperation::State::Finished;
      operation.password.reset();
    }
  }
  CancelPendingConnection(remote_id);
  if (ui_->gallery_requested_auth == remote_id)
    ui_->gallery_requested_auth.clear();
  if (ui_->gallery_auth_id == remote_id) {
    ui_->gallery_auth_id.clear();
    show_connection_status_window_ = false;
  }
  if (!props) {
    return;
  }
  if (props->extended_display_only_.load() && !props->closing_ &&
      props->connection_status_.load() == MiniRtcConnectionConnected) {
    StopExtendedDisplay(remote_id);
  }
  ReleaseGamepadForSession(remote_id, /*emit_disconnect=*/true);
  if (controlled_remote_id_ == remote_id || ui_->gallery_control_id == remote_id)
    ReleaseControl();
  else if (!gallery_group_control_id_.empty())
    ReleasePressedInput();
#if defined(_WIN32)
  if (local_ime_remote_id_ == remote_id) {
    if (HWND hwnd = static_cast<HWND>(local_ime_hwnd_); hwnd && IsWindow(hwnd)) {
      CancelLocalImeComposition(hwnd);
      SetLocalImeConfig(hwnd, false, {}, {});
    }
    local_ime_hwnd_ = nullptr;
    local_ime_hwnd_enabled_ = false;
    local_ime_remote_id_.clear();
    SetLocalImeEnabled(false);
    SetLocalImeComposing(false);
  }
#endif
  keyboard_.ReleaseRemotePressedKeys(remote_id, "stream_window_closed");
  CloseRemoteSession(props);
  ResetRemoteSessionResources(props);
  {
    std::unique_lock lock(remote_sessions_mutex_);
    remote_sessions_.erase(remote_id);
  }
  if (connection_dialog_target_ == remote_id) connection_dialog_target_.clear();
}

void GuiApplication::ResetPointerMotion() {
  ui_->pointer_motion = {};
  if (ui_->wall) (*ui_->wall)->global<ui::RemoteCursor>().invoke_reset();
  if (auto* view = FindStreamView(controlled_remote_id_); view && ui_->gallery_control_id.empty()) {
    EndSensitivityCapture(*view);
    view->sensitivity_capture = StreamView::SensitivityCapture::Ready;
    view->sensitivity_motion = {};
    view->window->global<ui::RemoteCursor>().invoke_reset();
  }
}

#ifndef __OHOS__
void GuiApplication::CancelRemoteDrag() {
  FlushPointerMove();
  RemoteAction escape{};
  escape.type = ControlType::keyboard;
  escape.k = {0x1b, 0x01, false, KeyFlag::key_down};
  // Always cancel the remote drag before releasing the mouse, even when
  // the physical Escape key has been remapped or disabled.
  SendRemoteInput(escape, 0, false, {}, KeyboardSource::RemoteCommand);
  escape.k.flag = KeyFlag::key_up;
  SendRemoteInput(escape, 0, false, {}, KeyboardSource::RemoteCommand);
  ReleasePressedMouseButtons();
}

void GuiApplication::CancelFileDrag(StreamView& view, bool escape_pressed) {
  auto drag = std::move(view.file_drag);
  if (!drag || drag->handed_off || !drag->outside || controlled_remote_id_ != view.session->remote_id_ ||
      !ui_->gallery_control_id.empty() || ui_->input_display >= 0 || !ui_->pressed_mouse_buttons.count(1)) return;
  // A timed-out or superseded release might still be a file drag. Escape
  // first so releasing over the last remote folder cannot move the original.
  if ((drag->drop_target.valid() && !drag->paths) || escape_pressed) CancelRemoteDrag();
  else if (drag->drop_target.valid()) ReleasePressedMouseButtons();
}

bool GuiApplication::HandleFileDrag(StreamView& view, int button, int kind, VideoPoint position) {
  using Kind = slint::PointerEventKind;
  const auto event = static_cast<Kind>(kind);
  auto drag = view.file_drag;
  if (!drag) return false;
  if (view.window->get_remote_app_active()) {
    view.file_drag.reset();
    return false;
  }
  if (event == Kind::Down || view.window->get_modal_visible() || view.session->view_only_ ||
      ui_->input_display >= 0 || !ui_->gallery_control_id.empty()) {
    CancelFileDrag(view);
    return false;
  }
  if (drag->drop_target.valid()) return true;
  const bool release = event == Kind::Up && button == static_cast<int>(slint::PointerEventButton::Left);
  if (!release && event != Kind::Move) return false;
  auto& window = view.window->window();
  const auto size = window.size();
  const float y = position.y + view.window->get_video_area_top();
  drag->outside = position.x < 0 || y < 0 || position.x * window.scale_factor() >= size.width ||
                  y * window.scale_factor() >= size.height;
  if (release && !drag->outside) {
    view.file_drag.reset();
    return drag->handed_off;
  }
  if (!drag->requested && (drag->outside ||
      std::hypot(position.x - drag->press.x, position.y - drag->press.y) >= 4)) {
    drag->requested = true;
    const auto session = view.session;
    const std::weak_ptr<StreamView::FileDrag> current = drag;
    if (!transfers_.browser().ReadDragSources(session->remote_id_, drag->origin.first, drag->origin.second,
        [this, session, current](std::vector<std::string> paths) {
          slint::invoke_from_event_loop([this, session, current, paths = std::move(paths)]() mutable {
            const auto drag = current.lock();
            auto* view = FindStreamView(session->remote_id_);
            if (!drag || !view || view->session != session || view->file_drag != drag) return;
            drag->paths = std::move(paths);
            FinishFileDrag(*view);
          });
        })) { view.file_drag.reset(); return false; }
  }
  if (release) {
    const auto point = LocalFilePoint(window, position.x, y);
    if (!point) { view.file_drag.reset(); return drag->handed_off; }
    drag->drop_target = transfers_.browser().CaptureDropTarget(view.session->remote_id_, point->first, point->second);
    drag->release_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  }
  FinishFileDrag(view);
  return drag->handed_off || drag->drop_target.valid();
}

void GuiApplication::FinishFileDrag(StreamView& view) {
  auto drag = view.file_drag;
  if (!drag || !drag->paths) return;
  if (view.session->closing_ || view.session->view_only_ || !view.session->stream_window_open_ ||
      controlled_remote_id_ != view.session->remote_id_ || ui_->input_display >= 0) {
    view.file_drag.reset();
    return;
  }
  if (drag->paths->empty()) { CancelFileDrag(view); return; }
  if (!drag->outside) return;
  // Only cancel a confirmed file drag. An ordinary drag that leaves the
  // window still receives its normal remote button-up.
  if (!drag->handed_off && ui_->pressed_mouse_buttons.count(1)) {
    CancelRemoteDrag();
    drag->handed_off = true;
  }
  if (!drag->handed_off || !drag->drop_target.valid()) return;
  view.file_drag.reset();
  auto error = [this, weak = slint::ComponentWeakHandle(view.window),
                id = view.session->remote_id_, language = localization_language_index_] {
    slint::invoke_from_event_loop([this, weak, id, language] {
      if (exit_ || !ui_) return;
      if (auto target = weak.lock()) {
        const auto message = UiText(localization::Literal(
            "无法发送到此位置，请在文件管理器中选择目标目录。", language));
        if (auto* stream_view = FindStreamView(id);
            stream_view && &*stream_view->window == &**target) {
          stream_view->ShowDropError(message);
        } else {
          (*target)->invoke_show_drop_error(message);
        }
      }
    });
  };
  if (!transfers_.DownloadDrop(view.session->remote_id_, std::move(*drag->paths), std::move(drag->drop_target), error))
    error();
}
#endif

bool GuiApplication::PrepareSensitivityCapture(StreamView& view, VideoPoint local, bool pressed) {
#ifndef __OHOS__
  using Capture = StreamView::SensitivityCapture;
  auto& stream = view.window;
  if (config_center_->GetMouseSensitivityPercent() == 100) return true;
  const auto bounds = view.VideoFrame();
  if (!bounds || view.session->view_only_ || stream->get_fullscreen_transitioning()) return false;
  auto& state = view.sensitivity_capture;
  if (view.WaitingForSensitivityReentry()) {
    if (!bounds->Contains(local)) {
      if (state == Capture::WarpedEdge) return false;
      state = Capture::Ready;
      return false;
    }
    if (state == Capture::WarpedEdge) {
      // A queued move can still carry the coordinates from before the warp.
      constexpr float kReentryInset = 2;
      const auto edge = *view.sensitivity_exit_edge;
      if (!bounds->HasReenteredFrom(local, edge, kReentryInset)) return false;
      auto native = StreamPointerPosition(stream->window());
      if (!native) return false;
      native->y -= stream->get_video_area_top();
      if (!bounds->HasReenteredFrom(*native, edge, kReentryInset) ||
          stream->invoke_is_local_control_area(native->x, native->y)) return false;
      local = *native;
    } else if (!pressed) {
      if (state == Capture::Handoff) state = Capture::HandoffInside;
      return false;
    }
    state = Capture::Ready;
  }
  if (state == Capture::Ready && bounds->Contains(local) &&
      !stream->invoke_is_local_control_area(local.x, local.y)) {
    if (!stream->window().set_relative_mouse_capture(true)) {
      state = Capture::Unavailable;
    } else {
      keyboard_.TakeEscapePress();
      state = Capture::Active;
      view.sensitivity_motion.Start(local, *bounds);
      auto& cursor = stream->global<ui::RemoteCursor>();
      cursor.set_adjusted_y(local.y);
      cursor.set_adjusted_x(local.x);
      cursor.set_outside_video(false);
      stream->set_sensitivity_capture_active(true);
      UpdateRelativeMouseTimer();
    }
  }
#endif
  return true;
}

void GuiApplication::EndSensitivityCapture(StreamView& view, std::optional<VideoPoint> handoff,
                                           std::optional<VideoEdge> edge, bool keep_drag) {
#ifndef __OHOS__
  using Capture = StreamView::SensitivityCapture;
  if (view.sensitivity_capture != Capture::Active) return;
  view.sensitivity_capture = Capture::Handoff;
  if (!keep_drag && ui_->gallery_control_id.empty() && controlled_remote_id_ == view.session->remote_id_)
    ReleasePressedMouseButtons();
  auto& stream = view.window;
  const auto& window = stream->window();
  const auto place_handoff = [&] {
    if (!handoff) return false;
    const auto video_top = stream->get_video_area_top();
    if (edge) {
      if (const auto bounds = view.VideoFrame()) {
        constexpr float kEdgeExitOffset = 4;
        const auto outside = bounds->OffsetFromEdge(view.sensitivity_motion.Position(), *edge,
                                                    kEdgeExitOffset);
        const float pixel = 1 / std::max(1.0f, window.scale_factor());
        const auto inside = bounds->Clamp(bounds->OffsetFromEdge(*handoff, *edge, -pixel));
        // At the outermost display edge, land just inside the frame.
        if (PlaceStreamControlPointer(window, outside.x, video_top + outside.y, true) ||
            PlaceStreamControlPointer(window, inside.x, video_top + inside.y, true)) return true;
      }
    }
    return PlaceStreamControlPointer(window, handoff->x, video_top + handoff->y);
  };
  if (keep_drag) {
    // Relative-mode buttons came from the capture overlay. Transfer the
    // outstanding release to the absolute input surface before hiding it.
    stream->invoke_set_remote_button(slint::PointerEventButton::Left, true);
  } else {
    stream->invoke_reset_pressed_input();
  }
  bool placed = false;
#if defined(__APPLE__)
  // Quartz can place the cursor while it is still disassociated.
  placed = place_handoff();
  window.set_relative_mouse_capture(false);
#else
  // Windows and X11 must remove confinement before moving the hidden cursor.
  window.release_relative_mouse_capture([&] { placed = place_handoff(); });
#endif
  view.sensitivity_exit_edge = placed ? edge : std::nullopt;
  stream->global<ui::RemoteCursor>().invoke_reset();
  stream->set_sensitivity_capture_active(false);
  view.sensitivity_motion = {};
  if (placed) {
    if (edge) {
      view.sensitivity_capture = Capture::WarpedEdge;
    } else if (stream->invoke_is_local_control_area(handoff->x, handoff->y)) {
      view.sensitivity_capture = Capture::Ready;
    }
  }
  UpdateRelativeMouseTimer();
#endif
}

bool GuiApplication::FlushSensitivityCapture(StreamView& view) {
#ifndef __OHOS__
  auto& stream = view.window;
  const auto bounds = view.VideoFrame();
  const int percent = config_center_->GetMouseSensitivityPercent();
  double dx = 0, dy = 0;
  if (!bounds || percent == 100 || !stream->window().take_relative_mouse_motion(dx, dy)) {
    EndSensitivityCapture(view);
    return false;
  }
  if (keyboard_.TakeEscapePress()) {
    CancelFileDrag(view);
    EndSensitivityCapture(view, bounds->Clamp(view.sensitivity_motion.Position()));
    return false;
  }
  const auto previous = view.sensitivity_motion.Position();
  const auto point = view.sensitivity_motion.Move(dx, dy, *bounds, percent);
  if (view.file_drag && (dx || dy))
    HandleFileDrag(view, 0, static_cast<int>(slint::PointerEventKind::Move), point);
  // Keep the remote drag captured until its last button-up has been sent.
  const bool can_handoff = ui_->pressed_mouse_buttons.empty();
  // The toolbar can sit over a black bar. Use the attempted motion only for
  // local hit testing, and keep the displayed and forwarded hotspot in-frame.
  const VideoBounds surface{0, 0, stream->get_video_area_width(), stream->get_video_area_height()};
  const auto toolbar_target = surface.Clamp(view.sensitivity_motion.ProjectedPosition());
  if (can_handoff && stream->invoke_is_local_control_area(toolbar_target.x, toolbar_target.y)) {
    EndSensitivityCapture(view, toolbar_target);
    return false;
  }
  if (point.x != previous.x || point.y != previous.y) {
    auto& cursor = stream->global<ui::RemoteCursor>();
    cursor.set_adjusted_y(point.y);
    cursor.set_adjusted_x(point.x);
    SendPointerInput(static_cast<int>(slint::PointerEventButton::Other),
                     static_cast<int>(slint::PointerEventKind::Move), point.x, point.y, false);
  }
  const auto edge = view.sensitivity_motion.ExitEdge();
  const bool file_drag = view.file_drag && view.file_drag->paths && !view.file_drag->paths->empty();
  if ((can_handoff || file_drag) && edge && !stream->get_fullscreen_enabled()) {
    // Native placement can round to a physical pixel. Stay at least one
    // physical pixel inside the exclusive frame edges.
    const float pixel = 1 / std::max(0.01f, stream->window().scale_factor());
    const VideoPoint target{std::min(point.x, std::max(bounds->left, bounds->right - pixel)),
                            std::min(point.y, std::max(bounds->top, bounds->bottom - pixel))};
    EndSensitivityCapture(view, target, edge, file_drag);
    return false;
  }
#endif
  return true;
}

std::optional<VideoPoint> GuiApplication::MapRemotePointer(
    RemoteSession& session, float x, float y, bool apply_sensitivity,
    bool allow_extrapolation) {
  const auto extrapolate = [](const VideoBounds& bounds,
                              VideoPoint point) -> std::optional<VideoPoint> {
    const float w = bounds.right - bounds.left;
    const float h = bounds.bottom - bounds.top;
    if (!std::isfinite(point.x) || !std::isfinite(point.y) ||
        !std::isfinite(w) || !std::isfinite(h) || w <= 0.0f || h <= 0.0f) {
      return std::nullopt;
    }
    return VideoPoint{
        std::clamp((point.x - bounds.left) / w, -2.0f, 3.0f),
        std::clamp((point.y - bounds.top) / h, -2.0f, 3.0f)};
  };
  const bool gallery = !ui_->gallery_control_id.empty();
  auto* view = FindStreamView(session.remote_id_);
  if (!gallery && !view) return std::nullopt;
  if (gallery && !ui_->wall) return std::nullopt;
  if (!gallery && ui_->input_remote_app_slot >= 1) {
    const auto it = view->remote_app_windows.find(ui_->input_remote_app_slot);
    if (it == view->remote_app_windows.end()) return std::nullopt;
    const auto& window = it->second.window;
    const auto bounds = ContainedVideoBounds(
        window->get_video_area_width(), window->get_video_area_height(),
        window->get_source_width(), window->get_source_height());
    if (!bounds) return std::nullopt;
    const auto normalized = bounds->Normalize({x, y}, window->window().scale_factor());
    if (normalized || !allow_extrapolation) return normalized;
    return extrapolate(*bounds, {x, y});
  }
  if (ui_->input_display >= 0) {
    const auto it = view->display_windows.find(ui_->input_display);
    if (it == view->display_windows.end()) return std::nullopt;
    const auto& window = it->second.window;
    const float display_scale = (std::max)(1.0f, window->window().scale_factor());
    if (window->get_display_scale_factor() != display_scale) {
      window->set_display_scale_factor(display_scale);
    }
    return MapVideoPoint(x, y, window->get_video_area_width(), window->get_video_area_height(),
                         window->get_source_width(), window->get_source_height(),
                         display_scale,
                         NormalizeRenderScaleMode(config_center_->GetRenderScaleMode()));
  }
  const auto width = gallery ? (*ui_->wall)->get_gallery_video_width()
                             : view->window->get_video_area_width();
  const auto height = gallery ? (*ui_->wall)->get_gallery_video_height()
                              : view->window->get_video_area_height();
  std::optional<VideoBounds> bounds;
  if (gallery) {
    std::lock_guard lock(session.video_frame_mutex_);
    bounds = ContainedVideoBounds(width, height, session.video_width_, session.video_height_);
  } else {
    bounds = view->VideoFrame();
  }
  if (!bounds) return std::nullopt;
  const float scale = gallery ? (*ui_->wall)->window().scale_factor()
                              : view->window->window().scale_factor();
  if (!apply_sensitivity) {
    const auto normalized = bounds->Normalize({x, y}, scale);
    if (normalized || !allow_extrapolation) return normalized;
    return extrapolate(*bounds, {x, y});
  }
  if (!gallery && view->sensitivity_capture == StreamView::SensitivityCapture::Active)
    return bounds->Normalize(view->sensitivity_motion.Position(), scale);

  const auto& cursor = gallery ? (*ui_->wall)->global<ui::RemoteCursor>()
                               : view->window->global<ui::RemoteCursor>();
  if (!std::isfinite(width) || !std::isfinite(height) ||
      !(width > 0 && height > 0 && x >= 0 && x < width && y >= 0 && y < height)) {
    cursor.set_adjusted_x(-1);
    cursor.set_outside_video(true);
    if (allow_extrapolation && !gallery) {
      return extrapolate(*bounds, {x, y});
    }
    return std::nullopt;
  }
  const int percent = config_center_->GetMouseSensitivityPercent();
  if (percent != 100) {
    auto& motion = gallery ? ui_->pointer_motion : view->sensitivity_motion;
    if (!cursor.get_adjusted()) {
      if (!bounds->Contains({x, y})) {
        return allow_extrapolation && !gallery ? extrapolate(*bounds, {x, y})
                                               : std::nullopt;
      }
      motion.Start({x, y}, *bounds);
    }
    const auto adjusted = motion.Update({x, y}, *bounds, percent);
    x = adjusted.x;
    y = adjusted.y;
    cursor.set_adjusted_y(y);
    cursor.set_adjusted_x(x);
  }
  const auto point = bounds->Normalize({x, y}, scale);
  cursor.set_outside_video(!point);
  if (!point && allow_extrapolation && !gallery) {
    return extrapolate(*bounds, {x, y});
  }
  // The stream takes over local hover after this callback. Do not send the
  // covered move, press or scroll to the peer.
  if (percent != 100 && !gallery && ui_->pressed_mouse_buttons.empty() &&
      view->window->invoke_is_local_control_area(x, y)) {
    return std::nullopt;
  }
  return point;
}

void GuiApplication::SyncPointerShift(bool shift) {
  if (ui_->gallery_control_id.empty() && !start_keyboard_capturer_) return;
  if (keyboard_capturer_is_started_ && !keyboard_capturer_uses_window_events_) {
    // A native Shift edge may already be queued for the next UI tick.
    devices_.DrainCapturedKeyboardInput();
  } else {
    keyboard_.SyncPointerShift(shift);
  }
}

void GuiApplication::SendAutoMatchResolution(StreamView& view, bool enabled) {
  const auto& props = view.session;
  if (!props || !props->peer_ || props->closing_ || props->view_only_.load() ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return;
  }
  DisplayResolution target{};
  if (enabled) {
    const SDL_DisplayID display =
        window_work_area::DisplayOf(view.window->window());
    if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(display)) {
      target = ComputeLocalMatchResolution(mode->w, mode->h,
                                           mode->pixel_density);
    }
    if (!ValidDisplayResolution(target)) {
      std::lock_guard lock(props->display_resolution_mutex_);
      props->auto_match_resolution_pending_ = false;
      props->auto_match_resolution_request_tick_ = 0;
      props->auto_match_resolution_failed_ = true;
      props->auto_match_resolution_reason_ = "local_display_unavailable";
      props->auto_match_resolution_retry_.OnFailure(
          props->auto_match_resolution_reason_,
          props->auto_match_resolution_host_info_gen_, false, SDL_GetTicks());
      return;
    }
  }
  RemoteAction action{};
  action.type = ControlType::auto_match_resolution_command;
  action.amr = {};
  action.amr.enabled = enabled;
  action.amr.target_width = target.width;
  action.amr.target_height = target.height;
  action.amr.allow_virtual_display = enabled;
  {
    std::lock_guard lock(props->display_resolution_mutex_);
    if (!props->auto_match_resolution_supported_) return;
    if (++props->auto_match_resolution_request_id_ == 0) {
      ++props->auto_match_resolution_request_id_;
    }
    action.amr.request_id = props->auto_match_resolution_request_id_;
    props->auto_match_resolution_pending_ = true;
    props->auto_match_resolution_request_tick_ = SDL_GetTicks();
    props->auto_match_resolution_failed_ = false;
    props->auto_match_resolution_reason_.clear();
  }
  const auto message = action.to_json();
  if (message.empty()) {
    std::lock_guard lock(props->display_resolution_mutex_);
    if (props->auto_match_resolution_request_id_ == action.amr.request_id) {
      props->auto_match_resolution_pending_ = false;
      props->auto_match_resolution_request_tick_ = 0;
      props->auto_match_resolution_failed_ = true;
      props->auto_match_resolution_reason_ = "send_failed";
      props->auto_match_resolution_retry_.OnFailure(
          props->auto_match_resolution_reason_,
          props->auto_match_resolution_host_info_gen_, false, SDL_GetTicks());
    }
    return;
  }
  const int ret = MiniRtcSendReliableDataFrame(
      props->peer_, message.data(), message.size(),
      props->control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Auto-match resolution command send failed, ret={}", ret);
    std::lock_guard lock(props->display_resolution_mutex_);
    if (props->auto_match_resolution_request_id_ == action.amr.request_id) {
      props->auto_match_resolution_pending_ = false;
      props->auto_match_resolution_request_tick_ = 0;
      props->auto_match_resolution_failed_ = true;
      props->auto_match_resolution_reason_ = "send_failed";
      props->auto_match_resolution_retry_.OnFailure(
          props->auto_match_resolution_reason_,
          props->auto_match_resolution_host_info_gen_, false, SDL_GetTicks());
    }
  }
}

void GuiApplication::SendDisplayDpiQuery(
    const std::shared_ptr<RemoteSession>& props, int display_id) {
  if (!props || !props->peer_ || props->closing_ ||
      props->connection_status_.load() != MiniRtcConnectionConnected ||
      display_id < 0 || display_id >= kMaxResolutionDisplays) {
    return;
  }
  RemoteAction action{};
  action.type = ControlType::display_dpi_command;
  action.display_dpi_cmd.action = DisplayDpiCommandAction::query;
  action.display_dpi_cmd.display_id = display_id;
  action.display_dpi_cmd.request_id = 0;
  const auto message = action.to_json();
  if (message.empty()) return;
  MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                               props->control_data_label_.c_str());
}

void GuiApplication::SendDisplayDpiChange(StreamView& view,
                                          int target_dpi_percent) {
  const auto& props = view.session;
  if (!props || !props->peer_ || props->closing_ || props->view_only_.load() ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return;
  }
  if (target_dpi_percent < kMinWireDisplayDpiPercent ||
      target_dpi_percent > kMaxWireDisplayDpiPercent) {
    return;
  }
  const int display_id = props->selected_display_.load();
  RemoteAction action{};
  action.type = ControlType::display_dpi_command;
  action.display_dpi_cmd.action = DisplayDpiCommandAction::set;
  action.display_dpi_cmd.display_id = display_id;
  action.display_dpi_cmd.display_key = view.dpi_choice_key;
  action.display_dpi_cmd.dpi_percent = target_dpi_percent;
  {
    std::lock_guard lock(props->display_resolution_mutex_);
    auto it = props->remote_dpi_by_display_.find(display_id);
    if (it == props->remote_dpi_by_display_.end() || !it->second.supported ||
        it->second.pending_request_id != 0 ||
        it->second.current_dpi_percent == target_dpi_percent) {
      return;
    }
    if (++props->next_display_dpi_request_id_ == 0) {
      ++props->next_display_dpi_request_id_;
    }
    action.display_dpi_cmd.request_id = props->next_display_dpi_request_id_;
    it->second.pending_request_id = action.display_dpi_cmd.request_id;
    it->second.pending_request_tick = SDL_GetTicks();
    it->second.failed = false;
    it->second.reason.clear();
  }
  const auto message = action.to_json();
  if (message.empty()) return;
  const int ret = MiniRtcSendReliableDataFrame(
      props->peer_, message.data(), message.size(),
      props->control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Display DPI command send failed: slot={} target={}% ret={}",
             display_id, target_dpi_percent, ret);
    std::lock_guard lock(props->display_resolution_mutex_);
    auto it = props->remote_dpi_by_display_.find(display_id);
    if (it != props->remote_dpi_by_display_.end() &&
        it->second.pending_request_id == action.display_dpi_cmd.request_id) {
      it->second.pending_request_id = 0;
      it->second.pending_request_tick = 0;
      it->second.failed = true;
      it->second.reason = "send_failed";
    }
  }
}

void GuiApplication::SendRemoteUpdateCommand(StreamView& view,
                                             RemoteUpdateAction command_action) {
  const auto& props = view.session;
  if (!props || !props->peer_ || props->closing_ || props->view_only_.load() ||
      props->used_temporary_password_ ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return;
  }
  RemoteAction action{};
  action.type = ControlType::remote_update_command;
  action.remote_update_cmd.action = command_action;
  {
    std::lock_guard lock(props->remote_update_mutex_);
    if (!props->remote_update_supported_) return;
    if (++props->next_remote_update_request_id_ == 0) {
      ++props->next_remote_update_request_id_;
    }
    action.remote_update_cmd.request_id = props->next_remote_update_request_id_;
    props->active_remote_update_request_id_ =
        action.remote_update_cmd.request_id;
    props->remote_update_stage_ = RemoteUpdateStage::checking;
    props->remote_update_download_percent_ = 0;
    props->remote_update_reason_.clear();
  }
  const auto message = action.to_json();
  if (message.empty()) return;
  const int ret = MiniRtcSendReliableDataFrame(
      props->peer_, message.data(), message.size(),
      props->control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Remote update command send failed: action={} ret={}",
             RemoteUpdateActionName(command_action), ret);
    std::lock_guard lock(props->remote_update_mutex_);
    if (props->active_remote_update_request_id_ ==
        action.remote_update_cmd.request_id) {
      props->remote_update_stage_ = RemoteUpdateStage::failed;
      props->remote_update_reason_ = "send_failed";
    }
  }
}

#if CROSSDESK_HAS_UPDATER
namespace {
RemoteUpdateStage MapUpdaterStateToWireStage(updater::RemoteUpdateState state) {
  switch (state) {
    case updater::RemoteUpdateState::Idle: return RemoteUpdateStage::idle;
    case updater::RemoteUpdateState::Checking: return RemoteUpdateStage::checking;
    case updater::RemoteUpdateState::UpToDate: return RemoteUpdateStage::up_to_date;
    case updater::RemoteUpdateState::Available: return RemoteUpdateStage::available;
    case updater::RemoteUpdateState::Downloading: return RemoteUpdateStage::downloading;
    case updater::RemoteUpdateState::Verifying: return RemoteUpdateStage::verifying;
    case updater::RemoteUpdateState::ReadyForAuth: return RemoteUpdateStage::ready_for_auth;
    case updater::RemoteUpdateState::Installing: return RemoteUpdateStage::installing;
    case updater::RemoteUpdateState::Restarting: return RemoteUpdateStage::restarting;
    case updater::RemoteUpdateState::Failed: return RemoteUpdateStage::failed;
    default: return RemoteUpdateStage::failed;
  }
}
}  // namespace

void GuiApplication::BroadcastHostRemoteUpdateSnapshot(
    const updater::RemoteUpdateSnapshot& snap) {
  const auto stage = MapUpdaterStateToWireStage(snap.state);
  if (stage == RemoteUpdateStage::downloading &&
      stage == host_remote_update_last_stage_ &&
      snap.progress > 0 && snap.progress < 100 &&
      host_remote_update_last_progress_ >= 0 &&
      std::abs(snap.progress - host_remote_update_last_progress_) < 2) {
    return;
  }
  host_remote_update_last_stage_ = stage;
  host_remote_update_last_progress_ = snap.progress;

  RemoteUpdateStatus status{};
  status.stage = stage;
  status.request_id = host_remote_update_request_id_;
  status.latest_version = snap.target_version;
  status.download_percent = (std::clamp)(snap.progress, 0, 100);
  status.estimated_restart_seconds =
      (std::clamp)(snap.estimated_restart_seconds, 0,
                   kMaxWireEstimatedRestartSeconds);
  status.silent_capable = snap.silent_capable;
  status.requires_local_auth = snap.requires_local_auth;
  status.reason = !snap.error_code.empty() ? snap.error_code : snap.reason;

  const auto controllers = ConnectedControllers();
  if (stage == RemoteUpdateStage::restarting) {
    for (const auto& id : controllers) {
      if (!UsesHostMirror(id) && IsAuthorizedController(id)) {
        RemoteUpdateStatus notify = status;
        if (id != host_remote_update_requester_id_) notify.request_id = 0;
        SendRemoteUpdateStatus(id, notify);
      }
    }
    if (updater_) updater_->AcknowledgeRemoteRestart();
  } else if (!host_remote_update_requester_id_.empty()) {
    const bool still_connected =
        std::find(controllers.begin(), controllers.end(),
                  host_remote_update_requester_id_) != controllers.end();
    if (still_connected && IsAuthorizedController(host_remote_update_requester_id_)) {
      SendRemoteUpdateStatus(host_remote_update_requester_id_, status);
    }
  }
}
#endif

void GuiApplication::HandleHostRemoteUpdateCommands() {
  for (size_t budget = 8; budget > 0; --budget) {
    PendingRemoteUpdateCommand item;
    {
      std::lock_guard lock(remote_update_commands_mutex_);
      if (remote_update_commands_.empty()) break;
      item = std::move(remote_update_commands_.front());
      remote_update_commands_.pop_front();
    }
    const auto source = item.source.lock();
    const bool active =
        !stopping_ && source && source->IsActive() &&
        source == ControllerEvents(item.remote_id) &&
        IsAuthorizedController(item.remote_id) &&
        !UsesHostMirror(item.remote_id);
    if (!active) continue;

    const auto caps = QueryHostRemoteUpdateCapabilities();
    if (!caps.supported) {
      RemoteUpdateStatus denied{};
      denied.stage = RemoteUpdateStage::failed;
      denied.request_id = item.command.request_id;
      denied.silent_capable = false;
      denied.requires_local_auth = false;
      denied.reason = caps.reason.empty() ? "unsupported" : caps.reason;
      SendRemoteUpdateStatus(item.remote_id, denied);
      continue;
    }

#if CROSSDESK_HAS_UPDATER
    if (!updater_) {
      RemoteUpdateStatus denied{};
      denied.stage = RemoteUpdateStage::failed;
      denied.request_id = item.command.request_id;
      denied.reason = "updater_unavailable";
      SendRemoteUpdateStatus(item.remote_id, denied);
      continue;
    }
    updater::RemoteUpdateRequest req{};
    req.check_only = (item.command.action == RemoteUpdateAction::check_only);
    req.mirror = config_center_->GetUpdateMirror();
    req.preferred_mirror =
        update_checker_ ? update_checker_->last_effective_mirror() : std::nullopt;
    req.proxy = config_center_->GetUpdateProxy();
    req.auto_launch_auth_install = !unattended_host_;

    const std::string prev_requester = host_remote_update_requester_id_;
    const uint32_t prev_req_id = host_remote_update_request_id_;
    host_remote_update_requester_id_ = item.remote_id;
    host_remote_update_request_id_ = item.command.request_id;
    host_remote_update_last_progress_ = -1;
    host_remote_update_last_stage_ = RemoteUpdateStage::idle;
    if (!updater_->TriggerRemoteUpdate(req)) {
      host_remote_update_requester_id_ = prev_requester;
      host_remote_update_request_id_ = prev_req_id;
      const auto current = updater_->RemoteSnapshot();
      RemoteUpdateStatus reply{};
      reply.stage = RemoteUpdateStage::failed;
      reply.request_id = item.command.request_id;
      reply.latest_version = current.target_version;
      reply.download_percent = (std::clamp)(current.progress, 0, 100);
      reply.silent_capable = caps.silent_capable;
      reply.requires_local_auth = caps.requires_local_auth;
      const bool already_busy =
          updater_->remote_update_active() || updater_->busy() ||
          updater_->state() == updater::Controller::State::Ready;
      reply.reason = already_busy
                         ? "already_running"
                         : !current.error_code.empty() ? current.error_code
                                                       : "rejected";
      SendRemoteUpdateStatus(item.remote_id, reply);
    }
#else
    RemoteUpdateStatus denied{};
    denied.stage = RemoteUpdateStage::failed;
    denied.request_id = item.command.request_id;
    denied.reason = "unsupported_build";
    SendRemoteUpdateStatus(item.remote_id, denied);
#endif
  }
}

void GuiApplication::TickRemoteUpdateReconnect() {
  if (!remote_update_reconnect_.Active()) return;
  const auto now = std::chrono::steady_clock::now();
  const auto& target = remote_update_reconnect_.target();
  auto props = FindRemoteSession(target.remote_id);
  if (!props && target.is_lan && !target.lan_address.empty()) {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, candidate] : remote_sessions_) {
      if (candidate && candidate->lan_session_ &&
          candidate->lan_session_->target.address == target.lan_address &&
          candidate->lan_session_->target.port == target.lan_port) {
        props = candidate;
        break;
      }
    }
    if (props) {
      remote_update_reconnect_.UpdateSessionId(props->remote_id_);
    }
  }
  const int lang = localization_language_index_;
  auto replace_placeholder = [](std::string text, const char* token,
                                const std::string& val) {
    if (const auto pos = text.find(token); pos != std::string::npos) {
      text.replace(pos, std::strlen(token), val);
    }
    return text;
  };

  if (props) {
    const auto status = props->connection_status_.load();
    if (status == MiniRtcConnectionConnected && !props->closing_) {
      bool host_info_ready = false;
      std::string current_ver;
      {
        std::lock_guard lock(props->remote_version_mutex_);
        host_info_ready = props->remote_host_info_received_;
        current_ver = props->remote_app_version_;
      }
      {
        std::lock_guard lock(props->remote_update_mutex_);
        if (!props->remote_update_current_version_.empty()) {
          current_ver = props->remote_update_current_version_;
        }
      }
      if (host_info_ready && remote_update_reconnect_.GetSnapshot(now).attempts > 0) {
        const bool was_headless = target.remote_update_only;
        const std::string completed_id = props->remote_id_;
        const auto phase =
            remote_update_reconnect_.OnReconnectedWithVersion(current_ver);
        remote_update_completed_remote_id_ = completed_id;
        remote_update_completed_until_ = now + std::chrono::seconds(12);
        if (phase == RemoteUpdateReconnectTracker::Phase::Succeeded) {
          remote_update_completed_succeeded_ = true;
          remote_update_completed_failed_ = false;
          remote_update_completed_message_ = replace_placeholder(
              localization::Literal("被控端已成功升级至 v{0}！", lang),
              "{0}", current_ver);
        } else {
          remote_update_completed_succeeded_ = false;
          remote_update_completed_failed_ = true;
          remote_update_completed_message_ = !current_ver.empty()
              ? replace_placeholder(
                    localization::Literal(
                        "已重新连接，被控端当前版本仍为 v{0}。", lang),
                    "{0}", current_ver)
              : localization::Literal("已重新连接至被控端。", lang);
        }
        if (ui_ && ui_->home_remote_update.open &&
            (ui_->home_remote_update.waiting_reconnect ||
             ui_->home_remote_update.session_id == completed_id)) {
          auto& hru = ui_->home_remote_update;
          hru.waiting_reconnect = false;
          hru.confirmed_version = current_ver;
          if (!current_ver.empty()) hru.current_version = current_ver;
          if (phase == RemoteUpdateReconnectTracker::Phase::Succeeded) {
            hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Succeeded;
            hru.error_message.clear();
          } else {
            hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Failed;
            hru.error_message = remote_update_completed_message_;
          }
        }
        if (was_headless && props->remote_update_only_.load()) {
          CloseHeadlessRemoteUpdateSession(completed_id);
        }
        if (remote_update_reconnect_banner_active_) {
          remote_update_reconnect_banner_active_ = false;
          ui_->main->set_offline_warning("");
        }
        return;
      }
    } else if (props->closing_ || props->join_error_ != nullptr ||
               status == MiniRtcConnectionDisconnected ||
               status == MiniRtcConnectionFailed ||
               status == MiniRtcConnectionClosed ||
               status == MiniRtcConnectionNoSuchTransmissionId ||
               status == MiniRtcConnectionRemoteUnavailable ||
               status == MiniRtcConnectionProxyRelayUnavailable) {
      const std::string failed_id = props->remote_id_;
      remote_update_reconnect_.OnDisconnected(now);
      DisconnectSession(failed_id,
                        /*preserve_remote_update_reconnect=*/true);
      if (connection_dialog_target_.empty() ||
          connection_dialog_target_ == failed_id) {
        show_connection_status_window_ = false;
      }
    }
  } else {
    if (remote_update_reconnect_.GetSnapshot(now).attempt_in_flight) {
      remote_update_reconnect_.OnAttemptFailed(now);
    }
    if (remote_update_reconnect_.PollShouldAttempt(now)) {
      RemoteSession::StartMode mode{};
      mode.background = target.background;
      mode.view_only = target.view_only;
      mode.load_saved_password = target.password.empty();
      mode.remote_app = target.remote_app;
      mode.remote_update = target.remote_update_only;
      LOG_INFO("Remote update auto-reconnect attempt={} target={} headless={}",
               remote_update_reconnect_.GetSnapshot(now).attempts,
               target.remote_id, target.remote_update_only);
      if (target.is_lan && !target.lan_address.empty()) {
        ConnectLan(target.lan_address, target.lan_port, target.password,
                   target.remember_password, mode);
        if (lan_connecting_ && !lan_connecting_->key.empty()) {
          remote_update_reconnect_.UpdateSessionId(lan_connecting_->key);
          if (ui_ && ui_->home_remote_update.open &&
              ui_->home_remote_update.waiting_reconnect) {
            ui_->home_remote_update.session_id = lan_connecting_->key;
          }
        }
      } else {
        ConnectTo(target.remote_id, target.password.c_str(),
                  target.remember_password, /*bypass_presence_check=*/true,
                  mode);
        if (connection_dialog_target_ == target.remote_id) {
          const auto new_props = FindRemoteSession(target.remote_id);
          const bool password_required =
              new_props &&
              new_props->connection_auth_.Get().password_required;
          if (!password_required) {
            show_connection_status_window_ = false;
          }
        }
      }
    }
  }

  const auto snap = remote_update_reconnect_.GetSnapshot(now);
  const bool handled_by_home_dialog =
      ui_ && ui_->home_remote_update.open &&
      (snap.remote_update_only || ui_->home_remote_update.waiting_reconnect);
  if (snap.phase == RemoteUpdateReconnectTracker::Phase::TimedOut) {
    const std::string timeout_msg = localization::Literal(
        "等待被控端重启超时，请稍后手动重连。", lang);
    if (handled_by_home_dialog) {
      ui_->home_remote_update.waiting_reconnect = false;
      ui_->home_remote_update.phase =
          SlintUi::HomeRemoteUpdateState::Phase::Failed;
      ui_->home_remote_update.error_message = timeout_msg;
    } else {
      remote_update_reconnect_banner_active_ = true;
      ui_->main->set_offline_warning(UiText(timeout_msg));
    }
    remote_update_reconnect_.Cancel();
    return;
  }

  const std::string active_id = remote_update_reconnect_.target().remote_id;
  if (remote_update_reconnect_.Active() && !FindStreamView(active_id) &&
      !handled_by_home_dialog) {
    remote_update_reconnect_banner_active_ = true;
    ui_->main->set_offline_warning(UiText(replace_placeholder(
        localization::Literal("被控端正在升级并重启，等待自动重连… ({0}s)", lang),
        "{0}", std::to_string(snap.remaining_seconds))));
  } else if (remote_update_reconnect_banner_active_ &&
             (FindStreamView(active_id) || handled_by_home_dialog)) {
    remote_update_reconnect_banner_active_ = false;
    ui_->main->set_offline_warning("");
  }
}

namespace {

std::string ReplacePlaceholderToken(std::string text, const char* token,
                                    const std::string& val) {
  if (const auto pos = text.find(token); pos != std::string::npos) {
    text.replace(pos, std::strlen(token), val);
  }
  return text;
}

std::string FormatHomeRemoteUpdateReason(const std::string& reason, int lang) {
  if (reason == "remote_update_disabled") {
    return localization::Literal("被控端已禁止远程升级。", lang);
  }
  if (reason == "portable_build") {
    return localization::Literal("绿色便携版暂不支持远程自动升级。", lang);
  }
  if (reason == "non_interactive_elevation") {
    return localization::Literal("无图形授权环境暂不支持远程升级。", lang);
  }
  if (reason == "already_running") {
    return localization::Literal("被控端已有升级任务正在进行中。", lang);
  }
  if (reason == "unauthorized_session" ||
      reason == "temporary_password_not_allowed") {
    return localization::Literal(
        "当前会话未获远程升级授权，请重试或打开远控桌面。", lang);
  }
  if (reason == "unsupported" || reason == "unsupported_build" ||
      reason == "updater_unavailable") {
    return localization::Literal(
        "当前被控端版本暂不支持远程自动升级，请升级至最新版被控端或手动更新。",
        lang);
  }
  if (reason == "lan_unavailable") {
    return localization::Literal("局域网直连暂不可用，请检查网络设置。", lang);
  }
  if (reason == "lan_busy") {
    return localization::Literal("正在建立另一条局域网连接，请稍后重试。", lang);
  }
  if (!reason.empty()) {
    return ReplacePlaceholderToken(
        localization::Literal("远程升级失败：{0}", lang), "{0}", reason);
  }
  return localization::Literal("远程升级失败，请稍后重试。", lang);
}

std::string FormatExtendedDisplayReason(const std::string& reason, int lang) {
  if (reason == kExtendedDisplayReasonUnsupported) {
    return localization::Literal(
        "远端宿主机暂不支持拓展屏模式（目前仅支持 Windows 宿主机）。", lang);
  }
  if (reason == kExtendedDisplayReasonDriverMissing) {
    return localization::Literal(
        "Windows 宿主机尚未安装虚拟显示器驱动（usbmmidd）。", lang);
  }
  if (reason == kExtendedDisplayReasonPackageMissing) {
    return localization::Literal(
        "Windows 宿主机安装包缺少虚拟显示器驱动组件，请重新安装最新版 CrossDeck。",
        lang);
  }
  if (reason == kExtendedDisplayReasonRequiresElevation) {
    return localization::Literal(
        "宿主机当前缺少管理员权限或系统服务，无法直接创建/安装虚拟拓展屏。",
        lang);
  }
  if (reason == kExtendedDisplayReasonPrivacyActive) {
    return localization::Literal(
        "宿主机当前已开启隐私屏，无法同时启用拓展屏模式。", lang);
  }
  if (reason == kExtendedDisplayReasonLimitReached) {
    return localization::Literal("宿主机已达到拓展屏数量上限。", lang);
  }
  if (reason == kExtendedDisplayReasonInvalidParams) {
    return localization::Literal(
        "拓展屏分辨率或刷新率参数不受宿主机支持。", lang);
  }
  if (reason == kExtendedDisplayReasonTopologyFailed) {
    return localization::Literal(
        "宿主机应用虚拟拓展屏布局失败，请重试或检查显示设置。", lang);
  }
  if (reason == kExtendedDisplayReasonProvisionFailed) {
    return localization::Literal(
        "宿主机创建虚拟拓展屏失败，请重试。", lang);
  }
  if (reason == kExtendedDisplayReasonReleaseFailed) {
    return localization::Literal("宿主机释放虚拟拓展屏失败。", lang);
  }
  if (reason == kExtendedDisplayReasonSessionUnauthorized) {
    return localization::Literal("当前会话未获得拓展屏操作授权。", lang);
  }
  if (reason == kExtendedDisplayReasonBusy) {
    return localization::Literal(
        "宿主机正在处理另一项显示变更，请稍后重试。", lang);
  }
  if (reason == kExtendedDisplayReasonRebootRequired) {
    return localization::Literal(
        "虚拟显示器驱动安装完成，请在 Windows 宿主机重启后再连接拓展屏。",
        lang);
  }
  if (!reason.empty()) {
    return ReplacePlaceholderToken(
        localization::Literal("拓展屏操作失败：{0}", lang), "{0}", reason);
  }
  return localization::Literal("拓展屏启动失败，请重试。", lang);
}

bool IsDesktopPlatformForRemoteUpdate(HostPlatform platform) noexcept {
  return platform != HostPlatform::Android && platform != HostPlatform::IOS &&
         platform != HostPlatform::HarmonyOS;
}

}  // namespace

void GuiApplication::StartHomeRemoteUpdate(const std::string& remote_id) {
  if (!ui_ || server_switching_ || remote_id.empty()) return;
  if (ui_->home_remote_update.open) {
    DismissHomeRemoteUpdate(false);
  }
  const int lang = localization_language_index_;
  bool is_lan = remote_id.rfind("lan-", 0) == 0;
  std::string lan_address;
  unsigned lan_port = 0;
  std::string display_name;
  HostPlatform platform = HostPlatform::Unknown;
  for (const auto& [_, recent] : recent_connections_) {
    if (recent.remote_id == remote_id && recent.controller_id.empty()) {
      display_name = settings_.RecentConnectionDisplayName(recent);
      platform = recent.platform;
      if (!recent.lan.address.empty() && recent.lan.port > 0) {
        is_lan = true;
        lan_address = recent.lan.address;
        lan_port = recent.lan.port;
      }
      break;
    }
  }
  if (display_name.empty()) {
    display_name = is_lan && !lan_address.empty()
        ? lan::FormatEndpoint(lan_address, lan_port)
        : FormatPeerId(remote_id.c_str());
  }

  auto& hru = ui_->home_remote_update;
  hru = {};
  hru.open = true;
  hru.target_id = remote_id;
  hru.device_name = display_name;
  hru.is_lan = is_lan;
  hru.lan_address = lan_address;
  hru.lan_port = lan_port;
  hru.started_at = std::chrono::steady_clock::now();

  if (!IsDesktopPlatformForRemoteUpdate(platform)) {
    hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Failed;
    hru.error_message = localization::Literal(
        "远程升级仅支持 Windows、macOS 与 Linux 桌面被控端。", lang);
    SyncHomeRemoteUpdateDialog();
    return;
  }

  if (!is_lan && !IdConnectionsAllowed()) {
    hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Failed;
    hru.error_message = localization::ip_only_id_disabled[lang];
    SyncHomeRemoteUpdateDialog();
    return;
  }

  const auto res = OpenHeadlessRemoteUpdateSession(
      remote_id, {}, false, is_lan, lan_address, lan_port);
  if (res.ok) {
    hru.session_id = res.session_id;
    hru.reused_existing_session = res.reused_existing_session;
    hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Connecting;
  } else if (is_lan && res.error == "password_required") {
    hru.awaiting_lan_password = true;
    hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Connecting;
    ui_->main->invoke_request_lan_remote_update(
        UiText(lan::FormatEndpoint(lan_address, lan_port)), "", false);
  } else {
    hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Failed;
    hru.error_message = FormatHomeRemoteUpdateReason(res.error, lang);
  }
  SyncHomeRemoteUpdateDialog();
}

void GuiApplication::RetryHomeRemoteUpdate() {
  if (!ui_ || !ui_->home_remote_update.open) return;
  const std::string target_id = ui_->home_remote_update.target_id;
  if (target_id.empty()) return;
  auto& hru = ui_->home_remote_update;
  if (!hru.session_id.empty()) {
    const auto snap = GetRemoteUpdateSessionSnapshot(hru.session_id);
    if (snap.connected && snap.host_info_received &&
        snap.remote_update_supported) {
      hru.legacy_local_result = false;
      hru.check_sent = true;
      hru.error_message.clear();
      hru.progress = -1;
      hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Checking;
      if (!SendRemoteUpdateCommandToSession(hru.session_id,
                                            RemoteUpdateAction::check_only)) {
        hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Failed;
        hru.error_message = localization::Literal(
            "发送更新检查指令失败，请重试。", localization_language_index_);
      }
      SyncHomeRemoteUpdateDialog();
      return;
    }
  }
  StartHomeRemoteUpdate(target_id);
}

void GuiApplication::TriggerHomeRemoteUpdateUpgrade() {
  if (!ui_ || !ui_->home_remote_update.open) return;
  auto& hru = ui_->home_remote_update;
  if (hru.session_id.empty()) return;
  hru.legacy_local_result = false;
  hru.check_sent = true;
  hru.error_message.clear();
  hru.progress = -1;
  hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Checking;
  if (!SendRemoteUpdateCommandToSession(hru.session_id,
                                        RemoteUpdateAction::start_upgrade)) {
    hru.phase = SlintUi::HomeRemoteUpdateState::Phase::Failed;
    hru.progress = -1;
    hru.error_message = localization::Literal(
        "远程升级失败，请稍后重试。", localization_language_index_);
  }
  SyncHomeRemoteUpdateDialog();
}

void GuiApplication::PromoteHomeRemoteUpdateToDesktop() {
  if (!ui_ || !ui_->home_remote_update.open) return;
  const std::string session_id = ui_->home_remote_update.session_id;
  if (session_id.empty()) return;
  auto props = FindRemoteSession(session_id);
  DismissHomeRemoteUpdate(/*keep_session=*/true);
  if (props && !props->closing_) {
    PromoteSessionToDesktop(props);
  }
}

void GuiApplication::DismissHomeRemoteUpdate(bool keep_session) {
  if (!ui_) return;
  auto& hru = ui_->home_remote_update;
  if (!keep_session) {
    if (hru.waiting_reconnect && remote_update_reconnect_.Active() &&
        remote_update_reconnect_.target().remote_update_only) {
      remote_update_reconnect_.Cancel();
    }
    if (hru.awaiting_lan_password) {
      if (lan_ && lan_connecting_) lan_->Close(lan_connecting_);
      lan_connecting_.reset();
      ui_->main->set_lan_connecting(false);
      ui_->main->set_lan_open(false);
    }
    if (!hru.reused_existing_session && !hru.session_id.empty()) {
      CloseHeadlessRemoteUpdateSession(hru.session_id);
      if (connection_dialog_target_ == hru.session_id) {
        show_connection_status_window_ = false;
      }
    }
  }
  hru = {};
  ui_->main->set_home_remote_update_open(false);
}

void GuiApplication::SyncHomeRemoteUpdateDialog() {
  if (!ui_) return;
  auto& hru = ui_->home_remote_update;
  if (!hru.open) {
    if (ui_->main->get_home_remote_update_open()) {
      ui_->main->set_home_remote_update_open(false);
    }
    return;
  }

  using Phase = SlintUi::HomeRemoteUpdateState::Phase;
  const int lang = localization_language_index_;
  const auto now = std::chrono::steady_clock::now();

  if (hru.awaiting_lan_password) {
    if (!ui_->main->get_lan_open() && !lan_connecting_ &&
        hru.session_id.empty()) {
      DismissHomeRemoteUpdate(false);
      return;
    }
  } else if (hru.waiting_reconnect) {
    if (remote_update_reconnect_.Active()) {
      hru.phase = Phase::VerifyingReconnect;
      hru.progress = -1;
    } else if (hru.phase != Phase::Succeeded && hru.phase != Phase::Failed) {
      hru.waiting_reconnect = false;
      if (remote_update_completed_succeeded_ &&
          remote_update_completed_remote_id_ == hru.session_id) {
        hru.phase = Phase::Succeeded;
        hru.error_message.clear();
      } else if (!remote_update_completed_message_.empty() &&
                 remote_update_completed_remote_id_ == hru.session_id) {
        hru.phase = Phase::Failed;
        hru.error_message = remote_update_completed_message_;
      } else {
        hru.phase = Phase::Failed;
        hru.error_message = localization::Literal(
            "等待被控端重启超时，请稍后手动重连。", lang);
      }
    }
  } else if (!hru.session_id.empty() && hru.phase != Phase::Succeeded &&
             hru.phase != Phase::Failed) {
    RemoteUpdateReconnectTracker::Target restart_target{};
    if (ConsumeRemoteUpdateRestartPending(hru.session_id, &restart_target)) {
      const auto pre_snap = GetRemoteUpdateSessionSnapshot(hru.session_id);
      if (!restart_target.previous_version.empty()) {
        hru.current_version = restart_target.previous_version;
      }
      if (!restart_target.expected_version.empty()) {
        hru.latest_version = restart_target.expected_version;
      }
      remote_update_reconnect_.Begin(std::move(restart_target), now);
      hru.waiting_reconnect = true;
      hru.phase = Phase::Restarting;
      hru.progress = -1;
      if (pre_snap.remote_update_only && pre_snap.legacy_downgraded) {
        remote_update_reconnect_.OnDisconnected(now);
        DisconnectSession(hru.session_id,
                          /*preserve_remote_update_reconnect=*/true);
      }
    } else {
      const auto snap = GetRemoteUpdateSessionSnapshot(hru.session_id);
      if (snap.session_exists && !snap.closing &&
          snap.connection_status == MiniRtcConnectionConnected &&
          !snap.connection_established) {
        if (hru.handshake_started_at == std::chrono::steady_clock::time_point{}) {
          hru.handshake_started_at = now;
        }
      } else {
        hru.handshake_started_at = {};
      }
      const bool pending_cleanup = pending_reconnects_.count(hru.session_id) > 0;
      const bool lan_connecting_active =
          hru.is_lan && lan_connecting_ && !lan_connecting_->closing;
      HomeRemoteUpdateConnectionState conn_state{};
      conn_state.session_exists = snap.session_exists;
      conn_state.closing = snap.closing;
      conn_state.established = snap.connection_established;
      conn_state.pending_cleanup = pending_cleanup;
      conn_state.lan_connecting = lan_connecting_active;
      conn_state.auth_in_progress = snap.auth_in_progress;
      conn_state.elapsed_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              now - hru.started_at)
              .count();
      conn_state.handshake_elapsed_ms =
          hru.handshake_started_at != std::chrono::steady_clock::time_point{}
              ? std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - hru.handshake_started_at)
                    .count()
              : 0;
      conn_state.status =
          ToHomeRemoteUpdateTransportStatus(snap.connection_status);
      const auto conn_phase = ClassifyHomeRemoteUpdateConnection(conn_state);
      if (!snap.session_exists) {
        if (remote_update_reconnect_.Active() &&
            remote_update_reconnect_.Matches(hru.session_id)) {
          hru.waiting_reconnect = true;
          hru.phase = Phase::VerifyingReconnect;
          hru.progress = -1;
        } else if (auto err_it = reconnect_errors_.find(hru.session_id);
                   err_it != reconnect_errors_.end()) {
          hru.phase = Phase::Failed;
          hru.progress = -1;
          hru.error_message = localization::Literal(err_it->second.message, lang);
        } else if (conn_phase ==
                   HomeRemoteUpdateConnectionPhase::TerminalFailure) {
          if (hru.phase != Phase::UpToDate) {
            hru.phase = Phase::Failed;
            hru.progress = -1;
            hru.error_message =
                localization::Literal("与被控端的连接已断开，请重试。", lang);
          }
        }
      } else {
        if (!snap.current_version.empty()) {
          hru.current_version = snap.current_version;
        }
        if (!snap.latest_version.empty()) {
          hru.latest_version = snap.latest_version;
        }
        hru.silent_capable = snap.silent_capable;
        hru.requires_local_auth = snap.requires_local_auth;

        if (!snap.join_error.empty()) {
          hru.phase = Phase::Failed;
          hru.progress = -1;
          hru.error_message =
              localization::Literal(snap.join_error.c_str(), lang);
        } else if (snap.password_required || snap.auth_retry_after > 0) {
          hru.phase = Phase::Connecting;
          hru.progress = -1;
          hru.started_at = now;
          hru.handshake_started_at = {};
          connection_dialog_target_ = hru.session_id;
          show_connection_status_window_ = true;
        } else if (conn_phase == HomeRemoteUpdateConnectionPhase::Connected) {
          if (hru.connected_at == std::chrono::steady_clock::time_point{}) {
            hru.connected_at = now;
          }
          if (!snap.host_info_received) {
            hru.phase = Phase::Checking;
            hru.progress = -1;
            if (now - hru.connected_at > std::chrono::seconds(8)) {
              hru.phase = Phase::Failed;
              hru.error_message = localization::Literal(
                  "获取被控端版本信息超时，请重试。", lang);
            }
          } else if (!IsDesktopPlatformForRemoteUpdate(snap.remote_platform)) {
            hru.phase = Phase::Failed;
            hru.progress = -1;
            hru.error_message = localization::Literal(
                "远程升级仅支持 Windows、macOS 与 Linux 桌面被控端。", lang);
          } else if (!snap.remote_update_supported) {
            bool local_up_to_date = false;
            if (!hru.current_version.empty() && update_checker_ &&
                update_checker_->latest()) {
              local_up_to_date =
                  !AvailableAppUpdate(hru.current_version,
                                      *update_checker_->latest())
                       .has_value();
            }
            if (local_up_to_date) {
              hru.phase = Phase::UpToDate;
              hru.progress = -1;
            } else {
              hru.phase = Phase::Failed;
              hru.progress = -1;
              hru.error_message =
                  !snap.reason.empty()
                      ? FormatHomeRemoteUpdateReason(snap.reason, lang)
                      : localization::Literal(
                            "当前被控端版本暂不支持远程自动升级，请升级至最新版被控端或手动更新。",
                            lang);
            }
          } else {
            if (!hru.check_sent) {
              const bool already_in_progress =
                  snap.stage == RemoteUpdateStage::downloading ||
                  snap.stage == RemoteUpdateStage::verifying ||
                  snap.stage == RemoteUpdateStage::ready_for_auth ||
                  snap.stage == RemoteUpdateStage::installing ||
                  snap.stage == RemoteUpdateStage::restarting;
              if (already_in_progress) {
                hru.check_sent = true;
              } else if (!snap.supports_headless_remote_update &&
                         snap.remote_update_only) {
                if (update_checker_ && update_checker_->latest() &&
                    !hru.current_version.empty()) {
                  hru.check_sent = true;
                  hru.legacy_local_result = true;
                  if (AvailableAppUpdate(hru.current_version,
                                         *update_checker_->latest())
                          .has_value()) {
                    hru.latest_version = update_checker_->latest()->version;
                    hru.phase = Phase::Available;
                  } else {
                    hru.phase = Phase::UpToDate;
                  }
                } else {
                  hru.phase = Phase::Checking;
                  if (update_checker_ &&
                      update_checker_->status() == UpdateChecker::Status::Idle) {
                    update_checker_->RequestCheck();
                  }
                  if (now - hru.connected_at > std::chrono::seconds(4)) {
                    hru.check_sent = true;
                    if (!SendRemoteUpdateCommandToSession(
                            hru.session_id, RemoteUpdateAction::check_only)) {
                      hru.phase = Phase::Failed;
                      hru.error_message = localization::Literal(
                          "无法从本机获取最新版本清单，点击「重试」可直接通过被控端检查更新。",
                          lang);
                    }
                  }
                }
              } else {
                hru.check_sent = true;
                hru.phase = Phase::Checking;
                if (!SendRemoteUpdateCommandToSession(
                        hru.session_id, RemoteUpdateAction::check_only)) {
                  hru.phase = Phase::Failed;
                  hru.error_message = localization::Literal(
                      "发送更新检查指令失败，请重试。", lang);
                }
              }
            }
            if (hru.check_sent && !hru.legacy_local_result &&
                hru.phase != Phase::Failed) {
              switch (snap.stage) {
                case RemoteUpdateStage::checking:
                  hru.phase = Phase::Checking;
                  hru.progress = -1;
                  break;
                case RemoteUpdateStage::up_to_date:
                  hru.phase = Phase::UpToDate;
                  hru.progress = -1;
                  break;
                case RemoteUpdateStage::available:
                  hru.phase = Phase::Available;
                  hru.progress = -1;
                  break;
                case RemoteUpdateStage::downloading:
                  hru.phase = Phase::Downloading;
                  hru.progress = (std::clamp)(snap.download_percent, 0, 100);
                  break;
                case RemoteUpdateStage::verifying:
                  hru.phase = Phase::Verifying;
                  hru.progress = 100;
                  break;
                case RemoteUpdateStage::ready_for_auth:
                  hru.phase = Phase::ReadyForAuth;
                  hru.progress = -1;
                  break;
                case RemoteUpdateStage::installing:
                  hru.phase = Phase::Installing;
                  hru.progress = -1;
                  break;
                case RemoteUpdateStage::restarting:
                  hru.phase = Phase::Restarting;
                  hru.progress = -1;
                  break;
                case RemoteUpdateStage::failed:
                  hru.phase = Phase::Failed;
                  hru.progress = -1;
                  hru.error_message =
                      FormatHomeRemoteUpdateReason(snap.reason, lang);
                  break;
                case RemoteUpdateStage::idle:
                default:
                  break;
              }
            }
          }
        } else if (conn_phase ==
                   HomeRemoteUpdateConnectionPhase::TerminalFailure) {
          if (remote_update_reconnect_.Active() &&
              remote_update_reconnect_.Matches(hru.session_id)) {
            hru.waiting_reconnect = true;
            hru.phase = Phase::VerifyingReconnect;
            hru.progress = -1;
          } else if (auto err_it = reconnect_errors_.find(hru.session_id);
                     err_it != reconnect_errors_.end()) {
            hru.phase = Phase::Failed;
            hru.progress = -1;
            hru.error_message =
                localization::Literal(err_it->second.message, lang);
          } else if (hru.phase != Phase::UpToDate) {
            hru.phase = Phase::Failed;
            hru.progress = -1;
            const auto err_status = FromHomeRemoteUpdateTransportStatus(
                NormalizeHomeRemoteUpdateFailureStatus(conn_state.status,
                                                       snap.closing));
            hru.error_message = ConnectionStatusText(err_status, lang);
          }
        }
      }
    }
  }

  std::string version_text;
  if (!hru.current_version.empty() && !hru.latest_version.empty() &&
      hru.current_version != hru.latest_version &&
      hru.phase != Phase::UpToDate && hru.phase != Phase::Succeeded) {
    version_text = "v" + hru.current_version + "  →  v" + hru.latest_version;
  } else if (!hru.confirmed_version.empty()) {
    version_text = ReplacePlaceholderToken(
        localization::Literal("当前版本：v{0}", lang), "{0}",
        hru.confirmed_version);
  } else if (!hru.current_version.empty()) {
    version_text = ReplacePlaceholderToken(
        localization::Literal("当前版本：v{0}", lang), "{0}",
        hru.current_version);
  }

  std::string status_text;
  std::string detail_text;
  switch (hru.phase) {
    case Phase::Connecting:
      status_text = localization::Literal("正在无画面连接被控端…", lang);
      detail_text = hru.reused_existing_session
          ? localization::Literal("复用当前活跃连接，关闭此窗口不会断开原有会话。", lang)
          : localization::Literal("全程不开启远程画面与音视频采集。", lang);
      break;
    case Phase::Checking:
      status_text = localization::Literal("正在检查被控端可用更新…", lang);
      break;
    case Phase::UpToDate:
      status_text = !hru.current_version.empty()
          ? ReplacePlaceholderToken(
                localization::Literal("被控端已是最新版本 (v{0})。", lang),
                "{0}", hru.current_version)
          : localization::Literal("被控端已是最新版本。", lang);
      if (hru.reused_existing_session) {
        detail_text = localization::Literal(
            "复用当前活跃连接，关闭此窗口不会断开原有会话。", lang);
      }
      break;
    case Phase::Available:
      status_text = !hru.latest_version.empty()
          ? ReplacePlaceholderToken(
                localization::Literal("发现新版本 v{0}，点击即可开始升级。", lang),
                "{0}", hru.latest_version)
          : localization::Literal("发现可用新版本，点击即可开始升级。", lang);
      detail_text = (hru.silent_capable && !hru.requires_local_auth)
          ? localization::Literal(
                "被控端支持后台静默升级，安装完成后将自动重启，控制端会自动重连。",
                lang)
          : localization::Literal(
                "被控端将先在后台下载并验签更新包，安装时需要在远端桌面确认系统管理员授权。",
                lang);
      break;
    case Phase::Downloading:
      status_text = ReplacePlaceholderToken(
          localization::Literal("正在下载被控端更新包… {0}%", lang), "{0}",
          std::to_string((std::clamp)(hru.progress, 0, 100)));
      break;
    case Phase::Verifying:
      status_text = localization::Literal("正在校验更新包签名与完整性…", lang);
      break;
    case Phase::ReadyForAuth:
      status_text = localization::Literal(
          "更新包已验签就绪，请在远端桌面确认系统管理员授权以继续安装。",
          lang);
      detail_text = localization::Literal(
          "点击下方按钮可直接打开远控桌面以完成授权确认。", lang);
      break;
    case Phase::Installing:
      status_text = localization::Literal("被控端正在静默安装更新…", lang);
      break;
    case Phase::Restarting:
      status_text = localization::Literal(
          "被控端正在升级并重启，等待自动重连…", lang);
      detail_text = localization::Literal(
          "将在后台无画面回连验证新版本，验证完成后自动断开临时连接。", lang);
      break;
    case Phase::VerifyingReconnect: {
      const auto rsnap = remote_update_reconnect_.GetSnapshot(now);
      status_text = ReplacePlaceholderToken(
          localization::Literal("被控端正在升级并重启，等待自动重连… ({0}s)", lang),
          "{0}", std::to_string(rsnap.remaining_seconds));
      detail_text = hru.reused_existing_session
          ? localization::Literal("正在重新连接以验证新版本…", lang)
          : localization::Literal(
                "将在后台无画面回连验证新版本，验证完成后自动断开临时连接。",
                lang);
      break;
    }
    case Phase::Succeeded:
      status_text = !hru.confirmed_version.empty()
          ? ReplacePlaceholderToken(
                localization::Literal("被控端已成功升级至 v{0}！", lang),
                "{0}", hru.confirmed_version)
          : localization::Literal("被控端已成功完成远程升级。", lang);
      if (!hru.reused_existing_session) {
        detail_text = localization::Literal("临时升级会话已自动断开。", lang);
      }
      break;
    case Phase::Failed:
      status_text = !hru.error_message.empty()
          ? hru.error_message
          : localization::Literal("远程升级失败，请稍后重试。", lang);
      break;
    case Phase::Idle:
    default:
      break;
  }

  const bool busy =
      hru.phase == Phase::Connecting || hru.phase == Phase::Checking ||
      hru.phase == Phase::Downloading || hru.phase == Phase::Verifying ||
      hru.phase == Phase::Installing || hru.phase == Phase::Restarting ||
      hru.phase == Phase::VerifyingReconnect;

  ui_->main->set_home_remote_update_open(true);
  ui_->main->set_home_remote_update_device_name(UiText(hru.device_name));
  ui_->main->set_home_remote_update_phase(static_cast<int>(hru.phase));
  ui_->main->set_home_remote_update_version_text(UiText(version_text));
  ui_->main->set_home_remote_update_status_text(UiText(status_text));
  ui_->main->set_home_remote_update_detail_text(UiText(detail_text));
  ui_->main->set_home_remote_update_progress(hru.progress);
  ui_->main->set_home_remote_update_can_upgrade(hru.phase == Phase::Available);
  ui_->main->set_home_remote_update_can_open_desktop(
      hru.phase == Phase::ReadyForAuth);
  ui_->main->set_home_remote_update_can_retry(hru.phase == Phase::Failed);
  ui_->main->set_home_remote_update_busy(busy);
}

namespace {

int ExtendedDisplayRefreshIndex(int refresh_rate) noexcept {
  const int normalized = NormalizeExtendedDisplayRefreshRate(refresh_rate);
  if (normalized >= 120) return 2;
  if (normalized >= 90) return 1;
  return 0;
}

int ExtendedDisplayDpiIndex(int dpi_percent) noexcept {
  return ExtendedDisplayDpiScaleIndex(dpi_percent);
}

bool ParseExtendedDisplayDimension(std::string_view text, int min_v, int max_v,
                                   int* out) noexcept {
  if (out == nullptr) return false;
  while (!text.empty() &&
         (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
          text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
          text.back() == '\n')) {
    text.remove_suffix(1);
  }
  if (text.empty() || text.size() > 5) return false;
  int value = 0;
  for (char ch : text) {
    if (ch < '0' || ch > '9') return false;
    value = value * 10 + (ch - '0');
  }
  if (value < min_v || value > max_v || (value % 2) != 0) return false;
  *out = value;
  return true;
}

std::string FormatTwoPlaceholders(std::string text, const std::string& first,
                                  const std::string& second) {
  if (const auto pos0 = text.find("{0}"); pos0 != std::string::npos) {
    text.replace(pos0, 3, first);
  }
  if (const auto pos1 = text.find("{1}"); pos1 != std::string::npos) {
    text.replace(pos1, 3, second);
  }
  return text;
}

}  // namespace

std::string GuiApplication::ExtendedDisplaySignalPreferenceKey(
    const std::string& compact_id) const {
  if (compact_id.empty()) return {};
  return nlohmann::json::array({"signal",
                                config_center_->GetSignalServerHost(),
                                config_center_->GetSignalServerPort(),
                                compact_id})
      .dump();
}

std::string GuiApplication::ExtendedDisplayLanPreferenceKey(
    const std::string& lan_record_id) const {
  if (lan_record_id.empty()) return {};
  return nlohmann::json::array({"lan", lan_record_id}).dump();
}

ExtendedDisplayPreferences GuiApplication::LoadExtendedDisplayPreferencesForDialog(
    bool is_lan, const std::string& target_id, const std::string& lan_address,
    unsigned lan_port, std::string* out_primary_key) {
  if (!is_lan) {
    const std::string compact = CompactPeerId(target_id);
    const std::string key = ExtendedDisplaySignalPreferenceKey(compact);
    if (out_primary_key) *out_primary_key = key;
    return key.empty() ? ExtendedDisplayPreferences{}
                       : remote_display_settings_.GetExtendedDisplayPreferences(key);
  }

  std::string lan_record_id;
  if (Thumbnail::IsLanRecordId(target_id)) {
    lan_record_id = target_id;
  } else if (!lan_address.empty() && lan_port > 0) {
    lan_record_id = Thumbnail::LanRecordId(lan_address, lan_port);
  }
  const std::string fallback_key = ExtendedDisplayLanPreferenceKey(lan_record_id);

  if (auto existing = FindActiveSessionForDevice(target_id, lan_address, lan_port);
      existing && !existing->closing_ && !existing->device_preference_key_.empty()) {
    const auto active_prefs =
        remote_display_settings_.GetExtendedDisplayPreferences(
            existing->device_preference_key_);
    if (active_prefs.has_saved) {
      if (out_primary_key) *out_primary_key = existing->device_preference_key_;
      return active_prefs;
    }
  }
  if (out_primary_key) *out_primary_key = fallback_key;
  return fallback_key.empty()
             ? ExtendedDisplayPreferences{}
             : remote_display_settings_.GetExtendedDisplayPreferences(fallback_key);
}

void GuiApplication::SaveExtendedDisplayPreferencesForSession(
    const RemoteSession& props, const ExtendedDisplayPreferences& prefs) {
  if (!props.device_preference_key_.empty()) {
    remote_display_settings_.SaveExtendedDisplayPreferences(
        props.device_preference_key_, prefs);
  }
  if (!props.lan_record_id_.empty()) {
    const std::string lan_key =
        ExtendedDisplayLanPreferenceKey(props.lan_record_id_);
    if (!lan_key.empty() && lan_key != props.device_preference_key_) {
      remote_display_settings_.SaveExtendedDisplayPreferences(lan_key, prefs);
    }
  }
}

void GuiApplication::OpenExtendedDisplayConnectDialog(
    const std::string& remote_id) {
  if (!ui_ || server_switching_ || remote_id.empty()) return;
  const int lang = localization_language_index_;
  auto& dlg = ui_->extended_display_connect;
  dlg = {};
  dlg.open = true;
  dlg.target_id = remote_id;
  dlg.is_lan = remote_id.rfind("lan-", 0) == 0;
  for (const auto& [_, recent] : recent_connections_) {
    if (recent.remote_id == remote_id && recent.controller_id.empty()) {
      dlg.device_name = settings_.RecentConnectionDisplayName(recent);
      if (!recent.lan.address.empty() && recent.lan.port > 0) {
        dlg.is_lan = true;
        dlg.lan_address = recent.lan.address;
        dlg.lan_port = recent.lan.port;
        dlg.lan_endpoint =
            lan::FormatEndpoint(recent.lan.address, recent.lan.port);
      }
      break;
    }
  }
  if (dlg.device_name.empty()) {
    dlg.device_name = !dlg.lan_endpoint.empty()
        ? dlg.lan_endpoint
        : FormatPeerId(remote_id.c_str());
  }

  const SDL_DisplayID display =
      window_work_area::DisplayOf(ui_->main->window());
  const LocalDisplayModeInventory inventory =
      QueryLocalDisplayModeInventory(ui_->main->window(), display);
  dlg.resolution_options = BuildExtendedDisplayResolutionOptions(inventory);
  dlg.custom_resolution_index =
      static_cast<int>(dlg.resolution_options.size()) - 1;
  dlg.is_hidpi_display =
      inventory.is_hidpi ||
      (!dlg.resolution_options.empty() &&
       dlg.resolution_options.front().is_native_hidpi);
  if (!dlg.resolution_options.empty()) {
    dlg.local_match_width = dlg.resolution_options.front().width;
    dlg.local_match_height = dlg.resolution_options.front().height;
  } else {
    dlg.local_match_width = kDefaultExtendedDisplayWidth;
    dlg.local_match_height = kDefaultExtendedDisplayHeight;
  }

  std::vector<slint::SharedString> res_options;
  res_options.reserve(dlg.resolution_options.size());
  const std::string match_local_prefix = localization::Literal("匹配本机", lang);
  const std::string native_tag = localization::Literal("原生", lang);
  const std::string supported_tag = localization::Literal("本机支持", lang);
  const std::string custom_label = localization::Literal("自定义", lang);
  for (const auto& opt : dlg.resolution_options) {
    switch (opt.kind) {
      case ExtendedDisplayResolutionOption::Kind::MatchLocalNative: {
        std::string label = match_local_prefix + " (" +
                            std::to_string(opt.width) + "×" +
                            std::to_string(opt.height);
        if (opt.is_native_hidpi) {
          label += " · " + native_tag;
        }
        label += ")";
        res_options.push_back(UiText(label));
        break;
      }
      case ExtendedDisplayResolutionOption::Kind::LocalSupported:
        res_options.push_back(UiText(std::to_string(opt.width) + " × " +
                                     std::to_string(opt.height) + " (" +
                                     supported_tag + ")"));
        break;
      case ExtendedDisplayResolutionOption::Kind::CommonPreset:
        res_options.push_back(UiText(std::to_string(opt.width) + " × " +
                                     std::to_string(opt.height)));
        break;
      case ExtendedDisplayResolutionOption::Kind::Custom:
        res_options.push_back(UiText(custom_label));
        break;
    }
  }

  std::vector<slint::SharedString> dpi_options;
  dpi_options.reserve(kExtendedDisplayDpiScales.size());
  for (int scale : kExtendedDisplayDpiScales) {
    if (scale == 0) {
      dpi_options.push_back(UiText(localization::Literal("自动", lang)));
    } else {
      dpi_options.push_back(UiText(std::to_string(scale) + "%"));
    }
  }

  const ExtendedDisplayPreferences saved =
      LoadExtendedDisplayPreferencesForDialog(
          dlg.is_lan, dlg.target_id, dlg.lan_address, dlg.lan_port,
          &dlg.preference_key);

  const int default_match_dpi =
      !dlg.resolution_options.empty()
          ? dlg.resolution_options.front().suggested_dpi_percent
          : 0;
  ExtendedDisplayPlacement initial_placement = ExtendedDisplayPlacement::right;
  int initial_res_index = 0;
  int initial_effective_w = dlg.local_match_width;
  int initial_effective_h = dlg.local_match_height;
  int initial_refresh_index = 0;
  int initial_dpi_index = ExtendedDisplayDpiIndex(default_match_dpi);
  bool initial_allow_input = true;
  bool initial_has_custom_pos = false;
  int initial_custom_left = 0;
  int initial_custom_top = 0;
  dlg.user_touched_dpi = false;

  if (saved.has_saved) {
    initial_placement = saved.placement;
    if (saved.width > 0 && saved.height > 0) {
      initial_effective_w = saved.width;
      initial_effective_h = saved.height;
      if (saved.use_custom_resolution) {
        initial_res_index = dlg.custom_resolution_index;
      } else if (const int matched_idx =
                     FindExtendedDisplayResolutionOptionIndex(
                         dlg.resolution_options, saved.width, saved.height);
                 matched_idx >= 0) {
        initial_res_index = matched_idx;
      } else {
        initial_res_index = dlg.custom_resolution_index;
      }
    }
    initial_refresh_index = ExtendedDisplayRefreshIndex(saved.refresh_rate);
    const int loaded_opt_suggested_dpi =
        (initial_res_index >= 0 &&
         static_cast<std::size_t>(initial_res_index) <
             dlg.resolution_options.size())
            ? dlg.resolution_options[static_cast<std::size_t>(initial_res_index)]
                  .suggested_dpi_percent
            : 0;
    if (saved.dpi_percent > 0) {
      initial_dpi_index = ExtendedDisplayDpiIndex(saved.dpi_percent);
      dlg.user_touched_dpi =
          (NormalizeExtendedDisplayDpiPercent(saved.dpi_percent) !=
           loaded_opt_suggested_dpi);
    } else if (initial_res_index == 0 && !dlg.resolution_options.empty() &&
               dlg.resolution_options.front().is_native_hidpi &&
               default_match_dpi > 0) {
      // Existing Auto preference upgrading onto a HiDPI native match adopts the
      // sharp native DPI recommendation instead of tiny 100% UI.
      initial_dpi_index = ExtendedDisplayDpiIndex(default_match_dpi);
      dlg.user_touched_dpi = false;
    } else {
      initial_dpi_index = 0;
      dlg.user_touched_dpi = false;
    }
    initial_allow_input = saved.allow_input;
    if (saved.has_custom_position &&
        ValidExtendedDisplayCustomCoord(saved.custom_left) &&
        ValidExtendedDisplayCustomCoord(saved.custom_top)) {
      initial_has_custom_pos = true;
      initial_custom_left = saved.custom_left;
      initial_custom_top = saved.custom_top;
    }
  }

  dlg.loaded_placement = initial_placement;
  dlg.loaded_effective_width = initial_effective_w;
  dlg.loaded_effective_height = initial_effective_h;
  dlg.loaded_has_custom_position = initial_has_custom_pos;
  dlg.loaded_custom_left = initial_custom_left;
  dlg.loaded_custom_top = initial_custom_top;

  const std::string custom_pos_text = initial_has_custom_pos
      ? FormatTwoPlaceholders(
            localization::Literal("已记住上次自定义位置 ({0}, {1})", lang),
            std::to_string(initial_custom_left),
            std::to_string(initial_custom_top))
      : std::string{};

  ui_->main->set_extended_display_connect_device_name(UiText(dlg.device_name));
  ui_->main->set_extended_display_resolution_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(
          std::move(res_options)));
  ui_->main->set_extended_display_connect_custom_resolution_index(
      dlg.custom_resolution_index);
  ui_->main->set_extended_display_connect_show_hidpi_hint(dlg.is_hidpi_display);
  ui_->main->set_extended_display_dpi_options(
      std::make_shared<slint::VectorModel<slint::SharedString>>(
          std::move(dpi_options)));
  ui_->main->set_extended_display_connect_placement(
      static_cast<int>(initial_placement));
  ui_->main->set_extended_display_connect_resolution_index(initial_res_index);
  ui_->main->set_extended_display_connect_custom_width(
      UiText(std::to_string(initial_effective_w)));
  ui_->main->set_extended_display_connect_custom_height(
      UiText(std::to_string(initial_effective_h)));
  ui_->main->set_extended_display_connect_dpi_index(initial_dpi_index);
  ui_->main->set_extended_display_connect_refresh_index(initial_refresh_index);
  ui_->main->set_extended_display_connect_allow_input(initial_allow_input);
  ui_->main->set_extended_display_connect_has_custom_position(
      initial_has_custom_pos);
  ui_->main->set_extended_display_connect_custom_position_text(
      UiText(custom_pos_text));
  ui_->main->set_extended_display_connect_error("");
  ui_->main->set_extended_display_connect_open(true);
}

void GuiApplication::ConfirmExtendedDisplayConnect(
    int placement, int resolution_index, const std::string& custom_width_text,
    const std::string& custom_height_text, int refresh_index, int dpi_index,
    bool allow_input, bool keep_custom_position) {
  if (!ui_ || !ui_->extended_display_connect.open) return;
  const int lang = localization_language_index_;
  const auto dlg = ui_->extended_display_connect;

  ExtendedDisplayCommand cmd{};
  cmd.action = ExtendedDisplayAction::start;
  cmd.placement = ValidExtendedDisplayPlacement(placement)
      ? static_cast<ExtendedDisplayPlacement>(placement)
      : ExtendedDisplayPlacement::right;

  bool use_custom_resolution = false;
  bool match_local = false;
  if (resolution_index == dlg.custom_resolution_index) {
    int custom_w = 0;
    int custom_h = 0;
    if (!ParseExtendedDisplayDimension(custom_width_text,
                                       kMinExtendedDisplayWidth,
                                       kMaxExtendedDisplayWidth, &custom_w) ||
        !ParseExtendedDisplayDimension(
            custom_height_text, kMinExtendedDisplayHeight,
            kMaxExtendedDisplayHeight, &custom_h)) {
      ui_->main->set_extended_display_connect_error(UiText(
          localization::Literal(
              "请输入有效的自定义分辨率（宽 320–4096、高 240–4096，须为偶数）。",
              lang)));
      return;
    }
    cmd.width = custom_w;
    cmd.height = custom_h;
    use_custom_resolution = true;
  } else if (resolution_index > 0 &&
             static_cast<std::size_t>(resolution_index) <
                 dlg.resolution_options.size()) {
    const auto& opt =
        dlg.resolution_options[static_cast<std::size_t>(resolution_index)];
    cmd.width = opt.width;
    cmd.height = opt.height;
  } else {
    cmd.width = dlg.local_match_width;
    cmd.height = dlg.local_match_height;
    match_local = true;
  }
  switch (refresh_index) {
    case 1:
      cmd.refresh_rate = 90;
      break;
    case 2:
      cmd.refresh_rate = 120;
      break;
    case 0:
    default:
      cmd.refresh_rate = 60;
      break;
  }
  if (dpi_index >= 0 &&
      static_cast<std::size_t>(dpi_index) < kExtendedDisplayDpiScales.size()) {
    cmd.dpi_percent = kExtendedDisplayDpiScales[static_cast<std::size_t>(dpi_index)];
  } else {
    cmd.dpi_percent = 0;
  }
  cmd.allow_input = allow_input;

  const bool preserve_custom_pos =
      keep_custom_position && dlg.loaded_has_custom_position &&
      cmd.placement == dlg.loaded_placement &&
      cmd.width == dlg.loaded_effective_width &&
      cmd.height == dlg.loaded_effective_height;
  if (preserve_custom_pos) {
    cmd.has_custom_position = true;
    cmd.custom_left = dlg.loaded_custom_left;
    cmd.custom_top = dlg.loaded_custom_top;
  }
  cmd = NormalizeExtendedDisplayCommand(cmd);

  ExtendedDisplayPreferences to_save{};
  to_save.has_saved = true;
  to_save.placement = cmd.placement;
  if (match_local) {
    to_save.width = 0;
    to_save.height = 0;
    to_save.use_custom_resolution = false;
  } else {
    to_save.width = cmd.width;
    to_save.height = cmd.height;
    to_save.use_custom_resolution = use_custom_resolution;
  }
  to_save.refresh_rate = cmd.refresh_rate;
  to_save.dpi_percent = cmd.dpi_percent;
  to_save.allow_input = cmd.allow_input;
  to_save.has_custom_position = cmd.has_custom_position;
  to_save.custom_left = cmd.custom_left;
  to_save.custom_top = cmd.custom_top;

  const auto persist_dialog_prefs =
      [&](const std::shared_ptr<RemoteSession>& existing_session) {
        if (!dlg.preference_key.empty()) {
          remote_display_settings_.SaveExtendedDisplayPreferences(
              dlg.preference_key, to_save);
        }
        if (existing_session) {
          SaveExtendedDisplayPreferencesForSession(*existing_session, to_save);
        }
      };

  if (dlg.is_lan) {
    if (!LanAvailable() || dlg.lan_endpoint.empty()) {
      ui_->main->set_extended_display_connect_error(
          UiText(localization::Literal("局域网直连暂不可用，请检查网络设置。", lang)));
      return;
    }
    if (auto existing = FindActiveSessionForDevice(
            dlg.target_id, dlg.lan_address, dlg.lan_port);
        existing && !existing->closing_) {
      if (existing->extended_display_only_.load()) {
        persist_dialog_prefs(existing);
        {
          std::lock_guard lock(existing->extended_display_mutex_);
          existing->extended_display_initial_cmd_ = cmd;
        }
        CancelExtendedDisplayConnect();
        if (existing->connection_established_.load(std::memory_order_acquire)) {
          SendExtendedDisplayCommand(existing->remote_id_, cmd);
        }
        ShowStreamWindow(existing);
        return;
      }
      ui_->main->set_extended_display_connect_error(UiText(localization::Literal(
          "当前已有活跃连接，请先断开后再连接拓展屏。", lang)));
      return;
    }
    persist_dialog_prefs(nullptr);
    ui_->pending_lan_extended_display_cmd = cmd;
    CancelExtendedDisplayConnect();
    ui_->main->invoke_request_lan_extended_display(UiText(dlg.lan_endpoint), "",
                                                   false);
    return;
  }

  if (!IdConnectionsAllowed()) {
    ui_->main->set_extended_display_connect_error(
        UiText(localization::ip_only_id_disabled[lang]));
    return;
  }
  const std::string compact_id = CompactPeerId(dlg.target_id);
  if (!gallery::Workspace::ValidId(compact_id)) {
    ui_->main->set_extended_display_connect_error(
        UiText(localization::Literal("请输入有效的 9 位设备 ID", lang)));
    return;
  }
  if (auto existing = FindActiveSessionForDevice(compact_id);
      existing && !existing->closing_) {
    if (existing->extended_display_only_.load()) {
      persist_dialog_prefs(existing);
      {
        std::lock_guard lock(existing->extended_display_mutex_);
        existing->extended_display_initial_cmd_ = cmd;
      }
      CancelExtendedDisplayConnect();
      if (existing->connection_established_.load(std::memory_order_acquire)) {
        SendExtendedDisplayCommand(existing->remote_id_, cmd);
      }
      ShowStreamWindow(existing);
      return;
    }
    ui_->main->set_extended_display_connect_error(UiText(localization::Literal(
        "当前已有活跃连接，请先断开后再连接拓展屏。", lang)));
    return;
  }

  persist_dialog_prefs(nullptr);
  CancelExtendedDisplayConnect();
  RemoteSession::StartMode mode{};
  mode.load_saved_password = true;
  mode.extended_display = true;
  mode.extended_display_initial_cmd = cmd;
  ConnectTo(compact_id, "", false, false, mode);
}

void GuiApplication::CancelExtendedDisplayConnect() {
  if (!ui_) return;
  ui_->extended_display_connect = {};
  ui_->main->set_extended_display_connect_show_hidpi_hint(false);
  ui_->main->set_extended_display_connect_has_custom_position(false);
  ui_->main->set_extended_display_connect_custom_position_text("");
  ui_->main->set_extended_display_connect_error("");
  ui_->main->set_extended_display_connect_open(false);
}

void GuiApplication::OpenExtendedDisplayShareDialog() {
  if (!ui_) return;
  RefreshExtendedDisplayShareStatus();
  ui_->main->set_extended_display_share_open(true);
}

void GuiApplication::RefreshExtendedDisplayShareStatus() {
  if (!ui_) return;
  const int lang = localization_language_index_;
  const auto cap = QueryHostExtendedDisplayCapability();
  bool ready = false;
  bool warning = false;
  std::string title;
  std::string detail;
  if (!cap.supported) {
    title = localization::Literal("当前平台暂不支持作为拓展屏宿主机", lang);
    detail = localization::Literal(
        "当前拓展屏宿主机仅支持 Windows 电脑；本机仍可通过设备卡片三点菜单作为副屏连接其他 Windows 宿主机。",
        lang);
  } else if (cap.driver_ready && cap.can_provision_now) {
    ready = true;
    title = localization::Literal("本机已就绪，可接收拓展屏连接", lang);
    detail = localization::Literal(
        "虚拟显示器驱动与权限均已就绪，另一台设备连接后即可立即扩展本机桌面。",
        lang);
  } else if (cap.driver_ready && cap.requires_elevation) {
    warning = true;
    title = localization::Literal("需要宿主机管理员权限", lang);
    detail = localization::Literal(
        "虚拟显示器驱动已安装，但创建拓展屏需要管理员权限或先在设置中安装 CrossDeck 系统服务。",
        lang);
  } else if (cap.package_available) {
    warning = true;
    title = localization::Literal("宿主机缺少虚拟显示器驱动", lang);
    detail = localization::Literal(
        "尚未安装虚拟显示器驱动（usbmmidd）。另一台设备连接拓展屏时可点击「一键在宿主机安装虚拟屏驱动」自动安装。",
        lang);
  } else {
    warning = true;
    title = localization::Literal("宿主机缺少虚拟显示器驱动", lang);
    detail = localization::Literal(
        "Windows 宿主机安装包缺少虚拟显示器驱动组件，请重新安装最新版 CrossDeck。",
        lang);
  }
  ui_->main->set_extended_display_share_supported(cap.supported);
  ui_->main->set_extended_display_share_ready(ready);
  ui_->main->set_extended_display_share_warning(warning);
  ui_->main->set_extended_display_share_status_title(UiText(title));
  ui_->main->set_extended_display_share_status_detail(UiText(detail));
}

void GuiApplication::SyncStreamExtendedDisplay(StreamView& view) {
  auto& stream = view.window;
  const auto& props = view.session;
  const bool ext_mode = props->extended_display_only_.load();
  stream->set_extended_display_mode(ext_mode);
  if (!ext_mode) {
    return;
  }

  const int lang = localization_language_index_;
  const auto snap = GetExtendedDisplaySnapshot(props->remote_id_);
  ExtendedDisplayCommand initial_cmd{};
  {
    std::lock_guard lock(props->extended_display_mutex_);
    initial_cmd = props->extended_display_initial_cmd_;
  }
  if (view.extended_display_initial_width == 0 && initial_cmd.width > 0 &&
      initial_cmd.height > 0) {
    view.extended_display_initial_width = initial_cmd.width;
    view.extended_display_initial_height = initial_cmd.height;
    ExtendedDisplayPreferences saved_prefs{};
    if (!props->device_preference_key_.empty()) {
      saved_prefs = remote_display_settings_.GetExtendedDisplayPreferences(
          props->device_preference_key_);
    }
    if (!saved_prefs.has_saved && !props->lan_record_id_.empty()) {
      saved_prefs = remote_display_settings_.GetExtendedDisplayPreferences(
          ExtendedDisplayLanPreferenceKey(props->lan_record_id_));
    }
    view.extended_display_started_match_local =
        saved_prefs.has_saved && saved_prefs.width == 0 &&
        saved_prefs.height == 0 && !saved_prefs.use_custom_resolution;
  }

  const bool revision_changed =
      snap.revision != view.extended_display_last_revision;
  if (revision_changed) {
    view.extended_display_last_revision = snap.revision;
    const bool was_installing = view.extended_display_driver_installing;
    if (snap.status.state != ExtendedDisplayState::provisioning) {
      view.extended_display_driver_installing = false;
    }
    const bool auto_start_after_install =
        was_installing && snap.status_received &&
        snap.status.state == ExtendedDisplayState::idle &&
        snap.status.reason.empty();
    if (snap.status_received &&
        snap.status.state == ExtendedDisplayState::active) {
      view.extended_display_applied_placement = snap.status.placement;
      if (snap.status.applied_width > 0) {
        view.extended_display_applied_width = snap.status.applied_width;
      }
      if (snap.status.applied_height > 0) {
        view.extended_display_applied_height = snap.status.applied_height;
      }
      if (snap.status.refresh_rate > 0) {
        view.extended_display_applied_refresh_rate = snap.status.refresh_rate;
      }
      view.extended_display_applied_dpi_percent = snap.status.dpi_percent;
      view.extended_display_applied_allow_input = snap.status.allow_input;
      if (const auto mouse_ctrl = ResolveClientExtendedDisplayMouseControl(
              snap.status, props->view_only_.load())) {
        props->control_mouse_ = *mouse_ctrl;
        props->enable_mouse_control_ = *mouse_ctrl;
        stream->set_mouse_control_enabled(*mouse_ctrl);
      }

      if (snap.status.applied_width > 0 && snap.status.applied_height > 0) {
        ExtendedDisplayPreferences existing_prefs{};
        if (!props->device_preference_key_.empty()) {
          existing_prefs =
              remote_display_settings_.GetExtendedDisplayPreferences(
                  props->device_preference_key_);
        }
        if (!existing_prefs.has_saved && !props->lan_record_id_.empty()) {
          existing_prefs =
              remote_display_settings_.GetExtendedDisplayPreferences(
                  ExtendedDisplayLanPreferenceKey(props->lan_record_id_));
        }

        ExtendedDisplayPreferences updated{};
        updated.has_saved = true;
        updated.placement = snap.status.placement;
        if (view.extended_display_started_match_local &&
            snap.status.applied_width == view.extended_display_initial_width &&
            snap.status.applied_height == view.extended_display_initial_height) {
          updated.width = 0;
          updated.height = 0;
          updated.use_custom_resolution = false;
        } else {
          view.extended_display_started_match_local = false;
          updated.width = snap.status.applied_width;
          updated.height = snap.status.applied_height;
          if (existing_prefs.has_saved &&
              existing_prefs.width == updated.width &&
              existing_prefs.height == updated.height) {
            updated.use_custom_resolution =
                existing_prefs.use_custom_resolution;
          } else {
            const auto& ref_window = stream->window();
            const SDL_DisplayID display =
                window_work_area::DisplayOf(ref_window);
            const auto resolution_options =
                BuildExtendedDisplayResolutionOptions(
                    QueryLocalDisplayModeInventory(ref_window, display));
            updated.use_custom_resolution =
                ResolveAppliedExtendedDisplayUseCustomResolution(
                    resolution_options, updated.width, updated.height,
                    existing_prefs.has_saved,
                    existing_prefs.use_custom_resolution,
                    existing_prefs.width, existing_prefs.height);
          }
        }
        updated.refresh_rate = snap.status.refresh_rate > 0
            ? snap.status.refresh_rate
            : view.extended_display_applied_refresh_rate;
        updated.dpi_percent = snap.status.dpi_percent > 0
            ? NormalizeExtendedDisplayDpiPercent(snap.status.dpi_percent)
            : existing_prefs.dpi_percent;
        updated.allow_input = snap.status.allow_input;
        const bool valid_bounds =
            snap.status.right > snap.status.left &&
            snap.status.bottom > snap.status.top &&
            ValidExtendedDisplayCustomCoord(snap.status.left) &&
            ValidExtendedDisplayCustomCoord(snap.status.top);
        if (valid_bounds) {
          updated.has_custom_position = true;
          updated.custom_left = snap.status.left;
          updated.custom_top = snap.status.top;
        } else if (existing_prefs.has_saved &&
                   existing_prefs.has_custom_position) {
          updated.has_custom_position = true;
          updated.custom_left = existing_prefs.custom_left;
          updated.custom_top = existing_prefs.custom_top;
        }
        SaveExtendedDisplayPreferencesForSession(*props, updated);

        ExtendedDisplayCommand synced_cmd =
            BuildExtendedDisplayUpdateLayoutCommand(snap.status, true,
                                                    initial_cmd);
        synced_cmd.action = ExtendedDisplayAction::start;
        {
          std::lock_guard lock(props->extended_display_mutex_);
          props->extended_display_initial_cmd_ = synced_cmd;
        }
      }
    } else if (!snap.status_received || auto_start_after_install) {
      view.extended_display_applied_placement = initial_cmd.placement;
      view.extended_display_applied_width =
          initial_cmd.width > 0 ? initial_cmd.width : kDefaultExtendedDisplayWidth;
      view.extended_display_applied_height =
          initial_cmd.height > 0 ? initial_cmd.height : kDefaultExtendedDisplayHeight;
      view.extended_display_applied_refresh_rate =
          initial_cmd.refresh_rate > 0 ? initial_cmd.refresh_rate
                                       : kDefaultExtendedDisplayRefreshRate;
      view.extended_display_applied_dpi_percent = initial_cmd.dpi_percent;
      view.extended_display_applied_allow_input = initial_cmd.allow_input;
    } else if (snap.has_active_status) {
      view.extended_display_applied_placement = snap.last_active_status.placement;
      if (snap.last_active_status.applied_width > 0) {
        view.extended_display_applied_width = snap.last_active_status.applied_width;
      }
      if (snap.last_active_status.applied_height > 0) {
        view.extended_display_applied_height = snap.last_active_status.applied_height;
      }
      if (snap.last_active_status.refresh_rate > 0) {
        view.extended_display_applied_refresh_rate =
            snap.last_active_status.refresh_rate;
      }
      view.extended_display_applied_dpi_percent =
          snap.last_active_status.dpi_percent;
      view.extended_display_applied_allow_input =
          snap.last_active_status.allow_input;
    }
    if (auto_start_after_install) {
      ExtendedDisplayCommand start_cmd = initial_cmd;
      start_cmd.action = ExtendedDisplayAction::start;
      start_cmd = NormalizeExtendedDisplayCommand(start_cmd);
      SendExtendedDisplayCommand(props->remote_id_, start_cmd);
    }
  }

  const ExtendedDisplayState state = snap.status_received
      ? snap.status.state
      : ExtendedDisplayState::provisioning;
  const ExtendedDisplayPlacement placement =
      view.extended_display_applied_placement;
  const int width = view.extended_display_applied_width;
  const int height = view.extended_display_applied_height;
  const int refresh_rate = view.extended_display_applied_refresh_rate;
  const int dpi_percent = view.extended_display_applied_dpi_percent;
  const bool allow_input = view.extended_display_applied_allow_input;
  view.extended_display_last_state = state;

  std::string spec = std::to_string(width) + "×" + std::to_string(height) +
                     " · " + std::to_string(refresh_rate) + " Hz";
  if (dpi_percent > 0) {
    spec += " · " + std::to_string(dpi_percent) + "%";
  }

  std::string status_title;
  std::string status_message;
  bool can_install_driver = false;
  bool can_retry = false;

  switch (state) {
    case ExtendedDisplayState::active:
      if (view.position_attempts == 0 &&
          !view.extended_display_auto_fullscreen_done) {
        view.extended_display_auto_fullscreen_done = true;
        if (!view.Fullscreen()) {
          SetStreamFullscreen(view, true, /*activate_window=*/true);
        } else {
#if defined(_WIN32)
          WindowsStreamFullscreen::ActivateWindow(stream->window().win32_hwnd());
#elif defined(__APPLE__)
          MacActivateWindow(stream->window().appkit_view());
#elif defined(__linux__) && !defined(__OHOS__)
          if (auto* surface = stream->window().wayland_surface()) {
            platform::ActivateWaylandWindow(stream->window().wayland_display(),
                                            surface, {});
          }
#endif
        }
        if (allow_input && !props->view_only_.load()) {
          SetStreamKeyboardFocus(view, true);
        }
      }
      break;
    case ExtendedDisplayState::driver_missing:
      status_title = localization::Literal("宿主机缺少虚拟显示器驱动", lang);
      status_message = view.extended_display_driver_installing
          ? localization::Literal("正在请求宿主机安装虚拟显示器驱动…", lang)
          : localization::Literal(
                "Windows 宿主机尚未安装虚拟显示器驱动（usbmmidd）。", lang) +
                "\n" +
                localization::Literal(
                    "点击下方按钮将请求 Windows 宿主机自动安装虚拟显示器驱动（若未安装系统服务，宿主机端可能会弹出 UAC 授权提示）。",
                    lang);
      can_install_driver = true;
      can_retry = true;
      break;
    case ExtendedDisplayState::requires_elevation:
      status_title = localization::Literal("需要宿主机管理员权限", lang);
      status_message = view.extended_display_driver_installing
          ? localization::Literal("正在请求宿主机安装虚拟显示器驱动…", lang)
          : localization::Literal(
                "宿主机当前缺少管理员权限或系统服务，无法直接创建/安装虚拟拓展屏。",
                lang) +
                "\n" +
                localization::Literal(
                    "可点击下方按钮尝试在宿主机提权安装驱动，或在宿主机端安装 CrossDeck 系统服务后重试。",
                    lang);
      can_install_driver = true;
      can_retry = true;
      break;
    case ExtendedDisplayState::stopping:
      status_title = localization::Literal("正在退出拓展屏…", lang);
      status_message = localization::Literal(
          "正在通知宿主机安全回收虚拟显示器…", lang);
      break;
    case ExtendedDisplayState::failed:
      status_title =
          snap.status.reason == kExtendedDisplayReasonUnsupported
              ? localization::Literal("宿主机不支持拓展屏", lang)
              : localization::Literal("拓展屏启动失败", lang);
      status_message = FormatExtendedDisplayReason(snap.status.reason, lang);
      can_retry = snap.status.reason != kExtendedDisplayReasonUnsupported &&
                  snap.status.reason != kExtendedDisplayReasonPackageMissing &&
                  snap.status.reason != kExtendedDisplayReasonRebootRequired;
      break;
    case ExtendedDisplayState::idle:
      status_title = localization::Literal("正在创建 Windows 虚拟拓展屏…", lang);
      status_message = view.extended_display_driver_installing
          ? localization::Literal("正在请求宿主机安装虚拟显示器驱动…", lang)
          : localization::Literal(
                "正在配置虚拟拓展屏分辨率与桌面排列，完成后将自动进入全屏显示。",
                lang);
      can_retry = !view.extended_display_driver_installing;
      break;
    case ExtendedDisplayState::provisioning:
    default:
      status_title = localization::Literal("正在创建 Windows 虚拟拓展屏…", lang);
      status_message = view.extended_display_driver_installing
          ? localization::Literal("正在请求宿主机安装虚拟显示器驱动…", lang)
          : localization::Literal(
                "正在配置虚拟拓展屏分辨率与桌面排列，完成后将自动进入全屏显示。",
                lang);
      break;
  }

  stream->set_extended_display_state(static_cast<int>(state));
  stream->set_extended_display_placement(static_cast<int>(placement));
  stream->set_extended_display_spec(UiText(spec));
  stream->set_extended_display_allow_input(allow_input);
  stream->set_extended_display_status_title(UiText(status_title));
  stream->set_extended_display_status_message(UiText(status_message));
  stream->set_extended_display_can_install_driver(can_install_driver);
  stream->set_extended_display_driver_installing(
      view.extended_display_driver_installing);
  stream->set_extended_display_can_retry(can_retry);
}

bool GuiApplication::EnterGameMouseLock(StreamView& view) {
#ifndef __OHOS__
  if (view.window->get_game_mouse_active()) return true;
  if (!view.window->window().set_relative_mouse_capture(true)) {
    return false;
  }
  view.game_motion = {};
  view.next_game_mouse_send = {};
#if defined(__APPLE__)
  view.raw_mouse.Start();
#endif
  view.window->set_game_mouse_active(true);
  SyncLocalImeState();
  SyncGameCursorPosition(view);
  view.SyncPresentationModes();
  UpdateRelativeMouseTimer();
  return true;
#else
  (void)view;
  return false;
#endif
}

void GuiApplication::ReleaseGameMouseLock(StreamView& view, bool align_pointer) {
  view.next_game_mouse_send = {};
  view.game_motion = {};
#if defined(__APPLE__)
  view.raw_mouse.Stop();
#endif
  if (!view.window->get_game_mouse_active()) return;
  if (!ui_->pressed_mouse_buttons.empty() &&
      controlled_remote_id_ == view.session->remote_id_ &&
      ui_->gallery_control_id.empty()) {
    ReleasePressedMouseButtons(true);
  }
  view.window->set_game_mouse_active(false);
  view.window->set_game_cursor_x(-1);
#ifndef __OHOS__
  view.window->window().set_relative_mouse_capture(false);
#endif
  if (align_pointer) {
    const auto& props = view.session;
    std::optional<VideoPoint> remote_cursor;
    {
      std::lock_guard lock(props->remote_cursor_state_mutex_);
      if (props->connection_status_.load() == MiniRtcConnectionConnected &&
          props->remote_cursor_state_received_) {
        const auto& cursor = props->remote_cursor_state_;
        if (cursor.position_valid &&
            cursor.display_id == props->selected_display_.load()) {
          remote_cursor = VideoPoint{
              std::clamp(cursor.x + cursor.visual_offset_x, 0.0f, 1.0f),
              std::clamp(cursor.y + cursor.visual_offset_y, 0.0f, 1.0f)};
        }
      }
    }
    if (remote_cursor) {
      int video_w = 0;
      int video_h = 0;
      {
        std::lock_guard lock(props->video_frame_mutex_);
        video_w = props->video_width_;
        video_h = props->video_height_;
      }
      if (video_w > 0 && video_h > 0) {
        const float area_w = view.window->get_video_area_width();
        const float area_h = view.window->get_video_area_height();
        const float scale = (std::min)(area_w / video_w, area_h / video_h);
        if (scale > 0.0f) {
          const float local_x =
              area_w * 0.5f + (remote_cursor->x - 0.5f) * video_w * scale;
          const float local_y =
              area_h * 0.5f + (remote_cursor->y - 0.5f) * video_h * scale;
          PlaceStreamControlPointer(
              view.window->window(), local_x,
              view.window->get_video_area_top() + local_y);
        }
      }
    }
  }
  view.SyncNativeCursor();
  view.SyncPresentationModes();
  SyncLocalImeState();
#ifndef __OHOS__
  UpdateRelativeMouseTimer();
#endif
}

void GuiApplication::SyncSmartGameMouse(StreamView& view) {
#ifndef __OHOS__
  auto& stream = view.window;
  if (!stream->get_game_mode_enabled()) {
    view.smart_game_mouse.Reset();
    return;
  }
  if (view.game_exit_requested) {
    EndGameMouse(view);
    return;
  }
  const auto& props = view.session;
  const bool game_mouse_available =
      view.Visible() && props->relative_mouse_supported_ &&
      props->control_mouse_ && !props->view_only_ &&
      props->connection_status_.load() == MiniRtcConnectionConnected;
  if (!game_mouse_available) {
    EndGameMouse(view);
    return;
  }
  const bool always_lock = config_center_->IsGameMouseAlwaysLockEnabled();
  const bool eligible =
      focus_on_stream_window_ && ui_->input_display < 0 &&
      controlled_remote_id_ == props->remote_id_ &&
      ui_->gallery_control_id.empty() && !stream->get_local_input_active() &&
      !stream->get_fullscreen_transitioning();
  if (always_lock) {
    view.smart_game_mouse.Reset();
    if (!eligible) {
      EndGameMouse(view);
    } else if (stream->get_game_mouse_active()) {
      FlushGameMouseMotion(view);
    }
    return;
  }

  SmartGameCursorVisibility cursor_visibility =
      SmartGameCursorVisibility::Unknown;
  {
    std::lock_guard lock(props->remote_cursor_state_mutex_);
    cursor_visibility = ClassifySmartGameCursor(
        props->remote_cursor_state_received_, props->remote_cursor_state_);
  }
  const auto now = std::chrono::steady_clock::now();
  bool pointer_in_video =
      stream->get_remote_cursor_over_frame() &&
      !stream->get_control_overlay_active();
#if defined(__APPLE__) || defined(_WIN32)
  if (view.direct_scanout_policy.IsTopWakeActive(now)) {
    pointer_in_video = false;
  }
#endif
  SmartGameMouseInput sm_in{};
  sm_in.game_mode_enabled = true;
  sm_in.always_lock = false;
  sm_in.eligible = eligible;
  sm_in.pointer_in_video = pointer_in_video;
  sm_in.currently_locked = stream->get_game_mouse_active();
  sm_in.cursor = cursor_visibility;

  const auto action = view.smart_game_mouse.Update(sm_in, now);
  if (action == SmartGameMouseAction::EnterRelativeLock) {
    FlushPointerMove();
    if (!EnterGameMouseLock(view)) {
      LOG_WARN("Smart game mouse could not acquire relative capture; staying on hardware cursor");
    }
  } else if (action == SmartGameMouseAction::ReleaseToHardware) {
    ReleaseGameMouseLock(view, /*align_pointer=*/eligible);
  } else if (stream->get_game_mouse_active()) {
    FlushGameMouseMotion(view);
  }
#else
  (void)view;
#endif
}

void GuiApplication::EndGameMouse(StreamView& view) {
  if (!view.window->get_game_mode_enabled()) return;
  view.game_exit_requested = false;
  view.smart_game_mouse.Reset();
  view.next_game_mouse_send = {};
#if defined(__APPLE__) || defined(_WIN32)
  view.direct_scanout_policy.OnGameModeDisabled();
#endif
#if defined(_WIN32)
  view.windowed_d3d11_policy.OnGameModeDisabled();
#endif
#if defined(__APPLE__)
  view.raw_mouse.Stop();
#endif
  view.window->set_game_mode_enabled(false);
  if (view.window->get_game_mouse_active()) {
    if (controlled_remote_id_ == view.session->remote_id_ && ui_->gallery_control_id.empty())
      ReleasePressedMouseButtons(true);
    view.window->set_game_mouse_active(false);
    view.window->set_game_cursor_x(-1);
#ifndef __OHOS__
    view.window->window().set_relative_mouse_capture(false);
#endif
  }
  SyncLocalImeState();
  view.window->invoke_reset_pressed_input();
  view.SyncNativeCursor();
  view.SyncPresentationModes();
  const bool keep_fullscreen_hud =
      view.window->get_fullscreen_enabled() &&
      !view.window->get_extended_display_mode() &&
      (view.window->get_game_mode_enabled() ||
       ConfigCenter::NormalizeGameModeHudStyle(view.window->get_game_hud_style()) !=
           ConfigCenter::kGameModeHudStyleOff);
  if (!view.session->net_traffic_stats_button_pressed_ && !keep_fullscreen_hud) {
    view.presenter.UpdateDirectScanoutStatsOverlay({});
  }
  view.window->set_direct_scanout_active(view.presenter.IsDirectScanoutActive());
#ifndef __OHOS__
  UpdateRelativeMouseTimer();
#endif
}

#ifndef __OHOS__
void GuiApplication::UpdateRelativeMouseTimer() {
  if (!ui_) return;
  bool game_active = false;
  bool sensitivity_active = false;
  for (const auto& [_, view] : ui_->streams) {
    if (view.window->get_game_mouse_active()) {
      game_active = true;
    }
    if (view.sensitivity_capture == StreamView::SensitivityCapture::Active) {
      sensitivity_active = true;
    }
  }
  if (game_active || sensitivity_active) {
    const auto interval = game_active ? 2ms : 4ms;
    if (!ui_->relative_mouse_timer.running() ||
        ui_->relative_mouse_timer.interval() != interval) {
      ui_->relative_mouse_timer.start(
          slint::TimerMode::Repeated, interval,
          [this] { PollRelativeMouseMotion(); });
    }
  } else if (ui_->relative_mouse_timer.running()) {
    ui_->relative_mouse_timer.stop();
  }
}

void GuiApplication::PollRelativeMouseMotion() {
  if (exit_ || !ui_) {
    if (ui_) ui_->relative_mouse_timer.stop();
    return;
  }
  for (auto& [_, view] : ui_->streams) {
    const auto& props = view.session;
    const bool visible = view.Visible();
    const auto status = props->connection_status_.load();
    if (view.window->get_game_mouse_active()) {
      const bool game_mouse_available = visible && props->relative_mouse_supported_ &&
          props->control_mouse_ && !props->view_only_ &&
          status == MiniRtcConnectionConnected;
      if (game_mouse_available && focus_on_stream_window_ && ui_->input_display < 0 &&
          controlled_remote_id_ == props->remote_id_ &&
          !view.window->get_local_input_active()) {
        FlushGameMouseMotion(view, true);
      } else if (!game_mouse_available ||
                 config_center_->IsGameMouseAlwaysLockEnabled()) {
        EndGameMouse(view);
      } else {
        ReleaseGameMouseLock(view, false);
      }
    }
    if (view.sensitivity_capture == StreamView::SensitivityCapture::Active) {
      if (visible && focus_on_stream_window_ && ui_->input_display < 0 &&
          controlled_remote_id_ == props->remote_id_ &&
          ui_->gallery_control_id.empty() && props->control_mouse_ &&
          !props->view_only_ && status == MiniRtcConnectionConnected &&
          !view.window->get_local_input_active() &&
          !view.window->get_fullscreen_transitioning()) {
        FlushSensitivityCapture(view);
      } else {
        EndSensitivityCapture(view);
      }
    }
  }
  UpdateRelativeMouseTimer();
}
#endif

void GuiApplication::SendGamepadState(const std::string& remote_id,
                                      const GamepadState& state,
                                      bool reliable) {
  if (remote_id.empty() || !ValidGamepadState(state)) return;
  const auto props = FindRemoteSession(remote_id);
  if (!props || !props->peer_ || props->closing_ ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return;
  }
  const bool is_release_or_disconnect =
      !state.connected ||
      (state.buttons == 0 && state.left_x == 0 && state.left_y == 0 &&
       state.right_x == 0 && state.right_y == 0 && state.left_trigger == 0 &&
       state.right_trigger == 0);
  if (props->view_only_.load() && !is_release_or_disconnect) {
    return;
  }
  RemoteAction action{};
  action.type = ControlType::gamepad_state;
  action.gamepad = state;
  const auto payload = action.to_json();
  if (payload.empty()) return;
  const int result =
      reliable
          ? MiniRtcSendReliableDataFrame(props->peer_, payload.data(),
                                         payload.size(),
                                         props->control_data_label_.c_str())
          : MiniRtcSendDataFrame(props->peer_, payload.data(), payload.size(),
                                 props->data_label_.c_str());
  if (result != 0) {
    LOG_DEBUG("Send gamepad state failed, reliable={} ret={}", reliable,
              result);
  }
}

void GuiApplication::ReleaseGamepadForSession(const std::string& remote_id,
                                              bool emit_disconnect) {
  if (remote_id.empty()) return;
  gamepad_gate_.OnSessionClosed(remote_id);
  if (gamepad_capture_ && gamepad_bound_remote_id_ == remote_id) {
    const auto now = std::chrono::steady_clock::now();
    gamepad_target_remote_id_ = remote_id;
    gamepad_capture_->ResetAndStopAll(emit_disconnect, now);
    gamepad_capture_->SetFocused(false, now);
    gamepad_capture_->SetEnabled(false, now);
    gamepad_target_remote_id_.clear();
    gamepad_bound_remote_id_.clear();
  }
  if (auto props = FindRemoteSession(remote_id)) {
    std::lock_guard lock(props->gamepad_mutex_);
    props->pending_gamepad_rumbles_.fill(std::nullopt);
  }
  UpdateGamepadPollTimer();
}

void GuiApplication::ReleaseAllGamepadState(bool emit_disconnect) {
  gamepad_gate_.Reset();
  if (gamepad_capture_) {
    const auto now = std::chrono::steady_clock::now();
    gamepad_target_remote_id_ = gamepad_bound_remote_id_;
    gamepad_capture_->ResetAndStopAll(emit_disconnect, now);
    gamepad_capture_->SetFocused(false, now);
    gamepad_capture_->SetEnabled(false, now);
    gamepad_target_remote_id_.clear();
  }
  gamepad_bound_remote_id_.clear();
  if (ui_) {
    ui_->gamepad_poll_timer.stop();
  }
}

void GuiApplication::UpdateGamepadPollTimer() {
  if (!ui_) return;
  const bool should_poll =
      !exit_ && gamepad_capture_ && gamepad_capture_->IsActive();
  if (should_poll) {
    constexpr auto kInterval = 4ms;
    if (!ui_->gamepad_poll_timer.running() ||
        ui_->gamepad_poll_timer.interval() != kInterval) {
      ui_->gamepad_poll_timer.start(slint::TimerMode::Repeated, kInterval,
                                    [this] { PollGamepadCapture(); });
    }
  } else if (ui_->gamepad_poll_timer.running()) {
    ui_->gamepad_poll_timer.stop();
  }
}

void GuiApplication::SyncGamepadCapture() {
  if (exit_ || !ui_ || !gamepad_capture_) return;
  if (ui_->streams.empty() && gamepad_bound_remote_id_.empty()) {
    gamepad_capture_->ReleaseBackendIfIdle();
    UpdateGamepadPollTimer();
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const bool passthrough_enabled =
      config_center_ && config_center_->IsGamepadPassthroughEnabled();
  if (!passthrough_enabled && gamepad_bound_remote_id_.empty()) {
    gamepad_capture_->ReleaseBackendIfIdle();
    UpdateGamepadPollTimer();
    return;
  }
  const bool rumble_enabled =
      config_center_ && config_center_->IsGamepadRumbleEnabled();
  gamepad_capture_->SetRumbleEnabled(rumble_enabled);

  const auto build_input = [&](const StreamView& view) {
    GamepadControlInput in{};
    const auto& props = view.session;
    if (!props || props->closing_) return in;
    in.connected =
        props->connection_status_.load() == MiniRtcConnectionConnected;
    const bool main_visible = view.Visible();
    bool display_visible = false;
    if (ui_->input_display >= 0) {
      if (const auto dit = view.display_windows.find(ui_->input_display);
          dit != view.display_windows.end()) {
        auto& dwin = dit->second.window->window();
        display_visible = dwin.is_visible() && !dwin.is_minimized();
      }
    } else if (ui_->input_remote_app_slot >= 1) {
      if (const auto rit = view.remote_app_windows.find(ui_->input_remote_app_slot);
          rit != view.remote_app_windows.end()) {
        auto& rwin = rit->second.window->window();
        display_visible = rwin.is_visible() && !rwin.is_minimized();
      }
    }
    in.window_visible = main_visible || display_visible;
    in.window_focused = focus_on_stream_window_ &&
                        ui_->gallery_control_id.empty() &&
                        controlled_remote_id_ == props->remote_id_;
    in.local_input_active = view.window->get_local_input_active();
    in.file_transfer_overlay_open = view.window->get_file_transfer_visible();
    in.view_only = props->view_only_.load();
    in.control_enabled = props->control_mouse_;
    in.wall_managed = props->wall_managed_.load();
    in.no_screen_only = props->IsNoScreenOnly();
    in.passthrough_enabled = passthrough_enabled;
    {
      std::lock_guard lock(props->gamepad_mutex_);
      in.remote_supports_gamepad = props->remote_supports_gamepad_;
      in.remote_max_slots = props->remote_gamepad_max_slots_;
      in.remote_driver_status = props->remote_gamepad_driver_status_;
    }
    return in;
  };

  std::string candidate_id;
  GamepadControlInput candidate_in{};
  if (focus_on_stream_window_ && ui_->gallery_control_id.empty() &&
      !controlled_remote_id_.empty()) {
    if (auto* focused = FindStreamView(controlled_remote_id_)) {
      candidate_id = controlled_remote_id_;
      candidate_in = build_input(*focused);
    }
  }

  const auto decision = gamepad_gate_.Evaluate(candidate_id, candidate_in);

  if (!gamepad_bound_remote_id_.empty()) {
    bool keep_bound = false;
    if (decision.active && decision.active_remote_id == gamepad_bound_remote_id_) {
      keep_bound = true;
    } else if (!decision.active) {
      if (auto* bound_view = FindStreamView(gamepad_bound_remote_id_)) {
        const auto bound_in = build_input(*bound_view);
        keep_bound = bound_in.connected && !bound_in.view_only &&
                     bound_in.control_enabled && !bound_in.wall_managed &&
                     !bound_in.no_screen_only && bound_in.passthrough_enabled &&
                     bound_in.remote_supports_gamepad &&
                     bound_in.remote_max_slots > 0 &&
                     IsGamepadDriverReady(bound_in.remote_driver_status);
      }
    }
    if (!keep_bound) {
      gamepad_target_remote_id_ = gamepad_bound_remote_id_;
      gamepad_capture_->ResetAndStopAll(/*emit_disconnect=*/true, now);
      gamepad_capture_->SetFocused(false, now);
      gamepad_capture_->SetEnabled(false, now);
      gamepad_target_remote_id_.clear();
      gamepad_bound_remote_id_.clear();
    }
  }

  if (decision.active) {
    gamepad_bound_remote_id_ = decision.active_remote_id;
    gamepad_target_remote_id_ = decision.active_remote_id;
    gamepad_capture_->SetEnabled(true, now);
    gamepad_capture_->SetFocused(true, now);
  } else if (!gamepad_bound_remote_id_.empty()) {
    gamepad_target_remote_id_ = gamepad_bound_remote_id_;
    gamepad_capture_->SetFocused(false, now);
  } else {
    gamepad_capture_->SetFocused(false, now);
    gamepad_capture_->SetEnabled(false, now);
  }

  for (auto& [id, view] : ui_->streams) {
    std::array<std::optional<GamepadRumble>, kMaxGamepadSlots> rumbles{};
    {
      std::lock_guard lock(view.session->gamepad_mutex_);
      rumbles.swap(view.session->pending_gamepad_rumbles_);
    }
    for (const auto& opt : rumbles) {
      if (!opt) continue;
      const bool is_stop = IsGamepadRumbleStop(*opt);
      if (is_stop) {
        if (id == gamepad_bound_remote_id_ || gamepad_bound_remote_id_.empty()) {
          gamepad_capture_->ApplyRumble(*opt, now);
        }
      } else if (decision.active && id == decision.active_remote_id &&
                 CanApplyGamepadRumble(candidate_in, rumble_enabled, false)) {
        gamepad_capture_->ApplyRumble(*opt, now);
      }
    }
  }

  gamepad_capture_->Poll(now);
  UpdateGamepadPollTimer();
}

void GuiApplication::PollGamepadCapture() {
  if (exit_ || !ui_ || !gamepad_capture_) {
    if (ui_) ui_->gamepad_poll_timer.stop();
    return;
  }
  SyncGamepadCapture();
}

bool GuiApplication::FlushGameMouseMotion(StreamView& view, bool force) {
#ifndef __OHOS__
  double winit_dx = 0, winit_dy = 0;
  if (view.game_exit_requested) {
    EndGameMouse(view);
    return false;
  }
  if (!view.window->get_game_mouse_active()) return true;
  const auto now = std::chrono::steady_clock::now();
  if (!force && now < view.next_game_mouse_send) return true;
  if (view.window->window().take_relative_mouse_motion(winit_dx, winit_dy)) {
    double dx = winit_dx;
    double dy = winit_dy;
#if defined(__APPLE__)
    double raw_dx = 0, raw_dy = 0;
    if (view.raw_mouse.TakeDelta(raw_dx, raw_dy)) {
      dx = raw_dx;
      dy = raw_dy;
    }
#endif
    if (dx || dy) {
      const float gain = config_center_->GetGameMouseSensitivityPercent() / 100.0f;
      RemoteAction action{};
      action.type = ControlType::mouse;
      action.m = view.game_motion.Move(static_cast<float>(dx * gain),
                                       static_cast<float>(dy * gain));
      if (action.m.dx || action.m.dy) {
        SendRemoteInput(action);
        view.next_game_mouse_send = now + 2ms;
      }
    }
    return true;
  }
#else
  (void)force;
#endif
  EndGameMouse(view);
  return false;
}

void GuiApplication::FlushPointerMove() {
  ui_->pointer_timer.stop();
  auto move = std::exchange(ui_->pending_move, std::nullopt);
  if (!move) return;
  const auto session = ui_->move_session.lock();
  if (session && session == FindRemoteSession(controlled_remote_id_) && session->control_mouse_ &&
      move->mouse_display == ui_->PointerDisplay(*session) &&
      move->remote_app_slot == ui_->pointer_remote_app_slot) {
    SendRemoteInput(*move);
    ui_->next_pointer_send = std::chrono::steady_clock::now() + 4ms;
  }
}

void GuiApplication::SendPointerInput(int button, int kind, float x, float y,
                                      bool shift, bool relative) {
  auto props = FindRemoteSession(controlled_remote_id_);
  if (!props || !props->peer_ || !props->control_mouse_) {
    return;
  }
  if (kind == 0) {
    // Losing mouse capture can cancel a gesture before the focus event.
    if (!ui_->gallery_control_id.empty() && gallery_group_control_id_.empty())
      ReleasePressedInput();
    else
      ReleaseControl();
    return;
  }
  if (kind == 2 && !ui_->pressed_mouse_buttons.count(button)) return;
  const int left_btn = static_cast<int>(slint::PointerEventButton::Left);
  const bool remote_app_target =
      !relative && ui_->gallery_control_id.empty() &&
      (ui_->input_remote_app_slot >= 1 ||
       (ui_->input_display < 0 && IsRemoteAppActive(props->remote_id_)));
  const bool allow_extrapolation =
      remote_app_target && (kind == 3 || kind == 2) &&
      ui_->pressed_mouse_buttons.count(left_btn) != 0;
  auto point = relative
      ? VideoPoint{}
      : MapRemotePointer(*props, x, y, true, allow_extrapolation);
  if (!point) {
    if (kind != 2) return;
    point = VideoPoint{ui_->pointer_x, ui_->pointer_y};
  }

  RemoteAction action{};
  action.type = ControlType::mouse;
  action.m = {};
  action.m.x = point->x;
  action.m.y = point->y;
  action.m.relative = relative;
  action.mouse_display = relative ? -1 : ui_->PointerDisplay(*props);
  if (!relative) {
    if (ui_->input_remote_app_slot >= 1) {
      action.remote_app_slot = ui_->input_remote_app_slot;
    } else if (ui_->input_display < 0 && ui_->gallery_control_id.empty() &&
               IsRemoteAppActive(props->remote_id_)) {
      action.remote_app_slot = 0;
    }
  }
  // Slint enum order: Cancel=0, Down=1, Up=2, Move=3.
  if (kind == 3) {
    action.m.flag = MouseFlag::move;
  } else if (kind == 1 || kind == 2) {
    const auto flag = PointerButtonFlag(button, kind == 1);
    if (!flag) return;
    if (kind == 1 && IsSideButton(*flag) && !props->side_buttons_supported_ &&
        gallery_group_control_id_ != controlled_remote_id_) return;
    action.m.flag = *flag;
  } else {
    return;
  }

  if (kind != 3) FlushPointerMove();
  if (kind == 1) {
    SyncPointerShift(shift);
    ui_->pressed_mouse_buttons.insert(button);
  }
  if (kind == 2) ui_->pressed_mouse_buttons.erase(button);
  ui_->pointer_display = action.mouse_display;
  ui_->pointer_remote_app_slot = action.remote_app_slot;
  ui_->pointer_x = point->x;
  ui_->pointer_y = point->y;
  if (kind == 3 && !relative) {
    // Send the first move immediately. Keep the latest absolute endpoint of a
    // burst and flush it before a click or scroll. Relative deltas are additive.
    ui_->pending_move = action;
    ui_->move_session = props;
    const auto delay = ui_->next_pointer_send - std::chrono::steady_clock::now();
    if (delay <= decltype(delay)::zero()) FlushPointerMove();
    else if (!ui_->pointer_timer.running())
      ui_->pointer_timer.start(slint::TimerMode::SingleShot,
          std::chrono::ceil<std::chrono::milliseconds>(delay), [this] { FlushPointerMove(); });
    return;
  }
  SendRemoteInput(action);
}

void GuiApplication::SendScrollInput(float delta_x, float delta_y, float x,
                                     float y, bool shift, bool precise, bool relative) {
  FlushPointerMove();
  auto props = FindRemoteSession(controlled_remote_id_);
  if (!props || !props->peer_ || !props->control_mouse_) {
    return;
  }
  const auto point = relative ? VideoPoint{} : MapRemotePointer(*props, x, y);
  if (!point) {
    return;
  }
  RemoteAction action{};
  action.type = ControlType::mouse;
  action.m.x = point->x;
  action.m.y = point->y;
  action.m.relative = relative;
  action.mouse_display = relative ? -1 : ui_->PointerDisplay(*props);
  if (!relative) {
    if (ui_->input_remote_app_slot >= 1) {
      action.remote_app_slot = ui_->input_remote_app_slot;
    } else if (ui_->input_display < 0 && ui_->gallery_control_id.empty() &&
               IsRemoteAppActive(props->remote_id_)) {
      action.remote_app_slot = 0;
    }
  }
  const bool vertical = std::abs(delta_y) >= std::abs(delta_x);
  const float delta = vertical ? delta_y : delta_x;
  action.m.flag =
      vertical ? MouseFlag::wheel_vertical : MouseFlag::wheel_horizontal;
  ui_->pointer_display = action.mouse_display;
  ui_->pointer_remote_app_slot = action.remote_app_slot;
  ui_->pointer_x = point->x;
  ui_->pointer_y = point->y;
  SyncPointerShift(shift);
  SendRemoteInput(action, delta, precise);
}

#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
KeyboardLayoutMode GuiApplication::CurrentKeyboardLayoutMode(MappedTypingKeys& keys) {
  if (controlled_remote_id_.empty()) return KeyboardLayoutMode::Physical;
  if (auto* view = FindStreamView(controlled_remote_id_);
      ui_->input_display < 0 && ui_->input_remote_app_slot < 1 &&
      ui_->gallery_control_id.empty() && view && view->window->get_game_mode_enabled())
    return KeyboardLayoutMode::Physical;
  if (gallery_group_control_id_ != controlled_remote_id_) {
    const auto props = FindRemoteSession(controlled_remote_id_);
    if (!props) return KeyboardLayoutMode::Physical;
    std::lock_guard lock(props->remote_version_mutex_);
    keys.Include(props->key_profile_);
    return props->keyboard_layout_mode_.load();
  }
  // A group shares one physical key state. Use text only when every
  // recipient can consume the same sequence of commits and shortcuts.
  std::shared_lock lock(remote_sessions_mutex_);
  auto mode = KeyboardLayoutMode::Text;
  bool has_recipient = false;
  for (const auto& [id, props] : remote_sessions_) {
    if (!props || !props->peer_ || props->closing_ || props->view_only_ ||
        props->connection_status_ != MiniRtcConnectionConnected) continue;
    std::lock_guard version_lock(props->remote_version_mutex_);
    keys.Include(props->key_profile_);
    const auto peer_mode = props->keyboard_layout_mode_.load();
    if (peer_mode == KeyboardLayoutMode::Physical) return peer_mode;
    mode = (std::min)(mode, peer_mode);
    has_recipient = true;
  }
  return has_recipient ? mode : KeyboardLayoutMode::Physical;
}
#endif

void GuiApplication::SendKeyInput(const std::string& text, bool pressed,
                                  bool control, bool alt, bool shift,
                                  bool meta) {
  (void)control;
  (void)alt;
  (void)meta;
  auto props = FindRemoteSession(controlled_remote_id_);
  if (!props || !props->peer_ || !props->control_mouse_ ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return;
  }


  // Native capture forwards the event independently. Slint keyboard events
  // are used only by platforms whose native capture backend is unavailable.
  if (keyboard_capturer_is_started_ && !keyboard_capturer_uses_window_events_) {
    return;
  }

#ifdef __APPLE__
  if (IsMacCrossDeskKeyboardEvent()) return;
#endif
  const int virtual_key = SlintKeyToWindowsVk(text);
#ifdef _WIN32
  if (ui_) {
    const bool local_ime_active = devices_.IsLocalImeEnabled();
    const bool local_ime_composing = devices_.IsLocalImeComposing();
    const bool vk_valid = virtual_key > 0 && virtual_key < 256;
    if (vk_valid &&
        ui_->local_ime_suppressed_window_keys.test(
            static_cast<size_t>(virtual_key))) {
      if (!pressed) {
        ui_->local_ime_suppressed_window_keys.reset(
            static_cast<size_t>(virtual_key));
      }
      return;
    }
    if (local_ime_active && pressed &&
        (!vk_valid || !keyboard_.HasWindowPress(virtual_key))) {
      const bool alt_gr =
          (keyboard_.HasWindowPress(VK_RMENU) || GetKeyState(VK_RMENU) < 0) &&
          !keyboard_.HasWindowPress(VK_LMENU) && GetKeyState(VK_LMENU) >= 0 &&
          !keyboard_.HasWindowPress(VK_RCONTROL) &&
          GetKeyState(VK_RCONTROL) >= 0;
      const bool ctrl_held =
          control || (GetKeyState(VK_CONTROL) < 0 && !alt_gr);
      const bool alt_held = alt || (GetKeyState(VK_MENU) < 0 && !alt_gr);
      const bool win_held =
          meta || GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0;
      if (ShouldPassKeyToLocalIme(local_ime_active, local_ime_composing,
                                  static_cast<uint32_t>(virtual_key),
                                  ctrl_held, alt_held, win_held, alt_gr)) {
        if (vk_valid) {
          ui_->local_ime_suppressed_window_keys.set(
              static_cast<size_t>(virtual_key));
        }
        return;
      }
      if (virtual_key == 0 && !ctrl_held && !alt_held && !win_held) {
        const auto cp = DecodeFirstUtf8CodePoint(text);
        if (cp >= 0x20 && !(cp >= 0x7f && cp <= 0x9f) &&
            !(cp >= 0xF700 && cp <= 0xF8FF)) {
          return;
        }
      }
    }
  }
#endif
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  const auto character = DecodeFirstUtf8CodePoint(text);
  MappedTypingKeys mapped_keys;
  const auto layout_mode = CurrentKeyboardLayoutMode(mapped_keys);
#ifdef __APPLE__
  const bool mapped = mapped_keys.Matches(virtual_key, meta, shift, alt, control);
#else
  const bool mapped = mapped_keys.Matches(virtual_key, control, shift, alt, meta);
#endif
  if (character > 0x20 && !(character >= 0x7f && character <= 0x9f) &&
      !(character >= 0xF700 && character <= 0xF8FF) &&
      !mapped && TranslatesLayoutKeys(layout_mode) &&
      !mapped_keys.ShortcutHeld([this](int vk) { return keyboard_.HasWindowPress(vk); }) && (
#if defined(__linux__) && !defined(__OHOS__)
          keyboard_.UsesWaylandWindow() ||
#endif
          !keyboard_.HasWindowPress(virtual_key))) {
    // Slint already provides layout-resolved text when the native hook is unavailable.
    bool text_chord = !control && !alt;
#ifdef _WIN32
    if (!text_chord && !meta && character <= 0xffff &&
        keyboard_.HasWindowPress(VK_RMENU) && !keyboard_.HasWindowPress(VK_LMENU) &&
        !keyboard_.HasWindowPress(VK_RCONTROL)) {
      // Right Alt is also an ordinary shortcut modifier on some layouts.
      const SHORT stroke = VkKeyScanExW(static_cast<wchar_t>(character), GetKeyboardLayout(0));
      text_chord = stroke != -1 && (HIBYTE(stroke) & 6) == 6;  // Ctrl + Alt
    }
#elif defined(__APPLE__)
    // Slint maps Command to control and Control to meta. Option selects characters.
    text_chord = !control;
#endif
    if (!meta && text_chord) {
#ifdef _WIN32
      const bool caps_lock = (GetKeyState(VK_CAPITAL) & 1) != 0;
#elif defined(__linux__) && !defined(__OHOS__)
      // The X11 window fallback receives layout-resolved letters too.
      XkbStateRec state{};
      const bool caps_lock = virtual_key >= 'A' && virtual_key <= 'Z' &&
          !keyboard_.UsesWaylandWindow() && ui_->x11_focus_display &&
          XkbGetState(ui_->x11_focus_display, XkbUseCoreKbd, &state) == Success &&
          (state.mods & LockMask);
#else
      constexpr bool caps_lock = false;
#endif
      const bool prefer_key = text.size() == 1 &&
          ImeTypingKey(character, shift, layout_mode, caps_lock) == virtual_key;
      keyboard_.SyncPointerShift(shift);
      keyboard_.SendWindowKey(virtual_key, pressed, shift, false, text, prefer_key);
      return;
    }
  }
#endif
  keyboard_.SendWindowKey(virtual_key, pressed, shift, text == "\x13");
}

void GuiApplication::OpenFileDialog(const std::string& title,
                                   std::function<void(std::string)> completion) {
  if (!ui_ || exit_) return;
  if (ui_->file_dialog_open) {
    completion({});
    return;
  }
  ui_->file_dialog_open = true;
  std::weak_ptr<void> lifetime = ui_->file_dialog_lifetime;
  auto finished = [this, lifetime, completion = std::move(completion)](std::string path) {
    // Native callbacks can arrive after cancellation during application exit.
    if (lifetime.expired()) return;
    ui_->file_dialog_open = false;
    if (!exit_) {
      if (!path.empty()) {
        const auto parent = PathFromUtf8(path).parent_path();
        if (!parent.empty()) {
          transfers_.RememberBrowserDirectory("", false, PathToUtf8(parent));
        }
      }
      completion(std::move(path));
    }
  };
#if defined(__APPLE__)
  OpenNativeFileDialog(title, std::move(finished));
#else
  std::string initial_dir = transfers_.ResolveLastLocalDirectory();
  if (!initial_dir.empty() && initial_dir.back() != '/' &&
      initial_dir.back() != '\\') {
#ifdef _WIN32
    initial_dir.push_back('\\');
#else
    initial_dir.push_back('/');
#endif
  }
  const char* path =
      tinyfd_openFileDialog(title.c_str(), initial_dir.c_str(), 0, nullptr, nullptr, 0);
  finished(path ? path : "");
#endif
}

#if _WIN32
void GuiApplication::CancelWindowsPathDialog() {
  auto& picker = ui_->path_dialog;
  if (!picker) return;
  picker->stop.request_stop();
  if (picker->kind == WindowsPathKind::receive_folder) {
    if (auto* target = ui_->FindWindow(picker->gallery))
      (*target)->set_receive_folder_pending(false);
  } else {
    ui_->ForEachMainWindow([](auto& window) { window->set_feedback_exporting(false); });
  }
  picker.reset();
  ui_->file_dialog_open = false;
}

void GuiApplication::PollWindowsPathDialog() {
  auto& picker = ui_->path_dialog;
  if (!picker) return;
  auto* window_ptr = ui_->FindWindow(picker->gallery);
  if (!window_ptr) {
    CancelWindowsPathDialog();
    return;
  }
  auto& window = *window_ptr;
  const bool save = picker->kind == WindowsPathKind::diagnostic_zip;
  if (save && !window->get_feedback_open()) {
    CancelWindowsPathDialog();
    return;
  }
  if (picker->result.wait_for(0ms) != std::future_status::ready) return;
  auto result = std::move(picker->result);
  picker.reset();
  ui_->file_dialog_open = false;
  if (!save) window->set_receive_folder_pending(false);
  try {
    auto path = result.get();
    if (save) {
      SaveDiagnosticLogs(std::move(path));
    } else if (window->get_settings_open() && !path.empty()) {
      window->set_file_save_path(UiText(path));
      transfers_.RememberBrowserDirectory("", false, path);
    }
  } catch (const std::exception& error) {
    LOG_WARN("Windows file dialog failed: {}", error.what());
    if (save) FinishDiagnosticExport(feedback::ExportError::write_failed);
  }
}
#endif

std::string GuiApplication::DiagnosticReport(bool failure) const {
  const bool custom = config_center_->IsSelfHosted();
  const auto host = custom ? config_center_->GetSignalServerHost() : config_center_->GetDefaultServerHost();
  const int port = custom ? config_center_->GetSignalServerPort() : config_center_->GetDefaultSignalServerPort();
  char report[2048]{};
  if (MiniRtcReadDiagnosticReport(DiagnosticDirectory().c_str(), host.c_str(), port,
                                  failure, report, sizeof(report)) != 0) return {};
  return std::string("CrossDeck ") + CROSSDESK_VERSION + " (" + SDL_GetPlatform() + ")\n" + report;
}

void GuiApplication::ExportDiagnosticLogs(bool gallery_window) {
  if (!ui_ || exit_ || ui_->file_dialog_open || ui_->diagnostic_export.valid()) return;
  ui_->ForEachMainWindow([](auto& window) {
    window->set_feedback_exporting(true);
    window->set_feedback_status("");
    window->set_feedback_saved_path("");
    window->set_feedback_succeeded(false);
  });
  const auto filename = feedback::DiagnosticFileName();
  const auto title = localization::Literal("导出诊断日志", localization_language_index_);
#ifdef _WIN32
  if (!ui_->StartPathDialog(gallery_window, WindowsPathKind::diagnostic_zip, title, filename))
    FinishDiagnosticExport(feedback::ExportError::write_failed);
#else
  (void)gallery_window;
  ui_->file_dialog_open = true;
  std::weak_ptr<void> lifetime = ui_->file_dialog_lifetime;
  auto finished = [this, lifetime](std::string path) {
    if (lifetime.expired()) return;
    ui_->file_dialog_open = false;
    if (!exit_) SaveDiagnosticLogs(std::move(path));
  };
#if defined(__APPLE__)
  SaveNativeFileDialog(title, filename, std::move(finished));
#elif defined(__OHOS__)
  const char* folder = tinyfd_selectFolderDialog(title.c_str(), "");
  finished(folder ? std::string(folder) + "/" + filename : "");
#else
  const char* filters[] = {"*.zip"};
  const char* path = tinyfd_saveFileDialog(title.c_str(), filename.c_str(), 1,
                                         filters, "ZIP archive");
  finished(path ? path : "");
#endif
#endif
}

void GuiApplication::SaveDiagnosticLogs(std::string path) {
  if (path.empty()) {
    ui_->ForEachMainWindow([](auto& window) { window->set_feedback_exporting(false); });
    return;
  }
  try {
    auto destination = PathFromUtf8(path);
    auto extension = PathToUtf8(destination.extension());
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // A save dialog only confirms replacement of the path it displayed.
    bool check_exists = extension != ".zip";
    if (check_exists) {
      destination += ".zip";
      path += ".zip";
    }
#ifdef __OHOS__
    check_exists = true;  // A folder picker never confirms replacement.
#endif
    ui_->diagnostic_saved_path = std::move(path);
    feedback::DiagnosticLogDirectories directories{};
    directories.application = exec_log_path_;
    directories.transport = PathFromUtf8(dll_log_path_);
    directories.crashes = crash_diagnostics::CrashDirectoryForLogs(exec_log_path_);
#ifdef _WIN32
    if (managed_host_frontend_) {
      directories.host = PathFromUtf8(local_host_status_.diagnostic_log_directory);
      directories.host_components = PathFromUtf8(local_host_status_.diagnostic_component_directory);
      directories.using_last_host_directories = !local_host_ || !local_host_->Connected() ||
          !local_host_status_.values.contains("diagnostic_log_directory");
    }
#endif
    ui_->diagnostic_export = std::async(std::launch::async,
        [directories = std::move(directories), destination, check_exists]() mutable {
          if (check_exists && std::filesystem::exists(destination))
            return feedback::ExportResult{feedback::ExportError::write_failed};
#ifdef _WIN32
          directories.user_profile = platform::GetLogPath("CrossDeck");
#endif
          get_logger()->flush();
          return feedback::ExportDiagnostics(directories, destination, CROSSDESK_VERSION);
        });
  } catch (...) {
    FinishDiagnosticExport(feedback::ExportError::write_failed);
  }
}

void GuiApplication::PollDiagnosticExport() {
  if (!ui_->diagnostic_export.valid() ||
      ui_->diagnostic_export.wait_for(0ms) != std::future_status::ready) return;
  feedback::ExportResult result{feedback::ExportError::write_failed};
  try { result = ui_->diagnostic_export.get(); } catch (...) {}
  FinishDiagnosticExport(result.error);
}

void GuiApplication::FinishDiagnosticExport(feedback::ExportError error) {
  const char* message = "无法保存诊断包，请选择其他位置重试。";
  switch (error) {
    case feedback::ExportError::none:
      message = "诊断日志已导出，请将 ZIP 附到 GitHub Issue。"; break;
    case feedback::ExportError::no_logs:
      message = "没有找到可导出的日志。"; break;
    case feedback::ExportError::read_failed:
      message = "无法读取日志，请稍后重试。"; break;
    case feedback::ExportError::write_failed: break;
  }
  const bool succeeded = error == feedback::ExportError::none;
  ui_->ForEachMainWindow([&](auto& window) {
    window->set_feedback_exporting(false);
    window->set_feedback_succeeded(succeeded);
    window->set_feedback_status(UiText(localization::Literal(message, localization_language_index_)));
    window->set_feedback_saved_path(UiText(succeeded ? ui_->diagnostic_saved_path : ""));
  });
}

bool GuiApplication::OpenUrl(const std::string& url) {
  return SDL_OpenURL(url.c_str());
}

void GuiApplication::SyncAudioPlayback() {
  const bool wall_open = ui_ && ui_->IsWallVisible();
  bool any_audio_allowed = false;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, props] : remote_sessions_) {
      (void)id;
      if (!props->closing_ &&
          props->connection_status_ == MiniRtcConnectionConnected &&
          props->audio_capture_button_pressed_ &&
          (props->stream_window_open_ || (wall_open && props->wall_managed_))) {
        any_audio_allowed = true;
        break;
      }
    }
  }

  const bool audio_subsystem_needed =
      any_audio_allowed || microphone_target_ != nullptr;
  if (audio_subsystem_needed && !viewer_audio_subsystem_acquired_) {
    // Acquire SDL audio on the UI main thread before setting audio_allowed_ so
    // the media thread never triggers SDL_InitSubSystem(SDL_INIT_AUDIO).
    if (devices_.AcquireAudioSubsystem()) {
      viewer_audio_subsystem_acquired_ = true;
    }
  }

  bool final_any_audio_allowed = false;
  {
    std::lock_guard delivery_lock(audio_delivery_mutex_);
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, props] : remote_sessions_) {
      const bool allowed = viewer_audio_subsystem_acquired_ &&
          !props->closing_ &&
          props->connection_status_ == MiniRtcConnectionConnected &&
          props->audio_capture_button_pressed_ &&
          (props->stream_window_open_ || (wall_open && props->wall_managed_));
      final_any_audio_allowed |= allowed;
      if (props->audio_allowed_.exchange(allowed) != allowed)
        props->preview_needs_sync_ = true;
      if (!allowed) devices_.ClearAudio(id);
    }
    if (!final_any_audio_allowed) {
      devices_.DestroyAudioOutput();
    }
  }

  const bool final_audio_subsystem_needed =
      final_any_audio_allowed || microphone_target_ != nullptr;
  if (!final_audio_subsystem_needed && viewer_audio_subsystem_acquired_) {
    devices_.ReleaseAudioSubsystem();
    viewer_audio_subsystem_acquired_ = false;
  }
}

void GuiApplication::ReleasePressedInput(bool preserve_local_ui) {
  ui_->pending_move.reset();
  ui_->pointer_timer.stop();
  ui_->next_pointer_send = {};
#if _WIN32
  ui_->local_ime_suppressed_window_keys.reset();
#endif
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, session] : remote_sessions_) session->scroll_ = {};
  }
  ResetPointerMotion();
  keyboard_.ForceReleasePressedKeys();
  auto* view = FindStreamView(controlled_remote_id_);
#ifndef __OHOS__
  if (view) view->file_drag.reset();
#endif
  if (view && ui_->gallery_control_id.empty()) {
    if (preserve_local_ui && view->window->get_game_mode_enabled() &&
        !config_center_->IsGameMouseAlwaysLockEnabled()) {
      ReleaseGameMouseLock(*view, false);
    } else {
      EndGameMouse(*view);
    }
  }
  ReleasePressedMouseButtons();
  if (view && ui_->gallery_control_id.empty()) {
    if (preserve_local_ui) view->window->invoke_reset_pressed_input();
    else view->window->invoke_reset_input_state();
  }
}

void GuiApplication::ReleasePressedMouseButtons(bool relative, int only_button) {
  for (int button : ui_->pressed_mouse_buttons) {
    if (only_button && button != only_button) continue;
    RemoteAction action{};
    action.type = ControlType::mouse;
    action.m = {};
    action.m.relative = relative;
    action.mouse_display = ui_->pointer_display;
    action.remote_app_slot = relative ? -1 : ui_->pointer_remote_app_slot;
    action.m.x = ui_->pointer_x;
    action.m.y = ui_->pointer_y;
    const auto flag = PointerButtonFlag(button, false);
    if (!flag) continue;
    action.m.flag = *flag;
    SendRemoteInput(action);
  }
  if (only_button) ui_->pressed_mouse_buttons.erase(only_button);
  else ui_->pressed_mouse_buttons.clear();
}

void GuiApplication::ReleaseInput(bool preserve_local_ui) {
  if (ui_->releasing_input) return;
  ui_->releasing_input = true;
#if defined(_WIN32)
  if (HWND hwnd = static_cast<HWND>(local_ime_hwnd_)) {
    if (IsWindow(hwnd)) {
      CancelLocalImeComposition(hwnd);
      SetLocalImeConfig(hwnd, false, {}, {});
    }
    local_ime_hwnd_ = nullptr;
    local_ime_hwnd_enabled_ = false;
    local_ime_remote_id_.clear();
  }
  SetLocalImeEnabled(false);
  SetLocalImeComposing(false);
#endif
#ifdef __APPLE__
  SetMacMouseCoalescingDisabled(false);
#endif
  clipboard_.SetInputCaptured(nullptr);
  focus_on_stream_window_ = false;
  if (gamepad_capture_ && !gamepad_bound_remote_id_.empty()) {
    gamepad_target_remote_id_ = gamepad_bound_remote_id_;
    gamepad_capture_->SetFocused(false);
    UpdateGamepadPollTimer();
  }
  devices_.StopKeyboardCapturer();
#if defined(__linux__) && !defined(__OHOS__)
  keyboard_.SetWaylandSurface(nullptr);
  devices_.SetXWaylandKeyboardWindow(0);
#endif
  ReleasePressedInput(preserve_local_ui);
  if (auto props = FindRemoteSession(controlled_remote_id_)) {
    ++props->input_generation_;
    props->legacy_display_input_.DiscardPending();
    props->clipboard_focused_ = false;
  }
  controlled_remote_id_.clear();
  ui_->input_display = -1;
  ui_->input_remote_app_slot = -1;
  start_keyboard_capturer_ = false;
  ui_->releasing_input = false;
}

void GuiApplication::ReleaseControl(bool preserve_local_ui) {
  if (ui_->releasing_input) return;
  auto gallery = FindRemoteSession(ui_->gallery_control_id);
  if (gallery) gallery->clipboard_target_ = RemoteSession::ClipboardTarget::Inactive;
  ReleaseInput(preserve_local_ui);
  gallery_group_control_id_.clear();
  if (ui_->wall) {
    (*ui_->wall)->set_gallery_group_controlling(false);
    (*ui_->wall)->set_gallery_remote_cursor_shape(
        static_cast<int>(RemoteCursorShape::default_cursor));
  }
  if (!ui_->gallery_control_id.empty()) {
    ui_->gallery_control_id.clear();
    if (ui_->wall) (*ui_->wall)->set_gallery_controlling(false);
    if (gallery) {
      gallery->control_mouse_ = ui_->gallery_previous_mouse_control;
      gallery->enable_mouse_control_ = gallery->control_mouse_;
    }
  }
}

void GuiApplication::ShowGalleryWindow() {
  if (!ui_) return;
  EnsureWallWindow();
  auto& wall = *ui_->wall;
  auto& window = wall->window();
  if (!window.is_visible()) {
    ReleaseControl();
    std::vector<std::shared_ptr<RemoteSession>> sessions;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (const auto& [_, props] : remote_sessions_)
        if (props && !props->closing_) sessions.push_back(props);
    }
    for (const auto& props : sessions) MuteRemoteAudio(props);
    // The original monitor may have disappeared while DeskHub was hidden.
    if (!ui_->gallery_shown || (!ui_->gallery_window.wall_maximized &&
                                !ui_->gallery_window.wall_fullscreen)) {
      ui_->gallery_window.BeginRestore();
      RestoreWindowGeometry(true, true);
      ui_->gallery_shown = true;
    }
    need_to_send_recent_connections_ = true;
    wall->show();
  }
  window.set_minimized(false);
#if defined(__APPLE__)
  ConfigureMainWindowChrome(window.appkit_view(), true);
  MacActivateWindow(window.appkit_view());
  ui_->gallery_native_titlebar_attempts = 30;
#elif defined(_WIN32)
  ConfigureWindowsWindowIcons(window.win32_hwnd());
  SetForegroundWindow(window.win32_hwnd());
#elif defined(__linux__) && !defined(__OHOS__)
  if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
  X11ActivateWindow(ui_->x11_focus_display, std::string(wall->get_window_title()));
#endif
  ui_->gallery_synced = {};
  SyncGallery();
}

void GuiApplication::CloseGalleryWindow() {
  if (!ui_ || !ui_->wall) return;
  auto& wall = *ui_->wall;
  if (wall->get_lan_open()) {
    wall->invoke_lan_cancel_connect();
    wall->set_lan_open(false);
  }
  ReleaseControl();
  // Snapshot all receivers, not just the current wall page/group. Include
  // requests without a live session so no queued work can reconnect on close.
  std::set<std::string> disconnect_ids;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, _] : remote_sessions_) disconnect_ids.insert(id);
  }
  for (const auto& [id, _] : pending_reconnects_) disconnect_ids.insert(id);
  for (const auto& operation : ui_->batch_operations)
    disconnect_ids.insert(operation.id);
  {
    std::lock_guard lock(pending_presence_probe_mutex_);
    if (!pending_presence_remote_id_.empty())
      disconnect_ids.insert(pending_presence_remote_id_);
  }
  // Reuse explicit disconnect: cancel retries, release input/media resources,
  // and queue peer teardown without waiting for the transport on the UI thread.
  for (const auto& id : disconnect_ids) DisconnectSession(id);
  need_to_rejoin_ = false;
  wall->invoke_reset_gallery_transient();
  wall->set_alias_open(false);
  wall->set_rename_group_open(false);
  wall->set_delete_open(false);
  wall->set_device_group_open(false);
  wall->set_self_host_settings_open(false);
  wall->set_settings_open(false);
  wall->set_about_open(false);
  wall->set_messages_open(false);
  ResetSettingsUi(true);
  ui_->gallery_requested_auth.clear();
  ui_->gallery_auth_id.clear();
  show_connection_status_window_ = false;
  SyncConnectionDialog();
  SyncWindowGeometry(true);
  ui_->gallery_transition.Cancel();
  wall->set_gallery_transitioning(false);
  ui_->window_saved = {};
  SaveGalleryWindowState();
#if defined(__APPLE__)
  // Restore application presentation options while the wall is hidden. Its
  // remembered fullscreen preference is applied again on the next open.
  if (IsGalleryWindowFullscreen()) {
    SetGalleryWindowFullscreen(false);
    ui_->gallery_window.BeginRestore();
  }
#endif
  wall->hide();
  ui_->gallery_synced = {};
  SyncGallery();
  SyncStreamWindows();
}

void GuiApplication::ToggleGalleryFullscreen() {
  if (!ui_ || !ui_->IsWallVisible() ||
      ui_->gallery_transition.Active()) return;
  auto& wall = *ui_->wall;
#if defined(__APPLE__)
  const bool fullscreen = IsGalleryWindowFullscreen();
#else
  const bool fullscreen = wall->window().is_fullscreen();
#endif
  const bool target = !(ui_->gallery_window.Restoring()
                            ? ui_->gallery_window.wall_fullscreen : fullscreen);
  ui_->gallery_transition.Begin(target, std::chrono::steady_clock::now());
  // Fullscreen only changes presentation. End held gestures before blocking
  // input, but retain the controlled session and its keyboard focus.
  if (!ui_->gallery_control_id.empty()) ReleasePressedInput();
  wall->set_gallery_transitioning(true);
  ui_->gallery_synced = {};
}

void GuiApplication::SaveGalleryWindowState() {
  const bool wall_resizing = ui_->wall && (*ui_->wall)->get_gallery_resizing();
  const bool wall_restoring = ui_->IsWallVisible() && ui_->gallery_window.Restoring();
  if (wall_resizing ||
      (ui_->main->window().is_visible() && ui_->connection_window.Restoring()) ||
      wall_restoring ||
      ui_->gallery_transition.Active()) return;
  if (ui_->wall) {
    ui_->saved_gallery_tile_width = (*ui_->wall)->get_gallery_tile_width();
    ui_->saved_gallery_focus_rail_height =
        (*ui_->wall)->get_gallery_focus_rail_height();
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - ui_->window_saved > 1s || exit_) {
    nlohmann::json state{{"version", 2},
                         {"tile_width", ui_->saved_gallery_tile_width},
                         {"focus_rail_height", ui_->saved_gallery_focus_rail_height},
                         {"fullscreen", ui_->gallery_window.wall_fullscreen},
                         {"maximized", ui_->gallery_window.wall_maximized},
                         {"connection_maximized", ui_->connection_window.connection_maximized}};
    if (ui_->gallery_window.wall_size) {
      state["width"] = int(std::lround(ui_->gallery_window.wall_size->width));
      state["height"] = int(std::lround(ui_->gallery_window.wall_size->height));
    }
    if (ui_->connection_window.connection_size) {
      state["connection_width"] =
          int(std::lround(ui_->connection_window.connection_size->width));
      state["connection_height"] =
          int(std::lround(ui_->connection_window.connection_size->height));
    }
    if (ui_->gallery_window.wall_position) {
      state["wall_x"] = ui_->gallery_window.wall_position->x;
      state["wall_y"] = ui_->gallery_window.wall_position->y;
      state["wall_position_scale"] = ui_->gallery_window.position_scale;
    }
    if (ui_->connection_window.connection_position) {
      state["connection_x"] = ui_->connection_window.connection_position->x;
      state["connection_y"] = ui_->connection_window.connection_position->y;
      state["connection_position_scale"] = ui_->connection_window.position_scale;
    }
    const auto text = state.dump();
    if (text != ui_->saved_window_signature &&
        gallery::WriteAtomically(std::filesystem::path(cache_path_) / "deskhub.json.window", text))
      ui_->saved_window_signature = text;
    ui_->window_saved = now;
  }
}

bool GuiApplication::AddGalleryDevice(const std::string& input,
                                      const std::string& password,
                                      const std::string& group,
                                      bool remember_password, bool direct) {
  if (!ui_ || !ui_->wall) return false;
  auto& wall_ui = *ui_->wall;
  const auto error = [this, &wall_ui](const char* zh) {
    wall_ui->set_gallery_notice(UiText(
        localization::Literal(zh, localization_language_index_).c_str()));
    return false;
  };
  auto updated = ui_->gallery;
  std::string id;
  if (direct) {
    if (!LanAvailable()) return error("IP 连接未就绪");
    try {
      id = updated.RegisterLanEndpoint(Trim(input));
    } catch (const std::exception& e) {
      wall_ui->set_gallery_notice(
          wall_ui->global<ui::LanStrings>().invoke_error_message(UiText(e.what())));
      return false;
    }
    if (!lan::ValidPassword(password))
      return error("访问密码必须为 6 位英文字母或数字，区分大小写。");
  } else {
    id = gallery::Workspace::NormalizeId(input);
    if (!gallery::Workspace::ValidId(id))
      return error("请输入有效的 9 位设备 ID");
    if (password.empty() || password.size() > 6 ||
        password.find_first_not_of(
            "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") !=
            std::string::npos)
      return error("请输入 1–6 位英文字母或数字密码");
    if (!signal_connected_ && !DetachedHostFrontend())
      return error("尚未连接服务器，请稍后重试");
  }
  using State = SlintUi::BatchOperation::State;
  for (const auto& operation : ui_->batch_operations)
    if (operation.id == id && operation.action == "connect" &&
        (operation.state == State::Queued || operation.state == State::Running))
      return error("该设备正在连接，请稍候");

  auto target_group = group;
  const auto validation = ui_->gallery.ResolveAssignmentGroup(
      target_group, ReservedGroupNames(localization_language_index_));
  if (const auto* message = GroupNameErrorMessage(validation)) return error(message);
  updated.Add(id, target_group);
  if (!updated.Save(ui_->gallery_path))
    return error("保存失败，请重试");
  ui_->gallery = std::move(updated);
  ui_->gallery_hidden_active_ids.erase(id);
  if (auto props = FindRemoteSession(id)) {
    props->wall_managed_ = true;
    MuteRemoteAudio(props);
  }
  for (auto& operation : ui_->batch_operations)
    if (operation.id == id && operation.action == "connect" &&
        operation.state == State::AwaitingPassword)
      operation.state = State::Finished;
  SlintUi::BatchOperation operation;
  operation.id = id;
  operation.action = "connect";
  operation.password = password;
  operation.remember_password = remember_password;
  ui_->batch_operations.push_back(std::move(operation));
  if (!direct) ui_->gallery_requested_auth = id;
  ui_->gallery_focus.clear();
  wall_ui->set_gallery_group_index(0);
  const auto ids = ui_->gallery.Ids();
  ui_->gallery.page = (std::find(ids.begin(), ids.end(), id) - ids.begin()) /
                      ui_->gallery.capacity;
  ui_->gallery_synced = {};
  wall_ui->set_gallery_notice("");
  return true;
}

bool GuiApplication::ImportGalleryRecent(const std::string& input_group) {
  if (!ui_ || !ui_->wall) return false;
  auto& wall_ui = *ui_->wall;
  auto updated = ui_->gallery;
  std::vector<std::string> ids;
  for (size_t i = 0; i < ui_->gallery_recent_model->row_count(); ++i) {
    const auto device = ui_->gallery_recent_model->row_data(i);
    if (device && device->selected && !device->added &&
        !ui_->gallery.Contains(std::string(device->id))) {
      if (device->endpoint.empty()) {
        ids.emplace_back(device->id);
      } else {
        try {
          ids.push_back(updated.RegisterLanEndpoint(std::string(device->endpoint)));
        } catch (const std::exception& e) {
          wall_ui->set_gallery_notice(
              wall_ui->global<ui::LanStrings>().invoke_error_message(UiText(e.what())));
          return false;
        }
      }
    }
  }
  if (ids.empty()) return false;
  auto group = input_group;
  const auto validation = ui_->gallery.ResolveAssignmentGroup(
      group, ReservedGroupNames(localization_language_index_));
  if (const auto* message = GroupNameErrorMessage(validation)) {
    wall_ui->set_gallery_notice(
        UiText(localization::Literal(message, localization_language_index_)));
    return false;
  }
  updated.AddMany(ids, group);
  if (!updated.Save(ui_->gallery_path)) {
    wall_ui->set_gallery_notice(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  ui_->gallery = std::move(updated);
  // Import only membership. Existing recent credentials remain in their own
  // store and are looked up by the normal connect action when requested.
  for (const auto& id : ids) {
    ui_->gallery_hidden_active_ids.erase(id);
    if (auto props = FindRemoteSession(id)) {
      props->wall_managed_ = true;
      MuteRemoteAudio(props);
    }
  }
  ui_->gallery_focus.clear();
  ui_->gallery.selected.clear();
  wall_ui->set_gallery_batch(false);
  const int group_index = group.empty() ? 0 :
      int(std::find(ui_->gallery.groups.begin(), ui_->gallery.groups.end(), group) -
          ui_->gallery.groups.begin()) + 1;
  wall_ui->set_gallery_group_index(group_index);
  const auto visible = ui_->gallery.Ids(group);
  ui_->gallery.page = (std::find(visible.begin(), visible.end(), ids.front()) -
                      visible.begin()) / ui_->gallery.capacity;
  ui_->gallery_synced = {};
  wall_ui->set_gallery_notice("");
  return true;
}

void GuiApplication::DeviceGroupAction(const std::string& action,
                                      const std::string& value,
                                      bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return;
  auto& editor = ui_->group_editors[gallery_window];
  auto& main = ui_->Window(gallery_window);
  main->set_device_group_error("");
  if (action == "close") {
    editor.id.clear();
    editor.options->set_vector({});
  } else if (action == "open") {
    editor.id = value;
    std::vector<ui::DeviceGroupOption> options;
    options.push_back({"", true});
    for (const auto& name : ui_->gallery.groups) {
      const bool selected = std::any_of(
          ui_->gallery.members.begin(), ui_->gallery.members.end(),
          [&](const auto& m) { return m.id == value && m.group == name; });
      options.push_back({UiText(name), selected});
      if (selected) options.front().selected = false;
    }
    editor.options->set_vector(options);
    main->set_device_group_options(editor.options);
  } else if (action == "toggle" && !editor.id.empty()) {
    bool grouped = false;
    for (size_t i = 1; i < editor.options->row_count(); ++i) {
      auto option = *editor.options->row_data(i);
      if (value.empty()) option.selected = false;
      else if (std::string(option.name) == value) option.selected = !option.selected;
      grouped |= option.selected;
      editor.options->set_row_data(i, option);
    }
    editor.options->set_row_data(0, {"", !grouped});
    if (value.empty()) main->set_device_group_new_name("");
  }
}

bool GuiApplication::SaveDeviceGroups(const std::string& new_group,
                                      bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return false;
  auto& editor = ui_->group_editors[gallery_window];
  auto& main = ui_->Window(gallery_window);
  const auto& id = editor.id;
  if (!gallery::Workspace::ValidMemberId(id)) return false;
  std::vector<std::string> names;
  for (size_t i = 0; i < editor.options->row_count(); ++i) {
    const auto option = *editor.options->row_data(i);
    if (option.selected && !option.name.empty()) names.emplace_back(option.name);
  }
  auto name = new_group;
  const auto validation = ui_->gallery.ResolveAssignmentGroup(
      name, ReservedGroupNames(localization_language_index_));
  if (const auto* message = GroupNameErrorMessage(validation)) {
    main->set_device_group_error(
        UiText(localization::Literal(message, localization_language_index_)));
    return false;
  }
  if (!name.empty()) names.push_back(name);

  auto updated = ui_->gallery;
  if (!updated.SetGroups(id, names) || !updated.Save(ui_->gallery_path)) {
    main->set_device_group_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  // Removing an empty group shifts indices. Retain the filter by name instead
  // of accidentally switching to a different group at the old index.
  const int index = ui_->wall ? (*ui_->wall)->get_gallery_group_index() : 0;
  const auto current = index > 0 && index <= int(ui_->gallery.groups.size())
                           ? ui_->gallery.groups[index - 1] : std::string{};
  ui_->gallery = std::move(updated);
  if (ui_->wall) {
    const auto found = std::find(ui_->gallery.groups.begin(),
                                 ui_->gallery.groups.end(), current);
    (*ui_->wall)->set_gallery_group_index(
        found == ui_->gallery.groups.end() ? 0
        : int(found - ui_->gallery.groups.begin()) + 1);
  }
  // Group edits never enroll or unhide a device, or take ownership of an
  // existing session. Only the explicit wall-add actions do that.
  ui_->gallery_synced = {};
  main->set_device_group_error("");
  SyncMainWindow();
  SyncGallery();
  return true;
}

bool GuiApplication::RenameGroup(const std::string& old_name,
                                 const std::string& new_name,
                                 bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return false;
  auto& window = ui_->Window(gallery_window);
  const auto fail = [&](const char* key) {
    window->set_rename_group_error(
        UiText(localization::Literal(key, localization_language_index_)));
    return false;
  };
  const auto trimmed = gallery::Workspace::TrimGroupName(new_name);
  if ((new_name == old_name || trimmed == old_name) && ui_->gallery.HasGroup(old_name)) {
    window->set_rename_group_error("");
    return true;
  }
  const auto validation = ui_->gallery.ValidateRenameGroup(
      old_name, new_name, ReservedGroupNames(localization_language_index_));
  if (const auto* message = GroupNameErrorMessage(validation)) return fail(message);

  auto updated = ui_->gallery;
  if (!updated.RenameGroup(old_name, trimmed) ||
      !updated.Save(ui_->gallery_path)) {
    return fail("保存失败，请重试");
  }

  const int wall_index = ui_->wall ? (*ui_->wall)->get_gallery_group_index() : 0;
  std::string wall_group =
      wall_index > 0 && wall_index <= int(ui_->gallery.groups.size())
          ? ui_->gallery.groups[wall_index - 1]
          : std::string{};
  if (wall_group == old_name) wall_group = trimmed;

  ui_->gallery = std::move(updated);
  if (ui_->wall) {
    if (wall_group.empty()) {
      (*ui_->wall)->set_gallery_group_index(0);
    } else {
      const auto found = std::find(ui_->gallery.groups.begin(),
                                   ui_->gallery.groups.end(), wall_group);
      (*ui_->wall)->set_gallery_group_index(
          found == ui_->gallery.groups.end()
              ? 0
              : int(found - ui_->gallery.groups.begin()) + 1);
    }
    if (std::string((*ui_->wall)->get_gallery_import_group()) == old_name)
      (*ui_->wall)->set_gallery_import_group(UiText(trimmed));
  }
  if (ui_->recent_group_filter == old_name)
    ui_->recent_group_filter = trimmed;

  // Keep any open device group dialogs in both windows synchronized in place.
  for (auto& editor : ui_->group_editors) {
    for (size_t row = 1; row < editor.options->row_count(); ++row) {
      auto option = *editor.options->row_data(row);
      if (std::string(option.name) == old_name) {
        option.name = UiText(trimmed);
        editor.options->set_row_data(row, option);
      }
    }
  }
  window->set_rename_group_error("");
  ui_->gallery_synced = {};
  SyncMainWindow();
  SyncGallery();
  return true;
}

bool GuiApplication::DeleteGroup(const std::string& name) {
  auto updated = ui_->gallery;
  if (!updated.DeleteGroup(name)) return true;
  if (!updated.Save(ui_->gallery_path)) return false;

  const auto removed = std::find(ui_->gallery.groups.begin(), ui_->gallery.groups.end(), name);
  const int removed_index = int(removed - ui_->gallery.groups.begin()) + 1;
  const int selected = ui_->wall ? (*ui_->wall)->get_gallery_group_index() : 0;
  ui_->gallery = std::move(updated);
  if (ui_->wall) {
    if (selected == removed_index) (*ui_->wall)->set_gallery_group_index(0);
    else if (selected > removed_index) (*ui_->wall)->set_gallery_group_index(selected - 1);
  }
  if (ui_->recent_group_filter == name) ui_->recent_group_filter.reset();

  // A device editor can still be open in the other window.
  for (auto& editor : ui_->group_editors) {
    if (editor.options->row_count() == 0) continue;
    std::vector<ui::DeviceGroupOption> options;
    for (size_t row = 0; row < editor.options->row_count(); ++row) {
      auto option = *editor.options->row_data(row);
      if (std::string(option.name) != name) options.push_back(option);
    }
    options.front().selected = std::none_of(options.begin() + 1, options.end(),
        [](const auto& option) { return option.selected; });
    editor.options->set_vector(options);
  }
  ui_->gallery_synced = {};
  SyncMainWindow();
  SyncGallery();
  return true;
}

void GuiApplication::GalleryAction(const std::string& action,
                                   const std::string& value,
                                   bool gallery_window) {
  if (action == "input-focus") {
    if (gallery_window && !ui_->gallery_control_id.empty()) {
      ui_->gallery_video_focused = value == "gained";
      SyncGalleryInputFocus();
    }
    return;
  }
  using OperationState = SlintUi::BatchOperation::State;
  auto& wall = ui_->gallery;
  ui_->gallery_synced = {};
  if (action == "settings-open") {
    ReleaseControl();
    ResetSettingsUi(gallery_window);
    return;
  }
  if (action == "network-open") {
    ReleaseControl();
    ui_->gallery_network_synced = {};
    return;
  }
  const auto tr = [this](const char* zh) {
    return UiText(localization::Literal(zh, localization_language_index_).c_str());
  };
  if (action == "recent-open") {
    if (!ui_->wall) return;
    auto& wall_ui = *ui_->wall;
    ReleaseControl();
    need_to_send_recent_connections_ = true;
    wall_ui->set_gallery_notice("");
    const int group_index = wall_ui->get_gallery_group_index();
    wall_ui->set_gallery_import_group(UiText(
        group_index > 0 && group_index <= int(wall.groups.size())
            ? wall.groups[group_index - 1] : ""));
    std::vector<ui::GalleryRecentDevice> devices;
    std::set<std::string> seen;
    int available = 0;
    for (const auto& [_, recent] : recent_connections_) {
      if (!recent.controller_id.empty()) continue;
      const bool direct = !recent.lan.address.empty();
      const auto id = direct ? Thumbnail::LanRecordId(recent.lan.address, recent.lan.port)
                             : recent.remote_id;
      if (!gallery::Workspace::ValidMemberId(id) || !seen.insert(id).second) continue;
      ui::GalleryRecentDevice device{};
      device.id = UiText(id);
      if (direct) device.endpoint = UiText(lan::FormatEndpoint(recent.lan.address, recent.lan.port));
      device.name = UiText(settings_.RecentConnectionDisplayName(recent));
      device.online = !direct && device_presence_cache_.IsOnline(id);
      device.added = wall.Contains(id);
      device.selected = device.added;
      if (!device.added) ++available;
      devices.push_back(std::move(device));
    }
    ui_->gallery_recent_model->set_vector(std::move(devices));
    wall_ui->set_gallery_recent_devices(ui_->gallery_recent_model);
    wall_ui->set_gallery_recent_selected(0);
    wall_ui->set_gallery_recent_available(available);
    return;
  }
  if (action == "recent-close") {
    ui_->gallery_recent_model->set_vector({});
    if (ui_->wall) {
      (*ui_->wall)->set_gallery_recent_selected(0);
      (*ui_->wall)->set_gallery_recent_available(0);
      (*ui_->wall)->set_gallery_notice("");
    }
    return;
  }
  if (action == "recent-select" || action == "recent-all") {
    if (!ui_->wall) return;
    auto& wall_ui = *ui_->wall;
    const bool select_all = wall_ui->get_gallery_recent_selected() <
                           wall_ui->get_gallery_recent_available();
    int count = 0;
    for (size_t i = 0; i < ui_->gallery_recent_model->row_count(); ++i) {
      auto device = *ui_->gallery_recent_model->row_data(i);
      if (device.added) continue;
      if (action == "recent-all" || std::string(device.id) == value) {
        device.selected = action == "recent-all" ? select_all : !device.selected;
        ui_->gallery_recent_model->set_row_data(i, device);
      }
      if (device.selected) ++count;
    }
    wall_ui->set_gallery_recent_selected(count);
    return;
  }
  if (action == "add-open") {
    if (ui_->wall) (*ui_->wall)->set_gallery_notice("");
    return;
  } else if (action == "group") {
    ReleaseControl();
    wall.page = 0;
    wall.selected.clear();
    ui_->gallery_focus.clear();
  } else if (action == "selection" || action == "view-mode") {
    ReleaseControl();
    wall.selected.clear();
    ui_->gallery_focus.clear();
  } else if (action == "select") {
    if (!wall.selected.erase(value)) wall.selected.insert(value);
  } else if (action == "all-select") {
    wall.ToggleSelectAll(ui_->gallery_ids);
  } else if (action == "page") {
    ReleaseControl();
    wall.page += value == "next" ? 1 : -1;
    ui_->gallery_focus.clear();
  } else if (action == "focus") {
    ReleaseControl();
    ui_->gallery_focus = value;
  } else if (action == "group-release") {
    // Flush releases to the old group before returning to single-device input.
    ReleasePressedInput();
    gallery_group_control_id_.clear();
    if (ui_->wall) (*ui_->wall)->set_gallery_group_controlling(false);
    if (auto viewer = FindRemoteSession(ui_->gallery_control_id))
      CaptureClipboard(viewer, RemoteSession::ClipboardTarget::Gallery);
  } else if (action == "control" || action == "group-control") {
    if (!ui_->wall) return;
    auto& wall_ui = *ui_->wall;
    ReleaseControl();
    auto props = FindRemoteSession(value);
    if (value != ui_->gallery_focus || !props || props->view_only_ || !props->peer_ ||
        props->closing_ ||
        props->connection_status_ != MiniRtcConnectionConnected)
      return;
    {
      std::lock_guard lock(props->gallery_frame_mutex_);
      if (!props->gallery_rgba_ ||
          std::chrono::steady_clock::now() - props->gallery_frame_at_ > 5s)
        return;
    }
    // Observe any pre-existing copy before selecting a new file recipient.
    clipboard_.HandleLocalUpdate();
    ui_->gallery_previous_mouse_control = props->control_mouse_;
    ui_->gallery_video_focused = true;
    ui_->gallery_control_id = props->remote_id_;
    controlled_remote_id_ = props->remote_id_;
    if (action == "group-control") gallery_group_control_id_ = props->remote_id_;
    wall_ui->set_gallery_group_controlling(!gallery_group_control_id_.empty());
    props->control_mouse_ = true;
    props->enable_mouse_control_ = true;
    CaptureClipboard(props, gallery_group_control_id_.empty()
                                ? RemoteSession::ClipboardTarget::Gallery
                                : RemoteSession::ClipboardTarget::Inactive);
    // The gallery window FocusScope owns keyboard input. Native capture stays
    // off so local toolbar/menu events never leak into this remote session.
    start_keyboard_capturer_ = false;
#if defined(__linux__) && !defined(__OHOS__)
    keyboard_.SetWaylandSurface(wall_ui->window().wayland_surface());
#endif
    SyncKeyboardLocks();
#ifdef __APPLE__
    devices_.UpdateMacRelayTarget(!ui_->gallery_transition.Active());
#endif
    wall_ui->set_gallery_controlling(true);
  } else if (action == "remove") {
    ReleaseControl();
    auto updated = wall;
    const int group_index = ui_->wall ? (*ui_->wall)->get_gallery_group_index() : 0;
    const std::string group =
        group_index > 0 && group_index <= int(wall.groups.size())
            ? wall.groups[group_index - 1]
            : "";
    updated.Remove(value, group);
    if (updated.Save(ui_->gallery_path)) {
      wall = std::move(updated);
      const auto retained =
          std::find(wall.groups.begin(), wall.groups.end(), group);
      if (ui_->wall) {
        (*ui_->wall)->set_gallery_group_index(
            retained == wall.groups.end() ? 0
            : int(retained - wall.groups.begin()) + 1);
      }
      // Only removing from All devices hides an active session. Removing a
      // group assignment still leaves the device enrolled in the wall.
      if (group.empty())
        ui_->gallery_hidden_active_ids.insert(value);
      ui_->gallery_focus.clear();
    }
  } else if (action == "release") {
    ReleaseControl();
  } else if (action == "connect" || action == "disconnect" || action == "mute" ||
             action == "unmute" || action == "file") {
    std::vector<std::string> ids;
    if (!value.empty())
      ids.push_back(value);
    else
      for (const auto& id : ui_->gallery_ids)
        if (wall.selected.count(id)) ids.push_back(id);
    if (ids.empty()) return;
    if (action == "mute" || action == "unmute") {
      for (const auto& id : ids) {
        if (auto props = FindRemoteSession(id);
            props && !props->closing_ &&
            props->connection_status_ == MiniRtcConnectionConnected) {
          if (action == "mute") {
            MuteRemoteAudio(props);
          } else {
            UnmuteRemoteAudio(props);
          }
        }
      }
      SyncGallery();
      return;
    }
    if (action == "connect" && gallery::Workspace::ValidId(value))
      ui_->gallery_requested_auth = value;
    ReleaseControl();
    if (action == "disconnect") {
      // Disconnect must not wait for long-running file transfers to finish.
      for (const auto& id : ids) DisconnectSession(id);
      SyncGallery();
      return;
    }
    // Capture the selection before the asynchronous file picker opens.
    const auto enqueue = [this, ids, action, value](const std::string& file) {
      RemoteSession::FileTransferInfo queued_file;
      if (action == "file") {
        queued_file.file_path = PathFromUtf8(file);
        const auto name = queued_file.file_path.filename().u8string();
        queued_file.file_name.assign(name.begin(), name.end());
        std::error_code ec;
        if (std::filesystem::is_regular_file(queued_file.file_path, ec)) {
          const auto size = std::filesystem::file_size(queued_file.file_path, ec);
          if (!ec) queued_file.file_size = size;
        } else {
          queued_file.status = RemoteSession::FileTransferStatus::Failed;
        }
        if (ec) queued_file.status = RemoteSession::FileTransferStatus::Failed;
      }
      for (const auto& id : ids) {
        if (action == "connect" && !value.empty()) {
          if (auto props = FindRemoteSession(id);
              props && props->connection_auth_.Get().password_required) {
            ui_->gallery_auth_id = id;
            show_connection_status_window_ = true;
          }
        }
        const bool pending =
            std::any_of(ui_->batch_operations.begin(),
                        ui_->batch_operations.end(), [&](const auto& t) {
                          return t.id == id && t.action == action &&
                                 (t.state == OperationState::Queued ||
                                  t.state == OperationState::Running ||
                                  t.state == OperationState::AwaitingPassword);
                        });
        // Repeated file selections are distinct transfers, even to a busy peer.
        if (pending && action != "file") continue;
        SlintUi::BatchOperation operation;
        operation.id = id;
        operation.action = action;
        operation.file = file;
        if (action == "file") {
          operation.file_id = file_transfer::Session::NextFileId();
          auto& notification = ui_->transfer_notifications[operation.file_id];
          notification.info = queued_file;
          notification.info.file_id = operation.file_id;
          notification.info.remote_id = id;
          if (queued_file.status == RemoteSession::FileTransferStatus::Failed)
            operation.state = OperationState::Finished;
        }
        ui_->batch_operations.push_back(std::move(operation));
      }
      SyncGallery();
    };
    if (action == "file") {
      OpenFileDialog(std::string(tr("选择分发文件")),
          [enqueue](std::string file) {
            if (!file.empty()) enqueue(file);
          });
    } else {
      enqueue({});
    }
    return;
  }
  SyncGallery();
}

void GuiApplication::RestoreWindowGeometry(bool before_show,
                                           bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return;
  auto& placement = gallery_window ? ui_->gallery_window : ui_->connection_window;
  if (!placement.RestoringNormal()) return;
  auto& component = ui_->Window(gallery_window);
  auto& window = component->window();
  const auto current_size = window.size();
  auto& fit = ui_->window_fit[gallery_window];
  const float scale = std::max(window.scale_factor(), 1.0f);
  auto& saved = gallery_window ? placement.wall_position : placement.connection_position;
  window_geometry::PlacementRequest request;
  request.frame = window_work_area::NativeFrame(window, component->get_custom_titlebar());
  request.client = {component->get_minimum_window_width(), component->get_minimum_window_height()};
  const auto& saved_size =
      gallery_window ? placement.wall_size : placement.connection_size;
  if (saved_size) {
    request.client = {std::max(request.client.width, saved_size->width),
                      std::max(request.client.height, saved_size->height)};
  }
  if (saved && window_work_area::CanPosition(window)) {
    request.position = window_geometry::Point{saved->x, saved->y};
    if (placement.position_scale > 0 && std::isfinite(placement.position_scale))
      request.position_scale = placement.position_scale;
  }
  if (before_show || !fit.target_display) {
    const auto fallback = gallery_window ? window_work_area::DisplayOf(ui_->main->window())
                                         : SDL_GetPrimaryDisplay();
    fit.target_display = window_work_area::TargetDisplay(fallback, request);
    if (!request.position) saved.reset();
  }

  // Re-evaluate the minimum after setting the available client size. Slint
  // includes notices and client-side titlebars in the connection canvas.
  auto display = fit.target_display;
  auto area = window_work_area::Query(display,
      before_show && display ? SDL_GetDisplayContentScale(display) : scale);
  if (!area && display != SDL_GetPrimaryDisplay()) {
    display = SDL_GetPrimaryDisplay();
    area = window_work_area::Query(display, scale);
    request.position.reset();
    saved.reset();
  }
  std::optional<window_geometry::Placement> fitted;
  if (area) {
    fit.Remember(display, *area);
    window_work_area::SetLimits(component, area->ClientLimit(request.frame));
  }
  const float min_width = component->get_minimum_window_width();
  const float min_height = component->get_minimum_window_height();
  auto target_size = placement.RestoreSize(gallery_window, scale, min_height, min_width);
  if (area) {
    request.client = {target_size.width / scale, target_size.height / scale};
    fitted = window_geometry::PlaceWindow(*area, request);
    const auto client = fitted->client;
    target_size = slint::PhysicalSize({uint32_t(std::lround(client.width * scale)),
                                       uint32_t(std::lround(client.height * scale))});
    placement.preferred.NoteFitted(fitted->clamped ? std::optional(client) : std::nullopt);
  }
  if (before_show) {
    placement.PrepareForShow(window, gallery_window, target_size, std::nullopt);
    if (fitted) window_work_area::SetPosition(window, fitted->position);
    return;
  }
  const bool normal_restored = placement.NormalSizeRestored(current_size, target_size);
  if (!normal_restored && current_size != target_size) window.set_size(target_size);
  if (fitted) window_work_area::SetPosition(window, fitted->position);
  if (normal_restored) {
    const bool want_maximized = gallery_window
        ? (placement.wall_maximized && !placement.wall_fullscreen)
        : placement.connection_maximized;
    if (want_maximized) {
#if defined(__APPLE__)
      MaximizeWindowWithoutAnimation(window.appkit_view());
#else
      window.set_maximized(true);
#endif
    }
    if (gallery_window && placement.wall_fullscreen) {
#if defined(__APPLE__)
      ConfigureMainWindowChrome(window.appkit_view(), true);
      SetGalleryWindowFullscreen(true);
#elif defined(_WIN32)
      ui_->wall_fullscreen.Set(*component, true);
#else
      window.set_fullscreen(true);
#endif
    }
  }
}

void GuiApplication::SyncWindowGeometry(bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return;
  auto& component = ui_->Window(gallery_window);
  auto& window = component->window();
  if (!window.is_visible() || window.is_minimized()) return;
  const auto current_size = window.size();
  auto& placement = gallery_window ? ui_->gallery_window : ui_->connection_window;
  const bool wall_mode = gallery_window;
  const bool transitioning = gallery_window && ui_->gallery_transition.Active();
#if defined(__APPLE__)
  const bool fullscreen = gallery_window && IsGalleryWindowFullscreen();
  const bool want_maximized =
      gallery_window ? placement.wall_maximized : placement.connection_maximized;
  // AppKit infers zoom from the frame. A normal window fitted on both
  // axes also fills visibleFrame and must still finish its normal restore.
  const bool fitted_normal = !want_maximized &&
      placement.preferred.IsFitted(window_work_area::CurrentSize(window));
  const bool maximized =
      !fullscreen && !fitted_normal && IsWindowMaximized(window.appkit_view());
#else
  const bool fullscreen = gallery_window && window.is_fullscreen();
  const bool maximized = !fullscreen && window.is_maximized();
#endif
  component->set_window_maximized(maximized);
#if defined(_WIN32)
  if (gallery_window)
    component->set_fullscreen_top_padding(ui_->wall_fullscreen.Update(window.win32_hwnd(), fullscreen));
#endif
  if (!transitioning && !placement.Restoring() && !fullscreen && !maximized) {
    auto& fit = ui_->window_fit[gallery_window];
    if (fit.Changed(window)) {
      placement.RememberPosition(gallery_window, window.position(), window.scale_factor());
      if (gallery_window) {
        placement.wall_fullscreen = false;
        placement.wall_maximized = false;
      } else {
        placement.connection_maximized = false;
      }
      placement.BeginRestore();
      ui_->restore_ticks[gallery_window] = 0;
    }
  }
  const float compact_width = component->get_minimum_window_width();
  const float compact_height = component->get_minimum_window_height();
  if (!transitioning && placement.RecoverSizeMismatch(wall_mode, window.position(), current_size,
                                 window.scale_factor(), window.is_visible(),
                                 window.is_minimized(), fullscreen, maximized,
                                 compact_height, compact_width)) {
    ui_->window_fit[gallery_window].target_display = window_work_area::DisplayOf(window);
    ui_->restore_ticks[gallery_window] = 0;
    const auto target = placement.RestoreSize(wall_mode, window.scale_factor(),
                                               compact_height, compact_width);
    LOG_WARN("DeskHub window size mismatch: wall={} client={}x{} scale={}; restoring={}x{}",
             wall_mode, current_size.width, current_size.height,
             window.scale_factor(), target.width, target.height);
  }
  if (placement.Restoring() && ++ui_->restore_ticks[gallery_window] == 120) {
    const auto target = placement.RestoreSize(wall_mode, window.scale_factor(),
                                            compact_height, compact_width);
    LOG_WARN("DeskHub window restore delayed: wall={} client={}x{} target={}x{} scale={} fullscreen={} maximized={}",
             wall_mode, current_size.width, current_size.height, target.width,
             target.height, window.scale_factor(), fullscreen, maximized);
  }
  if (placement.RestoringNormal()) {
    RestoreWindowGeometry(false, gallery_window);
  } else if (placement.Restoring()) {
    if (placement.FinishRestore(wall_mode, current_size, fullscreen, maximized))
      LOG_INFO("DeskHub window restored: {}; client={}x{} scale={} fullscreen={} maximized={}",
               wall_mode ? "wall" : "connection", current_size.width,
               current_size.height, window.scale_factor(), fullscreen, maximized);
  } else if (window.is_visible() && !window.is_minimized() && !transitioning) {
    placement.Observe(wall_mode, window.position(), current_size, window.scale_factor(),
                      fullscreen, maximized, compact_height, compact_width);
  }
}

void GuiApplication::SyncGallery() {
  using OperationState = SlintUi::BatchOperation::State;
  if (!ui_) return;
  SyncAudioPlayback();
  SyncWindowGeometry(false);
  const auto now = std::chrono::steady_clock::now();
  auto& wall = ui_->gallery;
  bool wall_mode = false;
  bool visible = false;
  gallery::PreviewResolution gallery_viewport{};
  gallery::PreviewResolution gallery_preview_viewport{};
  std::set<std::string> preview_ids;

  if (!ui_->wall) {
    if (now - ui_->gallery_synced < 200ms) return;
    ui_->gallery_synced = now;
    auto presence_ids = ui_->gallery.Ids();
    std::erase_if(presence_ids,
                  [](const auto& id) { return !gallery::Workspace::ValidId(id); });
    if (gallery_presence_ids_ != presence_ids) {
      gallery_presence_ids_ = presence_ids;
      need_to_send_recent_connections_ = true;
    }
    SaveGalleryWindowState();
  } else {
  auto& wall_ui = *ui_->wall;
  SyncWindowGeometry(true);
  auto& window = wall_ui->window();
  const auto current_size = window.size();
  if (ui_->observed_gallery_size &&
      (current_size.width != ui_->observed_gallery_size->width ||
       current_size.height != ui_->observed_gallery_size->height)) {
    if (!ui_->gallery_control_id.empty() && !ui_->gallery_transition.Active())
      ReleaseControl();
    // Native resize can redraw before the usual 200ms preview refresh.
    ui_->gallery_synced = {};
  }
  ui_->observed_gallery_size = current_size;
  wall_mode = window.is_visible();
  visible = wall_mode && !window.is_minimized();
  auto& placement = ui_->gallery_window;
  auto& transition = ui_->gallery_transition;
  if (!visible) transition.Cancel();
#if defined(__APPLE__)
  const bool fullscreen = IsGalleryWindowFullscreen();
#else
  const bool fullscreen = window.is_fullscreen();
#endif
  // Apply publishes the requested layout once. A resize notification can
  // still describe the old native state while the fullscreen switch is pending.
  if (wall_mode && !placement.Restoring() && !transition.Active() &&
      fullscreen != wall_ui->get_gallery_fullscreen()) {
    ReleaseControl();
    wall_ui->set_gallery_fullscreen(fullscreen);
  }
  const bool use_remote_cursor = config_center_->UseRemoteCursor();
  auto cursor_shape = RemoteCursorShape::default_cursor;
  bool cursor_suppressed = false;
  if (!ui_->gallery_control_id.empty()) {
    // Only the selected control source owns the wall cursor, including group
    // control. Followers can report different shapes without replacing it.
    auto controlled = FindRemoteSession(ui_->gallery_control_id);
    if (!visible || !controlled || controlled->closing_ ||
        controlled->connection_status_ != MiniRtcConnectionConnected) {
      ReleaseControl();
    } else {
      if (!controlled_remote_id_.empty()) RestoreClipboardFocus(*controlled);
      HostPlatform platform;
      {
        std::lock_guard lock(controlled->remote_version_mutex_);
        platform = controlled->remote_platform_;
      }
      std::lock_guard lock(controlled->remote_cursor_state_mutex_);
      if (controlled->remote_cursor_state_received_) {
        cursor_suppressed =
            controlled->remote_cursor_state_.render_mode == CursorRenderMode::embedded;
        if (use_remote_cursor && !cursor_suppressed)
          cursor_shape = controlled->cursor_presentation_.Resolve(SDL_GetTicks(), platform);
      }
    }
  }
  wall_ui->set_gallery_use_remote_cursor(use_remote_cursor);
  wall_ui->set_gallery_remote_cursor_suppressed(cursor_suppressed);
  wall_ui->set_gallery_remote_cursor_shape(static_cast<int>(cursor_shape));
  const float scale = window.scale_factor();
  // A native fullscreen exit can briefly report an icon-sized client. Keep
  // normal geometry recovery out of the transition until that size settles.
  const bool undersized_normal =
      transition.Active() && !fullscreen && !window.is_maximized() &&
      gallery::WindowState::IsUndersized(current_size, scale,
          wall_ui->get_minimum_window_height(), wall_ui->get_minimum_window_width());
  const bool size_valid = current_size.width && current_size.height && !undersized_normal;
  const auto action = transition.Advance(now, current_size.width, current_size.height,
                                         scale, fullscreen, placement.Restoring(), size_valid);
  if (action == gallery::FullscreenTransition::Action::Apply) {
    // Keep previews visible while native resizing and the gallery model catch
    // up. Only input and geometry persistence wait for the window to settle.
    wall_ui->set_gallery_fullscreen(transition.Target());
#if defined(__APPLE__)
    if (!SetGalleryWindowFullscreen(transition.Target())) {
      wall_ui->set_gallery_fullscreen(fullscreen);
      transition.Cancel();
    } else
#elif defined(_WIN32)
    ui_->wall_fullscreen.Set(*wall_ui, transition.Target());
#else
    window.set_fullscreen(transition.Target());
#endif
    {
      placement.wall_fullscreen = transition.Target();
    }
    ui_->gallery_synced = {};
  } else if (action == gallery::FullscreenTransition::Action::TimedOut) {
    LOG_WARN("DeskHub fullscreen transition timed out: target={} fullscreen={} client={}x{} scale={}",
             transition.Target(), fullscreen, current_size.width, current_size.height, scale);
    if (!transition.Target() && undersized_normal && !placement.Restoring()) {
      // Recover with the last valid normal position as well as its size.
      placement.wall_fullscreen = false;
      placement.wall_maximized = false;
      placement.BeginRestore();
      ui_->restore_ticks[true] = 0;
    }
  }
  wall_ui->set_gallery_transitioning(transition.Active());
  if (!transition.Active() && now - ui_->gallery_synced <
      (visible ? 16ms : 200ms))
    return;
  ui_->gallery_synced = now;
  // Track every group, including devices that have never connected, without
  // replacing the recent-device subscription or starting an interactive probe.
  auto presence_ids = ui_->gallery.Ids();
  std::erase_if(presence_ids, [](const auto& id) { return !gallery::Workspace::ValidId(id); });
  if (gallery_presence_ids_ != presence_ids) {
    gallery_presence_ids_ = presence_ids;
    need_to_send_recent_connections_ = true;
  }
  if (wall_ui->get_gallery_importing()) {
    // Keep the picker selection and ordering stable when presence changes.
    int available = 0, selected = 0;
    for (size_t i = 0; i < ui_->gallery_recent_model->row_count(); ++i) {
      auto device = *ui_->gallery_recent_model->row_data(i);
      const auto props = device.endpoint.empty() ? nullptr : FindRemoteSession(std::string(device.id));
      const bool online = device.endpoint.empty()
          ? device_presence_cache_.IsOnline(std::string(device.id))
          : props && props->connection_status_ == MiniRtcConnectionConnected && !props->closing_;
      const bool added = ui_->gallery.Contains(std::string(device.id));
      if (device.online != online || device.added != added) {
        device.online = online;
        if (device.added != added) device.selected = added;
        device.added = added;
        ui_->gallery_recent_model->set_row_data(i, device);
      }
      if (!device.added) {
        ++available;
        if (device.selected) ++selected;
      }
    }
    wall_ui->set_gallery_recent_available(available);
    wall_ui->set_gallery_recent_selected(selected);
  }
  const auto tr = [this](const char* zh) -> std::string {
    return localization::Literal(zh, localization_language_index_).c_str();
  };
  const auto endpoint = [this](const std::string& id, const std::shared_ptr<RemoteSession>& props) {
    const auto found = ui_->gallery.lan_endpoints.find(id);
    if (found != ui_->gallery.lan_endpoints.end()) return found->second;
    if (props && props->lan_session_) {
      const auto& target = props->lan_session_->target;
      return lan::FormatEndpoint(target.address, target.port);
    }
    return std::string{};
  };
  const auto name = [this, &endpoint](const std::string& id) {
    for (const auto& [_, recent] : recent_connections_)
      if (recent.remote_id == id)
        return settings_.RecentConnectionDisplayName(recent);
    Thumbnail::RecentConnection device{};
    device.remote_id = id;
    const auto props = FindRemoteSession(id);
    if (props) {
      std::lock_guard lock(props->remote_version_mutex_);
      device.remote_host_name = props->remote_host_name_;
    }
    const auto label = settings_.RecentConnectionDisplayName(device);
    return label == id && Thumbnail::IsLanRecordId(id) ? endpoint(id, props) : label;
  };
  if (visible && wall_ui->get_gallery_network_open() &&
      now - ui_->gallery_network_synced >= 1s) {
    ui_->gallery_network_synced = now;
    wall_ui->set_gallery_controller_system(UiText(PlatformVersion(ClientPlatform(), CROSSDESK_VERSION)));
    // This list follows live connections, independently of the wall's current
    // group and page. Never show saved, queued or still-connecting devices.
    std::vector<std::string> connected_ids;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (const auto& [id, props] : remote_sessions_)
        if (props && !props->closing_ &&
            props->connection_status_ == MiniRtcConnectionConnected)
          connected_ids.push_back(id);
    }
    std::sort(connected_ids.begin(), connected_ids.end());
    std::vector<ui::GalleryNetworkDevice> devices;
    for (const auto& id : connected_ids) {
      const auto props = FindRemoteSession(id);
      if (!props || props->closing_ ||
          props->connection_status_ != MiniRtcConnectionConnected)
        continue;
      ui::GalleryNetworkDevice device{};
      device.name = UiText(name(props->DeviceRecordId()));
      device.id = UiText(props->lan_session_ ? endpoint(props->DeviceRecordId(), props)
                                             : FormatPeerId(id.c_str()));
      const auto stats = props->net_traffic_stats_.Load();
      const auto mode_kind = ClassifySessionConnectionMode(*props, stats);
      device.mode = UiText(
          mode_kind == gui_detail::ConnectionModeKind::Unknown
              ? tr("等待统计")
              : ui_localization::ConnectionModeLabel(
                    mode_kind, localization_language_index_));
      device.inbound = device.outbound = device.loss = "—";
      device.video_latency = "—";
      // Prefer the wall's own frame path. An independently displayed stream
      // may still supply a measurement for a device outside the current page.
      auto video_latency = props->gallery_video_latency_->Get(now);
      if (!video_latency) video_latency = props->video_latency_->Get(now);
      if (video_latency) {
        const auto ms = video_latency->average_ms;
        device.video_latency = UiText(ms < 1 ? "<1 ms"
            : std::to_string(static_cast<int>(std::lround(ms))) + " ms");
      }
      const auto video = props->received_video_stats_.Get(now);
      device.resolution = video.width > 0 && video.height > 0
          ? UiText(FormatResolution(video.width, video.height))
          : UiText("—");
      device.fps = video.fps ? UiText(std::to_string(*video.fps) + " FPS") : UiText("—");
      const auto codecs = props->net_traffic_stats_.LoadVideoCodecs();
      {
        std::lock_guard lock(props->remote_version_mutex_);
        device.host = UiText(PlatformVersion(props->remote_platform_, props->remote_app_version_));
      }
      device.capture = UiText(codecs.capture_method.empty() ? "—" : codecs.capture_method);
      device.encoder = UiText(codecs.remote_encoder.empty() ? "—" : codecs.remote_encoder);
      device.decoder = UiText(codecs.local_decoder.empty() ? "—" : codecs.local_decoder);
      const bool has_report = props->net_traffic_stats_.HasRecentReport(now);
      if (gui_detail::IsDirectConnectionMode(mode_kind) && has_report) {
        device.local_endpoint = UiText(stats.local_endpoint);
        device.remote_endpoint = UiText(stats.remote_endpoint);
      }
      // Use negotiated transport state, never the local encryption preference.
      // Missing/stale reports cannot confirm either encrypted or plaintext.
      device.encryption_known = has_report;
      device.encryption_enabled = has_report && stats.srtp_active;
      if (mode_kind != gui_detail::ConnectionModeKind::Unknown && has_report) {
        device.inbound = UiText(FormatBitrate(stats.total_inbound_stats.bitrate));
        device.outbound = UiText(FormatBitrate(stats.total_outbound_stats.bitrate));
        // MiniRTC's total loss is a sum of media fractions, not an aggregate.
        // Report video loss explicitly, and only after receiving video packets.
        if (stats.video_inbound_stats.rtp_packet_count > 0 &&
            std::isfinite(stats.video_inbound_stats.loss_rate)) {
          char loss[24];
          std::snprintf(loss, sizeof(loss), "%.1f%%",
              std::clamp(stats.video_inbound_stats.loss_rate, 0.0f, 1.0f) * 100.0f);
          device.loss = UiText(loss);
        }
      }
      devices.push_back(std::move(device));
    }
    if (ui_->gallery_network_model->row_count() != devices.size())
      ui_->gallery_network_model->set_vector(std::move(devices));
    else
      for (size_t i = 0; i < devices.size(); ++i)
        ui_->gallery_network_model->set_row_data(i, devices[i]);
  }
  // Limit simultaneous operations without keeping a user-facing operation list
  // or operation history. Targets stay fixed when the selection changes.
  int running = std::count_if(
      ui_->batch_operations.begin(), ui_->batch_operations.end(),
      [](const auto& t) { return t.state == OperationState::Running; });
  std::string next_lan_endpoint, next_lan_password;
  bool remember_lan_password = false;
  for (auto& operation : ui_->batch_operations) {
    if (!IdConnectionsAllowed() && operation.action == "connect" &&
        !Thumbnail::IsLanRecordId(operation.id) && operation.state != OperationState::Finished) {
      if (config_center_->IsIpDirectOnly()) {
        operation.state = OperationState::Finished;
        operation.password.reset();
        wall_ui->set_gallery_notice(UiText(localization::ip_only_id_disabled[localization_language_index_]));
        continue;
      }
      // Keep queued requests intact until the host accepts or rejects the change.
      if (operation.state == OperationState::Queued) continue;
    }
    if (operation.state == OperationState::Queued && running < 4) {
      if (operation.action == "connect" && Thumbnail::IsLanRecordId(operation.id)) {
        if (const auto active = FindRemoteSession(operation.id)) {
          active->wall_managed_ = true;
          MuteRemoteAudio(active);
        } else {
          if (!next_lan_endpoint.empty() || lan_connecting_ || ui_->main->get_lan_open() ||
              wall_ui->get_lan_open() || wall_ui->get_connection_pending() ||
              wall_ui->get_connection_dialog_open())
            continue;
          if (LanAvailable()) {
            if (const auto found = ui_->gallery.lan_endpoints.find(operation.id);
                found != ui_->gallery.lan_endpoints.end()) {
              next_lan_endpoint = found->second;
              if (operation.password) next_lan_password = std::move(*operation.password);
              remember_lan_password = operation.remember_password;
            }
          } else {
            wall_ui->set_offline_warning(UiText(tr("IP 连接未就绪")));
          }
        }
        operation.state = OperationState::Finished;
        continue;
      }
      operation.started = now;
      operation.state = OperationState::Running;
      ++running;
      auto props = FindRemoteSession(operation.id);
      if (operation.action == "connect") {
        if (props && !props->closing_) {
          // A wall connect can reuse an already connected/connecting peer.
          props->wall_managed_ = true;
          MuteRemoteAudio(props);
        }
        const auto status = props ? props->connection_status_.load()
                                  : MiniRtcConnectionClosed;
        const bool usable = props && props->peer_ && !props->closing_;
        const bool connecting = usable &&
            (status == MiniRtcConnectionConnecting ||
             status == MiniRtcConnectionGathering);
        if (!signal_connected_ && !DetachedHostFrontend())
          operation.state = OperationState::Finished;
        else if (!(usable && status == MiniRtcConnectionConnected) &&
                 (!connecting || operation.password)) {
          // Join itself determines availability. Background probes must never
          // overwrite the interactive page's single pending presence probe.
          ConnectTo(operation.id, operation.password ? operation.password->c_str() : "",
                    operation.remember_password, true,
                    {.background = true, .load_saved_password = !operation.password});
          props = FindRemoteSession(operation.id);
          operation.password.reset();
        }
      } else if (!props || !props->peer_ ||
                 props->connection_status_ != MiniRtcConnectionConnected) {
        operation.state = OperationState::Finished;
      } else if (operation.action == "file") {
        if (!transfers_.ProcessSelectedFile(operation.file, props,
                                            props->file_label_, {}, operation.file_id))
          operation.state = OperationState::Finished;
      }
      operation.session = props;
    }
    if (operation.action == "connect" && operation.state == OperationState::Running) {
      if (pending_reconnects_.count(operation.id)) continue;
      operation.session = FindRemoteSession(operation.id);
    }
    auto props = operation.session.lock();
    if (props && ui_->gallery_requested_auth == operation.id) {
      const auto auth = props->connection_auth_.Get();
      if (auth.password_required || auth.error == MiniRtcJoinFailureKindThrottled) {
        ui_->gallery_auth_id = operation.id;
        ui_->gallery_requested_auth.clear();
        show_connection_status_window_ = true;
      }
    }
    if (operation.state == OperationState::Running ||
        operation.state == OperationState::AwaitingPassword) {
      if (!props || props->closing_)
        operation.state = OperationState::Finished;
      else if (operation.action == "connect") {
        const auto status = props->connection_status_.load();
        const auto auth = props->connection_auth_.Get();
        if (status == MiniRtcConnectionConnected)
          operation.state = OperationState::Finished;
        else if (auth.password_required && !auth.validating)
          operation.state = OperationState::AwaitingPassword;
        else if (status != MiniRtcConnectionConnecting &&
                 status != MiniRtcConnectionGathering && !auth.validating)
          operation.state = OperationState::Finished;
        else if (operation.state == OperationState::AwaitingPassword) {
          operation.state = OperationState::Running;
          operation.started = now;
        } else if (now - operation.started > 30s && !props->polling_join_) {
          operation.state = OperationState::Finished;
          // The batch slot can finish while an admitted ID transport is still negotiating.
          if (!props->join_attempt_) DisconnectSession(operation.id);
        }
      } else if (props->connection_status_ != MiniRtcConnectionConnected)
        operation.state = OperationState::Finished;
      else if (operation.action == "file") {
        std::lock_guard lock(props->file_transfer_.file_transfer_list_mutex_);
        const auto& files = props->file_transfer_.file_transfer_list_;
        const auto file = std::find_if(files.begin(), files.end(), [&](const auto& info) {
          return info.file_id == operation.file_id;
        });
        if (file == files.end() ||
            file->status == RemoteSession::FileTransferStatus::Completed ||
            file->status == RemoteSession::FileTransferStatus::Failed ||
            file->status == RemoteSession::FileTransferStatus::Cancelled)
          operation.state = OperationState::Finished;
      }
    }
  }
  std::erase_if(ui_->batch_operations, [](const auto& operation) {
    return operation.state == OperationState::Finished;
  });
  // Opening the shared password dialog can re-enter the UI. Dispatch after
  // removing the queued request, outside iteration over batch_operations.
  if (!next_lan_endpoint.empty())
    wall_ui->invoke_request_lan_connection(UiText(next_lan_endpoint), UiText(next_lan_password),
                                           remember_lan_password, false, false);
  SaveGalleryWindowState();

  std::unordered_map<std::string, std::string> group_labels;
  for (const auto& member : wall.members) {
    if (member.group.empty()) continue;
    auto& label = group_labels[member.id];
    if (!label.empty()) label += " · ";
    label += member.group;
  }
  std::vector<slint::SharedString> groups{
      UiText(tr("全部设备"))};
  for (const auto& group : wall.groups) groups.push_back(UiText(group));
  const auto old_groups = wall_ui->get_gallery_groups();
  bool changed_groups = !old_groups || old_groups->row_count() != groups.size();
  if (!changed_groups)
    for (size_t i = 0; i < groups.size(); ++i)
      changed_groups |= old_groups->row_data(i) != groups[i];
  if (changed_groups)
    wall_ui->set_gallery_groups(
        std::make_shared<slint::VectorModel<slint::SharedString>>(groups));
  const int group_index = std::clamp(wall_ui->get_gallery_group_index(), 0,
                                     int(wall.groups.size()));
  auto ids = wall.Ids(group_index == 0 ? "" : wall.groups[group_index - 1]);
  if (group_index == 0) {
    std::shared_lock lock(remote_sessions_mutex_);
    std::vector<std::string> active;
    std::set<std::string> seen(ids.begin(), ids.end());
    for (const auto& [_, props] : remote_sessions_) {
      if (!props || props->closing_ || props->IsNoScreenOnly()) continue;
      const auto& id = props->DeviceRecordId();
      if (!ui_->gallery_hidden_active_ids.count(id) && seen.insert(id).second)
        active.push_back(id);
    }
    std::sort(active.begin(), active.end());
    ids.insert(ids.end(), active.begin(), active.end());
  }
  ids = wall.OrderIds(ids);
  ui_->gallery_ids = ids;
  std::erase_if(wall.selected, [&](const auto& id) {
    return std::find(ids.begin(), ids.end(), id) == ids.end();
  });
  const int columns = (std::max)(1, wall_ui->get_gallery_columns());
  const int rows = (std::max)(1, wall_ui->get_gallery_rows());
  wall.ResizePage(columns * rows, ids.size());
  // Resizing/fullscreen changes page capacity. Keep the focused device in
  // the page model so the rail shows the other devices on the same page.
  if (!ui_->gallery_focus.empty()) {
    const auto focused = std::find(ids.begin(), ids.end(), ui_->gallery_focus);
    if (focused != ids.end())
      wall.page = std::distance(ids.begin(), focused) / wall.capacity;
    else {
      ReleaseControl();
      ui_->gallery_focus.clear();
    }
  }
  wall_ui->set_gallery_page(wall.page);
  wall_ui->set_gallery_pages(
      (std::max)(1, (int(ids.size()) + wall.capacity - 1) / wall.capacity));
  wall_ui->set_gallery_count(ids.size());
  int connected = 0, selected_on_page = 0;
  gallery_viewport = visible && !ui_->gallery_focus.empty()
      ? gallery::PreviewResolution::Viewport(
            wall_ui->get_gallery_video_width(),
            wall_ui->get_gallery_video_height(), window.scale_factor())
      : gallery::PreviewResolution{};
  gallery_preview_viewport = visible
      ? gallery::PreviewResolution::Viewport(
            wall_ui->get_gallery_preview_width(),
            wall_ui->get_gallery_preview_height(), window.scale_factor())
      : gallery::PreviewResolution{};
  std::vector<ui::GalleryTile> tiles;
  std::vector<VideoLatencyFrame> submitted_previews;
  const auto make_tile = [&](const std::string& id, bool preview) {
    ui::GalleryTile tile{};
    tile.id = UiText(id);
    tile.name = UiText(name(id));
    tile.group_names = UiText(group_labels[id]);
    tile.selected = wall.selected.count(id);
    auto props = FindRemoteSession(id);
    tile.endpoint = UiText(endpoint(id, props));
    for (const auto& [_, recent] : recent_connections_) {
      if (recent.remote_id != id) continue;
      tile.host_name = UiText(recent.remote_host_name);
      break;
    }
    if (props && tile.host_name.empty()) {
      std::lock_guard lock(props->remote_version_mutex_);
      tile.host_name = UiText(props->remote_host_name_);
    }
    tile.connected = props &&
                     props->connection_status_ == MiniRtcConnectionConnected &&
                     !props->closing_;
    const auto online = device_presence_cache_.GetOnline(id);
    tile.online = tile.connected || online.value_or(false);
    tile.presence_known = tile.connected || online.has_value();
    tile.status = UiText(
        tile.connected ? tr("等待画面")
                       : tr("未连接"));
    const bool queued = !tile.connected && std::any_of(
        ui_->batch_operations.begin(), ui_->batch_operations.end(),
        [&](const auto& operation) {
          return operation.id == id && operation.action == "connect" &&
                 operation.state == OperationState::Queued;
        });
    // A queued retry takes precedence over errors from the previous session.
    if (pending_reconnects_.count(id))
      tile.status = UiText(tr("正在清理上一次连接…"));
    else if (queued)
      tile.status = UiText(tr("队列中"));
    else if (const auto failure = reconnect_errors_.find(id); failure != reconnect_errors_.end())
      tile.status = UiText(tr(failure->second.message));
    else if (props && props->join_error_)
      tile.status = UiText(tr(props->join_error_));
    else if (props && props->connection_auth_.Get().password_required)
      tile.status = UiText(tr("需要密码"));
    else if (props && !tile.connected)
      tile.status = UiText(ConnectionStatusText(
          props->connection_status_.load(), localization_language_index_));
    if (preview && visible && tile.connected) {
      preview_ids.insert(id);
      const auto viewport = ui_->gallery_focus == id
          ? gallery_viewport : gallery_preview_viewport;
      props->gallery_preview_width_ =
          std::max({320, viewport.width, viewport.height});
      std::unique_lock lock(props->gallery_frame_mutex_);
      if (props->gallery_rgba_) {
        auto& cached = ui_->gallery_previews[id];
        if (cached.sequence != props->gallery_sequence_ ||
            cached.session.lock() != props) {
          slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels(
              props->gallery_width_, props->gallery_height_);
          std::memcpy(pixels.begin(), props->gallery_rgba_->data(),
                      props->gallery_rgba_->size());
          cached.image = slint::Image(std::move(pixels));
          cached.sequence = props->gallery_sequence_;
          cached.session = props;
          submitted_previews.push_back(props->gallery_frame_timing_);
        }
        tile.frame = cached.image;
        tile.has_frame = true;
        tile.stale = now - props->gallery_frame_at_ > 5s;
        const int display = props->gallery_display_;
        lock.unlock();
        // Cursor feedback can move independently of the cached video frame.
        if (!tile.stale) cached.UpdateCursor(*props, display, use_remote_cursor, tile);
        tile.status =
            UiText(tile.stale ? tr("画面已停留")
                              : tr("只读预览"));
      }
    }
    return tile;
  };
  for (size_t i = 0; i < ids.size(); ++i) {
    const auto props = FindRemoteSession(ids[i]);
    if (props && props->connection_status_ == MiniRtcConnectionConnected &&
        !props->closing_) {
      ++connected;
    }
    if (i >= size_t(wall.page * wall.capacity) &&
        i < size_t((wall.page + 1) * wall.capacity)) {
      if (wall.selected.count(ids[i])) ++selected_on_page;
      tiles.push_back(make_tile(ids[i], true));
    }
  }
  if (ui_->gallery_model->row_count() != tiles.size())
    ui_->gallery_model->set_vector(std::move(tiles));
  else
    for (size_t i = 0; i < tiles.size(); ++i)
      ui_->gallery_model->set_row_data(i, tiles[i]);
  wall_ui->set_gallery_focused(ui_->gallery_focus.empty()
                                   ? ui::GalleryTile{}
                                   : make_tile(ui_->gallery_focus, true));
  // Count each newly submitted image once, including conversion and UI queue
  // time. Slint image submission does not confirm physical screen presentation.
  for (const auto& timing : submitted_previews) timing.MarkSubmitted();
  wall_ui->set_gallery_connected(connected);
  if (!wall_ui->get_gallery_adding() && !wall_ui->get_gallery_importing())
    wall_ui->set_gallery_notice("");
  wall_ui->set_gallery_selected(wall.selected.size());
  wall_ui->set_gallery_hidden_selected(wall.selected.size() -
                                       selected_on_page);
  std::vector<ui::GalleryActionDevice> selected_devices;
  bool selected_audio_available = false, selected_audio_muted = true;
  for (const auto& id : ids)
    if (wall.selected.count(id)) {
      ui::GalleryActionDevice device{};
      device.id = UiText(id);
      device.name = UiText(name(id));
      const auto props = FindRemoteSession(id);
      device.endpoint = UiText(endpoint(id, props));
      device.connected = props && !props->closing_ &&
                         props->connection_status_ == MiniRtcConnectionConnected;
      if (device.connected) {
        selected_audio_available = true;
        selected_audio_muted &= !props->audio_capture_button_pressed_;
      }
      selected_devices.push_back(std::move(device));
    }
  wall_ui->set_gallery_selected_audio_available(selected_audio_available);
  wall_ui->set_gallery_selected_audio_muted(selected_audio_available &&
                                            selected_audio_muted);
  if (ui_->gallery_selected_model->row_count() != selected_devices.size())
    ui_->gallery_selected_model->set_vector(std::move(selected_devices));
  else
    for (size_t i = 0; i < selected_devices.size(); ++i) {
      const auto old = *ui_->gallery_selected_model->row_data(i);
      const auto& device = selected_devices[i];
      if (old.id != device.id || old.name != device.name ||
          old.connected != device.connected)
        ui_->gallery_selected_model->set_row_data(i, device);
    }
  }  // end if (ui_->wall)
  auto& pending_previews = ui_->gallery_pending_previews;
  std::vector<std::pair<std::shared_ptr<RemoteSession>, int>> legacy_refreshes;
  auto& bandwidth_demands = ui_->gallery_bandwidth_demands;
  pending_previews.clear();
  bandwidth_demands.clear();
  {
    std::shared_lock lock(remote_sessions_mutex_);
    pending_previews.reserve(remote_sessions_.size());
    bandwidth_demands.reserve(remote_sessions_.size());
    for (const auto& [id, props] : remote_sessions_) {
      if (!props || props->closing_) continue;
      const auto& gallery_id = props->DeviceRecordId();
      if (!preview_ids.count(gallery_id)) {
        props->gallery_preview_width_ = 0;
        props->gallery_preview_throttle_.Reset();
        std::unique_lock conversion_lock(props->gallery_conversion_mutex_,
                                         std::try_to_lock);
        if (conversion_lock.owns_lock()) {
          std::vector<unsigned char>().swap(props->gallery_nv12_);
          std::vector<unsigned char>().swap(props->gallery_scaled_);
          std::vector<unsigned char>().swap(props->gallery_scratch_);
        }
        std::lock_guard frame_lock(props->gallery_frame_mutex_);
        props->gallery_rgba_.reset();
      }
      const bool connected = props->connection_status_ == MiniRtcConnectionConnected;
      const auto* view = FindStreamView(id);
      if (!view) props->selected_display_ = props->display_windows_.Poll(now).current;
      const bool stream_visible = view && view->Visible() && props->stream_window_open_;
      const bool preview_visible = preview_ids.count(gallery_id);
      const bool primary_visible = stream_visible || preview_visible;
      const auto cached = ui_->gallery_previews.find(gallery_id);
      const bool primary_presented = (!stream_visible || view->window->get_has_frame()) &&
          (!preview_visible || (cached != ui_->gallery_previews.end() && cached->second.session.lock() == props));
      if (!connected || !props->preview_subscription_supported_) {
        const int slot = PrimaryFrameRefreshTarget(*props, connected && primary_visible, primary_presented, now);
        if (slot >= 0) legacy_refreshes.emplace_back(props, slot);
      } else {
        if (wall_mode && !props->IsNoScreenOnly() && !ui_->gallery_hidden_active_ids.count(gallery_id))
          props->wall_managed_ = true;
        // Keep session quality and audio; wall bandwidth, resolution and
        // cadence requests never overwrite session preferences.
        PreviewSubscription demand;
        {
          std::lock_guard settings_lock(props->video_settings_mutex_);
          demand = PreviewSubscription::Interactive(
              props->video_settings_.quality, props->video_settings_.frame_rate,
              props->video_settings_.preference, props->audio_allowed_.load());
        }
        if (props->wall_managed_)
          wall.stream_settings.ApplyFrameRate(demand, props->preview_fps15_supported_);
        if (!props->high_frame_rate_supported_) demand.frame_rate = std::min(demand.frame_rate, 60);
        const bool needs_sync = props->preview_needs_sync_.exchange(false);
        const bool stream_needs_video = view && props->stream_window_open_ &&
            (stream_visible || !view->subscribed_displays.empty() || !config_center_->IsPauseVideoWhenMinimized());
        if (props->preview_resolution_supported_) {
          const auto wall_viewport = !preview_ids.count(gallery_id)
              ? gallery::PreviewResolution{}
              : ui_->gallery_focus == gallery_id ? gallery_viewport
                                        : gallery_preview_viewport;
          const auto resolution = props->preview_resolution_.Update(
              wall.stream_settings.Resolution(
                  props->wall_managed_, wall_viewport,
                  stream_visible ? gallery::PreviewResolution::Viewport(
                      view->window->get_video_area_width(), view->window->get_video_area_height(),
                      view->window->window().scale_factor()) : gallery::PreviewResolution{}),
              now, needs_sync);
          demand.version = 2;
          demand.width = resolution.width;
          demand.height = resolution.height;
        }
        if (!preview_ids.count(gallery_id) && !stream_needs_video)
          demand.fps = 0;
        gallery::PreviewBandwidthDemand bandwidth;
        if (props->preview_bandwidth_supported_) {
          demand.max_bitrate_bps = 0;
          if (props->wall_managed_ && demand.fps > 0) {
            bandwidth = {
                demand.width, demand.height,
                demand.fps == 60 ? std::max(1, demand.frame_rate) : demand.fps,
                static_cast<MiniRtcVideoQuality>(demand.quality),
                stream_visible || (visible && ui_->gallery_focus == gallery_id)};
          }
        }
        bandwidth_demands.push_back(bandwidth);
        pending_previews.push_back({props, demand, needs_sync, primary_visible, primary_presented});
      }
    }
  }
  const auto& allocations = ui_->gallery_bandwidth_allocator.Allocate(
      bandwidth_demands, wall.stream_settings.bandwidth_mbps * 1'000'000);
  for (const auto& [props, slot] : legacy_refreshes) RequestDisplayKeyFrame(*props, slot);
  for (size_t i = 0; i < pending_previews.size(); ++i) {
    if (bandwidth_demands[i].fps == 0) continue;
    auto& demand = pending_previews[i].demand;
    // Quantize down to avoid resending subscriptions for sub-kbit rounding.
    const int bitrate = allocations[i] / 1000 * 1000;
    demand.max_bitrate_bps = bitrate;
    if (!bitrate) demand.fps = 0;
  }
  for (auto& pending : pending_previews) {
    auto& props = pending.props;
    auto& demand = pending.demand;
    // A frame already in flight when we paused can repopulate received_display_.
    // Only a fresh frame should stop keyframe retries after resuming video.
    if (demand.fps > 0 && props->preview_requested_.request_id && props->preview_requested_.fps == 0)
      props->received_display_ = -1;
    const int slot = PrimaryFrameRefreshTarget(*props, demand.fps > 0 && pending.primary_visible,
                                               pending.primary_presented, now);
    if (slot >= 0) RequestDisplayKeyFrame(*props, slot);
    std::lock_guard lock(props->video_settings_mutex_);
    const bool acknowledged = props->confirmed_frame_rate_.PreviewAcknowledged(props->preview_request_);
    if (pending.needs_sync || !demand.SameSettings(props->preview_requested_) ||
        (!acknowledged && now - props->preview_request_at_ > 5s)) {
      demand.request_id = ++props->preview_request_;
      if (!demand.request_id) demand.request_id = ++props->preview_request_;
      const auto message = demand.ToJson().dump();
      if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                props->control_data_label_.c_str()) == 0) {
        props->preview_requested_ = demand;
        props->confirmed_frame_rate_.PreviewSent(demand);
      }
      props->preview_request_at_ = now;
    }
  }
  // Reuse capacity without retaining disconnected sessions between refreshes.
  pending_previews.clear();
  std::erase_if(ui_->gallery_previews, [&](const auto& item) {
    return !preview_ids.count(item.first);
  });
}

void GuiApplication::Cleanup() {
  SetExtendedDisplayStatusCallback({});
  SetRemoteAppBeginLocalMoveCallback({});
#if defined(_WIN32)
  if (HWND hwnd = static_cast<HWND>(local_ime_hwnd_)) {
    if (IsWindow(hwnd)) {
      CancelLocalImeComposition(hwnd);
      SetLocalImeConfig(hwnd, false, {}, {});
    }
    local_ime_hwnd_ = nullptr;
    local_ime_hwnd_enabled_ = false;
    local_ime_remote_id_.clear();
  }
  SetLocalImeEnabled(false);
  SetLocalImeComposing(false);
#endif
  drain_keyboard_.reset();
  // Deactivate queued presentation work before sessions/renderers are released.
  // This covers every platform: the wakeup may be invoked from a decoder thread
  // that outlives the window.
  video_present_enabled_.store(false, std::memory_order_relaxed);
  std::atomic_store_explicit(&video_frame_wakeup_,
      std::shared_ptr<const std::function<void()>>{}, std::memory_order_release);
#if defined(__APPLE__)
  SetMacMouseCoalescingDisabled(false);
  if (ui_) ui_->video_scheduler.Stop();
#endif
  if (ui_) {
#ifndef __OHOS__
    for (auto& pending : ui_->pending_cli_connects) {
      pending.request.ClearSensitive();
    }
    ui_->pending_cli_connects.clear();
#endif
    ui_->pending_cli_remote_app_names.clear();
    ui_->gamepad_poll_timer.stop();
    ui_->cursor_share_timer.stop();
#if _WIN32
    ui_->SetViewerTimerPeriodActive(false);
#endif
  }
#ifndef __OHOS__
  platform::ClearPendingLaunchActivationRequest();
#endif
  ReleaseAllGamepadState(/*emit_disconnect=*/true);
  if (gamepad_capture_) {
    gamepad_capture_->SetStateCallback({});
  }
  gamepad_host_.SetRumbleCallback({});
  gamepad_host_.SetStatusCallback({});
  gamepad_host_.ResetAll();
  BeginShutdown();
  while (!ShutdownDrained())
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  virtual_microphone_.Close();
  remote_input_.Stop();
#if _WIN32
  windows_rdp_handoff_allowed_->store(false, std::memory_order_relaxed);
  windows_rdp_handoff_connected_->store(false, std::memory_order_relaxed);
  if (windows_service_worker_) windows_service_worker_->Reset();
#endif
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().BindServers({});
  HeadlessConsole::Instance().BindSettings(nullptr, {}, {});
#endif
  if (!ui_) {
    gamepad_capture_.reset();
    SDL_Quit();
    return;
  }
  ui_->file_dialog_lifetime.reset();
#if _WIN32
  CancelWindowsPathDialog();
#endif
#if defined(__APPLE__)
  CancelNativeFileDialog();
#endif
  SaveGalleryWindowState();
#if defined(__APPLE__)
  if (ui_->wall) SetGalleryWindowFullscreen(false);
#endif
  if (ui_->wall) (*ui_->wall)->hide();
  if (ui_->transfer_window) (*ui_->transfer_window)->hide();
  ui_->transfer_window.reset();
  ui_->transfer_notifications.clear();
  if (ui_->clipboard_notification) (*ui_->clipboard_notification)->hide();
  ui_->clipboard_notification.reset();
  ui_->timer.stop();
  ui_->video_timer.stop();
#ifndef __OHOS__
  ui_->relative_mouse_timer.stop();
#endif
#if defined(__APPLE__)
  for (auto& [_, view] : ui_->streams) view.raw_mouse.Stop();
#endif
#if _WIN32
  if (IsPortableBuild()) {
    JoinPortableWindowsServiceInstallThread();
  }
#endif
  privacy_.Disable();
  clipboard_.Shutdown();
  ReleaseControl();
  keyboard_.ReleaseAllRemotePressedKeys("application_exit");
  devices_.DestroyDevices();
  privacy_.Shutdown();
  HandleScreenLock();
  devices_.DestroyFactories();
  CloseAllRemoteSessions();
  WaitForSessionCleanup();
  devices_.DestroyAudioOutput();
  if (viewer_audio_subsystem_acquired_) {
    devices_.ReleaseAudioSubsystem();
    viewer_audio_subsystem_acquired_ = false;
  }
  ReleaseHostMicrophoneAudioSubsystemIfIdle();
  for (auto& [_, view] : ui_->streams) view.SaveSize(*config_center_);
  ui_->streams.clear();
  for (auto& [_, pf_window] : ui_->port_forwarding_windows) pf_window->Hide();
  ui_->port_forwarding_windows.clear();
  ui_->file_browsers.clear();
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  if (ui_->tray) {
    ui_->tray->RemoveTrayIcon();
    ui_->tray.reset();
  }
#endif
  ui_.reset();
  if (update_checker_) {
    update_checker_->Stop();
  }
#if CROSSDESK_HAS_UPDATER
  updater_.reset();
#endif
  gamepad_capture_.reset();
  SDL_Quit();
}

void GuiApplication::SyncFunctionShortcutsUi(bool gallery_window) {
  if (!ui_ || !config_center_ || (gallery_window && !ui_->HasWallWindow())) {
    return;
  }
  const int lang = localization_language_index_;
  const auto bindings = config_center_->GetFunctionShortcuts();
  std::vector<ui::FunctionShortcutEntry> rows;
  rows.reserve(kFunctionShortcutSpecs.size());
  for (const auto& spec : kFunctionShortcutSpecs) {
    const auto it = bindings.find(spec.id);
    const std::string raw_chord = it == bindings.end() ? std::string{} : it->second;
    ui::FunctionShortcutEntry entry{};
    entry.action_id = UiText(spec.id);
    entry.label = UiText(localization::Literal(spec.label_key, lang));
    entry.chord = UiText(DisplayFunctionShortcutChord(raw_chord));
    entry.conflict = !raw_chord.empty() &&
                     FindFunctionShortcutConflict(bindings, spec.id, raw_chord).has_value();
    rows.push_back(std::move(entry));
  }
  ui_->Window(gallery_window)->set_function_shortcuts(
      std::make_shared<slint::VectorModel<ui::FunctionShortcutEntry>>(std::move(rows)));
}

void GuiApplication::ToggleBossKeyHideAllWindows() {
  if (!ui_) return;
  if (!boss_key_hidden_) {
    ReleaseControl();
    boss_key_main_was_visible_ = ui_->main->window().is_visible();
    boss_key_wall_was_visible_ = ui_->IsWallVisible();
    boss_key_hidden_streams_.clear();
    if (boss_key_main_was_visible_) {
      ui_->main->hide();
    }
    if (boss_key_wall_was_visible_ && ui_->wall) {
      (*ui_->wall)->hide();
    }
    for (auto& [id, view] : ui_->streams) {
      if (view.window->window().is_visible()) {
        boss_key_hidden_streams_.push_back(id);
        view.ResetPresentationModes();
        view.window->hide();
      }
      for (auto& [_, disp] : view.display_windows) {
        if (disp.window->window().is_visible()) disp.window->hide();
      }
      for (auto& [_, sub] : view.remote_app_windows) {
        if (sub.window->window().is_visible()) sub.window->hide();
      }
    }
    boss_key_hidden_ = true;
    LOG_INFO("Boss key activated: hid all CrossDeck windows");
    return;
  }

  boss_key_hidden_ = false;
  if (boss_key_main_was_visible_) {
    ui_->main->show();
    ui_->main->window().set_minimized(false);
  }
  if (boss_key_wall_was_visible_ && ui_->wall) {
    (*ui_->wall)->show();
    (*ui_->wall)->window().set_minimized(false);
  }
  for (const auto& id : boss_key_hidden_streams_) {
    if (auto* view = FindStreamView(id)) {
      view->window->show();
      view->window->window().set_minimized(false);
    }
  }
  boss_key_hidden_streams_.clear();
  LOG_INFO("Boss key deactivated: restored CrossDeck windows");
}

bool GuiApplication::HandleFunctionShortcutAction(const std::string& action_id,
                                                  StreamView* active_view) {
  if (!ui_) return false;
  if (action_id == "boss_key") {
    ToggleBossKeyHideAllWindows();
    return true;
  }
  StreamView* view = active_view;
  if (!view && !controlled_remote_id_.empty()) {
    view = FindStreamView(controlled_remote_id_);
  }
  if (!view && !ui_->streams.empty()) {
    for (auto& [_, candidate] : ui_->streams) {
      if (candidate.window->get_window_active()) {
        view = &candidate;
        break;
      }
    }
  }
  if (!view) return false;
  const auto& props = view->session;
  const int lang = localization_language_index_;

  if (action_id == "toggle_fullscreen") {
    view->window->invoke_toggle_fullscreen();
    return true;
  }
  if (action_id == "toggle_floating_ball") {
    view->window->invoke_toggle_floating_ball_visibility();
    return true;
  }
  if (action_id == "prev_display" || action_id == "next_display") {
    if (view->tab_displays.size() <= 1) return false;
    const int cur = view->window->get_selected_display();
    const int count = static_cast<int>(view->tab_displays.size());
    const int next = action_id == "next_display" ? (cur + 1) % count
                                                 : (cur - 1 + count) % count;
    SwitchStreamDisplay(*view, view->tab_displays[static_cast<size_t>(next)]);
    return true;
  }
  if (action_id == "toggle_view_only") {
    if (!props || !props->connection_established_.load(std::memory_order_acquire))
      return false;
    SetSessionViewOnly(props, props->control_mouse_);
    ShowStreamActionToast(
        *view, localization::Literal(
                   props->view_only_.load() ? "已切换为仅观看模式" : "已恢复远控操作",
                   lang));
    return true;
  }
  if (action_id == "toggle_mouse_lock") {
    if (view->window->get_game_mode_enabled()) {
      view->game_exit_requested = true;
      view->presenter.SetControlHandleOverlay({});
      view->presenter.SetDirectScanoutAllowed(false);
#if defined(_WIN32)
      view->presenter.SetWindowedD3D11Allowed(false);
#endif
      return true;
    }
    if (view->window->get_game_mouse_available()) {
      view->window->invoke_toggle_game_mode();
      return true;
    }
    return false;
  }
  if (action_id == "toggle_mute") {
    view->window->invoke_toggle_audio();
    ShowStreamActionToast(
        *view, localization::Literal(
                   props->audio_capture_button_pressed_ ? "已开启远程声音" : "已静音远程声音",
                   lang));
    return true;
  }
  if (action_id == "send_ctrl_alt_del") {
    view->window->invoke_send_shortcut("Ctrl+Alt+Del");
    return true;
  }
  if (action_id == "open_file_transfer") {
    if (!props || props->view_only_.load()) return false;
    OpenFileManager(props->remote_id_);
    return true;
  }
  if (action_id == "toggle_privacy_screen") {
    if (!view->window->get_privacy_can_toggle()) return false;
    view->SendPrivacy(StreamView::PrivacyAction::Toggle);
    return true;
  }
  if (action_id == "toggle_network_stats") {
    view->window->invoke_toggle_stats();
    return true;
  }
  if (action_id == "toggle_hud_overlay") {
    if (!view->window->get_fullscreen_enabled() ||
        view->window->get_extended_display_mode()) {
      return false;
    }
    const int current = ConfigCenter::NormalizeGameModeHudStyle(
        config_center_->GetGameModeHudStyle());
    const int next = current == ConfigCenter::kGameModeHudStyleTranslucent
                         ? ConfigCenter::kGameModeHudStyleTransparent
                     : current == ConfigCenter::kGameModeHudStyleTransparent
                         ? ConfigCenter::kGameModeHudStyleOff
                         : ConfigCenter::kGameModeHudStyleTranslucent;
    if (config_center_->SetGameModeHudStyle(next) != 0) {
      LOG_WARN("Could not save game mode HUD style");
    }
    for (auto& [_, other] : ui_->streams) {
      other.window->set_game_hud_style(next);
      if (next == ConfigCenter::kGameModeHudStyleOff &&
          !other.session->net_traffic_stats_button_pressed_) {
        other.presenter.UpdateDirectScanoutStatsOverlay({});
      }
    }
    return true;
  }
  if (action_id == "toggle_clipboard_sync") {
    view->window->invoke_toggle_clipboard();
    return true;
  }
  if (action_id == "toggle_microphone") {
    if (!view->window->get_microphone_visible() || props->view_only_.load()) {
      return false;
    }
    view->window->invoke_toggle_microphone();
    return true;
  }
  if (action_id == "open_session_settings") {
    const bool next_open = !view->window->get_video_menu_open();
    if (next_open) {
      view->window->set_settings_active_tab(0);
    }
    view->window->set_video_menu_open(next_open);
    return true;
  }
  if (action_id == "switch_stream_window") {
    if (ui_->streams.size() <= 1) return false;
    auto it = ui_->streams.find(props->remote_id_);
    if (it == ui_->streams.end()) return false;
    ++it;
    if (it == ui_->streams.end()) it = ui_->streams.begin();
    auto& target_window = it->second.window;
    target_window->show();
    target_window->window().set_minimized(false);
#if defined(__APPLE__)
    MacActivateWindow(target_window->window().appkit_view());
#elif defined(_WIN32)
    SetForegroundWindow(target_window->window().win32_hwnd());
#endif
    return true;
  }
  if (action_id == "toggle_mini_window") {
    ToggleMiniWindow(*view);
    return true;
  }
  if (action_id == "disconnect_session") {
    view->window->invoke_open_disconnect_menu();
    return true;
  }
  return false;
}

void GuiApplication::ApplyMiniWindowPlatformState(StreamView& view) {
  auto& native = view.window->window();
  const int opacity_pct = ClampMiniWindowOpacityPercent(view.mini_window_opacity);
  ApplyMiniWindowNativeState(native, view.mini_window_active, opacity_pct);
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  if (ui_) {
    if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
    if (Display* dpy = ui_->x11_focus_display) {
      ::Window target_win = ActiveX11StreamWindow(dpy, native);
      if (!target_win) {
        ::Window focused = 0;
        int revert = 0;
        XGetInputFocus(dpy, &focused, &revert);
        if (focused && focused != PointerRoot &&
            X11GetWindowProcessId(dpy, focused) ==
                static_cast<unsigned long>(getpid())) {
          target_win = focused;
        }
      }
      if (target_win && target_win != PointerRoot) {
        const Atom wm_state = XInternAtom(dpy, "_NET_WM_STATE", False);
        const Atom wm_above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
        if (wm_state && wm_above) {
          XEvent ev{};
          ev.xclient.type = ClientMessage;
          ev.xclient.window = target_win;
          ev.xclient.message_type = wm_state;
          ev.xclient.format = 32;
          ev.xclient.data.l[0] = view.mini_window_active ? 1 : 0;  // _NET_WM_STATE_ADD / REMOVE
          ev.xclient.data.l[1] = static_cast<long>(wm_above);
          ev.xclient.data.l[2] = 0;
          ev.xclient.data.l[3] = 1;
          XSendEvent(dpy, DefaultRootWindow(dpy), False,
                     SubstructureRedirectMask | SubstructureNotifyMask, &ev);
        }
        const Atom opacity_atom = XInternAtom(dpy, "_NET_WM_WINDOW_OPACITY", False);
        if (opacity_atom) {
          const float frac = view.mini_window_active
              ? MiniWindowOpacityFraction(opacity_pct) : 1.0f;
          const unsigned long card = static_cast<unsigned long>(
              std::clamp<double>(frac * 4294967295.0, 0.0, 4294967295.0));
          XChangeProperty(dpy, target_win, opacity_atom, XA_CARDINAL, 32,
                          PropModeReplace, reinterpret_cast<const unsigned char*>(&card), 1);
        }
        XFlush(dpy);
      }
    }
  }
#endif
}

void GuiApplication::ToggleMiniWindow(StreamView& view) {
  auto& stream = view.window;
  auto& native = stream->window();
  const bool next_active = !view.mini_window_active;
  if (next_active && view.Fullscreen()) {
    SetStreamFullscreen(view, false);
  }
  if (next_active && native.is_maximized()) {
    native.set_maximized(false);
  }
  view.mini_window_active = next_active;
  stream->set_mini_window_active(next_active);

  if (next_active) {
    const float scale = (std::max)(1.0f, native.scale_factor());
    const auto cur = native.size();
    view.pre_mini_window_size = ConfigCenter::StreamWindowSize{
        static_cast<int>(std::lround(cur.width / scale)),
        static_cast<int>(std::lround(cur.height / scale))};
    const auto display = window_work_area::DisplayOf(native);
    const auto area = window_work_area::Query(display, scale);
    const auto limit = area ? area->ClientLimit({}) : window_work_area::Size{1280.0f, 720.0f};
    const float work_w = limit.width;
    const float work_h = limit.height;
    const float aspect = (view.session && view.session->video_width_ > 0 &&
                          view.session->video_height_ > 0)
                             ? static_cast<float>(view.session->video_width_) /
                                   static_cast<float>(view.session->video_height_)
                             : (16.0f / 9.0f);
    const auto mini_size = ComputeMiniWindowLogicalSize(work_w, work_h, aspect);
#if defined(_WIN32)
    if (native.win32_hwnd()) SetWindowsStreamSeamless(stream, true);
#elif defined(__APPLE__)
    if (void* appkit_view = native.appkit_view()) {
      SetMacStreamWindowSeamless(appkit_view, true);
    }
#endif
    native.set_size(mini_size);
    ApplyMiniWindowPlatformState(view);
    ShowStreamActionToast(
        view, localization::Literal("已进入悬浮小窗模式", localization_language_index_));
  } else {
    ApplyMiniWindowPlatformState(view);
    const bool keep_seamless =
        stream->get_remote_app_active() && stream->get_remote_app_seamless();
#if defined(_WIN32)
    if (native.win32_hwnd() && !keep_seamless) {
      SetWindowsStreamSeamless(stream, false);
    }
#elif defined(__APPLE__)
    if (void* appkit_view = native.appkit_view(); appkit_view && !keep_seamless) {
      SetMacStreamWindowSeamless(appkit_view, false);
    }
#endif
    const auto restore = view.pre_mini_window_size.value_or(view.normal_size);
    view.pre_mini_window_size.reset();
    native.set_size(slint::LogicalSize({
        static_cast<float>((std::max)(restore.width, 640)),
        static_cast<float>((std::max)(restore.height, 360))}));
    ShowStreamActionToast(
        view, localization::Literal("已还原主窗口", localization_language_index_));
  }
  view.SyncPresentationModes();
}

void GuiApplication::SetMiniWindowOpacity(StreamView& view, int opacity_percent) {
  const int clamped = ClampMiniWindowOpacityPercent(opacity_percent);
  view.mini_window_opacity = clamped;
  view.window->set_mini_window_opacity(clamped);
  if (view.mini_window_active) {
    ApplyMiniWindowPlatformState(view);
  }
}

void GuiApplication::SyncActiveSessionPills() {
  if (!ui_ || ui_->streams.empty()) return;
  std::vector<slint::SharedString> ids;
  std::vector<slint::SharedString> labels;
  ids.reserve(ui_->streams.size());
  labels.reserve(ui_->streams.size());
  for (const auto& [id, view] : ui_->streams) {
    ids.push_back(UiText(id));
    const auto name = SessionDisplayName(id);
    std::string label = name.empty() ? view.endpoint : name;
    if (view.endpoint_window_number > 1) {
      label += " #" + std::to_string(view.endpoint_window_number);
    }
    labels.push_back(UiText(label));
  }
  int idx = 0;
  for (auto& [_, view] : ui_->streams) {
    ui::UpdateModelRows(*view.active_session_ids_model, ids);
    ui::UpdateModelRows(*view.active_session_labels_model, labels);
    view.window->set_active_session_current(idx);
    ++idx;
  }
}

void GuiApplication::FocusStreamSession(const std::string& remote_id) {
  auto* view = FindStreamView(remote_id);
  if (!view) return;
  view->window->show();
  view->window->window().set_minimized(false);
#if defined(__APPLE__)
  MacActivateWindow(view->window->window().appkit_view());
#elif defined(_WIN32)
  if (HWND hwnd = view->window->window().win32_hwnd()) {
    SetForegroundWindow(hwnd);
  }
#endif
}

void GuiApplication::SyncStreamFileConflict(StreamView& view) {
  if (!view.session) return;
  const auto conflict = transfers_.NextPendingConflict(view.session->remote_id_);
  if (conflict) {
    view.window->set_file_conflict_visible(true);
    view.window->set_file_conflict_id(static_cast<int>(conflict->wire_file_id));
    view.window->set_file_conflict_name(UiText(conflict->file_name));
  } else if (view.window->get_file_conflict_visible()) {
    view.window->set_file_conflict_visible(false);
    view.window->set_file_conflict_id(0);
    view.window->set_file_conflict_name("");
  }
}

void GuiApplication::ResolveStreamFileConflict(StreamView& view,
                                               uint32_t wire_file_id,
                                               int choice) {
  if (!view.session) return;
  file_transfer::ConflictPolicy policy = file_transfer::ConflictPolicy::KeepBoth;
  const char* toast_key = "已保留两个文件";
  if (choice == 1) {
    policy = file_transfer::ConflictPolicy::Overwrite;
    toast_key = "已覆盖同名文件";
  } else if (choice == 2) {
    policy = file_transfer::ConflictPolicy::Skip;
    toast_key = "已跳过同名文件";
  }
  transfers_.ResolveFileConflict(view.session->remote_id_, wire_file_id, policy,
                                 /*remember_as_default=*/false);
  SyncStreamFileConflict(view);
  ShowStreamActionToast(
      view, localization::Literal(toast_key, localization_language_index_));
}

bool GuiApplication::SaveGallerySettingsFromUi(bool gallery_window) {
  if (!ui_ || (gallery_window && !ui_->HasWallWindow())) return false;
  auto& main = ui_->Window(gallery_window);
  main->set_gallery_settings_error("");
  const auto wall_settings = gallery::StreamSettings::FromIndices(
      main->get_gallery_resolution_draft(), main->get_gallery_frame_rate_draft(),
      main->get_gallery_bandwidth_draft());
  if (!wall_settings) {
    main->set_gallery_settings_error(
        UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  const auto shared_wall_path = std::filesystem::path(cache_path_) / "deskhub.json";
  gallery::Workspace updated_wall;
  updated_wall.Load(shared_wall_path);
  updated_wall.stream_settings = *wall_settings;
  if (!updated_wall.Save(shared_wall_path)) {
    main->set_gallery_settings_error(
        UiText(localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  ui_->gallery.stream_settings = *wall_settings;
  ui_->ForEachMainWindow([&](auto& win) {
    win->set_gallery_resolution_index(wall_settings->resolution);
    win->set_gallery_frame_rate_index(wall_settings->FrameRateIndex());
    win->set_gallery_bandwidth_index(wall_settings->BandwidthIndex());
    win->set_gallery_resolution_draft(wall_settings->resolution);
    win->set_gallery_frame_rate_draft(wall_settings->FrameRateIndex());
    win->set_gallery_bandwidth_draft(wall_settings->BandwidthIndex());
    win->set_gallery_settings_error("");
  });
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, props] : remote_sessions_) {
      if (props && !props->closing_ && props->wall_managed_) {
        props->preview_needs_sync_ = true;
      }
    }
  }
  ui_->gallery_synced = {};
  return true;
}

void GuiApplication::ShowStreamActionToast(StreamView& view,
                                           const std::string& text) {
  if (text.empty()) return;
  view.window->invoke_show_action_toast(UiText(text));
}

void GuiApplication::RefreshStreamQualityPresetUi(StreamView& view) {
  const auto& props = view.session;
  if (!props) return;
  VideoQualityPresetContext ctx{};
  int quality = 2;
  int fps_idx = 1;
  int policy = 1;
  bool tc444 = false;
  bool hdr10 = false;
  {
    std::lock_guard lock(props->video_settings_mutex_);
    ctx.high_frame_rate_supported = props->high_frame_rate_supported_;
    ctx.extended_quality_supported = props->host_supports_extended_video_quality_;
    ctx.true_color_444_supported =
        props->local_hevc_444_decode_supported_ &&
        props->remote_hevc_444_encode_supported_;
    ctx.hdr_10bit_available =
        props->local_hdr10_decode_supported_ &&
        props->remote_hdr10_encode_supported_ &&
        props->remote_host_display_hdr_active_;
    quality = props->ClampVideoQualityLocked(props->video_settings_.quality);
    fps_idx = static_cast<int>(
        std::find(kVideoFrameRates.begin(), kVideoFrameRates.end(),
                  props->video_settings_.frame_rate) -
        kVideoFrameRates.begin());
    if (fps_idx < 0 || fps_idx >= static_cast<int>(kVideoFrameRates.size())) fps_idx = 1;
    policy = props->video_settings_.preference;
    tc444 = props->true_color_444_requested_ && ctx.true_color_444_supported;
    hdr10 = props->hdr_10bit_requested_ && ctx.hdr_10bit_available;
  }
  const auto stats = props->net_traffic_stats_.Load();
  const auto mode_kind = ClassifySessionConnectionMode(*props, stats);
  ctx.is_relay = gui_detail::IsRelayConnectionMode(mode_kind);
  const int sharpness = config_center_->GetRenderSharpnessMode();
  const auto inferred = InferVideoQualityPreset(
      quality, fps_idx, policy, tc444, hdr10, sharpness, ctx);
  view.applied_quality_preset = static_cast<int>(inferred);
  view.window->set_quality_preset_index(view.applied_quality_preset);
}

void GuiApplication::ApplyQualityPresetToSession(StreamView& view,
                                                 int preset_index,
                                                 bool show_toast) {
  const auto& props = view.session;
  if (!props || props->closing_) return;
  const auto preset = NormalizeVideoQualityPreset(preset_index);
  if (preset == VideoQualityPreset::Custom) return;

  VideoQualityPresetContext ctx{};
  {
    std::lock_guard lock(props->video_settings_mutex_);
    ctx.high_frame_rate_supported = props->high_frame_rate_supported_;
    ctx.extended_quality_supported = props->host_supports_extended_video_quality_;
    ctx.true_color_444_supported =
        props->local_hevc_444_decode_supported_ &&
        props->remote_hevc_444_encode_supported_;
    ctx.hdr_10bit_available =
        props->local_hdr10_decode_supported_ &&
        props->remote_hdr10_encode_supported_ &&
        props->remote_host_display_hdr_active_;
  }
  const auto stats = props->net_traffic_stats_.Load();
  ctx.is_relay =
      gui_detail::IsRelayConnectionMode(ClassifySessionConnectionMode(*props, stats));
  const auto profile = ResolveVideoQualityPreset(preset, ctx);

  // Apply sharpness locally across active streams and save per-device preset.
  const int sharpness = ConfigCenter::NormalizeRenderSharpnessMode(profile.sharpness_mode);
  config_center_->SetRenderSharpnessMode(sharpness);
  view.window->set_render_sharpness_mode(sharpness);
  view.presenter.SetRenderSharpnessMode(NormalizeRenderSharpnessMode(sharpness));
  for (auto& [_, disp] : view.display_windows) {
    disp.presenter.SetRenderSharpnessMode(NormalizeRenderSharpnessMode(sharpness));
  }
  for (auto& [_, sub] : view.remote_app_windows) {
    sub.presenter.SetRenderSharpnessMode(NormalizeRenderSharpnessMode(sharpness));
  }

  remote_display_settings_.RememberQualityPreset(
      props->device_preference_key_, static_cast<int>(preset));
  remote_display_settings_.RememberTrueColor444(
      props->device_preference_key_, profile.prefer_true_color_444);
  remote_display_settings_.RememberHdr10Bit(
      props->device_preference_key_, profile.prefer_hdr_10bit);

  if (props->peer_ &&
      props->connection_status_.load() == MiniRtcConnectionConnected) {
    std::lock_guard lock(props->video_settings_mutex_);
    if (props->video_settings_supported_) {
      RemoteAction action{};
      action.type = ControlType::video_settings;
      action.vs = props->video_settings_;
      action.vs.request_id = props->video_settings_.request_id + 1;
      action.vs.quality = props->ClampVideoQualityLocked(profile.quality);
      const int rate_idx = std::clamp(
          profile.frame_rate_index, 0, static_cast<int>(kVideoFrameRates.size()) - 1);
      action.vs.frame_rate = kVideoFrameRates[rate_idx];
      if (action.vs.frame_rate > 60 && !props->high_frame_rate_supported_) {
        action.vs.frame_rate = 60;
      }
      action.vs.preference = profile.adaptation_policy;
      action.vs.hdr_10bit = profile.prefer_hdr_10bit && ctx.hdr_10bit_available;
      action.vs.chroma_444 = !action.vs.hdr_10bit &&
                             profile.prefer_true_color_444 &&
                             ctx.true_color_444_supported;
      action.vs.hdr_reason[0] = '\0';
      props->true_color_444_requested_ = action.vs.chroma_444;
      props->hdr_10bit_requested_ = action.vs.hdr_10bit;
      props->true_color_444_fallback_ = false;
      props->hdr_10bit_fallback_ = false;
      const auto message = action.to_json();
      if (!message.empty() &&
          MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                       props->control_data_label_.c_str()) == 0) {
        props->video_settings_ = action.vs;
        props->video_settings_pending_ = true;
        props->video_settings_failed_ = false;
        props->video_settings_request_tick_ = SDL_GetTicks();
      }
    }
  }

  view.applied_quality_preset = static_cast<int>(preset);
  view.window->set_quality_preset_index(view.applied_quality_preset);
  if (show_toast) {
    const int lang = localization_language_index_;
    const char* names[] = {"智能均衡", "办公文字", "影视原画", "极速电竞"};
    const int idx = std::clamp(static_cast<int>(preset), 0, 3);
    std::string msg = localization::Literal("已切换至「{0}」画质场景", lang);
    if (const auto pos = msg.find("{0}"); pos != std::string::npos) {
      msg.replace(pos, 3, localization::Literal(names[idx], lang));
    }
    ShowStreamActionToast(view, msg);
  }
}

void GuiApplication::StartInSessionReconnect(StreamView& view, bool immediate) {
  const auto now = std::chrono::steady_clock::now();
  const auto& props = view.session;
  if (!view.in_session_reconnect.Active()) {
    view.reconnect_target = {};
    if (props) {
      view.reconnect_target.remote_id = props->remote_id_;
      view.reconnect_target.password = props->remote_password_;
      view.reconnect_target.remember_password = props->remember_password_.load();
      view.reconnect_target.view_only = props->view_only_.load();
      if (props->lan_session_) {
        view.reconnect_target.is_lan = true;
        view.reconnect_target.lan_address = props->lan_session_->target.address;
        view.reconnect_target.lan_port = props->lan_session_->target.port;
      }
    }
    view.in_session_reconnect.Start(now);
    view.ResetPresentationModes();
    if (props && controlled_remote_id_ == props->remote_id_) {
      ReleaseControl();
    }
  } else if (immediate) {
    view.in_session_reconnect.TriggerImmediateRetry(now);
  }
  TickInSessionReconnect(view);
}

void GuiApplication::TickInSessionReconnect(StreamView& view) {
  if (!view.in_session_reconnect.Active()) return;
  const auto now = std::chrono::steady_clock::now();
  const int lang = localization_language_index_;
  auto& target = view.reconnect_target;
  auto& stream = view.window;

  // Check if an in-flight reconnect attempt failed and should be cleaned up.
  if (target.attempt_in_flight) {
    const std::string active_id =
        target.pending_session_id.empty() ? target.remote_id : target.pending_session_id;
    const auto attempt_props = FindRemoteSession(active_id);
    if (!attempt_props) {
      target.attempt_in_flight = false;
      target.pending_session_id.clear();
    } else {
      const auto status = attempt_props->connection_status_.load();
      if (attempt_props->closing_ || attempt_props->join_error_ != nullptr ||
          status == MiniRtcConnectionDisconnected ||
          status == MiniRtcConnectionFailed ||
          status == MiniRtcConnectionClosed ||
          status == MiniRtcConnectionNoSuchTransmissionId ||
          status == MiniRtcConnectionRemoteUnavailable ||
          status == MiniRtcConnectionProxyRelayUnavailable) {
        DisconnectSession(attempt_props->remote_id_);
        target.attempt_in_flight = false;
        target.pending_session_id.clear();
        if (connection_dialog_target_ == active_id) {
          show_connection_status_window_ = false;
        }
      }
    }
  }

  view.in_session_reconnect.CheckExhausted(now);
  if (!target.attempt_in_flight && view.in_session_reconnect.ConsumeAttemptDue(now)) {
    // Clean up stale timed-out session before establishing the replacement.
    if (view.session && FindRemoteSession(view.session->remote_id_) == view.session) {
      DisconnectSession(view.session->remote_id_);
    }
    RemoteSession::StartMode mode{};
    mode.background = false;
    mode.view_only = target.view_only;
    mode.load_saved_password = target.password.empty();
    target.attempt_in_flight = true;
    LOG_INFO("In-session auto-reconnect attempt={}/{} target={}",
             view.in_session_reconnect.Attempt(),
             gui_detail::InSessionReconnectBackoff::kMaxAutoAttempts,
             target.remote_id);
    if (target.is_lan && !target.lan_address.empty()) {
      ConnectLan(target.lan_address, target.lan_port, target.password,
                 target.remember_password, mode);
      if (lan_connecting_ && !lan_connecting_->key.empty()) {
        target.pending_session_id = lan_connecting_->key;
      }
    } else if (!target.remote_id.empty()) {
      ConnectTo(target.remote_id, target.password.c_str(), target.remember_password,
                /*bypass_presence_check=*/true, mode);
      target.pending_session_id = target.remote_id;
      if (connection_dialog_target_ == target.remote_id) {
        const auto new_props = FindRemoteSession(target.remote_id);
        const bool password_required =
            new_props && new_props->connection_auth_.Get().password_required;
        if (!password_required) {
          show_connection_status_window_ = false;
        }
      }
    }
  }

  const int elapsed = view.in_session_reconnect.ElapsedSeconds(now);
  const int attempts = view.in_session_reconnect.Attempt();
  const int max_attempts = gui_detail::InSessionReconnectBackoff::kMaxAutoAttempts;
  const int next_sec = view.in_session_reconnect.SecondsUntilNextAttempt(now);
  stream->set_recovery_can_retry(true);

  if (view.in_session_reconnect.Exhausted() && !target.attempt_in_flight) {
    stream->set_recovery_text(
        UiText(localization::Literal("自动重连暂未成功，请重试", lang)));
    std::string detail = localization::Literal("已耗时 {0} 秒 · 点击「立即重试」继续连接", lang);
    if (const auto pos = detail.find("{0}"); pos != std::string::npos) {
      detail.replace(pos, 3, std::to_string((std::max)(1, elapsed)));
    }
    stream->set_recovery_detail(UiText(detail));
  } else {
    stream->set_recovery_text(
        UiText(localization::Literal("连接中断，正在后台无感自动重连…", lang)));
    std::string detail;
    if (next_sec > 0 && !target.attempt_in_flight) {
      detail = localization::Literal("已耗时 {0} 秒 · 第 {1}/{2} 次重试（{3} 秒后再次尝试）", lang);
    } else {
      detail = localization::Literal("已耗时 {0} 秒 · 正在进行第 {1}/{2} 次重连…", lang);
    }
    auto replace_tok = [](std::string& s, const char* tok, int val) {
      if (const auto pos = s.find(tok); pos != std::string::npos) {
        s.replace(pos, std::strlen(tok), std::to_string(val));
      }
    };
    replace_tok(detail, "{0}", (std::max)(1, elapsed));
    replace_tok(detail, "{1}", (std::max)(1, attempts));
    replace_tok(detail, "{2}", max_attempts);
    replace_tok(detail, "{3}", next_sec);
    stream->set_recovery_detail(UiText(detail));
  }
}

void GuiApplication::SendDroppedFilesToDefaultDirectory(
    const std::shared_ptr<RemoteSession>& session,
    const std::vector<std::string>& paths) {
  if (!session || session->closing_ || session->view_only_.load() ||
      session->connection_status_.load() != MiniRtcConnectionConnected ||
      paths.empty()) {
    return;
  }
  constexpr size_t kMaxFallbackFiles = 200;
  std::vector<std::string> files_to_send;
  files_to_send.reserve(paths.size());
  for (const auto& raw : paths) {
    if (files_to_send.size() >= kMaxFallbackFiles) break;
    std::error_code ec;
    const auto p = PathFromUtf8(raw);
    if (std::filesystem::is_regular_file(p, ec)) {
      files_to_send.push_back(raw);
    } else if (std::filesystem::is_directory(p, ec)) {
      for (const auto& entry : std::filesystem::recursive_directory_iterator(
               p, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) {
          files_to_send.push_back(PathToUtf8(entry.path()));
          if (files_to_send.size() >= kMaxFallbackFiles) break;
        }
      }
    }
  }
  int queued = 0;
  for (const auto& file_path : files_to_send) {
    if (transfers_.ProcessSelectedFile(file_path, session, session->file_label_,
                                       session->remote_id_)) {
      ++queued;
    }
  }
  if (auto* view = FindStreamView(session->remote_id_)) {
    const int lang = localization_language_index_;
    if (queued > 0) {
      session->file_transfer_.file_transfer_window_visible_ = true;
      ShowStreamActionToast(
          *view, localization::Literal("已开始发送至远端默认接收目录", lang));
    } else {
      view->ShowDropError(
          UiText(localization::Literal("未找到可发送的文件。", lang)));
    }
  }
}

}  // namespace crossdesk
