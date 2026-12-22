/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include "runtime/remote_app_runtime.h"

#include <display_stream_id.h>
#include <remote_action.h>
#include <remote_app_protocol.h>

#include <algorithm>
#include <chrono>
#include <shared_mutex>
#include <utility>

#include "common/screen_lock.h"
#include "platform.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"
#include "screen_capturer.h"

#if defined(_WIN32)
#include "platform/windows/screen_capturer/wgc_plugin_capturer.h"
#include "platform/windows/screen_capturer/windows_window_picker.h"
#elif defined(__APPLE__)
#include "platform/macos/screen_capturer/screen_capturer_sck.h"
#elif defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/screen_capturer/screen_capturer_x11.h"
#endif

namespace crossdesk {
namespace {

constexpr auto kHostStatePollInterval = std::chrono::milliseconds(150);
constexpr auto kClickActivateMinInterval = std::chrono::milliseconds(150);

bool IsHostLocalSystem() {
#if defined(_WIN32)
  return IsCurrentProcessLocalSystem();
#else
  return false;
#endif
}

bool IsHostScreenLocked() {
#if defined(_WIN32) || defined(__APPLE__) || \
    (defined(__linux__) && !defined(__OHOS__))
  return QueryScreenLock() == ScreenLockState::locked;
#else
  return false;
#endif
}

std::vector<RemoteAppWindowInfo> EnumeratePlatformWindows(
    bool exclude_current_process) {
#if defined(_WIN32)
  return EnumerateWindowsRemoteAppWindows(exclude_current_process);
#elif defined(__APPLE__)
  return EnumerateMacRemoteAppWindows(exclude_current_process);
#elif defined(__linux__) && !defined(__OHOS__)
  if (IsWaylandSession()) return {};
  return ScreenCapturerX11::EnumerateWindows(exclude_current_process);
#else
  (void)exclude_current_process;
  return {};
#endif
}

bool QueryPlatformWindowInfo(uint64_t window_id,
                             RemoteAppWindowInfo* out_info) {
  if (window_id == 0 || !out_info) return false;
#if defined(_WIN32)
  return QueryWindowsWindowInfo(
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id)), out_info);
#elif defined(__APPLE__)
  return QueryMacRemoteAppWindowInfo(window_id, out_info);
#elif defined(__linux__) && !defined(__OHOS__)
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::QueryWindowInfo(window_id, out_info);
#else
  (void)window_id;
  (void)out_info;
  return false;
#endif
}

bool ActivatePlatformWindow(uint64_t window_id, uint32_t pid_hint) {
  if (window_id == 0) return false;
#if defined(_WIN32)
  (void)pid_hint;
  return BringWindowToForegroundSafe(
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id)));
#elif defined(__APPLE__)
  return ActivateMacRemoteAppWindow(window_id, pid_hint);
#elif defined(__linux__) && !defined(__OHOS__)
  (void)pid_hint;
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::ActivateWindow(window_id);
#else
  (void)window_id;
  (void)pid_hint;
  return false;
#endif
}

bool RestorePlatformWindow(uint64_t window_id, uint32_t pid_hint) {
  if (window_id == 0) return false;
#if defined(_WIN32)
  (void)pid_hint;
  return RestoreWindowsWindowSafe(
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id)));
#elif defined(__APPLE__)
  return RestoreMacRemoteAppWindow(window_id, pid_hint);
#elif defined(__linux__) && !defined(__OHOS__)
  (void)pid_hint;
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::RestoreWindow(window_id);
#else
  (void)window_id;
  (void)pid_hint;
  return false;
#endif
}

bool ClosePlatformWindow(uint64_t window_id, uint32_t pid_hint) {
  if (window_id == 0) return false;
#if defined(_WIN32)
  (void)pid_hint;
  return CloseWindowsWindowSafe(
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id)));
#elif defined(__APPLE__)
  return CloseMacRemoteAppWindow(window_id, pid_hint);
#elif defined(__linux__) && !defined(__OHOS__)
  (void)pid_hint;
  if (IsWaylandSession()) return false;
  return ScreenCapturerX11::CloseWindow(window_id);
#else
  (void)window_id;
  (void)pid_hint;
  return false;
#endif
}

RemoteAppFrameGeometry BuildInitialGeometry(const RemoteAppWindowInfo& info) {
  RemoteAppFrameGeometry geom{};
  geom.window_bounds = {info.left, info.top, info.width, info.height};
  geom.scale_factor = 1.0;
#if defined(_WIN32)
  RemoteAppRect ext{};
  RemoteAppRect raw{};
  const HWND hwnd =
      reinterpret_cast<HWND>(static_cast<uintptr_t>(info.window_id));
  if (QueryWindowsWindowBounds(hwnd, &ext, &raw)) {
    geom = MakeRemoteAppFrameGeometryWithDwm(raw, ext, 0, 0, 1.0);
  }
#endif
  return geom;
}

struct PolledWindowSnapshot {
  bool valid = false;
  bool closed = false;
  bool minimized = false;
  bool active = false;
  uint32_t pid = 0;
  std::string title;
  std::string app_name;
  RemoteAppFrameGeometry geometry{};
  RemoteAppRect bounds{};
};

