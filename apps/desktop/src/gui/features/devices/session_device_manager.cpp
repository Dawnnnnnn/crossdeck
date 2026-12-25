#include "features/devices/session_device_manager.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_hints.h>
#ifndef __OHOS__
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_video.h>
#endif
#include <SDL3/SDL_timer.h>

#include <display_stream_id.h>
#include <remote_action.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <shared_mutex>
#include <utility>

#include "device_controller_factory.h"
#include "screen_capturer_factory.h"
#include "platform.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"
#include "runtime/privacy_session_policy.h"
#include "speaker_capturer_factory.h"
#ifdef __APPLE__
#include "platform/macos/input/keyboard/keyboard_capturer.h"
#endif
#if defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/input/keyboard/keyboard_capturer.h"
#include "platform/linux/input/mouse/mouse_controller.h"
#include "platform/linux/screen_capturer/screen_capturer_linux.h"
#endif
#ifdef _WIN32
#include <nlohmann/json.hpp>
#include "platform/windows/input/keyboard/keyboard_capturer.h"
#include "platform/windows/input/mouse/mouse_controller.h"
#include "platform/windows/input/windows_input_injector.h"
#include "platform/windows/privacy/privacy_display_off.h"
#include "platform/windows/screen_capturer/display_label.h"
#include "platform/windows/screen_capturer/screen_capturer_win.h"
#include "platform/windows/service/interactive_desktop.h"
#include "platform/windows/windows_thread_dpi.h"
#include "service_host.h"
#include "session_helper_shared.h"
#endif

namespace crossdesk {
namespace {

#ifdef _WIN32
// Only these buttons need native release reconciliation (see ApplyRemoteMouse).
constexpr std::array<int, kMouseButtonCount> kButtonKeys{0, VK_RBUTTON, 0, VK_XBUTTON1, VK_XBUTTON2};

int ServiceMouseFlag(MouseFlag flag) {
  switch (flag) {
    case MouseFlag::back_down: return kServiceBackDown;
    case MouseFlag::back_up: return kServiceBackUp;
    case MouseFlag::forward_down: return kServiceForwardDown;
    case MouseFlag::forward_up: return kServiceForwardUp;
    default: return static_cast<int>(flag);  // Legacy IPC and wire codes 0..8 match.
  }
}
#endif

#if defined(_WIN32) || defined(__OHOS__) || defined(__APPLE__)
constexpr auto kKeyboardCaptureRetryDelay = std::chrono::seconds(1);
#endif

#ifdef _WIN32
BOOL CALLBACK CollectLightweightDisplayProc(HMONITOR monitor, HDC, LPRECT,
                                            LPARAM context) {
  auto* displays = reinterpret_cast<std::vector<DisplayInfo>*>(context);
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(monitor, &info)) {
    return TRUE;
  }
  const bool primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
  std::string name = GetDisplayLabel(info.szDevice);
  DisplayInfo entry(static_cast<void*>(monitor), std::move(name), primary,
                    info.rcMonitor.left, info.rcMonitor.top,
                    info.rcMonitor.right, info.rcMonitor.bottom);
  if (primary) {
    displays->insert(displays->begin(), std::move(entry));
  } else {
    displays->push_back(std::move(entry));
  }
  return TRUE;
}
#endif

std::vector<DisplayInfo> QueryOsDisplaysLightweight() {
  std::vector<DisplayInfo> displays;
#if defined(_WIN32)
  ScopedWindowsPhysicalCoordinates physical_coordinates;
  if (!EnumDisplayMonitors(nullptr, nullptr, CollectLightweightDisplayProc,
                           reinterpret_cast<LPARAM>(&displays))) {
    displays.clear();
  }
#elif !defined(__OHOS__)
  int count = 0;
  SDL_DisplayID* ids = SDL_GetDisplays(&count);
  const SDL_DisplayID primary_id = SDL_GetPrimaryDisplay();
  if (ids && count > 0) {
    displays.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
      SDL_Rect bounds{};
      if (!SDL_GetDisplayBounds(ids[i], &bounds) ||
          bounds.w <= 0 || bounds.h <= 0) {
        continue;
      }
      const char* raw_name = SDL_GetDisplayName(ids[i]);
      std::string name = (raw_name && raw_name[0] != '\0')
                             ? std::string(raw_name)
                             : ("Display" + std::to_string(i + 1));
      const bool is_primary =
          (primary_id != 0) ? (ids[i] == primary_id) : (i == 0);
      DisplayInfo entry(
          reinterpret_cast<void*>(static_cast<uintptr_t>(ids[i])),
          std::move(name), is_primary, bounds.x, bounds.y,
          bounds.x + bounds.w, bounds.y + bounds.h);
      if (is_primary) {
        displays.insert(displays.begin(), std::move(entry));
      } else {
        displays.push_back(std::move(entry));
      }
    }
  }
  if (ids) {
    SDL_free(ids);
  }
#endif
  return displays;
}

} // namespace

// Capture workers must be able to stop even if the UI cannot pump TickLan().
// They only inspect RTC's atomic session flags, never the UI's maps or peer.
struct SessionDeviceManager::CaptureDemand {
  struct Controller {
    std::weak_ptr<lan::Session> direct;
    bool mirrored = false;
    bool no_screen_only = false;
    bool extended_display_only = false;
    bool speaker_started = false;
  };
  std::mutex mutex;
  std::map<std::string, Controller> controllers;

  bool IsNoScreenOnly(const std::string& id) {
    std::lock_guard lock(mutex);
    const auto it = controllers.find(id);
    return it != controllers.end() &&
           (it->second.no_screen_only || it->second.extended_display_only);
  }

  bool Needed(bool video) {
    std::lock_guard lock(mutex);
    for (const auto& [id, controller] : controllers) {
      if (controller.no_screen_only || controller.extended_display_only) continue;
      if (video && controller.mirrored) continue;
      if (!id.starts_with("lan/")) return true;
      if (auto session = controller.direct.lock(); session && session->DataAllowed()) return true;
    }
    return false;
  }
};

void SessionDeviceManager::OnControllerConnectionsChanged(
    const std::string& id, std::weak_ptr<lan::Session> direct) {
  cursor_capture_dirty_.store(true, std::memory_order_relaxed);
  const auto it = owner_.connection_status_.find(id);
  const bool connected = it != owner_.connection_status_.end() &&
                         it->second == MiniRtcConnectionConnected;
  const bool mirrored = connected && owner_.UsesHostMirror(id);
  const bool no_screen_only = connected && owner_.privacy_sessions_.IsNoScreenOnly(id);
  const bool extended_display_only =
      connected && (owner_.privacy_sessions_.IsExtendedDisplayOnly(id) ||
                    owner_.extended_display_.SuppressesDesktopVideo(id));
  std::lock_guard lock(capture_demand_->mutex);
  if (connected) {
    auto& entry = capture_demand_->controllers[id];
    if (!direct.expired()) entry.direct = std::move(direct);
    const bool mode_changed =
        entry.no_screen_only != no_screen_only ||
        entry.extended_display_only != extended_display_only;
    entry.mirrored = mirrored;
    entry.no_screen_only = no_screen_only;
    entry.extended_display_only = extended_display_only;
    if (no_screen_only || extended_display_only || mode_changed) {
      entry.speaker_started = false;
    }
  } else {
    capture_demand_->controllers.erase(id);
    owner_.remote_app_.MarkControllerDisconnected(id);
    owner_.extended_display_.MarkControllerDisconnected(id);
  }
}

SessionDeviceManager::SessionDeviceManager(GuiRuntime &owner)
    : owner_(owner),
      capture_demand_(std::make_shared<CaptureDemand>()),
      speaker_capture_(
          [] {
            return std::unique_ptr<SpeakerCapturer>(
                SpeakerCapturerFactory().Create());
          },
          [this](unsigned char *data, size_t size, const char *) {
            MiniRtcAudioFrame frame{};
            frame.data = reinterpret_cast<const char *>(data);
            frame.size = size;
            for (const auto& id : owner_.ConnectedControllers()) {
              if (capture_demand_->IsNoScreenOnly(id)) continue;
              owner_.WithController(
                  id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
                    frame.captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
                    return PeerSendAudioFrameToPeer(peer, &frame,
                                                owner_.audio_label_.c_str(),
                                                wire.data(), wire.size());
                  });
            }
          }) {}

SessionDeviceManager::~SessionDeviceManager() { speaker_capture_.Shutdown(); }

#ifdef _WIN32
void SessionDeviceManager::ObserveWindowKeyRelease(const MSG& message) {
  if (auto* capture = dynamic_cast<PlatformKeyboardCapturer*>(keyboard_capturer_))
    capture->ObserveWindowKeyRelease(message);
}

bool SessionDeviceManager::OwnsNativeCursor() const {
  const auto* windows = dynamic_cast<ScreenCapturerWin*>(screen_capturer_);
  return windows && windows->OwnsNativeCursor();
}
void SessionDeviceManager::SetNativeCursorPolicy(bool default_enabled, bool current_enabled) {
  owner_.host_cursor_default_ = default_enabled;
  owner_.host_cursor_preference_ = current_enabled;
  if (auto* windows = dynamic_cast<ScreenCapturerWin*>(screen_capturer_))
    windows->SetNativeCursorPolicy(default_enabled, current_enabled);
}
#endif

bool SessionDeviceManager::ShouldSendCapturedFrame(
    std::chrono::steady_clock::time_point now, int fps) {
  return AdvanceCapturedFrameDeadline(next_frame_deadline_, now, fps);
}

void SessionDeviceManager::ResetCaptureMetrics() {
  std::lock_guard<std::mutex> lock(capture_metrics_mutex_);
  ++capture_metrics_generation_;
  capture_metrics_started_ = last_capture_callback_ = {};
  capture_callbacks_ = capture_rate_drops_ = capture_forwarded_ = 0;
  capture_secure_callbacks_ = 0;
  capture_send_errors_ = 0;
  capture_max_gap_us_ = capture_send_us_ = capture_max_send_us_ = 0;
}