PolledWindowSnapshot PollCapturerWindowState(
    ScreenCapturer* capturer, uint64_t window_id, int latest_frame_width,
    int latest_frame_height, const RemoteAppState& fallback_state) {
  PolledWindowSnapshot out{};
  out.title = fallback_state.title;
  out.app_name = fallback_state.app_name;
  out.bounds = {fallback_state.left, fallback_state.top, fallback_state.width,
                fallback_state.height};
  bool have_geometry = false;

#if defined(_WIN32)
  const HWND hwnd =
      reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
  if (auto* wgc = dynamic_cast<WgcPluginCapturer*>(capturer)) {
    CrossDeskWgcWindowState st{};
    st.struct_size = static_cast<uint32_t>(sizeof(st));
    if (wgc->GetWindowState(&st)) {
      out.valid = true;
      out.closed = st.closed;
      out.minimized = st.minimized;
      out.active = st.active;
      const int fw =
          st.frame_width > 0 ? st.frame_width : latest_frame_width;
      const int fh =
          st.frame_height > 0 ? st.frame_height : latest_frame_height;
      RemoteAppRect ext{st.left, st.top, st.width, st.height};
      RemoteAppRect raw{st.raw_left, st.raw_top, st.raw_width, st.raw_height};
      if (ext.valid()) {
        out.bounds = ext;
        out.geometry =
            MakeRemoteAppFrameGeometryWithDwm(raw.valid() ? raw : ext, ext, fw,
                                              fh, 1.0);
        have_geometry = true;
      }
    }
  }
  RemoteAppWindowInfo info{};
  if (QueryWindowsWindowInfo(hwnd, &info)) {
    out.valid = true;
    out.pid = info.pid;
    if (!info.title.empty()) out.title = info.title;
    if (!info.app_name.empty()) out.app_name = info.app_name;
    if (!out.closed) out.minimized = info.minimized;
    if (!have_geometry && !out.closed && !out.minimized && info.width > 0 &&
        info.height > 0) {
      out.bounds = {info.left, info.top, info.width, info.height};
      out.geometry = BuildInitialGeometry(info);
      out.geometry.encoded_width = latest_frame_width;
      out.geometry.encoded_height = latest_frame_height;
      have_geometry = true;
    }
  } else {
    out.valid = true;
    out.closed = true;
  }
#elif defined(__APPLE__)
  if (auto* sck = dynamic_cast<ScreenCapturerSck*>(capturer)) {
    MacRemoteAppWindowState st{};
    if (sck->GetWindowState(&st)) {
      out.valid = true;
      out.closed = st.closed;
      out.minimized = st.minimized;
      out.active = st.active;
      out.pid = st.pid;
      if (!st.title.empty()) out.title = st.title;
      if (!st.app_name.empty()) out.app_name = st.app_name;
      const int fw =
          st.frame_width > 0 ? st.frame_width : latest_frame_width;
      const int fh =
          st.frame_height > 0 ? st.frame_height : latest_frame_height;
      if (st.width > 0 && st.height > 0) {
        out.bounds = {st.left, st.top, st.width, st.height};
        out.geometry.window_bounds = out.bounds;
        out.geometry.encoded_width = fw;
        out.geometry.encoded_height = fh;
        out.geometry.scale_factor =
            st.scale_factor > 0.0 ? st.scale_factor : 1.0;
        have_geometry = true;
      }
    }
  }
  if (!out.valid || (!have_geometry && !out.closed && !out.minimized)) {
    RemoteAppWindowInfo info{};
    if (QueryMacRemoteAppWindowInfo(window_id, &info)) {
      out.valid = true;
      out.pid = info.pid;
      out.minimized = info.minimized;
      out.active = info.active;
      if (!info.title.empty()) out.title = info.title;
      if (!info.app_name.empty()) out.app_name = info.app_name;
      if (info.width > 0 && info.height > 0) {
        out.bounds = {info.left, info.top, info.width, info.height};
        out.geometry.window_bounds = out.bounds;
        out.geometry.encoded_width = latest_frame_width;
        out.geometry.encoded_height = latest_frame_height;
        out.geometry.scale_factor = 1.0;
        have_geometry = true;
      }
    } else if (!out.valid) {
      out.valid = true;
      out.closed = true;
    }
  }
#elif defined(__linux__) && !defined(__OHOS__)
  if (auto* x11 = dynamic_cast<ScreenCapturerX11*>(capturer)) {
    X11WindowState st{};
    if (x11->GetWindowState(&st)) {
      out.valid = true;
      out.closed = st.closed;
      out.minimized = st.minimized;
      out.active = st.active;
      out.pid = st.pid;
      if (!st.title.empty()) out.title = st.title;
      if (!st.app_name.empty()) out.app_name = st.app_name;
      const int fw =
          st.frame_width > 0 ? st.frame_width : latest_frame_width;
      const int fh =
          st.frame_height > 0 ? st.frame_height : latest_frame_height;
      if (st.width > 0 && st.height > 0) {
        out.bounds = {st.left, st.top, st.width, st.height};
        out.geometry.window_bounds = out.bounds;
        out.geometry.encoded_width = fw;
        out.geometry.encoded_height = fh;
        out.geometry.scale_factor = 1.0;
        have_geometry = true;
      }
    }
  }
  if (!out.valid || (!have_geometry && !out.closed && !out.minimized)) {
    RemoteAppWindowInfo info{};
    if (ScreenCapturerX11::QueryWindowInfo(window_id, &info)) {
      out.valid = true;
      out.pid = info.pid;
      out.minimized = info.minimized;
      out.active = info.active;
      if (!info.title.empty()) out.title = info.title;
      if (!info.app_name.empty()) out.app_name = info.app_name;
      if (info.width > 0 && info.height > 0) {
        out.bounds = {info.left, info.top, info.width, info.height};
        out.geometry.window_bounds = out.bounds;
        out.geometry.encoded_width = latest_frame_width;
        out.geometry.encoded_height = latest_frame_height;
        out.geometry.scale_factor = 1.0;
        have_geometry = true;
      }
    } else if (!out.valid) {
      out.valid = true;
      out.closed = true;
    }
  }
#else
  (void)capturer;
  (void)window_id;
  (void)latest_frame_width;
  (void)latest_frame_height;
  (void)have_geometry;
  out.valid = true;
  out.closed = true;
#endif
  (void)have_geometry;
  return out;
}

}  // namespace

struct RemoteAppRuntime::CaptureShared {
  std::atomic<bool> stopped{false};
  std::atomic<bool> keyframe_pending{true};
  std::atomic<bool> backend_reset{false};
  std::atomic<bool> frame_delivered{false};
  std::atomic<int> target_fps{60};
  std::atomic<int> frame_width{0};
  std::atomic<int> frame_height{0};
  mutable std::mutex geom_mutex;
  RemoteAppFrameGeometry geometry{};
};

struct RemoteAppRuntime::HostSession {
  std::string remote_id;
  uint64_t connection_epoch = 0;
  bool remote_app_only = false;
  bool view_only = false;
  bool active = false;
  bool retired = false;
  bool rebuild_pending = false;
  int backend_reset_retries = 0;
  uint64_t target_window_id = 0;
  uint32_t target_pid = 0;
  RemoteAppState last_state{};
  RemoteAppDragAnchor drag_anchor{};
  std::shared_ptr<CaptureShared> shared;
  std::unique_ptr<ScreenCapturer> capturer;
  std::chrono::steady_clock::time_point last_poll{};
  std::chrono::steady_clock::time_point last_activate{};
};

RemoteAppRuntime::RemoteAppRuntime(GuiRuntime& owner) : owner_(owner) {}

RemoteAppRuntime::~RemoteAppRuntime() { Shutdown(); }

bool RemoteAppRuntime::HostPlatformSupportsRemoteApp(bool unattended_host) {
  if (unattended_host) return false;
#if defined(_WIN32)
  return !IsCurrentProcessLocalSystem();
#elif defined(__APPLE__)
  return true;
#elif defined(__linux__) && !defined(__OHOS__)
  return !IsWaylandSession();
#else
  return false;
#endif
}

void RemoteAppRuntime::OnControllerConnected(const std::string& remote_id,
                                             uint64_t epoch,
                                             bool remote_app_only) {
  std::lock_guard lock(mutex_);
  auto it = host_sessions_.find(remote_id);
  if (it != host_sessions_.end() && it->second) {
    if (it->second->connection_epoch != epoch || it->second->retired) {
      it->second->retired = true;
      it->second->active = false;
      if (it->second->shared) {
        it->second->shared->stopped.store(true, std::memory_order_release);
      }
      retired_sessions_.push_back(std::move(it->second));
      host_sessions_.erase(it);
    } else {
      it->second->remote_app_only = remote_app_only;
      return;
    }
  }
  auto session = std::make_shared<HostSession>();
  session->remote_id = remote_id;
  session->connection_epoch = epoch;
  session->remote_app_only = remote_app_only;
  host_sessions_[remote_id] = std::move(session);
}

void RemoteAppRuntime::NoteControllerCapabilities(const std::string& remote_id,
                                                  bool remote_app_only,
                                                  bool view_only) {
  std::lock_guard lock(mutex_);
  auto& session = host_sessions_[remote_id];
  if (!session) {
    session = std::make_shared<HostSession>();
    session->remote_id = remote_id;
  }
  session->remote_app_only = remote_app_only;
  session->view_only = view_only;
}

void RemoteAppRuntime::MarkControllerDisconnected(
    const std::string& remote_id) {
  std::lock_guard lock(mutex_);
  const auto it = host_sessions_.find(remote_id);
  if (it != host_sessions_.end() && it->second) {
    it->second->retired = true;
    it->second->active = false;
    it->second->drag_anchor.Reset();
    if (it->second->shared) {
      it->second->shared->stopped.store(true, std::memory_order_release);
    }
  }
  std::erase_if(pending_commands_, [&](const PendingCommand& cmd) {
    return cmd.remote_id == remote_id;
  });
}

void RemoteAppRuntime::OnControllerDisconnected(const std::string& remote_id) {
  // Never tear down OS capturers on MiniRTC transport threads; stop frame
  // delivery immediately and defer Stop()/Destroy() to TickHost()/Shutdown().
  MarkControllerDisconnected(remote_id);
}

RemoteAppAccessContext RemoteAppRuntime::BuildAccessContext(
    const std::string& remote_id, PeerEventHandler* source,
    bool view_only) {
  RemoteAppAccessContext ctx{};
  ctx.is_local_system = IsHostLocalSystem();
  ctx.unattended_host = owner_.unattended_host_;
  ctx.uses_host_mirror = owner_.UsesHostMirror(remote_id);
  ctx.host_supported = owner_.SupportsRemoteApp();
  const auto current_events = owner_.ControllerEvents(remote_id);
  ctx.authorized_controller =
      owner_.IsAuthorizedController(remote_id) &&
      (source == nullptr || current_events.get() == source);
  ctx.view_only = view_only;
  ctx.screen_locked = IsHostScreenLocked();
  const auto privacy_snap = owner_.privacy_.Snapshot();
  ctx.privacy_remote_paused = privacy_snap.remote_paused;
  ctx.privacy_input_blocked = privacy_snap.input_blocked;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    ctx.no_screen_only = owner_.privacy_sessions_.IsNoScreenOnly(remote_id);
    if (ctx.authorized_controller &&
        !owner_.privacy_sessions_.AllowsRemoteApp(
            remote_id, ctx.privacy_remote_paused, ctx.privacy_input_blocked,
            ctx.screen_locked)) {
      if (owner_.privacy_sessions_.IsNoScreenOnly(remote_id)) {
        ctx.no_screen_only = true;
      }
    }
  }
  return ctx;
}

void RemoteAppRuntime::SendHostReply(const std::string& remote_id,
                                     const RemoteAppMessage& reply) {
  const std::string encoded = EncodeRemoteAppMessage(reply);
  if (encoded.empty()) return;
  const int ret = owner_.SendControllerData(
      remote_id, encoded.data(), encoded.size(),
      owner_.control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("RemoteApp: failed to send host reply action={}, ret={}",
             RemoteAppActionName(reply.action), ret);
  }
}

void RemoteAppRuntime::HandleControllerMessage(const std::string& remote_id,
                                               PeerEventHandler* source,
                                               std::string_view payload) {
  if (shutting_down_.load(std::memory_order_acquire)) return;

  RemoteAppMessage msg{};
  if (!DecodeRemoteAppMessage(payload, &msg)) {
    LOG_WARN("RemoteApp: ignoring malformed message from controller");
    return;
  }

  bool view_only = false;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second) {
      view_only = it->second->view_only;
    }
  }

  const auto ctx = BuildAccessContext(remote_id, source, view_only);
  const auto decision = EvaluateRemoteAppPolicy(ctx, msg);
  if (!decision.allowed) {
    LOG_WARN("RemoteApp: rejected controller request action={} reason={}",
             RemoteAppActionName(msg.action), decision.reason);
    if (decision.should_reply_error) {
      if (msg.action == RemoteAppAction::ListWindows) {
        SendHostReply(remote_id,
                      MakeWindowListResponse({}, msg.request_id, msg.slot,
                                             false, decision.reason));
      } else {
        RemoteAppState state{};
        state.active = false;
        state.slot = msg.slot;
        state.reason = decision.reason;
        SendHostReply(remote_id,
                      MakeWindowStateEvent(state, msg.request_id, false,
                                           decision.reason));
      }
    }
    return;
  }

  const auto events = owner_.ControllerEvents(remote_id);
  if (!events || (source != nullptr && events.get() != source)) return;

  uint64_t epoch = 0;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    const auto it = owner_.controller_connection_epochs_.find(remote_id);
    if (it == owner_.controller_connection_epochs_.end()) return;
    epoch = it->second;
  }

  std::lock_guard lock(mutex_);
  if (pending_commands_.size() >= kMaxPendingCommands) {
    LOG_WARN("RemoteApp: pending command queue full, dropping oldest");
    pending_commands_.pop_front();
  }
  pending_commands_.push_back(
      PendingCommand{remote_id, events, epoch, std::move(msg)});
}

void RemoteAppRuntime::SetControllerDesktopSuppression(
    const std::string& remote_id, bool suppress_desktop, bool remote_app_active,
    bool reset_main_slot_to_primary) {
  std::unique_lock lock(owner_.connection_status_mutex_);
  if (const auto it = owner_.controller_displays_.find(remote_id);
      it != owner_.controller_displays_.end()) {
    it->second.remote_app_suppresses_desktop = suppress_desktop;
    if (reset_main_slot_to_primary) {
      it->second.main_slot = 0;
    }
  }
  owner_.privacy_sessions_.SetRemoteAppActive(remote_id, remote_app_active);
}

void RemoteAppRuntime::DestroyCapturerOutsideLock(
    std::unique_ptr<ScreenCapturer> capturer,
    std::shared_ptr<CaptureShared> shared) {
  if (shared) {
    shared->stopped.store(true, std::memory_order_release);
  }
  if (capturer) {
    capturer->Stop();
    capturer->Destroy();
    // Explicitly destroy the capturer while |shared| (and its target_fps
    // atomic) is guaranteed to remain alive.
    capturer.reset();
  }
  shared.reset();
}

bool RemoteAppRuntime::StartWindowCapturer(
    const std::string& remote_id, uint64_t window_id,
    const RemoteAppFrameGeometry& initial_geometry, int target_fps,
    bool show_cursor, std::unique_ptr<ScreenCapturer>* out_capturer,
    std::shared_ptr<CaptureShared>* out_shared) {
  if (!out_capturer || !out_shared || window_id == 0) return false;

  auto shared = std::make_shared<CaptureShared>();
  shared->target_fps.store(target_fps, std::memory_order_relaxed);
  {
    std::lock_guard geom_lock(shared->geom_mutex);
    shared->geometry = initial_geometry;
  }

  const std::string wire_stream = MakeDisplayStreamId(0);
  auto frame_cb = [this, remote_id, window_id, wire_stream, shared](
                      unsigned char* data, int size, int width, int height,
                      const char* /*source*/,
                      const MiniRtcNativeVideoFrame* native_frame) {
    if (shared->stopped.load(std::memory_order_acquire) ||
        shutting_down_.load(std::memory_order_acquire)) {
      return;
    }
    if (size == ScreenCapturer::kBackendReset) {
      if (!shared->backend_reset.exchange(true, std::memory_order_acq_rel)) {
        LOG_WARN("RemoteApp: capturer signaled backend_reset for window_id={}",
                 window_id);
      }
      return;
    }
    if (!data && !native_frame) return;
    if (size <= 0 || width <= 0 || height <= 0) return;
    if (owner_.UsesHostMirror(remote_id)) return;
#if defined(_WIN32)
    if (owner_.DeferDisplayPublication()) return;
#endif
    const auto privacy_snap = owner_.privacy_.Snapshot();
    if (privacy_snap.remote_paused) return;

    shared->frame_delivered.store(true, std::memory_order_release);
    shared->frame_width.store(width, std::memory_order_relaxed);
    shared->frame_height.store(height, std::memory_order_relaxed);
    {
      std::lock_guard geom_lock(shared->geom_mutex);
      shared->geometry.encoded_width = width;
      shared->geometry.encoded_height = height;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!owner_.preview_subscriptions_.ShouldSend(remote_id, now, wire_stream)) {
      return;
    }

    MiniRtcVideoFrame frame{};
    frame.data = reinterpret_cast<const char*>(data);
    frame.size = size;
    frame.width = width;
    frame.height = height;
    frame.native_frame = native_frame;

    const bool request_keyframe =
        shared->keyframe_pending.exchange(false, std::memory_order_acq_rel);
    owner_.WithController(
        remote_id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
          if (request_keyframe) {
            MiniRtcRequestVideoKeyFrame(peer, wire_stream.c_str());
          }
          frame.captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
          return PeerSendVideoFrameToPeer(peer, &frame, wire_stream.c_str(),
                                          wire.data(), wire.size());
        });
  };

  std::unique_ptr<ScreenCapturer> capturer;
  bool started = false;
#if defined(_WIN32)
  {
    const HWND hwnd =
        reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
    auto wgc = WgcPluginCapturer::CreateForWindow(hwnd, &shared->target_fps);
    if (!wgc) {
      LOG_WARN("RemoteApp: failed to create WGC window capturer for window_id={}",
               window_id);
    } else if (!wgc->SupportsWindowCapture()) {
      LOG_WARN("RemoteApp: WGC plugin does not support window capture");
      wgc->Destroy();
    } else {
      const int init_ret = wgc->Init(target_fps, frame_cb);
      if (init_ret != 0) {
        LOG_WARN("RemoteApp: WGC Init failed for window_id={}, ret={}",
                 window_id, init_ret);
        wgc->Destroy();
      } else {
        const int start_ret = wgc->Start(show_cursor);
        if (start_ret != 0) {
          LOG_WARN("RemoteApp: WGC Start failed for window_id={}, ret={}",
                   window_id, start_ret);
          wgc->Destroy();
        } else {
          capturer = std::move(wgc);
          started = true;
        }
      }
    }
  }