uint64_t SessionDeviceManager::RecordCaptureCadence(
    std::chrono::steady_clock::time_point now, int fps,
    bool from_secure_desktop) {
  std::lock_guard<std::mutex> lock(capture_metrics_mutex_);
  if (capture_metrics_started_ == std::chrono::steady_clock::time_point{})
    capture_metrics_started_ = now;
  const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              now - capture_metrics_started_)
                              .count();
  if (elapsed_us >= 2000000) {
    if (capture_callbacks_) {
      const char* source = capture_secure_callbacks_ == 0 ? "normal_desktop"
                           : capture_secure_callbacks_ == capture_callbacks_
                               ? "secure_desktop"
                               : "mixed";
      LOG_DEBUG(
          "Capture delivery: source={} normal_callbacks={} secure_callbacks={} "
          "target_fps={} input_fps={:.2f} "
          "forwarded_fps={:.2f} callbacks={} rate_dropped={} "
          "forwarded={} send_errors={} max_callback_gap_us={} "
          "send_avg_us={} send_max_us={} window_ms={}",
          source, capture_callbacks_ - capture_secure_callbacks_,
          capture_secure_callbacks_, fps,
          capture_callbacks_ * 1000000.0 / elapsed_us,
          capture_forwarded_ * 1000000.0 / elapsed_us, capture_callbacks_,
          capture_rate_drops_, capture_forwarded_, capture_send_errors_,
          capture_max_gap_us_, capture_forwarded_ ? capture_send_us_ / capture_forwarded_ : 0,
          capture_max_send_us_, elapsed_us / 1000);
    }
    capture_metrics_started_ = now;
    capture_callbacks_ = capture_rate_drops_ = capture_forwarded_ = 0;
    capture_secure_callbacks_ = 0;
    capture_send_errors_ = 0;
    capture_max_gap_us_ = capture_send_us_ = capture_max_send_us_ = 0;
  }
  if (last_capture_callback_ != std::chrono::steady_clock::time_point{}) {
    capture_max_gap_us_ =
        std::max<int64_t>(capture_max_gap_us_,
                          std::chrono::duration_cast<std::chrono::microseconds>(
                              now - last_capture_callback_)
                              .count());
  }
  last_capture_callback_ = std::max(last_capture_callback_, now);
  ++capture_callbacks_;
  if (from_secure_desktop) ++capture_secure_callbacks_;
  return capture_metrics_generation_;
}

void SessionDeviceManager::Initialize() {
  owner_.extended_display_.Initialize();
#ifdef _WIN32
  // Audio can be requested by a transport callback before the first UI tick.
  UpdateSpeakerCaptureOptions({});
#endif
#ifdef __APPLE__
  mac_keyboard_source_.Refresh(false);
#endif
  screen_capturer_factory_ = new ScreenCapturerFactory();
  device_controller_factory_ = new DeviceControllerFactory();
  keyboard_capturer_ =
      static_cast<KeyboardCapturer *>(device_controller_factory_->Create(
          DeviceControllerFactory::Device::Keyboard));
  if (keyboard_capturer_) {
    keyboard_capturer_->SetLocalImeEnabled(
        local_ime_enabled_.load(std::memory_order_relaxed));
    keyboard_capturer_->SetLocalImeComposing(
        local_ime_composing_.load(std::memory_order_relaxed));
    keyboard_capturer_->SetTextCallback([this](std::string text) {
      if (captured_keyboard_inputs_.PushText(std::move(text)) && keyboard_wakeup_)
        keyboard_wakeup_();
    });
  }
#ifdef __APPLE__
  if (auto* capture = dynamic_cast<PlatformKeyboardCapturer*>(keyboard_capturer_)) {
    capture->SetSystemKeyCallback([this](MacSystemKey key) {
      // UpdateMacRelayTarget identifies a single, controllable Windows host.
      if (!owner_.keyboard_.MacRelayActive()) return false;
      if (captured_keyboard_inputs_.PushSystemKey(key) && keyboard_wakeup_)
        keyboard_wakeup_();
      return true;
    });
  }
#endif
}

int SessionDeviceManager::EnsureCaptureReady() {
  return screen_capturer_ ? 0 : InitializeScreenCapturer();
}

std::vector<DisplayInfo> SessionDeviceManager::EnumerateDisplaysLightweight() {
  if (screen_capturer_) {
    auto cached = display_info_list();
    if (!cached.empty()) {
      return cached;
    }
    auto from_capturer = screen_capturer_->GetDisplayInfoList();
    if (!from_capturer.empty()) {
      registered_display_stream_count_.store(from_capturer.size(),
                                             std::memory_order_relaxed);
      SetDisplayInfoList(from_capturer);
    }
    return from_capturer;
  }

  auto displays = QueryOsDisplaysLightweight();
  if (!displays.empty()) {
    registered_display_stream_count_.store(displays.size(),
                                           std::memory_order_relaxed);
    SetDisplayInfoList(displays);
  }
  return displays;
}

int SessionDeviceManager::InitializeScreenCapturer() {
#ifdef __APPLE__
  if (!owner_.EnsureMacScreenRecordingPermission()) {
    return -1;
  }
  headless_display_.Update(owner_.config_center_->IsAutoVirtualDisplay(), false);
#endif

  if (!screen_capturer_) {
    screen_capturer_ =
        static_cast<ScreenCapturer *>(screen_capturer_factory_->Create());
  }
  screen_capturer_->SetPrivacyController(&owner_.privacy_);
#if defined(__linux__) && !defined(__OHOS__)
  static_cast<ScreenCapturerLinux*>(screen_capturer_)->SetWaylandShareEndedCallback([this] {
    // Order the failure with admissions, before PipeWire and portal cleanup.
    // Sampling on the next UI tick could include a controller that reconnected.
    std::shared_lock lock(owner_.connection_status_mutex_);
    wayland_failed_epoch_ = owner_.next_controller_connection_epoch_;
  });
#endif
#ifdef _WIN32
  if (auto windows = dynamic_cast<ScreenCapturerWin*>(screen_capturer_)) {
    windows->EnableWebCursorFrames();
    windows->SetCaptureNeeded([demand = capture_demand_] { return demand->Needed(true); });
    windows->SetUnattendedHost(owner_.unattended_host_);
    windows->SetNativeCursorPolicy(owner_.host_cursor_default_, owner_.host_cursor_preference_);
  }
#endif

  next_frame_deadline_ = {};
  ResetCaptureMetrics();
  const int initial_rate = capture_frame_rate_.load(std::memory_order_relaxed);
  LOG_INFO("Init screen capturer with {} fps", initial_rate);
  SetDisplayInfoList({});
  registered_display_stream_count_ = 0;
  last_video_frame_stream_id_.clear();
  invalid_video_stream_id_logged_ = false;

  const int init_ret = screen_capturer_->Init(
      initial_rate, [this](unsigned char *data, int size, int width, int height,
                       const char *display_name,
                       const MiniRtcNativeVideoFrame *native_frame) {
        if (size == ScreenCapturer::kBackendReset) {
          capture_restart_pending_ = true;
          owner_.MarkHostTrueColor444StateDirty();
          return;
        }
        // Normal and secure desktop callbacks can overlap during handoff.
        std::lock_guard delivery_lock(capture_delivery_mutex_);
        const int fps = capture_frame_rate_.load(std::memory_order_relaxed);
        const auto now_time = std::chrono::steady_clock::now();
        bool from_secure_desktop = false;
#ifdef _WIN32
        owner_.host_capture_tick_ = SDL_GetTicks();
        from_secure_desktop =
            ScreenCapturerWin::CurrentFrameIsFromSecureDesktop();
        std::vector<CaptureDirtyRect> raw_dirty_rects;
        bool has_dirty_rects = false;
        if (!from_secure_desktop) {
          if (auto* windows = dynamic_cast<ScreenCapturerWin*>(screen_capturer_)) {
            has_dirty_rects = windows->ConsumeLatestDirtyRects(raw_dirty_rects);
          }
        }
#endif
        const uint64_t capture_generation =
            RecordCaptureCadence(now_time, fps, from_secure_desktop);
        const auto stream_count = registered_display_stream_count_.load();
        const std::string stream_id = ResolveDisplayStreamId(
            display_name, stream_count, -1, last_video_frame_stream_id_);
        const bool source_changed = from_secure_desktop != last_frame_from_secure_desktop_ ||
                                    stream_id != last_video_frame_stream_id_;
        if (!ShouldSendCapturedFrame(now_time, fps) &&
            !capture_restart_pending_ && !source_changed) {
#ifdef _WIN32
          dirty_rect_accumulator_.RecordDroppedFrame(
              raw_dirty_rects, has_dirty_rects, width, height, stream_id);
#endif
          std::lock_guard<std::mutex> lock(capture_metrics_mutex_);
          if (capture_generation == capture_metrics_generation_)
            ++capture_rate_drops_;
          return;
        }

#ifdef _WIN32
        // Backend progress, including the isolated-frame acknowledgement,
        // must continue while we withhold transitional desktop frames.
        if (!from_secure_desktop && owner_.DeferDisplayPublication()) {
          dirty_rect_accumulator_.RecordDroppedFrame(
              raw_dirty_rects, has_dirty_rects, width, height, stream_id);
          return;
        }
#endif

        if (stream_id.empty()) {
          if (!invalid_video_stream_id_logged_) {
            LOG_ERROR(
                "Drop captured frames with an empty or unregistered video "
                "stream id, reported='{}', registered_streams={}",
                display_name ? display_name : "",
                stream_count);
            invalid_video_stream_id_logged_ = true;
          }
          return;
        }
        invalid_video_stream_id_logged_ = false;
        // A late callback from the old output must not be delivered to the
        // new output's subscribers. Detached windows can also use this feed.
        const int slot = owner_.selected_display_.load();
        if (stream_id != MakeDisplayStreamId(slot)) return;
        const auto connected_remote_ids = DisplayViewers(slot);
        if (connected_remote_ids.empty()) {
#ifdef _WIN32
          dirty_rect_accumulator_.Reset();
#endif
          return;
        }
        const bool request_keyframe = capture_restart_pending_.exchange(false) || source_changed;
        last_frame_from_secure_desktop_ = from_secure_desktop;

        MiniRtcVideoFrame frame{};
        frame.data = reinterpret_cast<const char *>(data);
        frame.size = size;
        frame.width = width;
        frame.height = height;

        frame.native_frame = native_frame;
        const auto send_started = std::chrono::steady_clock::now();
        uint64_t send_errors = 0;
#ifdef _WIN32
        std::optional<MiniRtcVideoFrame> web_frame;
        bool web_frame_ready = false;
        std::vector<CaptureDirtyRect> merged_dirty_rects;
        const bool apply_dirty_rects = dirty_rect_accumulator_.ConsumeForSend(
            raw_dirty_rects, has_dirty_rects,
            request_keyframe || from_secure_desktop, width, height, stream_id,
            merged_dirty_rects);
        std::array<MiniRtcDirtyRect, DirtyRectAccumulator::kMaxOutputRects>
            minirtc_dirty_rects{};
        size_t minirtc_dirty_rect_count = 0;
        if (apply_dirty_rects) {
          minirtc_dirty_rect_count = (std::min)(
              merged_dirty_rects.size(), minirtc_dirty_rects.size());
          for (size_t i = 0; i < minirtc_dirty_rect_count; ++i) {
            minirtc_dirty_rects[i] = MiniRtcDirtyRect{
                merged_dirty_rects[i].left, merged_dirty_rects[i].top,
                merged_dirty_rects[i].right, merged_dirty_rects[i].bottom};
          }
        }
        std::vector<MiniRtcPeerPtr*> dirty_rect_peers_applied;
        bool sent_any_frame = false;
#endif
        for (const std::string &remote_id : connected_remote_ids) {
          if (owner_.UsesHostMirror(remote_id)) continue;
          if (owner_.extended_display_.SuppressesDesktopVideo(remote_id)) continue;
          if (owner_.remote_app_.SuppressesDesktopVideo(remote_id)) continue;
          // Warm/shared capture may already be running for another controller.
          const bool send_frame = owner_.DisplayResolutionsReadyForCapture(remote_id) &&
              owner_.preview_subscriptions_.ShouldSend(remote_id, now_time, stream_id);
          if (!send_frame && !request_keyframe) continue;
          auto* output = &frame;
#ifdef _WIN32
          if (send_frame && PrivacySessionPolicy::IsWebController(remote_id)) {
            if (!web_frame) {
              web_frame = frame;
              auto* windows = static_cast<ScreenCapturerWin*>(screen_capturer_);
              web_frame_ready = windows->PrepareWebCursorFrame(stream_id, *web_frame);
            }
            if (web_frame_ready) output = &*web_frame;
          }
#endif
          if (owner_.WithController(
                  remote_id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
                    // MiniRTC retains the request until it admits a frame,
                    // including for viewers that skip this preview sample.
                    if (request_keyframe)
                      MiniRtcRequestVideoKeyFrame(peer, stream_id.c_str());
                    if (!send_frame) return 0;
#ifdef _WIN32
                    sent_any_frame = true;
                    if (request_keyframe)
                      LOG_DEBUG("Forwarding desktop keyframe request with {} {}x{}",
                                stream_id, width, height);
                    if (std::find(dirty_rect_peers_applied.begin(),
                                  dirty_rect_peers_applied.end(),
                                  peer) == dirty_rect_peers_applied.end()) {
                      dirty_rect_peers_applied.push_back(peer);
                      const bool use_roi =
                          minirtc_dirty_rect_count > 0 && output == &frame;
                      MiniRtcSetNextVideoDirtyRects(
                          peer, stream_id.c_str(),
                          use_roi ? minirtc_dirty_rects.data() : nullptr,
                          use_roi ? minirtc_dirty_rect_count : 0);
                    }
#endif
                    output->captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
                    return PeerSendVideoFrameToPeer(peer, output, stream_id.c_str(),
                                                    wire.data(), wire.size());
                  }) != 0)
            ++send_errors;
        }
#ifdef _WIN32
        if (!sent_any_frame) {
          dirty_rect_accumulator_.RecordDroppedFrame(
              merged_dirty_rects, apply_dirty_rects, width, height, stream_id);
        }
#endif
        const auto send_us =
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - send_started)
                .count();
        {
          std::lock_guard<std::mutex> lock(capture_metrics_mutex_);
          // A callback already forwarding during stop/restart belongs to its
          // original window, not the new capture session.
          if (capture_generation == capture_metrics_generation_) {
            ++capture_forwarded_;
            capture_send_errors_ += send_errors;
            capture_send_us_ += send_us;
            capture_max_send_us_ =
                std::max<int64_t>(capture_max_send_us_, send_us);
          }
        }
        last_video_frame_stream_id_ = stream_id;
      });

  if (init_ret == 0) {
    LOG_INFO("Init screen capturer success");
    const bool capture_444 = screen_capturer_->SupportsTrueColor444Capture();
    capture_444_supported_.store(capture_444, std::memory_order_release);
    last_observed_capture_444_supported_ = capture_444;
    last_synced_true_color_444_ = false;
    if (desired_true_color_444_.load(std::memory_order_relaxed) &&
        capture_444) {
      if (screen_capturer_->SetTrueColor444Enabled(true)) {
        last_synced_true_color_444_ = true;
      } else {
        LOG_WARN("Screen capturer does not support 4:4:4 capture; keeping 4:2:0");
      }
    }
    owner_.MarkHostTrueColor444StateDirty();
    auto latest_display_info = screen_capturer_->GetDisplayInfoList();
    registered_display_stream_count_ = latest_display_info.size();
    if (!latest_display_info.empty()) {
      SetDisplayInfoList(std::move(latest_display_info));
    }
    return 0;
  }

  LOG_ERROR("Init screen capturer failed");
  screen_capturer_->Destroy();
  delete screen_capturer_;
  screen_capturer_ = nullptr;
  capture_444_supported_.store(false, std::memory_order_release);
  last_observed_capture_444_supported_ = false;
  last_synced_true_color_444_ = false;