#elif defined(__APPLE__)
  {
    auto sck = std::make_unique<ScreenCapturerSck>();
    sck->SetPrivacyController(&owner_.privacy_);
    const int target_ret = sck->SetTargetWindow(window_id);
    const int init_ret = target_ret == 0 ? sck->Init(target_fps, frame_cb) : -1;
    const int start_ret = init_ret == 0 ? sck->Start(show_cursor) : -1;
    if (target_ret == 0 && init_ret == 0 && start_ret == 0) {
      capturer = std::move(sck);
      started = true;
    } else {
      LOG_WARN(
          "RemoteApp: SCK start failed for window_id={}, target_ret={}, "
          "init_ret={}, start_ret={}",
          window_id, target_ret, init_ret, start_ret);
      sck->Destroy();
    }
  }
#elif defined(__linux__) && !defined(__OHOS__)
  if (!IsWaylandSession()) {
    auto x11 = std::make_unique<ScreenCapturerX11>();
    const int target_ret = x11->SetTargetWindow(window_id);
    const int init_ret = target_ret == 0 ? x11->Init(target_fps, frame_cb) : -1;
    const int start_ret = init_ret == 0 ? x11->Start(show_cursor) : -1;
    if (target_ret == 0 && init_ret == 0 && start_ret == 0) {
      capturer = std::move(x11);
      started = true;
    } else {
      LOG_WARN(
          "RemoteApp: X11 start failed for window_id={}, target_ret={}, "
          "init_ret={}, start_ret={}",
          window_id, target_ret, init_ret, start_ret);
      x11->Destroy();
    }
  }
#else
  (void)frame_cb;
  (void)show_cursor;
#endif

  if (!started || !capturer) {
    shared->stopped.store(true, std::memory_order_release);
    return false;
  }

  *out_capturer = std::move(capturer);
  *out_shared = std::move(shared);
  return true;
}

void RemoteAppRuntime::ExecuteListWindows(const std::string& remote_id,
                                          const RemoteAppMessage& request) {
  auto windows = EnumeratePlatformWindows(/*exclude_current_process=*/true);
  if (windows.size() > kMaxRemoteAppWindows) {
    windows.resize(kMaxRemoteAppWindows);
  }
  SendHostReply(remote_id,
                MakeWindowListResponse(std::move(windows), request.request_id,
                                       request.slot, true));
}

void RemoteAppRuntime::ExecuteSelectWindow(const std::string& remote_id,
                                           uint64_t epoch,
                                           const RemoteAppMessage& request) {
  const auto allowed =
      EnumeratePlatformWindows(/*exclude_current_process=*/true);
  if (!ValidateRemoteAppTargetWindowId(request.window_id, allowed)) {
    LOG_WARN("RemoteApp: select window rejected, window_id={} not found",
             request.window_id);
    RemoteAppState err_state{};
    err_state.active = false;
    err_state.slot = request.slot;
    err_state.window_id = request.window_id;
    err_state.reason = "window_not_found";
    SendHostReply(remote_id, MakeWindowStateEvent(err_state, request.request_id,
                                                  false, "window_not_found"));
    return;
  }

  RemoteAppWindowInfo target_info{};
  bool found_info = false;
  for (const auto& win : allowed) {
    if (win.window_id == request.window_id) {
      target_info = win;
      found_info = true;
      break;
    }
  }
  if (!found_info && !QueryPlatformWindowInfo(request.window_id, &target_info)) {
    LOG_WARN(
        "RemoteApp: select window rejected, window_id={} unavailable on query",
        request.window_id);
    RemoteAppState err_state{};
    err_state.active = false;
    err_state.slot = request.slot;
    err_state.window_id = request.window_id;
    err_state.reason = "window_not_found";
    SendHostReply(remote_id, MakeWindowStateEvent(err_state, request.request_id,
                                                  false, "window_not_found"));
    return;
  }

  if (target_info.minimized) {
    RestorePlatformWindow(request.window_id, target_info.pid);
  }
  ActivatePlatformWindow(request.window_id, target_info.pid);

  // Stop any previous window capturer for this controller outside the lock.
  std::unique_ptr<ScreenCapturer> old_capturer;
  std::shared_ptr<CaptureShared> old_shared;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second) {
      old_capturer = std::move(it->second->capturer);
      old_shared = std::move(it->second->shared);
      it->second->active = false;
      it->second->rebuild_pending = false;
      it->second->backend_reset_retries = 0;
      it->second->drag_anchor.Reset();
    }
  }
  DestroyCapturerOutsideLock(std::move(old_capturer), std::move(old_shared));

  const int target_fps = (std::clamp)(
      owner_.preview_subscriptions_.CaptureFrameRate({remote_id}), 15, 144);
  const bool show_cursor = PrivacySessionPolicy::IsWebController(remote_id);

  LOG_INFO(
      "RemoteApp: selecting window_id={} app='{}' bounds=({},{},{}x{}) "
      "minimized={} fps={}",
      request.window_id, target_info.app_name, target_info.left,
      target_info.top, target_info.width, target_info.height,
      target_info.minimized, target_fps);

  std::unique_ptr<ScreenCapturer> capturer;
  std::shared_ptr<CaptureShared> shared;
  const bool started = StartWindowCapturer(
      remote_id, request.window_id, BuildInitialGeometry(target_info),
      target_fps, show_cursor, &capturer, &shared);

  if (!started || !capturer || !shared) {
    LOG_WARN("RemoteApp: capture start failed for window_id={} app='{}'",
             request.window_id, target_info.app_name);
    RemoteAppState err_state{};
    err_state.active = false;
    err_state.slot = request.slot;
    err_state.window_id = request.window_id;
    err_state.reason = "capture_start_failed";
    SendHostReply(remote_id,
                  MakeWindowStateEvent(err_state, request.request_id, false,
                                       "capture_start_failed"));
    return;
  }

  // Verify the controller did not disconnect while the capturer started.
  bool still_same_connection = false;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    const auto status_it = owner_.connection_status_.find(remote_id);
    const auto epoch_it = owner_.controller_connection_epochs_.find(remote_id);
    still_same_connection =
        status_it != owner_.connection_status_.end() &&
        status_it->second == MiniRtcConnectionConnected &&
        epoch_it != owner_.controller_connection_epochs_.end() &&
        epoch_it->second == epoch;
  }
  if (!still_same_connection || shutting_down_.load(std::memory_order_acquire)) {
    DestroyCapturerOutsideLock(std::move(capturer), std::move(shared));
    return;
  }

  RemoteAppState active_state{};
  active_state.active = true;
  active_state.slot = request.slot;
  active_state.window_id = request.window_id;
  active_state.title = target_info.title;
  active_state.app_name = target_info.app_name;
  active_state.left = target_info.left;
  active_state.top = target_info.top;
  active_state.width = target_info.width;
  active_state.height = target_info.height;
  active_state.minimized = false;
  active_state.closed = false;

  {
    std::lock_guard lock(mutex_);
    auto& session = host_sessions_[remote_id];
    if (!session) {
      session = std::make_shared<HostSession>();
      session->remote_id = remote_id;
    }
    session->connection_epoch = epoch;
    session->retired = false;
    session->active = true;
    session->rebuild_pending = false;
    session->backend_reset_retries = 0;
    session->target_window_id = request.window_id;
    session->target_pid = target_info.pid;
    session->last_state = active_state;
    session->drag_anchor.Reset();
    session->shared = std::move(shared);
    session->capturer = std::move(capturer);
    session->last_poll = std::chrono::steady_clock::now();
    session->last_activate = session->last_poll;
  }

  SetControllerDesktopSuppression(remote_id, /*suppress_desktop=*/true,
                                  /*remote_app_active=*/true,
                                  /*reset_main_slot_to_primary=*/true);
  LOG_INFO("RemoteApp: capture started for window_id={} app='{}'",
           request.window_id, target_info.app_name);
  SendHostReply(remote_id,
                MakeWindowStateEvent(active_state, request.request_id, true));
}