#ifdef __APPLE__
  headless_display_.Release();
#endif
  return -1;
}

bool SessionDeviceManager::ShouldCaptureCursor() const {
  std::shared_lock lock(owner_.connection_status_mutex_);
  return std::any_of(owner_.connection_status_.begin(),
                     owner_.connection_status_.end(), [](const auto& entry) {
    return entry.second == MiniRtcConnectionConnected &&
           PrivacySessionPolicy::IsWebController(entry.first);
  });
}

int SessionDeviceManager::StartScreenCapturer() {
#ifdef __APPLE__
  if (!owner_.EnsureMacScreenRecordingPermission()) {
    return -1;
  }
#endif

  if (!screen_capturer_) {
    LOG_INFO("Screen capturer instance missing, recreating before start");
    if (InitializeScreenCapturer() != 0) {
      LOG_ERROR("Recreate screen capturer failed");
      return -1;
    }
  }

  // Clear before sampling, so a change arriving after the sample remains pending.
  cursor_capture_dirty_.store(false, std::memory_order_relaxed);
  const bool show_cursor = ShouldCaptureCursor();
  LOG_INFO("Start screen capturer, show cursor: {}", show_cursor);
  // Start may reuse the initialized backend after a disconnected interval.
  // Begin a new measurement window before it can deliver its first callback.
  ResetCaptureMetrics();
  capture_restart_pending_ = true;
  const int ret = screen_capturer_->Start(show_cursor);
  if (ret != 0) {
    LOG_ERROR("Start screen capturer failed: {}", ret);
  } else {
    const bool capture_444 = screen_capturer_->SupportsTrueColor444Capture();
    capture_444_supported_.store(capture_444, std::memory_order_release);
    last_observed_capture_444_supported_ = capture_444;
    owner_.MarkHostTrueColor444StateDirty();
  }
  return ret;
}

int SessionDeviceManager::StopScreenCapturer() {
  if (screen_capturer_) {
    if (!capture_stop_pending_) LOG_INFO("Stop screen capturer");
#ifdef _WIN32
    const auto result = static_cast<ScreenCapturerWin*>(screen_capturer_)->TryStop();
    capture_stop_pending_ = !result.has_value();
    if (capture_stop_pending_) return 1;
    // The task has ended even if the backend reported a cleanup error.
    if (*result != 0) LOG_WARN("Screen capturer stop failed: {}", *result);
#else
    const int ret = screen_capturer_->Stop();
    if (ret != 0) {
      LOG_WARN("Screen capturer stop failed: {}", ret);
      return ret;
    }
#endif
    LOG_INFO("Screen capturer stopped");
  }
  // Discard the final partial window and callback timestamp after stopping the
  // backend; a late completion cannot contribute to the next generation.
  ResetCaptureMetrics();
  owner_.screen_capturer_is_started_ = false;
  return 0;
}

bool SessionDeviceManager::ReleaseRemoteMouseButtons() {
  return remote_mouse_buttons_.ReleaseAll(
      [this](unsigned mask) { return ReleaseMouseButtonMask(mask); });
}

bool SessionDeviceManager::ReleaseRemoteMouseButtons(const std::string& remote_id,
                                                     unsigned mask) {
  return remote_mouse_buttons_.ReleaseController(
      remote_id, [this](unsigned buttons) { return ReleaseMouseButtonMask(buttons); }, mask);
}

unsigned SessionDeviceManager::ReleaseMouseButtonMask(unsigned mask) {
  unsigned released = mask;
#ifdef _WIN32
  for (unsigned i = 0; i < kMouseButtonCount; ++i)
    if (mask & observed_windows_buttons_ & (1u << i)) ReconcileWindowsButton(i);
#endif
  {
    std::lock_guard lock(mouse_controller_mutex_);
    if (mouse_controller_) released &= mouse_controller_->ReleasePressedButtons(mask);
  }
#ifdef _WIN32
  std::lock_guard lock(service_mouse_mutex_);
  for (unsigned button = 0; button < kMouseButtonCount; ++button) {
    const unsigned bit = 1u << button;
    if (!(service_mouse_buttons_ & mask & bit)) continue;
    const int up = ServiceMouseFlag(kMouseButtonUps[button]);
    auto response = SendCrossDeskSecureDesktopMouseInput(0, 0, 0, up, true);
    auto json = nlohmann::json::parse(response, nullptr, false);
    if (json.is_object() && json.value("error", "") == "unknown_command") {
      // Older services only accept a release at an absolute position.
      response = SendCrossDeskSecureDesktopMouseInput(service_mouse_x_, service_mouse_y_, 0, up, false);
      json = nlohmann::json::parse(response, nullptr, false);
    }
    if (json.is_object() && json.value("ok", false)) {
      service_mouse_buttons_ &= ~bit;
    } else {
      released &= ~bit;
      LOG_WARN("Service mouse button release failed: button={}, response={}",
               button, response);
    }
  }
  observed_windows_buttons_ &= ~released;
#endif
  return released;
}

#ifdef _WIN32
void SessionDeviceManager::ForgetWindowsButton(unsigned bit) {
  // A release through either route ends the press. Repeating the up on
  // disconnect can open a context menu or trigger another navigation.
  observed_windows_buttons_ &= ~bit;
  {
    std::lock_guard lock(mouse_controller_mutex_);
    if (auto* mouse = dynamic_cast<PlatformMouseController*>(mouse_controller_))
      mouse->ForgetPressedButtons(bit);
  }
  std::lock_guard lock(service_mouse_mutex_);
  service_mouse_buttons_ &= ~bit;
}

bool SessionDeviceManager::ReconcileWindowsButton(unsigned index) {
  // A zero async state alone is ambiguous before SendInput reaches the
  // desktop, on the lock screen and when this thread cannot see the input.
  const unsigned bit = 1u << index;
  const int vk = kButtonKeys[index];
  if (!(observed_windows_buttons_ & bit) || GetAsyncKeyState(vk) < 0 ||
      !IsDesktopReceivingInput(GetThreadDesktop(GetCurrentThreadId())) ||
      !IsCurrentSessionUserDesktopActive() || GetAsyncKeyState(vk) < 0)
    return false;
  ForgetWindowsButton(bit);
  return true;
}