void RemoteAppRuntime::ExecuteExitRemoteApp(const std::string& remote_id,
                                            const RemoteAppMessage& request) {
  std::unique_ptr<ScreenCapturer> old_capturer;
  std::shared_ptr<CaptureShared> old_shared;
  uint64_t exited_window_id = 0;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second) {
      exited_window_id = it->second->target_window_id;
      old_capturer = std::move(it->second->capturer);
      old_shared = std::move(it->second->shared);
      it->second->active = false;
      it->second->rebuild_pending = false;
      it->second->backend_reset_retries = 0;
      it->second->remote_app_only = false;
      it->second->target_window_id = 0;
      it->second->target_pid = 0;
      it->second->last_state = {};
      it->second->drag_anchor.Reset();
    }
  }
  LOG_INFO("RemoteApp: exiting RemoteApp mode for window_id={}",
           exited_window_id);
  DestroyCapturerOutsideLock(std::move(old_capturer), std::move(old_shared));

  SetControllerDesktopSuppression(remote_id, /*suppress_desktop=*/false,
                                  /*remote_app_active=*/false,
                                  /*reset_main_slot_to_primary=*/false);
  {
    std::unique_lock lock(owner_.connection_status_mutex_);
    owner_.privacy_sessions_.SetRemoteAppOnly(remote_id, false);
  }

  // Request an immediate full-desktop keyframe so the viewer recovers cleanly.
  const std::string stream = MakeDisplayStreamId(0);
  owner_.WithController(remote_id, [&](MiniRtcPeerPtr* peer, const std::string&) {
    return MiniRtcRequestVideoKeyFrame(peer, stream.c_str());
  });
  owner_.devices_.RequestDesktopKeyframe();

  RemoteAppState exited{};
  exited.active = false;
  exited.slot = request.slot;
  exited.window_id = 0;
  exited.reason = "exited";
  SendHostReply(remote_id,
                MakeWindowStateEvent(exited, request.request_id, true));
}

void RemoteAppRuntime::ExecuteWindowControl(const std::string& remote_id,
                                            const RemoteAppMessage& request) {
  uint64_t active_window_id = 0;
  uint32_t pid_hint = 0;
  RemoteAppState current_state{};
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second) {
      active_window_id = it->second->target_window_id;
      pid_hint = it->second->target_pid;
      current_state = it->second->last_state;
    }
  }

  const auto allowed =
      EnumeratePlatformWindows(/*exclude_current_process=*/true);
  if (!ValidateRemoteAppTargetWindowId(request.window_id, allowed,
                                       active_window_id)) {
    current_state.reason = "window_not_found";
    SendHostReply(remote_id,
                  MakeWindowStateEvent(current_state, request.request_id, false,
                                       "window_not_found"));
    return;
  }

  for (const auto& win : allowed) {
    if (win.window_id == request.window_id) {
      pid_hint = win.pid;
      break;
    }
  }

  bool ok = false;
  const char* error_code = "window_action_failed";
  if (request.action == RemoteAppAction::RestoreWindow) {
    ok = RestorePlatformWindow(request.window_id, pid_hint);
    if (ok) ActivatePlatformWindow(request.window_id, pid_hint);
    error_code = "restore_failed";
  } else if (request.action == RemoteAppAction::FocusWindow) {
    ok = ActivatePlatformWindow(request.window_id, pid_hint);
    error_code = "focus_failed";
  } else if (request.action == RemoteAppAction::CloseWindow) {
    ok = ClosePlatformWindow(request.window_id, pid_hint);
    error_code = "close_failed";
  }

  if (ok && request.window_id == active_window_id &&
      request.action == RemoteAppAction::RestoreWindow) {
    current_state.minimized = false;
  }
  SendHostReply(remote_id,
                MakeWindowStateEvent(current_state, request.request_id, ok,
                                     ok ? std::string{} : error_code));
}

void RemoteAppRuntime::ExecuteHostCommand(const PendingCommand& command) {
  auto events = command.source.lock();
  if (!events) return;

  bool view_only = false;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = host_sessions_.find(command.remote_id);
        it != host_sessions_.end() && it->second) {
      view_only = it->second->view_only;
    }
  }

  // Re-verify admission and connection epoch right before executing OS actions.
  bool epoch_matches = false;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    const auto status_it = owner_.connection_status_.find(command.remote_id);
    const auto epoch_it =
        owner_.controller_connection_epochs_.find(command.remote_id);
    epoch_matches =
        status_it != owner_.connection_status_.end() &&
        status_it->second == MiniRtcConnectionConnected &&
        epoch_it != owner_.controller_connection_epochs_.end() &&
        epoch_it->second == command.connection_epoch;
  }
  if (!epoch_matches) return;

  const auto ctx =
      BuildAccessContext(command.remote_id, events.get(), view_only);
  const auto decision = EvaluateRemoteAppPolicy(ctx, command.message);
  if (!decision.allowed) {
    if (decision.should_reply_error) {
      if (command.message.action == RemoteAppAction::ListWindows) {
        SendHostReply(command.remote_id,
                      MakeWindowListResponse({}, command.message.request_id,
                                             command.message.slot, false,
                                             decision.reason));
      } else {
        RemoteAppState state{};
        state.active = false;
        state.slot = command.message.slot;
        state.reason = decision.reason;
        SendHostReply(command.remote_id,
                      MakeWindowStateEvent(state, command.message.request_id,
                                           false, decision.reason));
      }
    }
    return;
  }

  switch (command.message.action) {
    case RemoteAppAction::ListWindows:
      ExecuteListWindows(command.remote_id, command.message);
      break;
    case RemoteAppAction::SelectWindow:
      ExecuteSelectWindow(command.remote_id, command.connection_epoch,
                          command.message);
      break;
    case RemoteAppAction::ExitRemoteApp:
      ExecuteExitRemoteApp(command.remote_id, command.message);
      break;
    case RemoteAppAction::RestoreWindow:
    case RemoteAppAction::FocusWindow:
    case RemoteAppAction::CloseWindow:
      ExecuteWindowControl(command.remote_id, command.message);
      break;
    default:
      break;
  }
}