InputOutcome SessionDeviceManager::ApplyWindowsButton(
    const std::string& id, MouseFlag flag, const std::function<InputOutcome()>& send) {
  const unsigned index = MouseButtonIndex(flag);
  const unsigned bit = 1u << index;
  return remote_mouse_buttons_.Apply(id, flag, [&] {
    const auto outcome = send();
    if (outcome == InputOutcome::applied) {
      if (IsMouseButtonUp(flag)) ForgetWindowsButton(bit);
      else if (GetAsyncKeyState(kButtonKeys[index]) < 0) observed_windows_buttons_ |= bit;
      else observed_windows_buttons_ &= ~bit;
    }
    return outcome;
  }, [this, index, flag] {
    // A foreground change can deny GetAsyncKeyState even on the active
    // desktop. Keep the owner's explicit RIGHTUP for WM_CONTEXTMENU and
    // reconcile stale presses on the next down or disconnect instead.
    return flag != MouseFlag::right_up && ReconcileWindowsButton(index);
  });
}

std::string SessionDeviceManager::SendServiceMouseCommand(int x, int y, const Mouse& mouse) {
  std::lock_guard lock(service_mouse_mutex_);
  if (!mouse.relative) {
    service_mouse_x_ = x;
    service_mouse_y_ = y;
  }
  const int index = MouseButtonIndex(mouse.flag);
  const unsigned bit = index < 0 ? 0 : 1u << index;
  const bool down = bit && !IsMouseButtonUp(mouse.flag);
  const unsigned previous_buttons = service_mouse_buttons_;
  // A timeout can follow successful injection. Keep downs for disconnect
  // cleanup even if the reply was lost; only clear a confirmed release.
  if (down) service_mouse_buttons_ |= bit;
  int flag = ServiceMouseFlag(mouse.flag);
  int wheel = mouse.s;
  if (mouse.wheel_delta && (mouse.flag == wheel_vertical || mouse.flag == wheel_horizontal)) {
    flag = mouse.flag == wheel_vertical ? kServicePreciseWheelVertical : kServicePreciseWheelHorizontal;
    wheel = mouse.wheel_delta;
  }
  const auto response = SendCrossDeskSecureDesktopMouseInput(x, y, wheel, flag, mouse.relative);
  if (!bit) return response;
  const auto json = nlohmann::json::parse(response, nullptr, false);
  if (!json.is_object()) return response;
  if (down) {
    // These failures precede injection. A repeated down must still
    // preserve any earlier press whose release has not been confirmed.
    const auto error = json.value("error", "");
    if (error == "pipe_unavailable" || error == "pipe_connect_failed" ||
        error == "unknown_command" || error == "invalid_mouse_flag")
      service_mouse_buttons_ = previous_buttons;
  } else if (json.value("ok", false)) {
    service_mouse_buttons_ &= ~bit;
  }
  return response;
}
#endif

void SessionDeviceManager::StartSpeakerCapturer() {
  if (owner_.unattended_host_) return;
  speaker_capture_.SetEnabled(true, [demand = capture_demand_] { return demand->Needed(false); });
}

void SessionDeviceManager::StopSpeakerCapturer() {
  speaker_capture_.SetEnabled(false);
}

bool SessionDeviceManager::SyncDisplayInfo() {
  if (!screen_capturer_) return false;
  auto displays = screen_capturer_->GetDisplayInfoList();
  if (displays.empty()) return false;
  // Called every UI tick; replace the shared list only when geometry actually
  // changed so readers on other threads rarely contend for the lock.
  bool changed = false;
#ifdef __APPLE__
  bool release_buttons = false;
#endif
  {
    std::lock_guard<std::mutex> lock(display_info_mutex_);
    changed = displays != display_info_list_;
    if (changed) {
#ifdef __APPLE__
      const size_t selected = owner_.selected_display_.load();
      release_buttons = selected < display_info_list_.size() &&
                        (selected >= displays.size() ||
                         displays[selected].handle != display_info_list_[selected].handle);
#endif
      display_info_list_ = displays;
    }
  }
#ifdef __APPLE__
  if (release_buttons) ReleaseRemoteMouseButtons();
#endif
  if (changed) {
#ifdef _WIN32
    // A native mode poll can precede the capture topology callback. Publish
    // the updated geometry even when the next mode list compares equal.
    owner_.display_geometry_changed_ = true;
#endif
    std::lock_guard lock(mouse_controller_mutex_);
    if (mouse_controller_) {
      touch_.Cancel(mouse_controller_);
      mouse_controller_->UpdateDisplayInfoList(displays);
    }
  }
  return true;
}

void SessionDeviceManager::SetDisplayInfoList(std::vector<DisplayInfo> displays) {
  std::lock_guard<std::mutex> lock(display_info_mutex_);
  display_info_list_ = std::move(displays);
}

int SessionDeviceManager::StartMouseController() {
#ifdef __APPLE__
  if (!owner_.EnsureMacAccessibilityPermission()) {
    return -1;
  }
#endif

  if (!device_controller_factory_) {
    LOG_INFO("Device controller factory is nullptr");
    return -1;
  }

#if defined(__linux__) && !defined(__OHOS__)
  const auto* capture = static_cast<ScreenCapturerLinux*>(screen_capturer_);
  const bool shared_portal = capture && capture->UsesWaylandPortal();
  if (shared_portal || IsWaylandSession()) {
    if (!screen_capturer_) {
      return 1;
    }
    if (shared_portal &&
        (!owner_.screen_capturer_is_started_ || capture->WaylandWorkerExited()))
      return 1;
    const auto latest_display_info = screen_capturer_->GetDisplayInfoList();
    if (latest_display_info.empty() ||
        latest_display_info[0].handle == nullptr) {
      return 1;
    }
  }
  if (shared_portal) remote_mouse_buttons_.SetEnabled(false);
#endif

  SyncDisplayInfo();
  std::unique_lock lock(mouse_controller_mutex_);
  mouse_controller_ =
      static_cast<MouseController *>(device_controller_factory_->Create(
          DeviceControllerFactory::Device::Mouse));
  if (!mouse_controller_) {
    LOG_ERROR("Create mouse controller failed");
    return -1;
  }

#if defined(__linux__) && !defined(__OHOS__)
  if (shared_portal)
    static_cast<PlatformMouseController*>(mouse_controller_)->RequireSharedWaylandSession();
#endif
  const int init_ret = mouse_controller_->Init(display_info_list());
  if (init_ret != 0) {
    LOG_INFO("Destroy mouse controller");
    mouse_controller_->Destroy();
    delete mouse_controller_;
    mouse_controller_ = nullptr;
  }
#if defined(__linux__) && !defined(__OHOS__)
  // Apply takes the button lock before the controller lock.
  lock.unlock();
  if (init_ret == 0) remote_mouse_buttons_.SetEnabled(true);
#endif
  return init_ret;
}

#if defined(__linux__) && !defined(__OHOS__)
bool SessionDeviceManager::TryDetachEndedWaylandPointer() {
  std::unique_ptr<MouseController> retired;
  {
    // A final D-Bus input call may still be waiting for its reply. Retry on
    // the next UI tick without waiting for the dispatcher's release queue.
    std::unique_lock lock(mouse_controller_mutex_, std::try_to_lock);
    if (!lock) return false;
    auto* mouse = static_cast<PlatformMouseController*>(mouse_controller_);
    if (!mouse || !mouse->InvalidateSharedWaylandSession()) return true;
    retired.reset(std::exchange(mouse_controller_, nullptr));
    touch_ = {};
  }
  // The compositor has discarded this session. Pending releases can only
  // finish once they see the old controller and its button owners are gone.
  remote_mouse_buttons_.SetEnabled(false);
  owner_.mouse_controller_is_started_ = false;
  native_touch_available_ = false;
  uses_wayland_pointer_ = false;
  next_touch_probe_ = {};
  return true;
}
#endif

int SessionDeviceManager::StopMouseController(bool force) {
  // The disconnect's display reset can be waiting on the retiring capture
  // backend. Keep dispatching UI events until input and button releases drain.
  if (force) {
    owner_.remote_input_.WaitIdle();
  } else if (owner_.remote_input_.HasPendingWork()) {
    return 1;
  }
  ReleaseRemoteMouseButtons();
  std::lock_guard lock(mouse_controller_mutex_);
  if (mouse_controller_) {
    touch_.Cancel(mouse_controller_);
    mouse_controller_->Destroy();
    touch_ = {};
    delete mouse_controller_;
    mouse_controller_ = nullptr;
  }
  return 0;
}

int SessionDeviceManager::StartKeyboardCapturer() {
#ifndef __APPLE__
  captured_keyboard_inputs_.Clear();
#endif
#if defined(_WIN32) || defined(__OHOS__) || defined(__APPLE__)
  next_keyboard_capture_retry_ =
      std::chrono::steady_clock::now() + kKeyboardCaptureRetryDelay;
#endif

#ifdef _WIN32
  if (!owner_.config_center_->IsGlobalKeyboardHookEnabled()) {
    owner_.keyboard_capturer_uses_window_events_ = true;
    return 0;
  }
#endif
#ifdef __APPLE__
  if (!owner_.EnsureMacAccessibilityPermission()) {
    owner_.keyboard_capturer_uses_window_events_ = true;
    return 0;
  }
#endif

#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  if (auto* capture = dynamic_cast<PlatformKeyboardCapturer*>(keyboard_capturer_))
    capture->SetExpectedFocus(xwayland_keyboard_window_);
  if (owner_.keyboard_.UsesWaylandWindow() ||
      (IsWaylandSession() && !xwayland_keyboard_window_)) {
    owner_.keyboard_capturer_uses_window_events_ = true;
    LOG_INFO("Using Slint window keyboard events in the Wayland session");
    return 0;
  }
#endif

  if (!keyboard_capturer_) {
    owner_.keyboard_capturer_uses_window_events_ = true;
    LOG_WARN(
        "keyboard capturer is nullptr, falling back to Slint keyboard events");
    return 0;
  }

  keyboard_capturer_->SetLocalImeEnabled(
      local_ime_enabled_.load(std::memory_order_relaxed));
  keyboard_capturer_->SetLocalImeComposing(
      local_ime_composing_.load(std::memory_order_relaxed));
  keyboard_capturer_->SetLocalFullscreenCallback([](void* context) {
    static_cast<SessionDeviceManager*>(context)->RequestFullscreenToggle();
  });
  const int hook_ret = keyboard_capturer_->Hook(
      [](int key_code, bool is_down, uint32_t scan_code, bool extended,
         void *user_ptr) {
        if (user_ptr) {
          auto *devices = static_cast<SessionDeviceManager *>(user_ptr);
          // Native hooks only enqueue; forwarding and logging stay off the
          // hook thread so they cannot trigger LowLevelHooksTimeout.
          if (devices->captured_keyboard_inputs_.Push({key_code, is_down, scan_code, extended}) &&
              devices->keyboard_wakeup_) devices->keyboard_wakeup_();
        }
      },
      this);
  if (hook_ret != 0) {
    keyboard_capturer_->Unhook();
    owner_.keyboard_capturer_uses_window_events_ = true;
    LOG_WARN(
        "Start keyboard capturer failed, falling back to Slint keyboard events");
  } else {
    // The native backend now owns the physical modifier edges. Its queued
    // presses must follow the release of any Shift inferred from window input.
    owner_.keyboard_capturer_uses_window_events_ = false;
    owner_.keyboard_.ReleaseInferredWindowShift();
#ifdef __APPLE__
    MonitorMacWindowKeys();
#endif
    LOG_INFO("Start keyboard capturer with native input");
  }
  return 0;
}

int SessionDeviceManager::StopKeyboardCapturer() {
  owner_.keyboard_capturer_is_started_ = false;
#ifdef __APPLE__
  window_key_monitor_.reset();
  owner_.keyboard_.SetMacRelayTarget({});
  DrainCapturedKeyboardInput();
#endif
  local_ime_composing_.store(false, std::memory_order_relaxed);
  if (keyboard_capturer_) {
    keyboard_capturer_->SetLocalImeComposing(false);
    keyboard_capturer_->Unhook();
  }
  // A shortcut queued by the previous window must not toggle its successor.
  fullscreen_toggles_.store(0);
  captured_keyboard_inputs_.Clear();
  if (owner_.keyboard_capturer_uses_window_events_) {
    owner_.keyboard_capturer_uses_window_events_ = false;
    LOG_INFO("Stop keyboard capturer with Slint keyboard backend");
    return 0;
  }

  if (keyboard_capturer_) {
    LOG_INFO("Stop keyboard capturer");
  }
  return 0;
}

bool SessionDeviceManager::AcquireAudioSubsystem() {
#ifdef __OHOS__
  return true;
#else
  std::lock_guard<std::mutex> lock(audio_subsystem_mutex_);
  if (audio_subsystem_refcount_ == 0) {
    const bool already_init =
        (SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) != 0;
    if (!already_init) {
      if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        LOG_ERROR("Failed to initialize SDL audio subsystem: {}",
                  SDL_GetError());
        return false;
      }
      audio_subsystem_owned_ = true;
      LOG_INFO("SDL audio subsystem initialized on demand");
    } else {
      audio_subsystem_owned_ = false;
    }
  }
  ++audio_subsystem_refcount_;
  return true;
#endif
}

void SessionDeviceManager::ReleaseAudioSubsystem() {
#ifndef __OHOS__
  std::lock_guard<std::mutex> lock(audio_subsystem_mutex_);
  if (audio_subsystem_refcount_ == 0) {
    return;
  }
  --audio_subsystem_refcount_;
  if (audio_subsystem_refcount_ == 0 && audio_subsystem_owned_) {
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    audio_subsystem_owned_ = false;
    LOG_INFO("SDL audio subsystem released");
  }
#endif
}

int SessionDeviceManager::InitializeAudioOutput() {
  if (output_device_) return 0;
  const auto now = std::chrono::steady_clock::now();
  if (now < next_audio_output_retry_) return -1;
  // A missing/unavailable playback device must not be reopened for every frame.
  next_audio_output_retry_ = now + std::chrono::seconds(1);

  if (!audio_output_holds_subsystem_) {
    if (!AcquireAudioSubsystem()) {
      return -1;
    }
    audio_output_holds_subsystem_ = true;
  }

  SDL_AudioSpec desired_out{};
  desired_out.freq = PeerAudioStream::kSampleRate;
  desired_out.format = SDL_AUDIO_S16;
  desired_out.channels = PeerAudioStream::kChannels;

#if defined(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES) && !defined(__OHOS__)
  // Lower the SDL audio device period from the 1024-frame (21.3 ms) default
  // unless explicitly overridden via environment/hint.
  // On macOS CoreAudio (fallback path when native AudioUnit is unavailable),
  // SDL 3.2.26 allocates numAudioBuffers = ceil(15/ms)*2 when ms < 15:
  // 384 frames (8.0 ms @ 48 kHz) keeps AudioQueue at 32 ms (4 x 8 ms).
  // On Windows/Linux, 240 frames (5 ms @ 48 kHz) divides evenly into 10 ms
  // Opus frames and substantially reduces WASAPI/PipeWire playback buffering.
#if defined(__APPLE__)
  constexpr const char* kPreferredAudioSampleFrames = "384";
#else
  constexpr const char* kPreferredAudioSampleFrames = "240";
#endif
  if (!SDL_GetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES)) {
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, kPreferredAudioSampleFrames);
  }
#endif

  output_audio_channels_ = PeerAudioStream::kChannels;
  output_device_ = SDL_OpenAudioDevice(
      SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_out);
  if (!output_device_) {
    LOG_WARN("Failed to open 2ch stereo audio output ({}); retrying with 1ch mono fallback",
             SDL_GetError());
    desired_out.channels = 1;
    output_audio_channels_ = 1;
    output_device_ = SDL_OpenAudioDevice(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_out);
  }
  if (!output_device_) {
    // Capture and playback share SDL's audio subsystem. Retry playback on
    // its own schedule without invalidating an active recording stream.
    LOG_ERROR("Failed to open output stream: {}", SDL_GetError());
    if (audio_output_holds_subsystem_) {
      audio_output_holds_subsystem_ = false;
      ReleaseAudioSubsystem();
    }
    return -1;
  }

  SDL_AudioSpec obtained_out{};
  int obtained_frames = 0;
  sdl_output_latency_us_ = 10'000;
  if (SDL_GetAudioDeviceFormat(output_device_, &obtained_out, &obtained_frames)) {
    if (obtained_out.channels == 1) {
      output_audio_channels_ = 1;
    }
    if (obtained_out.freq > 0 && obtained_frames > 0) {
      const double period_ms =
          static_cast<double>(obtained_frames) * 1000.0 / obtained_out.freq;
#if defined(__APPLE__)
      const int buffers =
          period_ms < 15.0 ? static_cast<int>(std::ceil(15.0 / period_ms)) * 2 : 3;
#else
      const int buffers = 2;
#endif
      sdl_output_latency_us_ = std::clamp<int64_t>(
          static_cast<int64_t>(std::llround(period_ms * buffers * 1000.0)),
          4'000, 120'000);
    }
    LOG_INFO("Audio output opened: freq={} device_channels={} stream_channels={} sample_frames={} est_latency_us={}",
             obtained_out.freq, obtained_out.channels, output_audio_channels_,
             obtained_frames, sdl_output_latency_us_);
  }

  if (!SDL_ResumeAudioDevice(output_device_)) {
    LOG_ERROR("Failed to resume output device: {}", SDL_GetError());
    DestroyAudioOutput();
    return -1;
  }
  next_audio_output_retry_ = {};
  return 0;
}

int SessionDeviceManager::DestroyAudioOutput() {
  output_streams_.clear();
  if (output_device_) {
    SDL_CloseAudioDevice(output_device_);
    output_device_ = 0;
  }
  if (audio_output_holds_subsystem_) {
    audio_output_holds_subsystem_ = false;
    ReleaseAudioSubsystem();
  }
  return 0;
}

void SessionDeviceManager::ClearVideoTiming(const std::string& remote_id) {
  if (remote_id.empty()) return;
  std::lock_guard lock(av_sync_mutex_);
  video_timings_.erase(remote_id);
}

void SessionDeviceManager::ClearAudio(const std::string& remote_id) {
  ClearVideoTiming(remote_id);
  const auto found = output_streams_.find(remote_id);
  if (found == output_streams_.end()) return;
  output_streams_.erase(found);
  // An open SDL playback device can keep the Windows audio driver active even
  // without queued samples. Release it when no peer needs playback anymore.
  if (output_streams_.empty()) DestroyAudioOutput();
}

void SessionDeviceManager::ObserveVideoTiming(const std::string& remote_id,
                                              int64_t captured_us,
                                              int64_t present_us,
                                              int64_t observed_us) {
  if (remote_id.empty() || captured_us <= 0 || present_us <= captured_us) return;
  const int64_t obs = observed_us > 0 ? observed_us : present_us;
  std::lock_guard lock(av_sync_mutex_);
  video_timings_[remote_id] = {captured_us, present_us, obs};
}

void SessionDeviceManager::PushAudio(const std::string& remote_id,
                                     const char *data, size_t size,
                                     int64_t audio_captured_us,
                                     int64_t local_now_us) {
  if (!data || !size || size % PeerAudioStream::kSampleFrameBytes ||
      owner_.unattended_host_) return;

  PeerAudioStream::VideoTimingSnapshot video_timing{};
  const PeerAudioStream::VideoTimingSnapshot* video_timing_ptr = nullptr;
  {
    std::lock_guard lock(av_sync_mutex_);
    const auto vit = video_timings_.find(remote_id);
    if (vit != video_timings_.end()) {
      video_timing = vit->second;
      video_timing_ptr = &video_timing;
    }
  }

  auto [it, inserted] = output_streams_.try_emplace(remote_id);
  if (inserted) {
#ifdef __APPLE__
    if (!it->second.OpenNative()) {
      LOG_WARN("macOS AudioUnit init failed for {}; falling back to SDL3",
               remote_id);
      if (InitializeAudioOutput() != 0 ||
          !it->second.Open(output_device_, sdl_output_latency_us_,
                           output_audio_channels_)) {
        LOG_ERROR("Failed to open peer audio stream: {}", SDL_GetError());
        ClearAudio(remote_id);
        return;
      }
    }
#else
    if (InitializeAudioOutput() != 0 ||
        !it->second.Open(output_device_, sdl_output_latency_us_,
                         output_audio_channels_)) {
      LOG_ERROR("Failed to open peer audio stream: {}", SDL_GetError());
      ClearAudio(remote_id);
      return;
    }
#endif
  }

  if (!it->second.Push(data, size, audio_captured_us, local_now_us,
                       video_timing_ptr)) {
#ifdef __APPLE__
    if (it->second.IsUsingNativeOutput()) {
      LOG_WARN("macOS AudioUnit failed at runtime for {}; falling back to SDL3",
               remote_id);
      it->second.CloseNative();
      if (InitializeAudioOutput() == 0 &&
          it->second.Open(output_device_, sdl_output_latency_us_,
                          output_audio_channels_) &&
          it->second.Push(data, size, audio_captured_us, local_now_us,
                          video_timing_ptr)) {
        return;
      }
    }
#endif
    LOG_ERROR("Failed to queue peer audio: {}", SDL_GetError());
    ClearAudio(remote_id);
  }
}