void RemoteAppRuntime::TickHost() {
  if (shutting_down_.load(std::memory_order_acquire)) return;

  // 1. Drain retired sessions and reconcile against currently connected peers.
  std::vector<
      std::pair<std::unique_ptr<ScreenCapturer>, std::shared_ptr<CaptureShared>>>
      to_destroy;
  std::deque<PendingCommand> commands;
  {
    std::unordered_map<std::string, uint64_t> connected_epochs;
    {
      std::shared_lock lock(owner_.connection_status_mutex_);
      for (const auto& [id, status] : owner_.connection_status_) {
        if (status != MiniRtcConnectionConnected) continue;
        if (const auto ep = owner_.controller_connection_epochs_.find(id);
            ep != owner_.controller_connection_epochs_.end()) {
          connected_epochs.emplace(id, ep->second);
        }
      }
    }

    std::vector<std::shared_ptr<HostSession>> retired;
    std::lock_guard lock(mutex_);
    retired.swap(retired_sessions_);
    commands.swap(pending_commands_);
    for (auto& old_session : retired) {
      if (old_session && (old_session->capturer || old_session->shared)) {
        to_destroy.emplace_back(std::move(old_session->capturer),
                                std::move(old_session->shared));
      }
    }
    for (auto it = host_sessions_.begin(); it != host_sessions_.end();) {
      auto& session = it->second;
      const auto conn_it = connected_epochs.find(it->first);
      const bool disconnected =
          !session || session->retired || conn_it == connected_epochs.end() ||
          (session->connection_epoch != 0 &&
           conn_it->second != session->connection_epoch);
      if (disconnected) {
        if (session && (session->capturer || session->shared)) {
          to_destroy.emplace_back(std::move(session->capturer),
                                  std::move(session->shared));
        }
        it = host_sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& [capturer, shared] : to_destroy) {
    DestroyCapturerOutsideLock(std::move(capturer), std::move(shared));
  }
  to_destroy.clear();

  // 2. Execute queued controller commands on the GUI/device thread.
  for (const auto& command : commands) {
    ExecuteHostCommand(command);
  }

  // 3. Periodically poll active RemoteApp windows for geometry/minimize/close
  //    changes and enforce screen-lock / privacy-pause guards.
  const auto now = std::chrono::steady_clock::now();
  std::vector<std::string> active_ids;
  {
    std::lock_guard lock(mutex_);
    for (const auto& [id, session] : host_sessions_) {
      if (session && session->active && !session->retired &&
          now - session->last_poll >= kHostStatePollInterval) {
        active_ids.push_back(id);
      }
    }
  }
  if (active_ids.empty()) return;

  const bool screen_locked = IsHostScreenLocked();
  const auto privacy_snap = owner_.privacy_.Snapshot();
  const bool privacy_blocked = privacy_snap.remote_paused;

  for (const auto& id : active_ids) {
    if (screen_locked) {
      std::unique_ptr<ScreenCapturer> old_capturer;
      std::shared_ptr<CaptureShared> old_shared;
      bool keep_suppressing = false;
      uint64_t old_window_id = 0;
      {
        std::lock_guard lock(mutex_);
        const auto it = host_sessions_.find(id);
        if (it == host_sessions_.end() || !it->second || !it->second->active) {
          continue;
        }
        old_window_id = it->second->target_window_id;
        keep_suppressing = it->second->remote_app_only;
        old_capturer = std::move(it->second->capturer);
        old_shared = std::move(it->second->shared);
        it->second->active = false;
        it->second->rebuild_pending = false;
        it->second->backend_reset_retries = 0;
        it->second->target_window_id = 0;
        it->second->drag_anchor.Reset();
        it->second->last_poll = now;
      }
      DestroyCapturerOutsideLock(std::move(old_capturer), std::move(old_shared));
      SetControllerDesktopSuppression(id, keep_suppressing, false, false);
      RemoteAppState locked_state{};
      locked_state.active = false;
      locked_state.window_id = old_window_id;
      locked_state.reason = "screen_locked";
      SendHostReply(id, MakeWindowStateEvent(locked_state));
      continue;
    }

    // Grab non-owning pointers/snapshots safely: TickHost is the sole thread
    // that creates/destroys capturers (aside from OnControllerDisconnected/Shutdown
    // which detach under mutex_). Keep a shared_ptr to HostSession while reading,
    // and only access capturer while re-checking under lock or on the UI thread.
    std::shared_ptr<HostSession> session;
    {
      std::lock_guard lock(mutex_);
      const auto it = host_sessions_.find(id);
      if (it == host_sessions_.end() || !it->second || !it->second->active ||
          it->second->retired) {
        continue;
      }
      session = it->second;
      session->last_poll = now;
    }

    if (privacy_blocked) continue;

    // Update target FPS dynamically if controller changed video settings.
    const int desired_fps = (std::clamp)(
        owner_.preview_subscriptions_.CaptureFrameRate({id}), 15, 144);
    if (session->shared) {
      const int prev_fps =
          session->shared->target_fps.exchange(desired_fps, std::memory_order_relaxed);
      if (prev_fps != desired_fps && session->capturer) {
        session->capturer->SetCaptureFrameRate(desired_fps);
      }
    }

    const bool backend_reset =
        session->rebuild_pending ||
        (session->shared &&
         session->shared->backend_reset.load(std::memory_order_acquire));
    const bool frame_delivered =
        session->shared &&
        session->shared->frame_delivered.load(std::memory_order_acquire);
    const int fw = session->shared
                       ? session->shared->frame_width.load(std::memory_order_relaxed)
                       : 0;
    const int fh = session->shared
                       ? session->shared->frame_height.load(std::memory_order_relaxed)
                       : 0;

    PolledWindowSnapshot polled = PollCapturerWindowState(
        session->capturer.get(), session->target_window_id, fw, fh,
        session->last_state);
    if (backend_reset && !polled.closed) {
      // Double-check live OS window existence before deciding between genuine
      // closure and capture backend recovery.
      RemoteAppWindowInfo probe_info{};
      if (!QueryPlatformWindowInfo(session->target_window_id, &probe_info)) {
        polled.valid = true;
        polled.closed = true;
      }
    }
    if (!polled.valid) continue;

    if (!polled.closed && !backend_reset && frame_delivered &&
        session->backend_reset_retries > 0) {
      session->backend_reset_retries = 0;
    }

    const auto finish_session = [&](bool is_window_closed,
                                    const char* reason_code,
                                    bool accepted_event,
                                    const char* error_code) {
      std::unique_ptr<ScreenCapturer> old_capturer;
      std::shared_ptr<CaptureShared> old_shared;
      bool keep_suppressing = false;
      uint64_t ended_id = 0;
      std::string ended_title;
      std::string ended_app;
      int retries_used = 0;
      {
        std::lock_guard lock(mutex_);
        const auto it = host_sessions_.find(id);
        if (it == host_sessions_.end() || it->second != session) return;
        ended_id = session->target_window_id;
        ended_title = session->last_state.title;
        ended_app = session->last_state.app_name;
        retries_used = session->backend_reset_retries;
        keep_suppressing = session->remote_app_only;
        old_capturer = std::move(session->capturer);
        old_shared = std::move(session->shared);
        session->active = false;
        session->rebuild_pending = false;
        session->backend_reset_retries = 0;
        session->target_window_id = 0;
        session->target_pid = 0;
        session->drag_anchor.Reset();
        session->last_state = {};
      }
      if (is_window_closed) {
        LOG_INFO(
            "RemoteApp: target window closed window_id={} app='{}' "
            "backend_reset={}",
            ended_id, ended_app, backend_reset);
      } else {
        LOG_WARN(
            "RemoteApp: capture failed for alive window_id={} app='{}' after "
            "{} retries; reporting {}",
            ended_id, ended_app, retries_used, reason_code);
      }
      DestroyCapturerOutsideLock(std::move(old_capturer), std::move(old_shared));
      SetControllerDesktopSuppression(id, keep_suppressing, false, false);
      if (!keep_suppressing) {
        owner_.devices_.RequestDesktopKeyframe();
      }
      RemoteAppState end_state{};
      end_state.active = false;
      end_state.slot = 0;
      end_state.window_id = ended_id;
      end_state.title = std::move(ended_title);
      end_state.app_name = std::move(ended_app);
      end_state.closed = is_window_closed;
      end_state.minimized = false;
      end_state.reason = reason_code;
      SendHostReply(id, MakeWindowStateEvent(end_state, /*request_id=*/0,
                                             accepted_event, error_code));
    };

    const auto action = DecideRemoteAppBackendResetAction(
        polled.closed, backend_reset, session->backend_reset_retries);

    if (action == RemoteAppBackendResetAction::ReportWindowClosed) {
      finish_session(/*is_window_closed=*/true, "window_closed",
                     /*accepted_event=*/true, "");
      continue;
    }

    if (action == RemoteAppBackendResetAction::RetryCaptureRebuild) {
      const int attempt = session->backend_reset_retries + 1;
      const uint64_t retry_window_id = session->target_window_id;
      const uint64_t retry_epoch = session->connection_epoch;
      const std::string retry_app = session->last_state.app_name;
      RemoteAppFrameGeometry initial_geom = polled.geometry;
      if (!initial_geom.window_bounds.valid() && session->shared) {
        std::lock_guard geom_lock(session->shared->geom_mutex);
        initial_geom = session->shared->geometry;
      }

      LOG_WARN(
          "RemoteApp: backend_reset on alive window_id={} app='{}', "
          "rebuilding capturer attempt {}/{}",
          retry_window_id, retry_app, attempt,
          kMaxRemoteAppBackendResetRetries);

      std::unique_ptr<ScreenCapturer> old_capturer;
      std::shared_ptr<CaptureShared> old_shared;
      bool still_active = false;
      {
        std::lock_guard lock(mutex_);
        const auto it = host_sessions_.find(id);
        if (it != host_sessions_.end() && it->second == session &&
            session->active && !session->retired &&
            session->target_window_id == retry_window_id) {
          still_active = true;
          session->backend_reset_retries = attempt;
          session->rebuild_pending = false;
          old_capturer = std::move(session->capturer);
          old_shared = std::move(session->shared);
        }
      }
      if (!still_active) continue;
      DestroyCapturerOutsideLock(std::move(old_capturer), std::move(old_shared));

      const bool show_cursor = PrivacySessionPolicy::IsWebController(id);
      std::unique_ptr<ScreenCapturer> new_capturer;
      std::shared_ptr<CaptureShared> new_shared;
      const bool rebuilt = StartWindowCapturer(
          id, retry_window_id, initial_geom, desired_fps, show_cursor,
          &new_capturer, &new_shared);

      bool still_same_connection = false;
      {
        std::shared_lock lock(owner_.connection_status_mutex_);
        const auto status_it = owner_.connection_status_.find(id);
        const auto epoch_it = owner_.controller_connection_epochs_.find(id);
        still_same_connection =
            status_it != owner_.connection_status_.end() &&
            status_it->second == MiniRtcConnectionConnected &&
            epoch_it != owner_.controller_connection_epochs_.end() &&
            epoch_it->second == retry_epoch;
      }
      if (!still_same_connection ||
          shutting_down_.load(std::memory_order_acquire)) {
        DestroyCapturerOutsideLock(std::move(new_capturer),
                                   std::move(new_shared));
        continue;
      }

      if (rebuilt && new_capturer && new_shared) {
        bool installed = false;
        {
          std::lock_guard lock(mutex_);
          const auto it = host_sessions_.find(id);
          if (it != host_sessions_.end() && it->second == session &&
              session->active && !session->retired &&
              session->target_window_id == retry_window_id) {
            session->capturer = std::move(new_capturer);
            session->shared = std::move(new_shared);
            session->rebuild_pending = false;
            session->last_poll = std::chrono::steady_clock::now();
            installed = true;
          }
        }
        if (!installed) {
          DestroyCapturerOutsideLock(std::move(new_capturer),
                                     std::move(new_shared));
        } else {
          LOG_INFO(
              "RemoteApp: capturer rebuild succeeded for window_id={} "
              "(attempt {}/{})",
              retry_window_id, attempt, kMaxRemoteAppBackendResetRetries);
        }
        continue;
      }

      LOG_WARN(
          "RemoteApp: capturer rebuild failed for window_id={} (attempt {}/{})",
          retry_window_id, attempt, kMaxRemoteAppBackendResetRetries);

      RemoteAppWindowInfo post_retry_info{};
      if (!QueryPlatformWindowInfo(retry_window_id, &post_retry_info)) {
        finish_session(/*is_window_closed=*/true, "window_closed",
                       /*accepted_event=*/true, "");
        continue;
      }
      if (attempt < kMaxRemoteAppBackendResetRetries) {
        std::lock_guard lock(mutex_);
        const auto it = host_sessions_.find(id);
        if (it != host_sessions_.end() && it->second == session &&
            session->active && !session->retired &&
            session->target_window_id == retry_window_id) {
          session->rebuild_pending = true;
          session->last_poll = std::chrono::steady_clock::now();
        }
        continue;
      }

      finish_session(/*is_window_closed=*/false, "capture_failed",
                     /*accepted_event=*/false, "capture_failed");
      continue;
    }

    if (action == RemoteAppBackendResetAction::ReportCaptureFailed) {
      finish_session(/*is_window_closed=*/false, "capture_failed",
                     /*accepted_event=*/false, "capture_failed");
      continue;
    }

    if (session->shared && polled.geometry.window_bounds.valid()) {
      std::lock_guard geom_lock(session->shared->geom_mutex);
      session->shared->geometry = polled.geometry;
    }

    RemoteAppState next_state = session->last_state;
    next_state.active = true;
    next_state.slot = 0;
    next_state.window_id = session->target_window_id;
    if (!polled.title.empty()) next_state.title = polled.title;
    if (!polled.app_name.empty()) next_state.app_name = polled.app_name;
    if (polled.bounds.valid()) {
      next_state.left = polled.bounds.left;
      next_state.top = polled.bounds.top;
      next_state.width = polled.bounds.width;
      next_state.height = polled.bounds.height;
    }
    next_state.minimized = polled.minimized;
    next_state.closed = false;
    next_state.reason.clear();

    bool state_changed = false;
    {
      std::lock_guard lock(mutex_);
      const auto it = host_sessions_.find(id);
      if (it != host_sessions_.end() && it->second == session &&
          session->active) {
        if (polled.pid != 0) session->target_pid = polled.pid;
        if (next_state != session->last_state) {
          session->last_state = next_state;
          state_changed = true;
        }
      }
    }
    if (state_changed) {
      SendHostReply(id, MakeWindowStateEvent(next_state));
    }
  }
}

bool RemoteAppRuntime::SuppressesDesktopVideo(
    const std::string& remote_id) const {
  std::lock_guard lock(mutex_);
  const auto it = host_sessions_.find(remote_id);
  if (it == host_sessions_.end() || !it->second || it->second->retired) {
    return false;
  }
  return it->second->active || it->second->remote_app_only;
}

bool RemoteAppRuntime::HasActiveHostSession(
    const std::string& remote_id) const {
  std::lock_guard lock(mutex_);
  const auto it = host_sessions_.find(remote_id);
  return it != host_sessions_.end() && it->second && !it->second->retired &&
         it->second->active;
}

bool RemoteAppRuntime::MapHostPointerEvent(
    const std::string& remote_id, const Mouse& mouse,
    const std::vector<DisplayInfo>& displays, int* out_display,
    float* out_norm_x, float* out_norm_y, bool* out_should_activate) {
  if (!out_display || !out_norm_x || !out_norm_y || !out_should_activate) {
    return false;
  }
  *out_should_activate = false;
  if (mouse.relative) return false;

  RemoteAppFrameGeometry current_geometry{};
  RemoteAppScreenPoint screen_pt{};
  bool mapped = false;
  {
    std::lock_guard lock(mutex_);
    const auto it = host_sessions_.find(remote_id);
    if (it == host_sessions_.end() || !it->second || !it->second->active ||
        it->second->retired || it->second->last_state.minimized ||
        it->second->last_state.closed || !it->second->shared) {
      return false;
    }
    auto& session = *it->second;
    {
      std::lock_guard geom_lock(session.shared->geom_mutex);
      current_geometry = session.shared->geometry;
    }
    const int btn_idx = MouseButtonIndex(mouse.flag);
    const uint32_t btn_bit =
        btn_idx >= 0 ? (1u << static_cast<unsigned>(btn_idx)) : 0u;
    if (btn_bit != 0 && !IsMouseButtonUp(mouse.flag)) {
      mapped = session.drag_anchor.OnButtonDown(
          btn_bit, mouse.x, mouse.y, current_geometry, &screen_pt);
      const auto now = std::chrono::steady_clock::now();
      if (mapped && now - session.last_activate >= kClickActivateMinInterval) {
        session.last_activate = now;
        *out_should_activate = true;
      }
    } else if (btn_bit != 0 && IsMouseButtonUp(mouse.flag)) {
      mapped = session.drag_anchor.OnButtonUp(btn_bit, mouse.x, mouse.y,
                                              current_geometry, &screen_pt);
    } else {
      mapped = session.drag_anchor.OnMove(mouse.x, mouse.y, current_geometry,
                                          &screen_pt);
    }
  }
  if (!mapped) return false;
  return MapScreenPointToDisplayNormalized(screen_pt.x, screen_pt.y, displays,
                                           out_display, out_norm_x, out_norm_y);
}

void RemoteAppRuntime::ActivateHostTargetWindow(const std::string& remote_id) {
  uint64_t window_id = 0;
  uint32_t pid = 0;
  {
    std::lock_guard lock(mutex_);
    const auto it = host_sessions_.find(remote_id);
    if (it == host_sessions_.end() || !it->second || !it->second->active ||
        it->second->retired) {
      return;
    }
    window_id = it->second->target_window_id;
    pid = it->second->target_pid;
  }
  if (window_id != 0) {
    ActivatePlatformWindow(window_id, pid);
  }
}

void RemoteAppRuntime::ResetDragAnchor(const std::string& remote_id) {
  std::lock_guard lock(mutex_);
  if (const auto it = host_sessions_.find(remote_id);
      it != host_sessions_.end() && it->second) {
    it->second->drag_anchor.Reset();
  }
}

bool RemoteAppRuntime::RemapCursorStateForController(
    const std::string& remote_id, const std::vector<DisplayInfo>& displays,
    CursorState* state) const {
  if (!state) return false;
  RemoteAppFrameGeometry geometry{};
  bool active = false;
  {
    std::lock_guard lock(mutex_);
    const auto it = host_sessions_.find(remote_id);
    if (it != host_sessions_.end() && it->second && it->second->active &&
        !it->second->retired && it->second->shared) {
      std::lock_guard geom_lock(it->second->shared->geom_mutex);
      geometry = it->second->shared->geometry;
      active = geometry.window_bounds.valid();
    }
  }
  if (!active) return false;
  return MapHostCursorStateToRemoteApp(displays, geometry, state);
}

void RemoteAppRuntime::HandleHostMessage(const std::string& remote_id,
                                         std::string_view payload) {
  RemoteAppMessage msg{};
  if (!DecodeRemoteAppMessage(payload, &msg)) {
    LOG_WARN("RemoteApp: ignoring malformed message from host");
    return;
  }

  auto props = owner_.FindRemoteSession(remote_id);
  if (!props || props->closing_.load()) return;

  std::lock_guard lock(props->remote_app_mutex_);
  auto& state = props->remote_app_;
  if (msg.action == RemoteAppAction::WindowList) {
    if (msg.request_id != 0 && msg.request_id < state.list_request_id) {
      return;
    }
    if (msg.accepted) {
      state.windows = std::move(msg.windows);
      state.last_error.clear();
    } else {
      state.last_error = msg.error;
    }
    if (msg.request_id == 0 || msg.request_id == state.list_request_id ||
        msg.request_id == state.pending_request_id) {
      state.loading = false;
      if (state.pending_request_id == msg.request_id) {
        state.pending_request_id = 0;
      }
    }
    ++state.revision;
  } else if (msg.action == RemoteAppAction::WindowState) {
    if (msg.accepted) {
      state.active = msg.state.active;
      state.state = msg.state;
      state.last_error.clear();
      if (msg.state.active) {
        props->selected_display_ = 0;
      }
    } else {
      if (msg.request_id == 0) {
        state.active = msg.state.active;
        state.state = msg.state;
      }
      state.last_error = !msg.error.empty() ? msg.error : msg.state.reason;
      if (!msg.state.reason.empty()) {
        state.state.reason = msg.state.reason;
      } else {
        state.state.reason = state.last_error;
      }
    }
    if (msg.request_id == 0 || msg.request_id == state.pending_request_id) {
      state.loading = false;
      state.pending_request_id = 0;
    }
    ++state.revision;
  }
}

bool RemoteAppRuntime::SendClientRequest(const std::string& remote_id,
                                         RemoteAppMessage message,
                                         bool is_list_request) {
  std::shared_lock sessions_lock(owner_.remote_sessions_mutex_);
  const auto it = owner_.remote_sessions_.find(remote_id);
  if (it == owner_.remote_sessions_.end() || !it->second) return false;
  const auto& props = it->second;
  if (props->closing_.load() || !props->peer_ ||
      props->connection_status_.load() != MiniRtcConnectionConnected ||
      props->view_only_.load() || props->IsNoScreenOnly() ||
      !props->remote_app_supported_.load()) {
    return false;
  }

  uint32_t req_id = 0;
  {
    std::lock_guard lock(props->remote_app_mutex_);
    req_id = ++props->remote_app_.next_request_id;
    if (req_id == 0) req_id = ++props->remote_app_.next_request_id;
  }
  message.request_id = req_id;
  const std::string encoded = EncodeRemoteAppMessage(message);
  if (encoded.empty()) return false;

  const int ret = MiniRtcSendReliableDataFrame(
      props->peer_, encoded.data(), encoded.size(),
      props->control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("RemoteApp: failed to send client request action={}, ret={}",
             RemoteAppActionName(message.action), ret);
    return false;
  }

  {
    std::lock_guard lock(props->remote_app_mutex_);
    auto& state = props->remote_app_;
    state.loading = true;
    state.pending_request_id = req_id;
    if (is_list_request) state.list_request_id = req_id;
    state.last_error.clear();
    ++state.revision;
  }
  return true;
}

bool RemoteAppRuntime::RequestWindowList(const std::string& remote_id) {
  return SendClientRequest(remote_id, MakeListWindowsRequest(0, 0),
                           /*is_list_request=*/true);
}

bool RemoteAppRuntime::SelectWindow(const std::string& remote_id,
                                    uint64_t window_id) {
  if (window_id == 0) return false;
  return SendClientRequest(remote_id, MakeSelectWindowRequest(window_id, 0, 0),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::ExitRemoteApp(const std::string& remote_id) {
  return SendClientRequest(remote_id, MakeExitRemoteAppRequest(0, 0),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::RestoreWindow(const std::string& remote_id,
                                     uint64_t window_id) {
  if (window_id == 0) {
    window_id = GetSnapshot(remote_id).state.window_id;
  }
  if (window_id == 0) return false;
  return SendClientRequest(remote_id, MakeRestoreWindowRequest(window_id, 0, 0),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::FocusWindow(const std::string& remote_id,
                                   uint64_t window_id) {
  if (window_id == 0) {
    window_id = GetSnapshot(remote_id).state.window_id;
  }
  if (window_id == 0) return false;
  return SendClientRequest(remote_id, MakeFocusWindowRequest(window_id, 0, 0),
                           /*is_list_request=*/false);
}

bool RemoteAppRuntime::CloseWindow(const std::string& remote_id,
                                   uint64_t window_id) {
  if (window_id == 0) {
    window_id = GetSnapshot(remote_id).state.window_id;
  }
  if (window_id == 0) return false;
  return SendClientRequest(remote_id, MakeCloseWindowRequest(window_id, 0, 0),
                           /*is_list_request=*/false);
}

RemoteAppSnapshot RemoteAppRuntime::GetSnapshot(
    const std::string& remote_id) const {
  RemoteAppSnapshot snap{};
  std::shared_lock sessions_lock(owner_.remote_sessions_mutex_);
  const auto it = owner_.remote_sessions_.find(remote_id);
  if (it == owner_.remote_sessions_.end() || !it->second) return snap;
  const auto& props = it->second;
  snap.supported = props->remote_app_supported_.load();
  snap.protocol_version = props->remote_app_protocol_version_.load();
  snap.remote_app_only = props->remote_app_only_.load();
  std::lock_guard lock(props->remote_app_mutex_);
  const auto& state = props->remote_app_;
  snap.active = state.active;
  snap.loading = state.loading;
  snap.list_request_id = state.list_request_id;
  snap.pending_request_id = state.pending_request_id;
  snap.revision = state.revision;
  snap.windows = state.windows;
  snap.state = state.state;
  snap.last_error = state.last_error;
  return snap;
}

void RemoteAppRuntime::Shutdown() {
  shutting_down_.store(true, std::memory_order_release);
  std::vector<
      std::pair<std::unique_ptr<ScreenCapturer>, std::shared_ptr<CaptureShared>>>
      to_destroy;
  {
    std::vector<std::shared_ptr<HostSession>> retired;
    std::lock_guard lock(mutex_);
    retired.swap(retired_sessions_);
    pending_commands_.clear();
    for (auto& old_session : retired) {
      if (old_session && (old_session->capturer || old_session->shared)) {
        to_destroy.emplace_back(std::move(old_session->capturer),
                                std::move(old_session->shared));
      }
    }
    for (auto& [_, session] : host_sessions_) {
      if (session && (session->capturer || session->shared)) {
        to_destroy.emplace_back(std::move(session->capturer),
                                std::move(session->shared));
      }
    }
    host_sessions_.clear();
  }
  for (auto& [capturer, shared] : to_destroy) {
    DestroyCapturerOutsideLock(std::move(capturer), std::move(shared));
  }
}

}  // namespace crossdesk