void SessionDeviceManager::RefreshIdleDisplays() {
  bool recreate_peer = false;
  size_t display_count = 0;
  std::shared_lock admission(owner_.connection_status_mutex_, std::defer_lock);
  const auto accept = [&](size_t count) {
#ifdef _WIN32
    if (owner_.has_endpoint_routes_ || owner_.id_router_.HasGuiSessions()) return false;
#endif
    if (owner_.lan_ && owner_.lan_->HasIncomingSession()) return false;
    if (owner_.extended_display_.HasAnyHostDisplay()) return false;
    admission.lock();
    if (!owner_.connection_status_.empty()) return false;
    {
      std::lock_guard lock(owner_.controller_trust_mutex_);
      if (!owner_.controller_trust_.empty()) return false;
    }
    display_count = count;
    // Cloud peers negotiate their registered streams when a viewer joins.
    // Retire only the listening peer, before a new callback can enter.
    recreate_peer = owner_.peer_ && count != registered_display_stream_count_.load();
    return !recreate_peer || owner_.peer_events_->StopAcceptingIfIdle();
  };
  if (!screen_capturer_) {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_lightweight_display_probe_) return;
    next_lightweight_display_probe_ = now + std::chrono::seconds(2);
    auto displays = QueryOsDisplaysLightweight();
    if (displays.empty() || displays == display_info_list() ||
        !accept(displays.size())) {
      return;
    }
    SetDisplayInfoList(std::move(displays));
    registered_display_stream_count_ = display_count;
    owner_.selected_display_ = 0;
    admission.unlock();
    if (recreate_peer) owner_.CloseConnectionPeer();
    return;
  }
  if (!screen_capturer_->RefreshIdleDisplays(accept)) return;
  SyncDisplayInfo();
  registered_display_stream_count_ = display_count;
  owner_.selected_display_ = 0;
  admission.unlock();
  if (recreate_peer) owner_.CloseConnectionPeer();
}

void SessionDeviceManager::UpdateSpeakerCaptureOptions(const std::vector<std::string>& controllers) {
  SpeakerCaptureController::Options options;
  const bool remote_force_mute =
      !controllers.empty() && owner_.RemoteForceMuteLocalAudio();
  options.mute_local_output =
      !owner_.unattended_host_ && SpeakerCapturer::SupportsMutedOutput() &&
      (remote_force_mute ||
       (owner_.EffectiveMuteLocalAudio() &&
        owner_.preview_subscriptions_.WantsAudio(controllers)));
#ifdef _WIN32
  options.capture_all_outputs = owner_.config_center_->IsCaptureAllAudioOutputsEnabled();
#endif
  speaker_capture_.SetOptions(options);
}

void SessionDeviceManager::UpdateInteractions(bool window_shortcut_in_progress,
                                              bool gallery_keyboard_active) {
#if defined(__linux__) && !defined(__OHOS__)
  uint64_t newest_epoch;
  auto controllers = owner_.ConnectedControllers(&newest_epoch);
#else
  auto controllers = owner_.ConnectedControllers();
#endif
#ifdef __APPLE__
  mac_keyboard_source_.Refresh(!controllers.empty());
#endif
  std::vector<std::string> all_interactive;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    for (const auto& id : controllers) {
      if (!owner_.privacy_sessions_.IsNoScreenOnly(id) &&
          !owner_.privacy_sessions_.IsExtendedDisplayOnly(id) &&
          !owner_.extended_display_.SuppressesDesktopVideo(id))
        all_interactive.push_back(id);
    }
  }
  // The interactive frontend also captures audio for mirrored Windows sessions.
  UpdateSpeakerCaptureOptions(all_interactive);
  if (!owner_.unattended_host_) {
    if (all_interactive.empty()) {
      StopIdleSpeakerCapturer();
    } else if (owner_.DisplayResolutionsReadyForCapture()) {
      const bool remote_force_mute = owner_.RemoteForceMuteLocalAudio();
      bool start_speaker = remote_force_mute && !speaker_capture_.IsRunning();
      bool all_subscribed = true;
      {
        std::lock_guard lock(capture_demand_->mutex);
        for (const auto& id : all_interactive) {
          const auto sub = owner_.preview_subscriptions_.Get(id);
          if (!sub) all_subscribed = false;
          auto entry = capture_demand_->controllers.find(id);
          if (entry != capture_demand_->controllers.end() && !entry->second.speaker_started) {
            entry->second.speaker_started = true;
            if (!sub || sub->audio) start_speaker = true;
          }
        }
      }
      if (start_speaker) {
        StartSpeakerCapturer();
      } else if (all_subscribed && !remote_force_mute &&
                 !owner_.preview_subscriptions_.WantsAudio(all_interactive)) {
        StopSpeakerCapturer();
      }
    }
  }
  if (owner_.managed_host_frontend_) {
    // The Windows service owns capture for mirrored (non-LAN) controllers.
    std::erase_if(controllers, [this](const auto& id) { return owner_.UsesHostMirror(id); });
  }
  std::vector<std::string> local_interactive;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    for (const auto& id : controllers) {
      if (!owner_.privacy_sessions_.IsNoScreenOnly(id) &&
          !owner_.privacy_sessions_.IsExtendedDisplayOnly(id) &&
          !owner_.extended_display_.SuppressesDesktopVideo(id))
        local_interactive.push_back(id);
    }
  }
  const bool extended_display_active =
      owner_.extended_display_.HasAnyActiveHostSession();
  const bool wants_video =
      !local_interactive.empty() && owner_.preview_subscriptions_.WantsVideo(local_interactive);
  bool capture_needed =
      !local_interactive.empty() && (wants_video || owner_.privacy_.Requested());
  bool defer_display = false;
#ifdef _WIN32
  // Keep the system awake, but only wake the virtual output once the guard
  // has isolated it. A failed or declined activation ends the wait as well.
  defer_display = capture_needed && owner_.WaitingForPrivacyDisplay() &&
                  GetWindowsPrivacyOutputState() != PrivacyOutputState::isolated &&
                  !IsWindowsPrivacyHardwareDisplayOffActive();
#endif
  bool viewer_active = false;
  {
    std::shared_lock lock(owner_.remote_sessions_mutex_);
    viewer_active = std::any_of(
        owner_.remote_sessions_.begin(), owner_.remote_sessions_.end(),
        [](const auto& entry) {
          const auto& session = entry.second;
          return session && !session->closing_ &&
                 (session->connection_status_ == MiniRtcConnectionConnecting ||
                  session->connection_status_ == MiniRtcConnectionConnected);
        });
  }
  // The persistent Windows host owns the idle policy. Its frontend still
  // handles the display and system requests for locally captured LAN sessions.
  screen_sharing_power_.Update(
      capture_needed || extended_display_active,
      owner_.managed_host_frontend_
          ? KeepAwakeMode::off
          : owner_.config_center_->GetKeepAwakeMode(),
      defer_display,
      capture_needed || extended_display_active || viewer_active ||
          !controllers.empty());

  // Restore the previous session's modes and apply the new controller's saved
  // selections before starting capture or allowing an early input return.
  owner_.HandleDisplayResolutionChanges();
#ifdef _WIN32
  // A worker can have started draining before the UI sees a disconnect.
  // Consume its future even if another controller has already reconnected.
  if (owner_.screen_capturer_is_started_ && !capture_stop_pending_) {
    if (auto* windows = dynamic_cast<ScreenCapturerWin*>(screen_capturer_))
      capture_stop_pending_ = !windows->Running();
  }
  if (owner_.screen_capturer_is_started_ && !capture_stop_pending_ &&
      cursor_capture_dirty_.load(std::memory_order_relaxed)) {
    if (auto* windows = dynamic_cast<ScreenCapturerWin*>(screen_capturer_)) {
      cursor_capture_dirty_.store(false, std::memory_order_relaxed);
      windows->SetCursorCapture(ShouldCaptureCursor());
    }
  }
#endif
  const int capture_rate =
      owner_.preview_subscriptions_.CaptureFrameRate(local_interactive);
  // Decide on the device thread from the current controllers. Never hold
  // the connection lock across Stop(): the last frame callback also takes it.
#ifdef __APPLE__
  if (screen_capturer_) {
    headless_display_.Update(owner_.config_center_->IsAutoVirtualDisplay(),
                             capture_needed || owner_.screen_capturer_is_started_, capture_rate);
  }
#endif
  bool allow_capture_start = true;
#if defined(__linux__) && !defined(__OHOS__)
  const bool share_was_ended = WaylandShareEnded();
  auto* linux_capture = static_cast<ScreenCapturerLinux*>(screen_capturer_);
  if (owner_.screen_capturer_is_started_ && linux_capture &&
      linux_capture->WaylandWorkerExited()) {
    if (!TryDetachEndedWaylandPointer()) return;
    StopScreenCapturer();
    SyncDisplayInfo();
    owner_.privacy_.IdleCaptureStopped();
    wayland_share_ended_ = true;
    LOG_WARN("Wayland screen sharing ended; reconnect to request sharing again");
  }
  // A closed or denied portal must not open another consent dialog on each
  // tick. Drain input's reference to the old session before a new admission.
  allow_capture_start = !WaylandShareEnded() ||
      (newest_epoch > wayland_failed_epoch_ && !owner_.mouse_controller_is_started_);
  // Preserve a running Wayland portal across reconnects.
  capture_needed = capture_needed || (owner_.screen_capturer_is_started_ &&
      linux_capture && linux_capture->UsesWaylandPortal());
#endif
  if (screen_capturer_) {
    const bool capture_444_supported =
        screen_capturer_->SupportsTrueColor444Capture();
    capture_444_supported_.store(capture_444_supported,
                                 std::memory_order_release);
    const bool want_444 =
        desired_true_color_444_.load(std::memory_order_relaxed) &&
        capture_444_supported;
    if (want_444 != last_synced_true_color_444_) {
      const bool ok = screen_capturer_->SetTrueColor444Enabled(want_444);
      if (want_444 && !ok) {
        last_synced_true_color_444_ = false;
        capture_444_supported_.store(false, std::memory_order_release);
        owner_.MarkHostTrueColor444StateDirty();
        LOG_WARN("Screen capturer does not support 4:4:4 capture; keeping 4:2:0");
      } else {
        last_synced_true_color_444_ = want_444;
        LOG_INFO("Screen capturer 4:4:4 capture {}",
                 want_444 ? "enabled" : "disabled");
        RequestDesktopKeyframe();
      }
    }
    if (capture_444_supported != last_observed_capture_444_supported_) {
      last_observed_capture_444_supported_ = capture_444_supported;
      owner_.MarkHostTrueColor444StateDirty();
    }
  }
  if (screen_capturer_ && capture_needed) {
    capture_frame_rate_.store(capture_rate, std::memory_order_relaxed);
    screen_capturer_->SetCaptureFrameRate(capture_rate);
  }
  if (capture_needed && allow_capture_start && !owner_.screen_capturer_is_started_) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= next_capture_start_retry_ &&
        owner_.DisplayResolutionsReadyForCapture()) {
      next_capture_start_retry_ = now + std::chrono::seconds(1);
      if (StartScreenCapturer() == 0) {
        owner_.screen_capturer_is_started_ = true;
        wayland_share_ended_ = false;
        next_capture_start_retry_ = {};
      }
    }
  } else if ((!capture_needed || capture_stop_pending_) && owner_.screen_capturer_is_started_) {
    if (StopScreenCapturer() == 0) owner_.privacy_.IdleCaptureStopped();
  }
  if (!capture_needed && !owner_.screen_capturer_is_started_)
    RefreshIdleDisplays();
  if (!capture_needed) next_capture_start_retry_ = {};
  capture_method_.store(
      owner_.screen_capturer_is_started_ && !capture_stop_pending_ && screen_capturer_
          ? screen_capturer_->CaptureMethod() : "");
  owner_.TickHostTrueColor444State();

#if defined(__linux__) && !defined(__OHOS__)
  if (share_was_ended != WaylandShareEnded()) {
    for (const auto& id : controllers)
      if (owner_.IsAuthorizedController(id)) owner_.AnnounceHostCapabilities(id);
  }
  if (owner_.screen_capturer_is_started_) {
    // StartScreenCapturer can create the backend on this tick.
    static_cast<ScreenCapturerLinux*>(screen_capturer_)->SetVideoWanted(wants_video);
  }
#endif

  UpdateDisplayCaptures();
  owner_.remote_app_.TickHost();
  owner_.extended_display_.TickHost();

#if defined(__linux__) && !defined(__OHOS__)
  // Use the same admission snapshot as capture. A late disconnect callback
  // can otherwise clear the mouse request after another controller connected.
  const bool want_mouse = !local_interactive.empty() && !WaylandShareEnded() &&
                          owner_.DisplayResolutionsReadyForCapture();
#else
  const bool extended_wants_input =
      owner_.extended_display_.AnyHostSessionAllowsInput();
  owner_.start_mouse_controller_ =
      !local_interactive.empty() || extended_wants_input;
  const bool want_mouse =
      owner_.start_mouse_controller_ &&
      (extended_wants_input || owner_.DisplayResolutionsReadyForCapture());
#endif
  if (want_mouse && !owner_.mouse_controller_is_started_) {
    if (StartMouseController() == 0) {
      owner_.mouse_controller_is_started_ = true;
    }
  } else if (!want_mouse &&
             owner_.mouse_controller_is_started_) {
    if (StopMouseController() == 0) owner_.mouse_controller_is_started_ = false;
  }

  // Some hosts grant input permission asynchronously. Only query the OS
  // while serving a controller and avoid probing on every GUI tick.
  const auto now = std::chrono::steady_clock::now();
  if (!owner_.mouse_controller_is_started_) {
    native_touch_available_ = false;
    next_touch_probe_ = {};
  } else if (!controllers.empty() && now >= next_touch_probe_) {
    // An input worker can be inside a native injection call. Keep pumping
    // disconnects and retry this optional probe on the next tick.
    std::unique_lock lock(mouse_controller_mutex_, std::try_to_lock);
    if (lock) {
      next_touch_probe_ = now + std::chrono::seconds(1);
      const bool available = mouse_controller_ && mouse_controller_->SupportsNativeTouch();
      const bool wayland_pointer = mouse_controller_ && mouse_controller_->UsesWaylandPointer();
      if (!available) touch_.Cancel(mouse_controller_);
      lock.unlock();
      const bool touch_changed = native_touch_available_.exchange(available) != available;
      const bool backend_changed = uses_wayland_pointer_.exchange(wayland_pointer) != wayland_pointer;
      if (touch_changed || backend_changed) {
        for (const auto& peer : controllers)
          if (owner_.IsAuthorizedController(peer)) owner_.AnnounceHostCapabilities(peer);
      }
    }
  }

#ifdef _WIN32
  // Sample readiness before syncing: the cached list may still describe the
  // physical output even though the capture thread already saw the IDD frame.
  const bool publish_display = owner_.display_publication_pending_ &&
                               !owner_.WaitingForPrivacyDisplay();
#endif
  if (owner_.screen_capturer_is_started_ && !capture_stop_pending_ &&
      screen_capturer_ && SyncDisplayInfo()) {
#if defined(_WIN32) || defined(__OHOS__) || defined(__linux__)
    std::unique_lock captures_lock(display_captures_mutex_, std::try_to_lock);
    const int active_display = captures_lock ? screen_capturer_->GetCurrentMonitorIndex() : -1;
    const auto displays = display_info_list();
    if (active_display >= 0 &&
        active_display < static_cast<int>(displays.size())) {
      FollowPrimaryDisplay(active_display);
#ifdef _WIN32
      if (displays[active_display].width <= 0 ||
          displays[active_display].height <= 0)
        ReleaseRemoteMouseButtons();
#endif
    }
#endif
  }

#ifdef _WIN32
  if (owner_.mouse_controller_is_started_ && !controllers.empty()) {
    std::unique_lock lock(mouse_controller_mutex_, std::try_to_lock);
    if (lock && mouse_controller_) touch_.RefreshStationaryContacts(*mouse_controller_, now);
  }
  if (publish_display) {
    capture_restart_pending_ = true;
    owner_.display_publication_pending_ = false;
    if (!controllers.empty()) {
      LOG_INFO("Privacy: resuming desktop video and display geometry");
      for (const auto& id : controllers)
        owner_.AnnounceHostCapabilities(id);
    }
  }
#endif
  const bool input_blocked = owner_.privacy_.Snapshot().input_blocked;
  const bool stream_keyboard_active = owner_.start_keyboard_capturer_ &&
      owner_.focus_on_stream_window_ && !input_blocked;
#ifdef __APPLE__
  UpdateMacRelayTarget(stream_keyboard_active || gallery_keyboard_active);
  if (!controllers.empty()) owner_.SyncMacKeyboardInput(controllers);
#endif
  if (stream_keyboard_active) {
    // Keep repeats and releases with the window handler that saw the press.
    bool can_start_hook = !window_shortcut_in_progress;
#ifdef _WIN32
    const bool use_hook = owner_.config_center_->IsGlobalKeyboardHookEnabled();
    if (owner_.keyboard_capturer_is_started_ && !owner_.keyboard_capturer_uses_window_events_ &&
        !use_hook) {
      StopKeyboardCapturer();
      owner_.keyboard_.ForceReleasePressedKeys();
    }
    // Keep the window backend while disabled and until its last key-up.
    if (owner_.keyboard_capturer_uses_window_events_ &&
        (!use_hook || owner_.keyboard_.HasPressedKeys())) can_start_hook = false;
#endif
#if defined(_WIN32) || defined(__APPLE__)
    // Slint can receive the first press between gaining focus and this tick.
    if (!owner_.keyboard_capturer_is_started_ && owner_.keyboard_.HasPressedKeys())
      can_start_hook = false;
#endif
#if defined(_WIN32) || defined(__OHOS__) || defined(__APPLE__)
    if (can_start_hook && owner_.keyboard_capturer_is_started_ &&
        owner_.keyboard_capturer_uses_window_events_ && keyboard_capturer_ &&
        now >= next_keyboard_capture_retry_ && keyboard_capturer_->ShouldRetryHook()) {
#ifdef __APPLE__
      // Keep the window backend until its last key-up and a successful install.
      if (owner_.mac_accessibility_permission_granted_ && !owner_.keyboard_.HasPressedKeys()) {
        StartKeyboardCapturer();
      }
#else
      // A transient installation failure or stalled hook must not leave
      // system shortcuts in the window-event fallback until focus changes.
      StopKeyboardCapturer();
      owner_.keyboard_.ForceReleasePressedKeys();
#endif
    }
#endif
    if (can_start_hook && !owner_.keyboard_capturer_is_started_ &&
        StartKeyboardCapturer() == 0) {
      owner_.keyboard_capturer_is_started_ = true;
    }
    if (owner_.keyboard_capturer_is_started_) {
      if (!owner_.keyboard_capturer_uses_window_events_ &&
          (!keyboard_capturer_ || !keyboard_capturer_->IsHookActive())) {
        StopKeyboardCapturer();
        owner_.keyboard_.ForceReleasePressedKeys();
        owner_.keyboard_capturer_uses_window_events_ = true;
        owner_.keyboard_capturer_is_started_ = true;
#if defined(_WIN32) || defined(__OHOS__) || defined(__APPLE__)
        next_keyboard_capture_retry_ =
            std::chrono::steady_clock::now() + kKeyboardCaptureRetryDelay;
#endif
        LOG_WARN("Native keyboard capture stopped; using Slint keyboard events");
      }
    }
#ifdef __APPLE__
    if (auto* capture = dynamic_cast<PlatformKeyboardCapturer*>(keyboard_capturer_))
      capture->FlushPendingCapsLock(now);
    // A held window key may delay installation of the native hook.
    DrainCapturedKeyboardInput();
#else
    if (owner_.keyboard_capturer_is_started_) DrainCapturedKeyboardInput();
#endif
    // Window input remains active while a held key delays the first hook.
    if (owner_.keyboard_capturer_is_started_ || !can_start_hook)
      owner_.keyboard_.SendHeartbeat(false);
  } else if (owner_.keyboard_capturer_is_started_) {
    StopKeyboardCapturer();
    owner_.keyboard_.ForceReleasePressedKeys();
  }

#ifdef __APPLE__
  if (!stream_keyboard_active) DrainCapturedKeyboardInput();
#endif
  if (gallery_keyboard_active && !input_blocked) owner_.keyboard_.SendHeartbeat(false);
  owner_.keyboard_.CheckRemoteTimeouts();
}

#ifdef __APPLE__
void SessionDeviceManager::UpdateMacRelayTarget(bool active) {
  // DeskHub takes local keys from its window, but relayed keys already carry
  // their original codes and can be sent without starting a native hook.
  std::string relay_target;
  if (active && !owner_.privacy_.Snapshot().input_blocked &&
      owner_.gallery_group_control_id_.empty()) {
    const auto target = owner_.FindRemoteSession(owner_.controlled_remote_id_);
    if (target && !target->view_only_ && target->control_mouse_ && !target->closing_ && target->peer_ &&
        target->connection_status_ ==
            MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
      std::lock_guard lock(target->remote_version_mutex_);
      if (target->remote_platform_ == HostPlatform::Windows)
        relay_target = owner_.controlled_remote_id_;
    }
  }
  owner_.keyboard_.SetMacRelayTarget(relay_target);
}
#endif

void SessionDeviceManager::DrainCapturedKeyboardInput() {
#ifdef _WIN32
  if (auto* capture = dynamic_cast<PlatformKeyboardCapturer*>(keyboard_capturer_);
      capture && capture->IsHookActive())
    capture->DrainPendingInput();
#endif
  const auto inputs = captured_keyboard_inputs_.Drain();
  const bool input_blocked = owner_.privacy_.Snapshot().input_blocked;
  if (inputs.resync) {
    if (input_blocked) return;
    LOG_WARN("Captured keyboard queue overflow; reconciling pressed keys");
    owner_.keyboard_.RecoverCapturedState(inputs);
    return;
  }
  for (const auto& event : inputs.events) {
    if (input_blocked && !(event.key.preserve_metadata && !event.key.is_down)) continue;
    owner_.keyboard_.SendCapturedEvent(event);
  }
}

bool SessionDeviceManager::SupportsTextInput() const {
  return keyboard_capturer_ && keyboard_capturer_->SupportsTextInput();
}

void SessionDeviceManager::SetLocalImeEnabled(bool enabled) {
  local_ime_enabled_.store(enabled, std::memory_order_relaxed);
  if (!enabled) {
    local_ime_composing_.store(false, std::memory_order_relaxed);
  }
  if (keyboard_capturer_) {
    keyboard_capturer_->SetLocalImeEnabled(enabled);
  }
}

void SessionDeviceManager::SetLocalImeComposing(bool composing) {
  const bool effective =
      composing && local_ime_enabled_.load(std::memory_order_relaxed);
  local_ime_composing_.store(effective, std::memory_order_relaxed);
  if (keyboard_capturer_) {
    keyboard_capturer_->SetLocalImeComposing(effective);
  }
}

bool SessionDeviceManager::SendTextCommand(const std::string& text,
                                          const TextInputContext& context) {
  return keyboard_capturer_ && keyboard_capturer_->SendTextCommand(text, context) == 0;
}

bool SessionDeviceManager::SendKeyboardCommand(int key_code, bool is_down,
                                               uint32_t scan_code,
                                               bool extended) {
  return keyboard_capturer_ && keyboard_capturer_->SendKeyboardCommand(
                                   key_code, is_down, scan_code, extended) == 0;
}

#ifdef __APPLE__
bool SessionDeviceManager::SendMacKeyboardCommand(const KeyboardKey& key, bool down,
                                                  uint64_t modifiers) {
  auto* capture = dynamic_cast<PlatformKeyboardCapturer*>(keyboard_capturer_);
  return capture && capture->SendKeyWithModifiers(key, down, modifiers) == 0;
}
#endif

bool SessionDeviceManager::ReleaseTouch(const std::string& id) {
  std::lock_guard lock(mouse_controller_mutex_);
  return !touch_.OwnedBy(id) || touch_.Cancel(mouse_controller_);
}

InputOutcome SessionDeviceManager::ApplyTouch(const std::string& id,
                                              const RemoteAction& action, int display) {
  std::lock_guard lock(mouse_controller_mutex_);
  if (action.contacts.empty())
    return !touch_.OwnedBy(id) || touch_.Cancel(mouse_controller_)
               ? InputOutcome::applied : InputOutcome::failed;
  if (!mouse_controller_ || !native_touch_available_ ||
      (action.contacts.front().pen && !SupportsNativePen()) || display != action.touch_display) return InputOutcome::ignored;
  const auto displays = display_info_list();
  if (display < 0 || size_t(display) >= displays.size() ||
      displays[display].width <= 0 || displays[display].height <= 0) return InputOutcome::ignored;
  return touch_.Apply(*mouse_controller_, id, displays[display], action.contacts);
}

InputOutcome SessionDeviceManager::ApplyTouchOnDisplay(
    const std::string& id, const RemoteAction& action,
    const DisplayInfo& display) {
  std::lock_guard lock(mouse_controller_mutex_);
  if (action.contacts.empty())
    return !touch_.OwnedBy(id) || touch_.Cancel(mouse_controller_)
               ? InputOutcome::applied : InputOutcome::failed;
  if (!mouse_controller_ || !native_touch_available_ ||
      (action.contacts.front().pen && !SupportsNativePen()) ||
      display.width <= 0 || display.height <= 0) {
    return InputOutcome::ignored;
  }
  return touch_.Apply(*mouse_controller_, id, display, action.contacts);
}

bool SessionDeviceManager::SendMouseCommand(const RemoteAction &action,
                                           int selected_display,
                                           uint64_t modifier_flags) {
  std::lock_guard lock(mouse_controller_mutex_);
  if (mouse_controller_) {
    return mouse_controller_->SendMouseCommand(action, selected_display, modifier_flags) == 0;
  }
  return false;
}

int SessionDeviceManager::SwitchDisplay(const std::string& remote_id, int display_id) {
  if (!screen_capturer_ || display_id < 0 ||
      size_t(display_id) >= registered_display_stream_count_.load()) return -1;
  std::unique_lock captures_lock(display_captures_mutex_);
  const int primary = owner_.selected_display_.load();
  uint64_t epoch;
  bool separate_cursor;
  bool shared = false;
  {
    std::shared_lock lock(owner_.connection_status_mutex_);
    const auto it = owner_.controller_displays_.find(remote_id);
    if (it == owner_.controller_displays_.end()) return -1;
    if (it->second.main_slot == display_id) return 0;
    separate_cursor = it->second.separate_main_cursor;
    epoch = owner_.controller_connection_epochs_.at(remote_id);
    for (const auto& [id, sub] : owner_.controller_displays_) {
      if (id != remote_id && sub.Wants(primary) && !owner_.UsesHostMirror(id)) {
        shared = true;
        break;
      }
    }
  }
  if (!ReleaseTouch(remote_id)) return -1;
  // Starting or draining a backend may wait for a frame callback. Never
  // hold the connection lock while doing so, or commit to a reconnected ID.
  if (display_id != primary) {
    if (shared) {
      if (!PrepareIndependentDisplay(display_id, separate_cursor)) return -1;
    } else if (SwitchPrimaryDisplay(display_id) != 0) {
      return -1;
    }
  }
  {
    std::unique_lock lock(owner_.connection_status_mutex_);
    const auto it = owner_.controller_connection_epochs_.find(remote_id);
    if (it == owner_.controller_connection_epochs_.end() || it->second != epoch) return -1;
    owner_.controller_displays_.at(remote_id).main_slot = display_id;
  }
  captures_lock.unlock();
  // Rejoining an already-running stream does not change its capture source.
  const auto stream = MakeDisplayStreamId(display_id);
  owner_.WithController(remote_id, [&](MiniRtcPeerPtr* peer, const std::string&) {
    return MiniRtcRequestVideoKeyFrame(peer, stream.c_str());
  });
  return 0;
}

int SessionDeviceManager::SwitchPrimaryDisplay(int slot) {
  // DXGI permits one duplication of an output per process.
  std::erase_if(display_captures_, [slot](const auto& item) { return item.first.slot == slot; });
  if (screen_capturer_->SwitchTo(slot) != 0) return -1;
  owner_.selected_display_ = slot;
  SyncDisplayInfo();
  return 0;
}

void SessionDeviceManager::FollowPrimaryDisplay(int slot) {
  // A backend fallback (e.g. hot unplug) or a last-disconnect reset can
  // change the physical capture without a controller requesting a switch.
  if (owner_.selected_display_ == slot) return;
  std::unique_lock lock(owner_.connection_status_mutex_);
  const int previous = owner_.selected_display_.exchange(slot);
  for (auto& [id, sub] : owner_.controller_displays_)
    if (sub.main_slot == previous) sub.main_slot = slot;
}

InputOutcome SessionDeviceManager::ResetToInitialDisplay() {
  if (!screen_capturer_) {
    return InputOutcome::ignored;
  }
  std::lock_guard lock(display_captures_mutex_);
  std::erase_if(display_captures_, [](const auto& item) { return item.first.slot == 0; });
  const int ret = screen_capturer_->ResetToInitialMonitor();
  if (ret != 0) {
    LOG_WARN("Reset to initial display failed, ret={}", ret);
    return InputOutcome::failed;
  }
  // Capture backends start at display 0. Reset the input mapping as well so
  // the next connection cannot show that display while controlling another.
  FollowPrimaryDisplay(0);
  SyncDisplayInfo();
  return InputOutcome::applied;
}

std::vector<DisplayInfo> SessionDeviceManager::display_info_list() const {
  std::lock_guard<std::mutex> lock(display_info_mutex_);
  return display_info_list_;
}

std::vector<HostDisplay> SessionDeviceManager::host_display_list() const {
  const auto snapshot = display_info_list();
  std::vector<HostDisplay> displays;
  displays.reserve(snapshot.size());
  for (const auto &display : snapshot) {
#ifdef _WIN32
    // Use the same live, name-checked physical bounds as input mapping while
    // DXGI is rebuilding duplication. Keep the negotiated capture slot order.
    if (const auto bounds = GetWindowsInputDisplayBounds(display)) {
      displays.push_back({display.name, int(bounds->left), int(bounds->top),
                          int(bounds->right), int(bounds->bottom)});
      continue;
    }
#endif
    displays.push_back({display.name, display.left, display.top, display.right,
                        display.bottom});
  }
  return displays;
}

bool SessionDeviceManager::SupportsTrueColor444Capture() const {
  return !owner_.stopping_ &&
         capture_444_supported_.load(std::memory_order_acquire);
}

bool SessionDeviceManager::RefreshTrueColor444CaptureSupport() {
  const bool supported =
      !owner_.stopping_ && screen_capturer_ != nullptr &&
      screen_capturer_->SupportsTrueColor444Capture();
  capture_444_supported_.store(supported, std::memory_order_release);
  return supported;
}

bool SessionDeviceManager::IsTrueColor444CaptureActive() const {
  return !owner_.stopping_ && screen_capturer_ != nullptr &&
         screen_capturer_->SupportsTrueColor444Capture() &&
         screen_capturer_->IsTrueColor444Enabled();
}

void SessionDeviceManager::DestroyDevices() {
  {
    std::lock_guard lock(av_sync_mutex_);
    video_timings_.clear();
  }
  owner_.extended_display_.Shutdown();
  owner_.remote_app_.Shutdown();
  {
    std::lock_guard lock(display_captures_mutex_);
    for (auto& [_, capture] : display_captures_)
      if (capture.capturer) capture.capturer->Destroy();
    display_captures_.clear();
  }
  capture_method_.store("");
  wayland_share_ended_ = false;
  capture_stop_pending_ = false;
  owner_.screen_capturer_is_started_ = false;
  screen_sharing_power_.Reset();
  DestroyAudioOutput();
  speaker_capture_.Shutdown();
  StopMouseController(true);
  if (screen_capturer_) {
    screen_capturer_->SetTrueColor444Enabled(false);
    screen_capturer_->ClearAdaptiveVirtualDisplay();
    screen_capturer_->Destroy();
    delete screen_capturer_;
    screen_capturer_ = nullptr;
  }
  capture_444_supported_.store(false, std::memory_order_release);
  last_observed_capture_444_supported_ = false;
  last_synced_true_color_444_ = false;
#ifdef __APPLE__
  headless_display_.Release();
  window_key_monitor_.reset();
#endif
  if (keyboard_capturer_) {
    delete keyboard_capturer_;
    keyboard_capturer_ = nullptr;
  }
}

void SessionDeviceManager::DestroyFactories() {
  delete screen_capturer_factory_;
  screen_capturer_factory_ = nullptr;
  delete device_controller_factory_;
  device_controller_factory_ = nullptr;
}

} // namespace crossdesk
