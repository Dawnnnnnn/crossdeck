#include <SDL3/SDL_timer.h>

#include "runtime/peer_event_handler.h"

#include <app_version.h>
#include <bounded_json.h>
#include <display_stream_id.h>
#include <remote_action.h>
#include <remote_app_protocol.h>
#include <stream_names.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "device_controller.h"
#include "file_transfer.h"
#include "localization.h"
#include "filesystem_utf8.h"
#include "platform.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"
#include "screen_capturer.h"
#include "web_clipboard_protocol.h"
#ifdef __OHOS__
#include "platform/harmony/input/system_shortcuts.h"
#endif

#if _WIN32
#include "desktop_transition_policy.h"
#include "platform/windows/input/windows_input_injector.h"
#include "interactive_desktop.h"
#include "platform/windows/input/absolute_mouse_coordinates.h"
#include "service_host.h"
#endif

namespace crossdesk {

namespace {
#if _WIN32
constexpr uint32_t kSecureDesktopInputLogIntervalMs = 2000;

bool BuildAbsoluteMousePosition(const std::vector<DisplayInfo>& displays,
                                int display_index, float normalized_x,
                                float normalized_y, POINT& point) {
  if (display_index < 0 || display_index >= static_cast<int>(displays.size()) ||
      !std::isfinite(normalized_x) || !std::isfinite(normalized_y))
    return false;

  const auto bounds = GetWindowsInputDisplayBounds(displays[display_index]);
  if (!bounds) return false;
  point.x = MouseDisplayCoordinate(normalized_x, bounds->left, bounds->right - bounds->left);
  point.y = MouseDisplayCoordinate(normalized_y, bounds->top, bounds->bottom - bounds->top);
  return true;
}

void LogSecureDesktopInputBlocked(uint32_t *last_tick, const char *side,
                                  const char *stage) {
  if (last_tick == nullptr) {
    return;
  }

  const uint32_t now = static_cast<uint32_t>(SDL_GetTicks());
  if (*last_tick != 0 && now - *last_tick < kSecureDesktopInputLogIntervalMs) {
    return;
  }

  *last_tick = now;
  LOG_WARN("{} secure-desktop input blocked, stage={}, normal SendInput path "
           "cannot drive the Windows password UI",
           side != nullptr ? side : "unknown", stage != nullptr ? stage : "");
}

#endif

} // namespace

bool PeerEventHandler::QueueEarlyData(const char* data, size_t size,
                                      const char* label, size_t label_size) {
  if (!direct_bound_) return false;
  auto session = direct_.lock();
  if (!session || session->closing || session->failed) return true;
  std::lock_guard lock(early_data_mutex_);
  if (session->authorized) return false;
  // Keep bounded reliable metadata until the manager commits Connected. Mouse,
  // keyboard, clipboard, files and tunnel frames never enter this pre-auth queue.
  const std::string_view channel(label, label_size);
  if (channel == kTunnelStream || channel == kShellStream ||
      channel != owner_.control_data_label_)
    return true;
  // A display mode list can exceed the per-frame limit. Keep the total queue
  // bounded and only allow that exception for HostInfo.
  if (early_data_.size() >= 16 || size > 65536 - early_data_bytes_ ||
      (size > 8192 && GuiRuntime::ParseLargeHostInfo(data, size).is_null())) {
    session->failed = true;
    return true;
  }
  early_data_bytes_ += size;
  early_data_.emplace_back(data, size);
  return true;
}
void PeerEventHandler::FlushEarlyData() {
  std::vector<std::string> queued;
  {
    std::lock_guard lock(early_data_mutex_);
    queued.swap(early_data_);
    early_data_bytes_ = 0;
  }
  const auto session = direct_.lock();
  if (!session || !session->DataAllowed()) return;
  const auto& label = owner_.control_data_label_;
  for (const auto& data : queued)
    OnReceiveDataBuffer(data.data(), data.size(), session->remote_id.data(),
                        session->remote_id.size(), label.data(), label.size(),
                        this);
}

void PeerEventHandler::OnReceiveDataBuffer(
    const char *data, size_t size, const char *user_id, size_t user_id_size,
    const char *src_id, size_t src_id_size, void *user_data) {
  auto *handler = static_cast<PeerEventHandler *>(user_data);
  if (!handler) return;
  auto callback = handler->EnterCallback();
  if (!callback || handler->QueueEarlyData(data, size, src_id, src_id_size) ||
      !handler->DataAllowed())
    return;
  GuiRuntime* runtime = &handler->owner_;

  std::string source_id = std::string(src_id, src_id_size);
  const auto remote_id = handler->ConnectionKey(user_id, user_id_size);
  if (source_id == runtime->control_data_label_ &&
      runtime->HandleDeviceTrustMessage(remote_id, handler, data, size)) return;
  const auto viewer = runtime->FindRemoteSession(remote_id);
  if (viewer && viewer->peer_events_.get() != handler) return;
  if (viewer && size) viewer->stream_liveness_.Received();
#ifdef _WIN32
  if (!viewer && IsFilePayload(source_id, data, size))
    runtime->CountEndpointPayload(remote_id, handler->endpoint_epoch_, false, false, size);
#endif
  if (!viewer) {
    const bool trusted = runtime->TrustedControllerAllowed(remote_id);
#ifdef _WIN32
    if (runtime->unattended_host_ &&
        runtime->ForwardUserSessionData(remote_id, source_id, data, size, trusted)) return;
#endif
    if (!trusted) return;
  }
  if (source_id == kTunnelStream) {
    if (viewer) {
      if (!viewer->closing_.load() && !viewer->view_only_.load() &&
          viewer->connection_established_.load(std::memory_order_acquire)) {
        runtime->port_forward_.OnClientFrame(remote_id, data, size);
      }
    } else if (!runtime->UsesHostMirror(remote_id) &&
               runtime->IsAuthorizedController(remote_id)) {
      runtime->port_forward_.OnHostFrame(remote_id, data, size);
    }
    return;
  }
  if (source_id == kShellStream) {
    if (!viewer && !runtime->UsesHostMirror(remote_id) &&
        runtime->IsAuthorizedController(remote_id)) {
      if (runtime->config_center_) {
        runtime->shell_runtime_.SetHostPolicy(
            ShellRuntime::ModeFromInt(
                runtime->config_center_->GetRemoteShellMode()),
            /*close_active_when_disabled=*/true);
      }
      runtime->shell_runtime_.OnHostFrame(remote_id, data, size);
    }
    return;
  }
  // The service-owned host runs as SYSTEM. Do not expose filesystem or
  // clipboard operations in that security context.
  if (runtime->unattended_host_ &&
      (source_id == runtime->file_label_ ||
       source_id == runtime->file_feedback_label_ ||
       source_id == runtime->clipboard_label_ ||
       source_id == kClipboardFilesStream ||
       source_id == web_clipboard::kStream))
    return;
  // MiniRTC reports the browser's reliable control channel as data-stream.
  if ((source_id == runtime->control_data_label_ || source_id == kWebControlStream) &&
      runtime->transfers_.HandleBrowser(data, size, handler, remote_id)) return;
  if (source_id == web_clipboard::kStream) {
    runtime->clipboard_.ReceiveWeb(
        data, size, remote_id, handler);
    return;
  }
  if (source_id == kClipboardFilesStream) {
    runtime->clipboard_.ReceiveFiles(data, size, remote_id, handler);
    return;
  }
  if (source_id == runtime->file_label_) {
    runtime->transfers_.Receive(data, size, handler, remote_id);
    return;
  } else if (source_id == runtime->clipboard_label_) {
    runtime->clipboard_.ReceiveNativeText(data, size, remote_id, *handler, viewer);
    return;
  } else if (source_id == runtime->file_feedback_label_) {
    runtime->transfers_.HandleAck(data, size, handler, remote_id);
    return;
  }

  const std::string wire_id = handler->WireId(remote_id);
  MiniRtcPeerPtr* bound_peer =
      handler->BoundPeer(runtime->peer_);
  std::string json_str(data, size);
  if (viewer && source_id == viewer->control_data_label_ &&
      json_str.find("\"automation_result\"") != std::string::npos) {
    const auto reply = WithinJsonDepth(json_str)
                           ? nlohmann::json::parse(json_str, nullptr, false)
                           : nlohmann::json{};
    if (reply.is_object() && reply.value("type", nlohmann::json{}) == "automation_result") {
      const auto id = reply.find("id");
      if (reply.value("version", nlohmann::json{}) == 1 && id != reply.end() &&
          id->is_number_unsigned() && id->get<uint64_t>() <= INT64_MAX) {
        const auto result = reply.find("result");
        const bool applied = reply.value("ok", nlohmann::json{}) == true && result != reply.end() &&
            result->is_object() && result->value("state", nlohmann::json{}) == "applied";
        viewer->legacy_display_input_.Acknowledge(id->get<int64_t>(), applied);
      }
      return;
    }
  }
  if (json_str.find("\"automation\"") != std::string::npos) {
    const auto request = WithinJsonDepth(json_str)
                             ? nlohmann::json::parse(json_str, nullptr, false)
                             : nlohmann::json{};
    if (request.is_object() && request.value("type", nlohmann::json{}) == "automation") {
      if (source_id == runtime->control_data_label_ && runtime->IsAuthorizedController(remote_id))
        runtime->HandleAutomation(remote_id, request);
      return;
    }
  }
  const auto preview_json =
      json_str.find("\"deskhub_preview") != std::string::npos &&
              WithinJsonDepth(json_str)
          ? nlohmann::json::parse(json_str, nullptr, false)
          : nlohmann::json{};
  if (preview_json.is_object() &&
      preview_json.value("type", nlohmann::json{}) == "deskhub_preview") {
    if (source_id != runtime->control_data_label_ ||
        !runtime->IsAuthorizedController(remote_id))
      return;
    const auto subscription = PreviewSubscription::Parse(preview_json);
    if (!subscription) return;
    if (runtime->UsesHostMirror(remote_id)) {
      runtime->preview_subscriptions_.Set(remote_id, *subscription);
      if (subscription->audio) runtime->devices_.StartSpeakerCapturer();
      return;  // The persistent host has already applied/acknowledged this.
    }
    const auto previous = runtime->preview_subscriptions_.Get(remote_id);
    bool accepted = subscription->frame_rate <= 60 || ScreenCapturer::kSupportsHighFrameRate;
    // Apply encoder quality to this controller only; other controllers retain
    // their own demand. MiniRTC owns per-peer video/audio pause state.
    if (accepted && (!previous || subscription->IsNewerThan(*previous))) {
      if (subscription->fps > 0)
        accepted = MiniRtcUpdateVideoSettings(
                       bound_peer, wire_id.data(), wire_id.size(),
                       static_cast<MiniRtcVideoQuality>(subscription->quality),
                       subscription->fps == 15 ? 15 : subscription->frame_rate,
                       static_cast<MiniRtcVideoDegradationPreference>(
                           subscription->EncoderPreference())) == 0;
      if (accepted && (!previous || previous->max_bitrate_bps.value_or(0) !=
                                       subscription->max_bitrate_bps.value_or(0)))
        accepted = MiniRtcUpdateVideoBitrateLimit(
                       bound_peer, wire_id.data(), wire_id.size(),
                       subscription->max_bitrate_bps.value_or(0)) == 0;
      // Rebalancing bandwidth alone must not force every device to send a
      // keyframe. The pause API requests its own keyframes on resume.
      if (accepted && (!previous || previous->width != subscription->width ||
                       previous->height != subscription->height))
        accepted = MiniRtcUpdateVideoResolution(bound_peer, wire_id.data(),
                                         wire_id.size(), subscription->width,
                                         subscription->height) == 0;
      if (accepted)
        accepted =
            MiniRtcSetVideoSendPaused(bound_peer, wire_id.data(), wire_id.size(),
                               subscription->fps == 0) == 0;
      if (accepted)
        accepted =
            MiniRtcSetAudioSendPaused(bound_peer, wire_id.data(), wire_id.size(),
                               !subscription->audio) == 0;
      if (accepted && subscription->audio)
        runtime->devices_.StartSpeakerCapturer();
    }
    if (accepted) runtime->preview_subscriptions_.Set(remote_id, *subscription);
    const auto reply = nlohmann::json{
        {"type", "deskhub_preview_status"},
        {"version", subscription->version},
        {"request_id", subscription->request_id},
        {"accepted",
         accepted}}.dump();
    PeerSendReliableDataFrameToPeer(bound_peer, reply.data(), reply.size(),
                                runtime->control_data_label_.c_str(),
                                wire_id.data(), wire_id.size());
    return;
  }
  if (preview_json.is_object() &&
      preview_json.value("type", nlohmann::json{}) ==
          "deskhub_preview_status") {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_) {
      try {
        if ((preview_json.at("version") == 1 ||
             preview_json.at("version") == 2) &&
            preview_json.at("request_id").is_number_unsigned() &&
            preview_json.at("request_id").get<uint64_t>() > 0 &&
            preview_json.at("request_id").get<uint64_t>() <= UINT32_MAX &&
            preview_json.at("accepted").is_boolean()) {
          std::lock_guard lock(props->video_settings_mutex_);
          if (props->preview_subscription_supported_)
            props->confirmed_frame_rate_.PreviewReply(
                preview_json.at("request_id").get<uint32_t>(),
                preview_json.at("accepted").get<bool>());
        }
      } catch (...) {
      }
    }
    return;
  }
  if (IsRemoteAppJsonPayload(json_str)) {
    if (viewer) {
      if (source_id == viewer->control_data_label_) {
        runtime->remote_app_.HandleHostMessage(remote_id, json_str);
      }
    } else if (source_id == runtime->control_data_label_ ||
               source_id == kWebControlStream) {
      runtime->remote_app_.HandleControllerMessage(remote_id, handler, json_str);
    }
    return;
  }
  RemoteAction remote_action{};
  if (!remote_action.from_json(json_str)) {
    if (remote_action.type == ControlType::cursor_image)
      LOG_WARN("Invalid cursor image packet");
    else
      LOG_ERROR("Failed to parse RemoteAction JSON payload");
    return;
  }

  if (remote_action.type == ControlType::disconnect_lock_request) {
    if (!viewer && source_id == runtime->control_data_label_)
      runtime->QueueDisconnectLock(remote_id, handler, remote_action.lock_request_id);
    return;
  }
  if (remote_action.type == ControlType::disconnect_lock_result) {
    if (viewer && source_id == viewer->control_data_label_) {
      std::lock_guard lock(viewer->remote_version_mutex_);
      viewer->disconnect_lock_request_.Complete(remote_action.lock_request_id, remote_action.lock_accepted);
    }
    return;
  }

  if (remote_action.type == ControlType::display_windows) {
    if (viewer || source_id != runtime->control_data_label_ ||
        !runtime->IsAuthorizedController(remote_id) ||
        !runtime->devices_.SupportsDisplayWindows()) return;
    std::unique_lock lock(runtime->connection_status_mutex_);
    auto it = runtime->controller_displays_.find(remote_id);
    if (it == runtime->controller_displays_.end()) return;
    it->second.windows = std::move(remote_action.window_displays);
#ifdef _WIN32
    it->second.separate_window_cursor = it->second.separate_main_cursor;
#else
    it->second.separate_window_cursor = remote_action.separate_display_cursor;
#endif
    return;
  }
  if (remote_action.type == ControlType::microphone_request) {
    if (!viewer && source_id == runtime->control_data_label_) {
      runtime->QueueMicrophoneRequest(remote_id, handler,
                                      remote_action.microphone);
    }
    return;
  }
  if (remote_action.type == ControlType::microphone_status) {
    if (viewer && source_id == viewer->control_data_label_) {
      std::lock_guard lock(viewer->microphone_reply_mutex_);
      if (viewer->microphone_request_id_ == remote_action.microphone.request_id)
        viewer->microphone_reply_ = remote_action.microphone.state;
    }
    return;
  }

  if (remote_action.type == ControlType::display_resolution_status) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_ && !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionConnected) {
      std::lock_guard lock(props->display_resolution_mutex_);
      auto& state = props->display_resolution_;
      const auto& change = remote_action.resolution_change;
      if (!state.Matches(change)) {
        LOG_WARN("Display resolution: ignoring stale reply request={} slot={}",
                 change.request_id, change.display_id);
        return;
      }
      const auto confirmed = state.Complete(change, std::move(remote_action.display_resolutions));
      const auto* actual = FindResolutionDisplay(state.displays, change);
      LOG_INFO("Display resolution: reply request={} slot={} requested={}x{} accepted={} "
               "present={} current={}x{} pending={}", change.request_id, change.display_id,
               change.resolution.width, change.resolution.height, change.accepted, actual != nullptr,
               actual ? actual->current.width : 0, actual ? actual->current.height : 0, state.pending);
      if (confirmed && !runtime->remote_display_settings_.RememberResolution(
                           props->device_preference_key_, *confirmed))
        LOG_WARN("Could not save remote display resolution");
    }
    return;
  }
  if (remote_action.type == ControlType::display_resolution) {
    if (source_id == runtime->control_data_label_ || source_id == kWebControlStream)
      runtime->QueueDisplayResolutionChange(remote_id, handler, remote_action.resolution_change);
    return;
  }
  if (remote_action.type == ControlType::auto_match_resolution_command) {
    if (!viewer && (source_id == runtime->control_data_label_ ||
                    source_id == kWebControlStream)) {
      runtime->QueueAutoMatchResolutionCommand(remote_id, handler,
                                               remote_action.amr);
    }
    return;
  }
  if (remote_action.type == ControlType::auto_match_resolution_status) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_ && !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionConnected) {
      bool privacy_known_active = false;
      {
        std::lock_guard privacy_lock(props->privacy_status_mutex_);
        if (props->privacy_status_received_) {
          const auto st = props->privacy_status_.state;
          privacy_known_active =
              props->privacy_status_.physical_displays_off ||
              st == PrivacyState::on || st == PrivacyState::starting ||
              st == PrivacyState::stopping;
        }
      }
      std::lock_guard lock(props->display_resolution_mutex_);
      const auto& status = remote_action.amrs;
      if (status.request_id != 0 &&
          props->auto_match_resolution_request_id_ != 0 &&
          status.request_id != props->auto_match_resolution_request_id_) {
        return;
      }
      props->auto_match_resolution_pending_ = false;
      props->auto_match_resolution_request_tick_ = 0;
      props->auto_match_resolution_active_ = status.active;
      props->auto_match_resolution_mode_ = status.mode;
      props->auto_match_resolution_failed_ = status.failed;
      props->auto_match_resolution_reason_.assign(
          status.reason, strnlen(status.reason, sizeof(status.reason)));
      if (status.active && !status.failed) {
        props->auto_match_resolution_retry_.OnSucceeded();
      } else if (status.failed) {
        props->auto_match_resolution_retry_.OnFailure(
            props->auto_match_resolution_reason_,
            props->auto_match_resolution_host_info_gen_,
            privacy_known_active, SDL_GetTicks());
      }
      LOG_INFO("Auto-match resolution status: request={} supported={} active={} mode={} applied={}x{} failed={} reason={}",
               status.request_id, status.supported, status.active,
               static_cast<int>(status.mode), status.applied_width,
               status.applied_height, status.failed, status.reason);
    }
    return;
  }
  if (remote_action.type == ControlType::display_dpi_command) {
    if (!viewer && (source_id == runtime->control_data_label_ ||
                    source_id == kWebControlStream)) {
      runtime->QueueDisplayDpiCommand(remote_id, handler,
                                      remote_action.display_dpi_cmd);
    }
    return;
  }
  if (remote_action.type == ControlType::display_dpi_status) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_ && !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionConnected) {
      std::lock_guard lock(props->display_resolution_mutex_);
      const auto& st = remote_action.display_dpi_st;
      auto& entry = props->remote_dpi_by_display_[st.display_id];
      if (st.request_id != 0 && entry.pending_request_id != 0 &&
          st.request_id != entry.pending_request_id) {
        return;
      }
      entry.display_id = st.display_id;
      entry.display_key = st.display_key;
      entry.supported = st.supported;
      entry.current_dpi_percent = st.current_dpi_percent;
      entry.recommended_dpi_percent = st.recommended_dpi_percent;
      entry.supported_dpi_scales = st.supported_dpi_scales;
      if (st.request_id != 0 && st.request_id == entry.pending_request_id) {
        entry.pending_request_id = 0;
        entry.pending_request_tick = 0;
        entry.failed = st.failed || !st.accepted;
        entry.reason = st.reason;
      } else if (st.request_id == 0) {
        entry.failed = false;
        entry.reason = st.reason;
      }
      if (st.supported) props->remote_dpi_supported_ = true;
      LOG_INFO("Display DPI status: slot={} supported={} current={}% rec={}% scales={} req={} accepted={} failed={} reason={}",
               st.display_id, st.supported, st.current_dpi_percent,
               st.recommended_dpi_percent, st.supported_dpi_scales.size(),
               st.request_id, st.accepted, st.failed, st.reason);
    }
    return;
  }
  if (remote_action.type == ControlType::remote_update_command) {
    if (!viewer && source_id == runtime->control_data_label_) {
      runtime->QueueRemoteUpdateCommand(remote_id, handler,
                                        remote_action.remote_update_cmd);
    }
    return;
  }
  if (remote_action.type == ControlType::remote_update_status) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_ && !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionConnected) {
      const auto& st = remote_action.remote_update_st;
      bool try_legacy_retry = false;
      {
        std::lock_guard lock(props->remote_update_mutex_);
        if (st.request_id != 0 && props->active_remote_update_request_id_ != 0 &&
            st.request_id != props->active_remote_update_request_id_) {
          return;
        }
        if (props->remote_update_only_.load() &&
            st.stage == RemoteUpdateStage::failed &&
            st.reason == "unauthorized_session" &&
            !props->remote_update_legacy_downgraded_.load(
                std::memory_order_acquire)) {
          try_legacy_retry = true;
        }
      }
      if (try_legacy_retry &&
          runtime->RetryHeadlessRemoteUpdateAfterUnauthorized(props)) {
        LOG_INFO("Retrying headless remote update after implicit legacy "
                 "downgrade: remote={}",
                 remote_id);
        return;
      }
      std::lock_guard lock(props->remote_update_mutex_);
      if (st.request_id != 0 && props->active_remote_update_request_id_ != 0 &&
          st.request_id != props->active_remote_update_request_id_) {
        return;
      }
      props->remote_update_stage_ = st.stage;
      if (!st.latest_version.empty()) {
        props->remote_update_latest_version_ = st.latest_version;
      }
      props->remote_update_download_percent_ = st.download_percent;
      props->remote_update_estimated_restart_seconds_ =
          st.estimated_restart_seconds;
      props->remote_update_silent_capable_ =
          props->remote_update_silent_capable_ || st.silent_capable;
      props->remote_update_requires_local_auth_ = st.requires_local_auth;
      props->remote_update_reason_ = st.reason;
      if (st.stage == RemoteUpdateStage::restarting) {
        props->remote_update_restarting_pending_ = true;
      }
      LOG_INFO("Remote update status: stage={} req={} latest={} pct={} restart_s={} silent={} auth={} reason={}",
               RemoteUpdateStageName(st.stage), st.request_id, st.latest_version,
               st.download_percent, st.estimated_restart_seconds,
               st.silent_capable, st.requires_local_auth, st.reason);
    }
    return;
  }
  if (remote_action.type == ControlType::gamepad_state) {
    if (!viewer &&
        (source_id == runtime->data_label_ ||
         source_id == runtime->control_data_label_ ||
         source_id == runtime->mouse_label_ ||
         source_id == runtime->keyboard_label_ ||
         source_id == kWebControlStream)) {
      runtime->HandleGamepadState(remote_id, remote_action.gamepad);
    }
    return;
  }
  if (remote_action.type == ControlType::gamepad_rumble) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props &&
        (source_id == props->control_data_label_ ||
         source_id == props->data_label_) &&
        !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionConnected &&
        ValidGamepadRumble(remote_action.rumble)) {
      std::lock_guard lock(props->gamepad_mutex_);
      props->pending_gamepad_rumbles_[remote_action.rumble.slot] =
          remote_action.rumble;
    }
    return;
  }
  if (remote_action.type == ControlType::gamepad_host_status) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_ && !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionConnected &&
        ValidGamepadHostStatus(remote_action.gamepad_status)) {
      std::lock_guard lock(props->gamepad_mutex_);
      const auto& st = remote_action.gamepad_status;
      props->remote_supports_gamepad_ = st.supported;
      if (st.supported && props->remote_gamepad_max_slots_ <= 0) {
        props->remote_gamepad_max_slots_ = static_cast<int>(kMaxGamepadSlots);
      } else if (!st.supported) {
        props->remote_gamepad_max_slots_ = 0;
      }
      props->remote_gamepad_driver_status_ = st.driver_status;
      props->remote_gamepad_active_slots_ = st.active_slots;
      props->remote_gamepad_reason_ = st.reason;
      LOG_INFO("Gamepad host status: supported={} driver_status={} active_slots=0x{:x} reason={}",
               st.supported, st.driver_status, st.active_slots, st.reason);
    }
    return;
  }
  if (remote_action.type == ControlType::extended_display_command) {
    if (!viewer && (source_id == runtime->control_data_label_ ||
                    source_id == kWebControlStream)) {
      runtime->extended_display_.HandleControllerCommand(
          remote_id, handler, remote_action.extended_display_cmd);
    }
    return;
  }
  if (remote_action.type == ControlType::extended_display_status) {
    if (viewer && source_id == viewer->control_data_label_ &&
        !viewer->closing_ &&
        viewer->connection_status_ == MiniRtcConnectionConnected) {
      runtime->extended_display_.HandleHostStatus(
          remote_id, remote_action.extended_display_st);
    }
    return;
  }
  if (remote_action.type == ControlType::video_codec_status) {
    if (auto props = runtime->FindRemoteSession(remote_id);
        props && source_id == props->control_data_label_ &&
        !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionConnected) {
      props->net_traffic_stats_.StoreRemoteVideoStatus(remote_action.vcs);
    }
    return;
  }

  if (remote_action.type == ControlType::video_settings_status) {
    if (auto props = runtime->FindRemoteSession(remote_id)) {
      if (source_id != props->control_data_label_) return;
      std::lock_guard lock(props->video_settings_mutex_);
      if (!props->video_settings_supported_ ||
          (remote_action.vs.frame_rate > 60 && !props->high_frame_rate_supported_) ||
          (remote_action.vs.quality > kLegacyMaxVideoQuality &&
           !props->host_supports_extended_video_quality_)) {
        return;
      }
      const auto id = remote_action.vs.request_id;
      if (static_cast<int32_t>(id - props->initial_video_settings_request_) < 0 ||
          static_cast<int32_t>(id - props->video_settings_.request_id) > 0) return;
      if (remote_action.vs.accepted &&
          (!props->applied_video_settings_.accepted ||
           static_cast<int32_t>(remote_action.vs.request_id -
                                props->applied_video_settings_.request_id) > 0)) {
        props->applied_video_settings_ = remote_action.vs;
        props->confirmed_frame_rate_.SetEncoderRate(remote_action.vs.frame_rate);
        if (id != props->initial_video_settings_request_) {
          props->video_settings_save_failed_ =
              !runtime->remote_display_settings_.RememberVideoSettings(
                  props->device_preference_key_, remote_action.vs);
          if (props->video_settings_save_failed_)
            LOG_WARN("Could not save remote video settings");
        }
      }
      if (remote_action.vs.request_id != props->video_settings_.request_id) return;
      props->video_settings_pending_ = false;
      props->video_settings_failed_ = !remote_action.vs.accepted;
      if (remote_action.vs.accepted) {
        props->video_settings_ = remote_action.vs;
        props->applied_video_settings_ = remote_action.vs;
        props->true_color_444_active_ = remote_action.vs.chroma_444;
        props->true_color_444_fallback_ =
            props->true_color_444_requested_ &&
            props->local_hevc_444_decode_supported_ &&
            props->remote_hevc_444_encode_supported_ &&
            !remote_action.vs.chroma_444;
        props->hdr_10bit_active_ = remote_action.vs.hdr_10bit;
        props->hdr_10bit_reason_ = remote_action.vs.hdr_reason;
        if (remote_action.vs.hdr_10bit) {
          props->hdr_10bit_fallback_ = false;
        } else {
          props->hdr_10bit_fallback_ =
              !props->hdr_10bit_reason_.empty() ||
              (props->hdr_10bit_requested_ &&
               props->local_hdr10_decode_supported_ &&
               props->remote_hdr10_encode_supported_ &&
               props->remote_host_display_hdr_active_);
          if (props->hdr_10bit_reason_ == kHdrReasonHostDisplaySdr) {
            props->remote_host_display_hdr_active_ = false;
          }
          if (!props->hdr_10bit_reason_.empty()) {
            props->hdr_10bit_switched_from_444_ = false;
          }
        }
      } else {
        const auto request_id = props->video_settings_.request_id;
        props->video_settings_ = props->applied_video_settings_;
        props->video_settings_.request_id = request_id;
        props->true_color_444_active_ = props->applied_video_settings_.chroma_444;
        props->hdr_10bit_active_ = props->applied_video_settings_.hdr_10bit;
      }
    }
    return;
  }
  if (remote_action.type == ControlType::video_settings) {
    // Web multiplexes its reliable control actions on a single DataChannel.
    // Accept that transport's source alias while retaining controller admission.
    if ((source_id != runtime->control_data_label_ &&
         source_id != kWebControlStream) ||
        !runtime->IsAuthorizedController(remote_id))
      return;
    const auto& settings = remote_action.vs;
    const auto preview = runtime->preview_subscriptions_.Get(remote_id);
    remote_action.vs.hdr_reason[0] = '\0';
    remote_action.vs.accepted =
        ValidVideoSettings(settings) &&
        (settings.frame_rate <= 60 || ScreenCapturer::kSupportsHighFrameRate) &&
        MiniRtcUpdateVideoSettings(
            bound_peer, wire_id.data(), wire_id.size(),
            static_cast<MiniRtcVideoQuality>(settings.quality),
            preview && preview->fps == 15 ? 15 : settings.frame_rate,
            static_cast<MiniRtcVideoDegradationPreference>(
                settings.preference)) == 0;
    if (remote_action.vs.accepted) {
      runtime->preview_subscriptions_.SetVideoFrameRate(remote_id, settings.frame_rate);
      MiniRtcVideoCapabilities caps{};
      caps.struct_size = sizeof(caps);
      const bool caps_ok = (MiniRtcQueryVideoCapabilities(&caps) == 0);
      const bool host_hdr10_hw_encode =
          caps_ok && (caps.hevc_10bit_hw_encode || caps.av1_10bit_hw_encode);
      const bool host_display_hdr = runtime->QueryHostDisplayHdrActive();
      const bool mirror = runtime->UsesHostMirror(remote_id);

      bool active_444 = false;
      bool active_hdr10 = false;
      bool apply_444_state = false;
      bool retain_444_request = false;
      const char* hdr_reason = nullptr;

      // Double-enforced mutual exclusion on host: HDR 10-bit and 4:4:4 cannot
      // both be enabled in the same request.
      if (settings.hdr_10bit && settings.chroma_444) {
        hdr_reason = kHdrReasonChroma444Conflict;
      }

      if (settings.hdr_10bit && !settings.chroma_444) {
        MiniRtcUpdateVideoChromaFormat(
            bound_peer, wire_id.data(), wire_id.size(), MiniRtcVideoChroma420);
        runtime->SetControllerTrueColor444(remote_id, false);
        if (mirror || !runtime->params_.hardware_acceleration) {
          hdr_reason = !runtime->params_.hardware_acceleration
                           ? kHdrReasonHardwareAccelOff
                           : kHdrReasonCodecUnsupported;
        } else if (!host_hdr10_hw_encode) {
          hdr_reason = kHdrReasonCodecUnsupported;
        } else if (!host_display_hdr) {
          hdr_reason = kHdrReasonHostDisplaySdr;
        } else if (!runtime->SetControllerHdr10Bit(remote_id, true)) {
          hdr_reason = kHdrReasonHostDisplaySdr;
        } else if (MiniRtcUpdateVideoHdrModeForPeer(
                       bound_peer, wire_id.data(), wire_id.size(), true) == 0) {
          active_hdr10 = true;
        } else {
          runtime->SetControllerHdr10Bit(remote_id, false);
          hdr_reason = kHdrReasonEncoderInitFailed;
        }
        if (!active_hdr10) {
          MiniRtcUpdateVideoHdrModeForPeer(
              bound_peer, wire_id.data(), wire_id.size(), false);
          runtime->SetControllerHdr10Bit(remote_id, false);
        }
      } else {
        MiniRtcUpdateVideoHdrModeForPeer(
            bound_peer, wire_id.data(), wire_id.size(), false);
        runtime->SetControllerHdr10Bit(remote_id, false);
        const bool encoder_444_eligible =
            settings.chroma_444 && caps_ok && caps.hevc_444_hw_encode &&
            runtime->params_.hardware_acceleration && !mirror;
        const bool capture_444_supported =
            runtime->devices_.SupportsTrueColor444Capture();
        const bool want_444 = encoder_444_eligible && capture_444_supported;
        if (want_444) {
          active_444 = MiniRtcUpdateVideoChromaFormat(
                           bound_peer, wire_id.data(), wire_id.size(),
                           MiniRtcVideoChroma444) == 0;
        } else {
          MiniRtcUpdateVideoChromaFormat(
              bound_peer, wire_id.data(), wire_id.size(), MiniRtcVideoChroma420);
          if (encoder_444_eligible && !capture_444_supported) {
            LOG_INFO(
                "Video settings: capture backend does not support 4:4:4; "
                "keeping 4:2:0 for controller={}",
                remote_id);
          }
        }
        retain_444_request =
            active_444 || (encoder_444_eligible && !capture_444_supported);
        apply_444_state = true;
      }

      remote_action.vs.chroma_444 = active_444;
      remote_action.vs.hdr_10bit = active_hdr10;
      if (hdr_reason && hdr_reason[0] != '\0') {
        const std::size_t len =
            (std::min)(std::strlen(hdr_reason),
                       sizeof(remote_action.vs.hdr_reason) - 1);
        std::memcpy(remote_action.vs.hdr_reason, hdr_reason, len);
        remote_action.vs.hdr_reason[len] = '\0';
      }
      runtime->RememberHostControllerVideoSettings(remote_id, remote_action.vs);
      if (apply_444_state) {
        runtime->SetControllerTrueColor444(remote_id, active_444,
                                           retain_444_request);
      }
    } else {
      remote_action.vs.chroma_444 = false;
      remote_action.vs.hdr_10bit = false;
    }
    LOG_INFO(
        "Video settings: source={} request={} quality={} fps={} preference={} chroma_444={} hdr_10bit={} hdr_reason={} accepted={}",
        source_id, settings.request_id, settings.quality, settings.frame_rate,
        settings.preference, remote_action.vs.chroma_444,
        remote_action.vs.hdr_10bit, remote_action.vs.hdr_reason,
        remote_action.vs.accepted);
    remote_action.type = ControlType::video_settings_status;
    const auto message = remote_action.to_json();
    PeerSendReliableDataFrameToPeer(bound_peer, message.data(), message.size(),
                                runtime->control_data_label_.c_str(),
                                wire_id.data(), wire_id.size());
    return;
  }
  if (remote_action.type == ControlType::privacy_status) {
    const auto& props = viewer;
    if (!props || source_id != props->control_data_label_) return;
    std::optional<bool> confirmed;
    {
      std::lock_guard lock(props->privacy_status_mutex_);
      if (!props->privacy_status_received_ ||
          static_cast<int32_t>(remote_action.ps.revision - props->privacy_status_.revision) >= 0) {
        if (props->privacy_status_received_ &&
            static_cast<int32_t>(remote_action.ps.local_unlock_revision -
                                 props->privacy_status_.local_unlock_revision) > 0)
          props->privacy_unlock_notice_ = true;
        if (remote_action.ps.state == PrivacyState::on)
          props->privacy_unlock_notice_ = false;
        props->privacy_status_ = remote_action.ps;
        props->privacy_status_received_ = true;
        props->privacy_status_tick_ = SDL_GetTicks();
        if (props->privacy_unlock_notice_ || remote_action.ps.state == PrivacyState::on ||
            remote_action.ps.state == PrivacyState::starting)
          props->privacy_restore_pending_ = false;
        confirmed = props->privacy_request_.Confirm(remote_action.ps, props->privacy_status_tick_);
      }
    }
    if (confirmed && !props->closing_ && props->connection_status_ == MiniRtcConnectionConnected)
      runtime->SaveToolbarPreference(*props, &ToolbarPreferences::privacy_screen, *confirmed);
    return;
  }
  if (remote_action.type == ControlType::privacy_command) {
    if (runtime->unattended_host_) return;
    if (source_id == runtime->control_data_label_)
      runtime->QueuePrivacyCommand(remote_id, remote_action.pc);
    return;
  }
  if (remote_action.type == ControlType::host_audio_command) {
    if (!viewer && (source_id == runtime->control_data_label_ ||
                    source_id == kWebControlStream)) {
      runtime->HandleHostAudioCommand(remote_id, remote_action.hac);
    }
    return;
  }
  if (remote_action.type == ControlType::host_audio_status) {
    if (viewer && source_id == viewer->control_data_label_) {
      std::lock_guard lock(viewer->host_audio_status_mutex_);
      const bool out_of_band_unavailable =
          remote_action.has.revision == 0 && remote_action.has.failed &&
          !remote_action.has.supported;
      const bool accept =
          out_of_band_unavailable || !viewer->host_audio_status_received_ ||
          static_cast<int32_t>(remote_action.has.revision -
                               viewer->host_audio_status_revision_) >= 0;
      if (accept) {
        viewer->host_audio_mute_supported_ = remote_action.has.supported;
        viewer->host_audio_muted_ =
            remote_action.has.supported && remote_action.has.muted;
        viewer->host_audio_mute_failed_ = remote_action.has.failed;
        viewer->host_audio_status_revision_ =
            out_of_band_unavailable ? 0 : remote_action.has.revision;
        viewer->host_audio_status_received_ = !out_of_band_unavailable;
      }
    }
    return;
  }
  if (RemoteInputDispatcher::Accepts(remote_action)) {
    if (!runtime->IsAuthorizedController(remote_id)) return;
    {
      std::shared_lock lock(runtime->connection_status_mutex_);
      if (runtime->privacy_sessions_.IsNoScreenOnly(remote_id)) return;
    }
    if (remote_action.type == ControlType::touch_frame && source_id != runtime->mouse_label_) return;
    if (remote_action.type == ControlType::text_input &&
        source_id != runtime->keyboard_label_) return;
    if (runtime->remote_input_.Push(remote_id, remote_action) ==
        RemoteInputDispatcher::Result::overflow)
      LOG_WARN(
          "Remote input queue overflow: clearing stale input and releasing "
          "keys/buttons");
    return;
  }
  if (remote_action.type == ControlType::audio_capture) {
    if (!runtime->IsAuthorizedController(remote_id)) return;
    {
      std::shared_lock lock(runtime->connection_status_mutex_);
      if (runtime->privacy_sessions_.IsNoScreenOnly(remote_id) ||
          runtime->privacy_sessions_.IsExtendedDisplayOnly(remote_id)) {
        return;
      }
    }
#ifdef _WIN32
    if (runtime->privacy_.Engaged() && !IsWindowsPrivacyDesktopAvailable())
      runtime->privacy_.SuspendForDesktop();
#endif
  }
  if (remote_action.type == ControlType::service_status) {
    if (auto props = runtime->FindRemoteSession(remote_id)) {
      runtime->ApplyRemoteServiceStatus(*props, remote_action.ss);
    }
    return;
  }
  if (remote_action.type == ControlType::screen_lock_status) {
    if (viewer && source_id == viewer->control_data_label_ &&
        !viewer->closing_ &&
        viewer->connection_status_ == MiniRtcConnectionConnected) {
      runtime->ApplyRemoteScreenLockStatus(*viewer, remote_action.screen_lock_st);
    }
    return;
  }

  if (remote_action.type == ControlType::cursor_image) {
    if (!viewer || (source_id != viewer->mouse_label_ &&
                    source_id != kCursorImageStream)) return;
    std::function<void()> refresh;
    {
      std::lock_guard lock(viewer->remote_cursor_state_mutex_);
      const auto id = remote_action.cursor_bitmap.image_id;
      // Repeated references do not change admission order. The sender has no
      // image-cache acknowledgement, so keeping both caches FIFO prevents
      // their eviction order from diverging.
      if (viewer->cursor_images_.Find(id)) return;
      auto bitmap = DecodeCursorImage(remote_action.cursor_bitmap);
      if (!bitmap) LOG_WARN("Failed to decode cursor image: id={}", id);
      if (bitmap && viewer->remote_cursor_state_.image_id == id)
        refresh = viewer->refresh_cursor_image_;
      // Keep failed entries in wire LRU order. A later state referencing one
      // can still display the semantic cursor.
      viewer->cursor_images_.Insert(id, std::move(bitmap));
    }
    if (refresh) refresh();
    return;
  }

  if (remote_action.type == ControlType::cursor_state) {
    const auto& props = viewer;
    if (!props || source_id != props->mouse_label_) return;

    std::function<void()> refresh;
    {
      std::lock_guard lock(props->remote_cursor_state_mutex_);
      const uint32_t previous_seq = props->remote_cursor_state_.seq;
      const bool is_newer =
          !props->remote_cursor_state_received_ ||
          static_cast<int32_t>(remote_action.cs.seq - previous_seq) > 0;
      if (is_newer) {
        const bool changed =
            !props->remote_cursor_state_received_ ||
            props->remote_cursor_state_.visible != remote_action.cs.visible ||
            props->remote_cursor_state_.shape != remote_action.cs.shape ||
            props->remote_cursor_state_.render_mode !=
                remote_action.cs.render_mode ||
            props->remote_cursor_state_.hidden_reason !=
                remote_action.cs.hidden_reason;
        const int merged_remote_app_slot =
            remote_action.remote_app_slot >= 0
                ? remote_action.remote_app_slot
                : (remote_action.cs.position_update
                       ? -1
                       : (props->remote_cursor_state_received_
                              ? props->remote_cursor_remote_app_slot_
                              : -1));
        const bool visual_changed =
            changed ||
            props->remote_cursor_remote_app_slot_ != merged_remote_app_slot ||
            props->remote_cursor_state_.image_id != remote_action.cs.image_id ||
            (remote_action.cs.position_update &&
             (props->remote_cursor_state_.position_valid !=
                  remote_action.cs.position_valid ||
              props->remote_cursor_state_.display_id !=
                  remote_action.cs.display_id ||
              props->remote_cursor_state_.x != remote_action.cs.x ||
              props->remote_cursor_state_.y != remote_action.cs.y));
        CursorState merged = remote_action.cs;
        if (!remote_action.cs.position_update &&
            props->remote_cursor_state_received_) {
          merged.position_valid = props->remote_cursor_state_.position_valid;
          merged.x = props->remote_cursor_state_.x;
          merged.y = props->remote_cursor_state_.y;
          merged.display_id = props->remote_cursor_state_.display_id;
        }
        props->remote_cursor_state_ = merged;
        props->remote_cursor_remote_app_slot_ = merged_remote_app_slot;
        props->remote_cursor_state_received_ = true;
        props->cursor_presentation_.Observe(merged, SDL_GetTicks());
        if (visual_changed) refresh = props->refresh_cursor_image_;
        if (changed) {
          LOG_DEBUG("Received cursor state: seq={}, visible={}, shape={}, "
                    "mode={}, reason={}",
                    remote_action.cs.seq, remote_action.cs.visible,
                    static_cast<int>(remote_action.cs.shape),
                    static_cast<int>(remote_action.cs.render_mode),
                    static_cast<int>(remote_action.cs.hidden_reason));
        }
      }
    }
    if (refresh) refresh();
    return;
  }

  if (remote_action.type == ControlType::host_infomation) {
    if (source_id == runtime->control_data_label_ || source_id == kWebControlStream) {
      // Mobile panels send explicit requests, never a queued desktop copy.
      // HarmonyOS desktop advertises chunked text, unlike the mobile app.
      const auto& info = remote_action.i;
      const bool manual = info.platform == HostPlatform::IOS || info.platform == HostPlatform::Android ||
          (info.platform == HostPlatform::HarmonyOS && !info.supports_chunked_clipboard_text);
      handler->ClipboardText().SetSupport(remote_id, info.supports_chunked_clipboard_text,
                                          info.supports_clipboard_write_ack, manual);
      runtime->transfers_.SetBrowserSupport(handler, remote_id,
          remote_action.i.supports_file_browser, remote_action.i.platform, remote_action.i.supports_file_drag_out);
      runtime->clipboard_.SetFileSupport(remote_id, handler,
          remote_action.i.supports_file_clipboard && remote_action.i.file_clipboard_version == 2,
          info.supports_clipboard_folders,
          info.supports_clipboard_images && info.supports_clipboard_write_ack);
    }
    bool is_client_mode = false;
    std::shared_ptr<GuiRuntime::RemoteSession> props;
    {
      std::shared_lock lock(runtime->remote_sessions_mutex_);
      auto props_it = runtime->remote_sessions_.find(remote_id);
      if (props_it != runtime->remote_sessions_.end()) {
        is_client_mode = true;
        props = props_it->second;
      }
    }

    if (is_client_mode) {
      if (props && source_id == props->control_data_label_) {
        std::lock_guard lock(props->display_resolution_mutex_);
        props->auto_match_resolution_supported_ =
            remote_action.i.supports_auto_match_resolution;
        ++props->auto_match_resolution_host_info_gen_;
        props->remote_dpi_supported_ = remote_action.i.supports_remote_dpi;
        auto& state = props->display_resolution_;
        if (const auto confirmed = state.UpdateDisplays(std::move(remote_action.display_resolutions))) {
          LOG_INFO("Display resolution: request={} confirmed by host information",
                   state.requested.request_id);
          if (!runtime->remote_display_settings_.RememberResolution(props->device_preference_key_, *confirmed))
            LOG_WARN("Could not save remote display resolution");
        }
      }
      if (props && source_id == props->control_data_label_) {
        std::lock_guard lock(props->remote_update_mutex_);
        props->remote_update_supported_ =
            remote_action.i.remote_update_supported;
        props->remote_update_silent_capable_ =
            remote_action.i.remote_update_silent_capable;
        props->remote_update_requires_local_auth_ =
            remote_action.i.remote_update_requires_local_auth;
        props->supports_headless_remote_update_.store(
            remote_action.i.supports_headless_remote_update,
            std::memory_order_release);
        if (remote_action.i.remote_update_current_version[0] != '\0') {
          props->remote_update_current_version_ =
              remote_action.i.remote_update_current_version;
        } else if (IsValidAppVersion(remote_action.i.app_version)) {
          props->remote_update_current_version_ = remote_action.i.app_version;
        }
      }
      if (props && source_id == props->control_data_label_) {
        props->host_supports_extended_display_.store(
            remote_action.i.supports_extended_display,
            std::memory_order_release);
        props->host_extended_display_driver_ready_.store(
            remote_action.i.extended_display_driver_ready,
            std::memory_order_release);
        props->host_extended_display_max_count_.store(
            remote_action.i.extended_display_max_count,
            std::memory_order_release);
      }
      if (props && source_id == props->control_data_label_) {
        std::lock_guard lock(props->gamepad_mutex_);
        props->remote_supports_gamepad_ = remote_action.i.supports_gamepad;
        props->remote_gamepad_max_slots_ =
            (std::max)(0, (std::min)(static_cast<int>(kMaxGamepadSlots),
                                     remote_action.i.gamepad_max_slots));
        props->remote_gamepad_driver_status_ =
            remote_action.i.gamepad_driver_status;
      }
      if (props && source_id == props->control_data_label_) {
        std::lock_guard lock(props->remote_version_mutex_);
        props->remote_host_info_received_ = true;
        props->lock_on_disconnect_ = remote_action.lock_on_disconnect;
        props->other_controllers_connected_ = remote_action.other_controllers_connected;
        props->wayland_share_ended_ = remote_action.i.wayland_share_ended;
        props->display_windows_supported_ = remote_action.i.supports_display_windows;
        props->display_input_supported_ = remote_action.i.supports_display_input;
        props->separate_display_cursor_supported_ = remote_action.i.supports_separate_display_cursor;
        props->display_windows_reported_ = remote_action.i.display_windows_reported;
        props->relative_mouse_supported_ = remote_action.i.supports_relative_mouse;
        props->precise_wheel_supported_ = remote_action.i.supports_precise_wheel;
        props->side_buttons_supported_ = remote_action.i.supports_side_buttons;
        props->port_forward_supported_ = remote_action.i.supports_port_forward;
        props->port_forward_allowed_ =
            remote_action.i.supports_port_forward &&
            remote_action.i.port_forward_allowed;
        props->port_forward_lan_allowed_ =
            remote_action.i.supports_port_forward &&
            remote_action.i.port_forward_allowed &&
            remote_action.i.port_forward_lan_allowed;
        props->port_forward_version_ = remote_action.i.port_forward_version;
        const bool ra_supported =
            remote_action.i.supports_remote_app &&
            remote_action.i.remote_app_version >= 1;
        const bool ra_multi =
            ra_supported && remote_action.i.supports_multi_remote_app &&
            remote_action.i.remote_app_max_slots > 1;
        const int ra_max_slots =
            ra_multi
                ? (std::max)(1, (std::min)(kMaxRemoteAppSlots,
                                           remote_action.i.remote_app_max_slots))
                : 1;
        const bool ra_resize =
            ra_supported && remote_action.i.supports_remote_app_resize;
        props->remote_app_supported_ = ra_supported;
        props->remote_app_protocol_version_ =
            ra_supported ? remote_action.i.remote_app_version : 0;
        props->remote_app_multi_supported_ = ra_multi;
        props->remote_app_max_slots_ = ra_max_slots;
        props->remote_app_resize_supported_ = ra_resize;
        {
          std::lock_guard audio_lock(props->host_audio_status_mutex_);
          props->host_audio_mute_supported_ =
              remote_action.i.supports_remote_host_audio_mute;
          if (!props->host_audio_mute_supported_) {
            props->host_audio_muted_ = false;
            props->host_audio_mute_failed_ = false;
            props->host_audio_status_received_ = false;
            props->host_audio_status_revision_ = 0;
          } else if (!props->host_audio_status_received_) {
            props->host_audio_muted_ = remote_action.i.host_local_audio_muted;
            props->host_audio_mute_failed_ = false;
          }
        }
        const auto platform = remote_action.i.platform;
        auto layout_mode = KeyboardLayoutMode::Physical;
        if (remote_action.i.supports_text_input) {
          layout_mode = KeyboardLayoutMode::PhysicalWithText;
          if (platform == HostPlatform::Linux) layout_mode = KeyboardLayoutMode::Text;
#if defined(__linux__) && !defined(__OHOS__)
          // Sending '?' as text bypasses the Windows IME. Forward Shift+/
          // so the host can choose between full-width and ASCII punctuation.
          if (platform == HostPlatform::Windows) layout_mode = KeyboardLayoutMode::Ime;
#endif
        }
#if defined(_WIN32) || (defined(__linux__) && !defined(__OHOS__))
        if (platform == HostPlatform::MacOS) {
          // Older Macs can advertise text while an IME is already active.
          // Keep ordinary typing keys available to that IME until the host
          // explicitly identifies a plain keyboard layout.
          if (remote_action.prefers_ime_keys.value_or(false))
            layout_mode = KeyboardLayoutMode::Ime;
          else if (remote_action.i.supports_text_input)
            layout_mode = remote_action.prefers_ime_keys.has_value()
                              ? KeyboardLayoutMode::Text
                              : KeyboardLayoutMode::ImeFallback;
        }
#endif
        props->supports_text_input_ = remote_action.i.supports_text_input;
        props->keyboard_layout_mode_ = layout_mode;
        props->microphone_supported_ = remote_action.i.supports_microphone;
        if (props->remote_platform_ != platform) {
          props->remote_platform_ = platform;
          props->LoadKeyboardMapping(*runtime->config_center_);
        }
        props->recent_platform_ = remote_action.i.platform;
        props->remote_app_version_ = IsValidAppVersion(remote_action.i.app_version)
                                        ? remote_action.i.app_version : "";
      }
      if (props && source_id == props->control_data_label_) {
        runtime->remote_app_.NoteHostCapabilities(
            remote_id, props->remote_app_multi_supported_.load(),
            props->remote_app_max_slots_.load(),
            props->remote_app_resize_supported_.load());
      }
      // Negotiate live settings only on the reliable control stream. Old
      // hosts omit this capability and retain their existing video behavior.
      if (props && source_id == props->control_data_label_) {
        std::lock_guard lock(props->video_settings_mutex_);
        const bool restore_settings =
            remote_action.i.supports_video_settings && !props->video_settings_supported_;
        const bool prev_host_display_hdr = props->remote_host_display_hdr_active_;
        props->remote_hevc_444_encode_supported_ =
            remote_action.i.supports_hevc_444_encode;
        props->remote_hdr10_encode_supported_ =
            remote_action.i.supports_hdr10_encode;
        props->remote_host_display_hdr_active_ =
            remote_action.i.host_display_hdr_active;
        props->preview_subscription_supported_ =
            remote_action.i.supports_deskhub_preview;
        props->preview_resolution_supported_ =
            remote_action.i.supports_deskhub_resolution;
        props->high_frame_rate_supported_ = remote_action.i.supports_high_frame_rate;
        props->host_supports_extended_video_quality_ =
            remote_action.i.supports_extended_video_quality;
        const bool can_request_hdr10 =
            props->hdr_10bit_requested_ &&
            !props->true_color_444_requested_ &&
            props->local_hdr10_decode_supported_ &&
            props->remote_hdr10_encode_supported_ &&
            props->remote_host_display_hdr_active_;
        const bool can_request_444 =
            !can_request_hdr10 &&
            props->true_color_444_requested_ &&
            props->local_hevc_444_decode_supported_ &&
            props->remote_hevc_444_encode_supported_;
        bool send_video_settings = false;
        if (restore_settings) {
          const auto next_id = props->video_settings_.request_id + 1;
          if (props->extended_display_only_.load()) {
            int ext_hz = kDefaultExtendedDisplayRefreshRate;
            {
              std::lock_guard ext_lock(props->extended_display_mutex_);
              ext_hz = NormalizeExtendedDisplayRefreshRate(
                  props->extended_display_initial_cmd_.refresh_rate);
            }
            props->video_settings_ = GuiRuntime::RemoteSession::kDefaultVideoSettings;
            props->video_settings_.frame_rate =
                MapExtendedDisplayRefreshToLiveVideoFps(ext_hz);
          } else {
            const auto saved = runtime->remote_display_settings_.GetVideoSettings(
                props->device_preference_key_);
            props->video_settings_ = saved.value_or(GuiRuntime::RemoteSession::kDefaultVideoSettings);
          }
          props->video_settings_.request_id = next_id;
          props->video_settings_.chroma_444 = can_request_444;
          props->video_settings_.hdr_10bit = can_request_hdr10;
          props->video_settings_.hdr_reason[0] = '\0';
          props->initial_video_settings_request_ = next_id;
          props->applied_video_settings_ = GuiRuntime::RemoteSession::kDefaultVideoSettings;
          props->video_settings_save_failed_ = false;
          props->true_color_444_active_ = false;
          props->true_color_444_fallback_ = false;
          props->hdr_10bit_active_ = false;
          props->hdr_10bit_fallback_ = false;
          props->hdr_10bit_reason_.clear();
          send_video_settings = true;
        } else if (remote_action.i.supports_video_settings &&
                   !prev_host_display_hdr &&
                   props->remote_host_display_hdr_active_ &&
                   can_request_hdr10 && !props->hdr_10bit_active_ &&
                   (props->hdr_10bit_reason_.empty() ||
                    props->hdr_10bit_reason_ == kHdrReasonHostDisplaySdr)) {
          props->video_settings_.request_id = props->video_settings_.request_id + 1;
          props->video_settings_.chroma_444 = false;
          props->video_settings_.hdr_10bit = true;
          props->video_settings_.hdr_reason[0] = '\0';
          props->hdr_10bit_fallback_ = false;
          props->hdr_10bit_reason_.clear();
          send_video_settings = true;
        }
        if (!props->remote_host_display_hdr_active_ && props->hdr_10bit_active_) {
          props->hdr_10bit_active_ = false;
          if (props->hdr_10bit_reason_.empty()) {
            props->hdr_10bit_reason_ = kHdrReasonHostDisplaySdr;
          }
          props->hdr_10bit_fallback_ = true;
        }
        if (!props->high_frame_rate_supported_) {
          props->video_settings_.frame_rate = (std::min)(60, props->video_settings_.frame_rate);
          props->applied_video_settings_.frame_rate = (std::min)(60, props->applied_video_settings_.frame_rate);
        }
        props->video_settings_.quality =
            props->ClampVideoQualityLocked(props->video_settings_.quality);
        props->applied_video_settings_.quality =
            props->ClampVideoQualityLocked(props->applied_video_settings_.quality);
        props->preview_fps15_supported_ = remote_action.i.supports_deskhub_fps15;
        props->preview_bandwidth_supported_ = remote_action.i.supports_deskhub_bandwidth;
        props->video_settings_supported_ =
            remote_action.i.supports_video_settings;
        if (send_video_settings) {
          RemoteAction settings{};
          settings.type = ControlType::video_settings;
          props->video_settings_pending_ = true;
          props->video_settings_request_tick_ = SDL_GetTicks();
          settings.vs = props->video_settings_;
          settings.vs.quality = props->ClampVideoQualityLocked(settings.vs.quality);
          const auto message = settings.to_json();
          MiniRtcSendReliableDataFrame(
              handler->BoundPeer(props->peer_),
              message.data(), message.size(),
              props->control_data_label_.c_str());
        }
      }
      // client mode
      if (props) {
        std::lock_guard lock(props->remote_version_mutex_);
        if (props->remote_host_name_.empty()) {
          props->remote_host_name_ = std::string(remote_action.i.host_name,
                                                 remote_action.i.host_name_size);
          LOG_DEBUG("Remote hostname: [{}]", props->remote_host_name_);
        }
        // Preserve legacy hosts' initial display list on their original data
        // channel; live topology updates use the reliable control channel.
        if (source_id == props->control_data_label_ ||
            (source_id == props->data_label_ && !props->remote_host_info_received_ &&
             props->display_info_list_.empty())) {
          props->display_info_list_.clear();
          for (int i = 0; i < remote_action.i.display_num; i++) {
            props->display_info_list_.push_back(
                DisplayInfo(remote_action.i.display_list[i],
                            remote_action.i.left[i], remote_action.i.top[i],
                            remote_action.i.right[i], remote_action.i.bottom[i]));
          }
          props->display_windows_.SetDisplayCount(props->display_info_list_.size());
        }
        if (!props->remote_update_only_.load()) {
          props->recent_connection_dirty_ = true;
        }
      }
      if (props && source_id == props->control_data_label_ &&
          props->extended_display_only_.load()) {
        bool should_send_start = false;
        bool mark_unsupported = false;
        ExtendedDisplayCommand initial_cmd{};
        ExtendedDisplayStatus unsupported_status{};
        {
          std::lock_guard lock(props->extended_display_mutex_);
          if (!props->extended_display_auto_start_sent_) {
            props->extended_display_auto_start_sent_ = true;
            if (remote_action.i.supports_extended_display) {
              initial_cmd = props->extended_display_initial_cmd_;
              initial_cmd.action = ExtendedDisplayAction::start;
              if (props->view_only_.load()) {
                initial_cmd.allow_input = false;
              }
              should_send_start = true;
            } else {
              props->extended_display_status_.state =
                  ExtendedDisplayState::failed;
              props->extended_display_status_.reason =
                  kExtendedDisplayReasonUnsupported;
              props->extended_display_status_received_ = true;
              ++props->extended_display_status_revision_;
              unsupported_status = props->extended_display_status_;
              mark_unsupported = true;
            }
          }
        }
        if (should_send_start) {
          runtime->SendExtendedDisplayCommand(remote_id, std::move(initial_cmd));
        } else if (mark_unsupported) {
          runtime->extended_display_.NotifyClientStatus(remote_id,
                                                        unsupported_status);
        }
      }
      if (props && source_id == props->control_data_label_ &&
          props->remote_app_only_.load() &&
          props->remote_app_supported_.load() && !props->view_only_.load()) {
        bool should_request_list = false;
        {
          std::lock_guard lock(props->remote_app_mutex_);
          if (!props->remote_app_.auto_list_requested) {
            props->remote_app_.auto_list_requested = true;
            should_request_list = true;
          }
        }
        if (should_request_list) {
          runtime->RequestRemoteAppList(remote_id);
        }
      }
      FreeRemoteAction(remote_action);
    } else {
      // server mode
      std::string host_name(remote_action.i.host_name,
                            remote_action.i.host_name_size);
      {
        std::unique_lock lock(runtime->connection_status_mutex_);
        auto& host = runtime->controller_hosts_[remote_id];
        host.name = host_name;
        if (source_id == runtime->control_data_label_)
          host.platform = remote_action.i.platform;
        if (handler->incoming_history_) {
          auto& history = runtime->controller_history_[remote_id];
          auto& record = history.record;
          if (record.remote_host_name != host_name || record.platform != remote_action.i.platform) {
            record.remote_host_name = host_name;
            record.platform = remote_action.i.platform;
            if (history.store) runtime->QueueIncomingHistory(history);
          }
        }
        runtime->incoming_controllers_changed_ = true;
        if (source_id == runtime->control_data_label_) {
          if (remote_action.i.supports_cursor_image)
            runtime->cursor_image_controllers_.insert(remote_id);
          else
            runtime->cursor_image_controllers_.erase(remote_id);
          if (remote_action.i.supports_video_codec_status)
            runtime->codec_status_controllers_.insert(remote_id);
          else
            runtime->codec_status_controllers_.erase(remote_id);
        }
      }
      LOG_DEBUG("Remote hostname: [{}]", host_name);
      if (source_id == runtime->control_data_label_) {
        const bool remote_update_only = remote_action.i.remote_update_only;
        const bool no_screen_only =
            remote_action.i.file_transfer_only || remote_action.i.tunnel_only ||
            remote_update_only || remote_action.i.shell_only;
        const bool remote_app_only =
            !no_screen_only && remote_action.i.remote_app_only;
        const bool extended_display_only =
            !no_screen_only && !remote_app_only &&
            remote_action.i.extended_display_only;
        bool was_no_screen_only = false;
        bool reset_host_audio = false;
        {
          std::unique_lock lock(runtime->connection_status_mutex_);
          const auto found = runtime->connection_status_.find(remote_id);
          const bool connected =
              found != runtime->connection_status_.end() &&
              found->second == MiniRtcConnectionConnected;
          was_no_screen_only = runtime->privacy_sessions_.IsNoScreenOnly(remote_id);
          if (connected) {
            const bool auto_privacy = runtime->privacy_sessions_.SetNoScreenOnly(
                remote_id, no_screen_only, runtime->config_center_->IsEnablePrivacyScreen());
            runtime->privacy_sessions_.SetRemoteUpdateOnly(remote_id, remote_update_only);
            runtime->privacy_sessions_.SetRemoteAppOnly(remote_id, remote_app_only);
            const bool ext_auto_privacy =
                runtime->privacy_sessions_.SetExtendedDisplayOnly(
                    remote_id, extended_display_only,
                    runtime->config_center_->IsEnablePrivacyScreen());
            if (remote_app_only) {
              if (auto disp = runtime->controller_displays_.find(remote_id);
                  disp != runtime->controller_displays_.end()) {
                disp->second.remote_app_suppresses_desktop = true;
              }
            }
            runtime->disconnect_lock_.SetNoScreenOnly(remote_id, no_screen_only);
            runtime->disconnect_lock_.SetRemoteUpdateOnly(remote_id, remote_update_only);
            runtime->disconnect_lock_.SetExtendedDisplayOnly(remote_id, extended_display_only);
            runtime->devices_.OnControllerConnectionsChanged(remote_id);
            if (!no_screen_only && !extended_display_only && was_no_screen_only &&
                !runtime->UsesHostMirror(remote_id))
              runtime->start_mouse_controller_ = true;
            if (no_screen_only || was_no_screen_only || extended_display_only || ext_auto_privacy)
              runtime->ApplyPrivacyAdmission(auto_privacy || ext_auto_privacy);
            if ((no_screen_only || extended_display_only) &&
                !runtime->privacy_sessions_.HasInteractiveControllers()) {
              runtime->ResetRemoteHostAudioOverride(/*refresh_capture=*/false);
              reset_host_audio = true;
            }
          } else if (found != runtime->connection_status_.end() &&
                     (found->second == MiniRtcConnectionConnecting ||
                      found->second == MiniRtcConnectionGathering)) {
            runtime->privacy_sessions_.RememberNoScreenOnly(remote_id, no_screen_only);
            runtime->privacy_sessions_.RememberRemoteUpdateOnly(remote_id, remote_update_only);
            runtime->privacy_sessions_.RememberRemoteAppOnly(remote_id, remote_app_only);
            runtime->privacy_sessions_.RememberExtendedDisplayOnly(remote_id, extended_display_only);
            runtime->disconnect_lock_.SetNoScreenOnly(remote_id, no_screen_only);
            runtime->disconnect_lock_.SetRemoteUpdateOnly(remote_id, remote_update_only);
            runtime->disconnect_lock_.SetExtendedDisplayOnly(remote_id, extended_display_only);
          }
        }
        if (reset_host_audio) {
          runtime->RefreshHostSpeakerCaptureOptions();
        }
        runtime->extended_display_.NoteControllerCapabilities(
            remote_id, extended_display_only);
        runtime->remote_app_.NoteControllerCapabilities(remote_id, remote_app_only);
        // Admit automatic privacy before the same hello can release capture.
        runtime->SetControllerPrivacySupport(
            remote_id, remote_action.i.supports_privacy_screen);
        if (no_screen_only) {
          runtime->gamepad_host_.OnControllerDisconnected(remote_id);
          // Pure file-transfer, tunnel-only, or remote-update-only sessions do
          // not alter host display resolutions or hold up capture startup.
          if (!runtime->UsesHostMirror(remote_id) &&
              !runtime->preview_subscriptions_.Get(remote_id)) {
            MiniRtcSetVideoSendPaused(bound_peer, wire_id.data(),
                                      wire_id.size(), true);
            MiniRtcSetAudioSendPaused(bound_peer, wire_id.data(),
                                      wire_id.size(), true);
          }
          std::lock_guard lock(runtime->display_resolution_commands_mutex_);
          runtime->initial_display_resolutions_.erase(remote_id);
        } else if (remote_app_only || extended_display_only) {
          std::lock_guard lock(runtime->display_resolution_commands_mutex_);
          runtime->initial_display_resolutions_.erase(remote_id);
        } else {
          if (was_no_screen_only) {
            if (!runtime->UsesHostMirror(remote_id) &&
                !runtime->preview_subscriptions_.Get(remote_id)) {
              MiniRtcSetVideoSendPaused(bound_peer, wire_id.data(),
                                        wire_id.size(), false);
              MiniRtcSetAudioSendPaused(bound_peer, wire_id.data(),
                                        wire_id.size(), false);
            }
            runtime->BeginDisplayResolutionStartup(remote_id, handler);
          }
          runtime->ReceiveDisplayResolutionStartup(remote_id, handler,
              std::move(remote_action.preferred_display_resolutions));
        }
      }
      FreeRemoteAction(remote_action);
    }
  } else {
    if (remote_action.type == ControlType::audio_capture) {
      runtime->preview_subscriptions_.SetLegacyAudio(remote_id, remote_action.a);
      if (runtime->UsesHostMirror(remote_id)) {
        if (remote_action.a) runtime->devices_.StartSpeakerCapturer();
        return;
      }
      // A negotiated subscription remains authoritative if a legacy capture
      // command arrives after it (e.g. when unmuting an inactive window).
      const auto subscription = runtime->preview_subscriptions_.Get(remote_id);
      const bool paused = subscription ? !subscription->audio : !remote_action.a;
      const int ret = MiniRtcSetAudioSendPaused(bound_peer, wire_id.data(),
                                         wire_id.size(), paused);
      if (remote_action.a)
        runtime->devices_.StartSpeakerCapturer();
      else if (ret != 0 && !runtime->RemoteForceMuteLocalAudio() &&
               !runtime->preview_subscriptions_.WantsAudio(runtime->ConnectedControllers()))
        // On legacy transports stop shared capture only after the last listener.
        runtime->devices_.StopSpeakerCapturer();
    }
  }
}

InputOutcome GuiRuntime::ApplyRemoteInput(const std::string& remote_id,
                                  const RemoteAction& remote_action) {
  if (!IsAuthorizedController(remote_id)) return InputOutcome::ignored;
  if (remote_action.type == ControlType::mouse && remote_action.m.relative &&
      !HostSupportsRelativeMouse())
    return InputOutcome::ignored;
  if (extended_display_.SuppressesDesktopVideo(remote_id)) {
    if (remote_action.type == ControlType::display_id) {
      return InputOutcome::ignored;
    }
    if (remote_action.type == ControlType::mouse ||
        remote_action.type == ControlType::keyboard ||
        remote_action.type == ControlType::keyboard_state ||
        remote_action.type == ControlType::text_input ||
        remote_action.type == ControlType::touch_frame) {
      if (!extended_display_.HasActiveHostSession(remote_id) ||
          !extended_display_.HostSessionAllowsInput(remote_id)) {
        return InputOutcome::ignored;
      }
    }
  }
  if (remote_app_.SuppressesDesktopVideo(remote_id) &&
      !remote_app_.HasActiveHostSession(remote_id)) {
    // A remote_app_only controller with no active target window must not inject
    // blind input into the underlying host desktop.
    if (remote_action.type == ControlType::mouse ||
        remote_action.type == ControlType::keyboard ||
        remote_action.type == ControlType::keyboard_state ||
        remote_action.type == ControlType::text_input ||
        remote_action.type == ControlType::touch_frame) {
      return InputOutcome::ignored;
    }
  }
  if (remote_action.type == ControlType::text_input) {
    return keyboard_.ApplyRemoteText(remote_id, remote_action.text);
  }
#ifdef _WIN32
  const bool keyboard_input = remote_action.type == ControlType::keyboard ||
                              remote_action.type == ControlType::keyboard_state;
  if (!keyboard_input && privacy_.Engaged() &&
      !IsWindowsPrivacyDesktopAvailable())
    privacy_.SuspendForDesktop();
#endif
  if (remote_action.type == ControlType::service_command) {
    if (privacy_.Engaged()) {
      privacy_.Fail(
          "Security shortcut requested; privacy screen will turn off");
    }
#if _WIN32
    if (remote_action.c.flag == ServiceCommandFlag::send_sas) {
      pending_windows_service_sas_.store(true, std::memory_order_relaxed);
      return InputOutcome::applied;
    } else if (remote_action.c.flag == ServiceCommandFlag::lock_workstation) {
      if (!LockWorkStation()) {
        LOG_WARN("Remote lock workstation request failed, error={}",
                 GetLastError());
        return InputOutcome::failed;
      }
      return InputOutcome::applied;
    }
#elif defined(__OHOS__)
    if (!SendHarmonySystemShortcut(remote_action.c.flag)) {
      LOG_WARN(
          "Harmony system shortcut unsupported or unauthorized, command={}",
          static_cast<int>(remote_action.c.flag));
      return InputOutcome::failed;
    }
    return InputOutcome::applied;
#endif
    return InputOutcome::ignored;
  }

  const bool ext_session = extended_display_.HasActiveHostSession(remote_id);
  int display = remote_action.mouse_display;
  if (!ext_session &&
      (remote_action.type == ControlType::touch_frame ||
       (remote_action.type == ControlType::mouse && display < 0))) {
    std::shared_lock lock(connection_status_mutex_);
    const auto it = controller_displays_.find(remote_id);
    if (it == controller_displays_.end()) return InputOutcome::ignored;
    display = it->second.main_slot;
  }
  if (remote_action.type == ControlType::touch_frame) {
    if (remote_app_.HasActiveHostSession(remote_id)) {
      return InputOutcome::ignored;
    }
    if (ext_session) {
      if (!extended_display_.HostSessionAllowsInput(remote_id)) {
        return InputOutcome::ignored;
      }
      DisplayInfo ext_display("", 0, 0, 0, 0);
      if (!extended_display_.GetActiveHostDisplayInfo(remote_id, &ext_display)) {
        return InputOutcome::ignored;
      }
      return devices_.ApplyTouchOnDisplay(remote_id, remote_action, ext_display);
    }
    return devices_.ApplyTouch(remote_id, remote_action, display);
  }
  if (is_server_mode_ && remote_action.type == ControlType::mouse) {
    std::lock_guard lock(remote_pointer_input_mutex_);
    const auto now = std::chrono::steady_clock::now();
    auto [position, first] = last_remote_pointer_input_time_.try_emplace(remote_id, now);
    // Relative input has no predicted screen position. Its sender needs the
    // host's actual hotspot to point at menus while its own mouse is captured.
    position->second = remote_action.m.relative ? std::chrono::steady_clock::time_point{} : now;
    if (first) LOG_INFO("Remote pointer input received");
  }

  if (remote_action.type == ControlType::mouse) {
    RemoteAction effective_action = remote_action;
    int effective_display = display;
    bool remote_app_mapped = false;
    if (!extended_display_.HasActiveHostSession(remote_id) &&
        remote_app_.HasActiveHostSession(remote_id) && !effective_action.m.relative) {
      if (privacy_.Snapshot().remote_paused) {
        return InputOutcome::ignored;
      }
      int mapped_display = effective_display;
      float mapped_x = effective_action.m.x;
      float mapped_y = effective_action.m.y;
      bool should_activate = false;
      bool intercepted_local_move = false;
      bool release_host_left_button = false;
      if (!remote_app_.MapHostPointerEvent(
              remote_id, effective_action.m, devices_.display_info_list(),
              &mapped_display, &mapped_x, &mapped_y, &should_activate,
              effective_action.remote_app_slot, &intercepted_local_move,
              &release_host_left_button)) {
        if (release_host_left_button) {
          const int left_idx = MouseButtonIndex(MouseFlag::left_down);
          if (left_idx >= 0) {
            devices_.ReleaseRemoteMouseButtons(
                remote_id, 1u << static_cast<unsigned>(left_idx));
          }
        }
        (void)intercepted_local_move;
        return InputOutcome::ignored;
      }
      if (should_activate) {
        remote_app_.ActivateHostTargetWindow(remote_id,
                                             effective_action.remote_app_slot);
      }
      effective_action.m.x = mapped_x;
      effective_action.m.y = mapped_y;
      effective_action.mouse_display = mapped_display;
      effective_display = mapped_display;
      remote_app_mapped = true;
    }
    return devices_.ApplyRemoteMouse(remote_id, effective_action.m.flag,
        [this, &remote_id, &effective_action, effective_display, remote_app_mapped] {
          return InjectRemoteMouse(remote_id, effective_action,
                                   effective_display, remote_app_mapped);
        });
  } else if (remote_action.type == ControlType::keyboard) {
    return keyboard_.ApplyRemoteEvent(remote_id, remote_action);
  } else if (remote_action.type == ControlType::keyboard_state) {
    return keyboard_.ApplyRemoteState(remote_id, remote_action);
  } else if (remote_action.type == ControlType::display_id) {
    const int ret = devices_.SwitchDisplay(remote_id, remote_action.d);
    if (ret == 0) {
      MarkHostHdrStateDirty();
      MarkHostTrueColor444StateDirty();
      return InputOutcome::applied;
    }
    LOG_WARN("Display switch failed, display_id={}", remote_action.d);
    return InputOutcome::failed;
  }
  return InputOutcome::ignored;
}

InputOutcome GuiRuntime::InjectRemoteMouse(const std::string& remote_id,
                                          RemoteAction remote_action, int display,
                                          bool remote_app_mapped) {
  if (extended_display_.HasActiveHostSession(remote_id)) {
    if (!extended_display_.HostSessionAllowsInput(remote_id) ||
        privacy_.Snapshot().remote_paused) {
      return InputOutcome::ignored;
    }
    return extended_display_.InjectHostMouse(remote_id, remote_action);
  }
  if (!remote_app_mapped && remote_app_.HasActiveHostSession(remote_id) &&
      !remote_action.m.relative) {
    if (privacy_.Snapshot().remote_paused) {
      return InputOutcome::ignored;
    }
    int mapped_display = display;
    float mapped_x = remote_action.m.x;
    float mapped_y = remote_action.m.y;
    bool should_activate = false;
    if (!remote_app_.MapHostPointerEvent(
            remote_id, remote_action.m, devices_.display_info_list(),
            &mapped_display, &mapped_x, &mapped_y, &should_activate,
            remote_action.remote_app_slot)) {
      return InputOutcome::ignored;
    }
    if (should_activate) {
      remote_app_.ActivateHostTargetWindow(remote_id,
                                           remote_action.remote_app_slot);
    }
    remote_action.m.x = mapped_x;
    remote_action.m.y = mapped_y;
    remote_action.mouse_display = mapped_display;
    display = mapped_display;
  }
#if _WIN32
  auto& mouse = remote_action.m;
  POINT anchor{};
  const HWND locked = mouse.relative ? nullptr : GetLockedMouseWindow(anchor);
  bool translated = false;
  if (locked) {
    const auto displays = devices_.display_info_list();
    if (display < 0 || display >= static_cast<int>(displays.size())) return InputOutcome::failed;
    const auto target = GetWindowsInputDisplayBounds(displays[display]);
    if (target && PtInRect(&*target, anchor)) {
      if (!std::isfinite(mouse.x) || !std::isfinite(mouse.y)) return InputOutcome::failed;
      mouse = locked_mouse_motion_[remote_id].Translate(mouse, locked, *target);
      translated = true;
    }
  }
  if (!translated) locked_mouse_motion_.erase(remote_id);
  if (is_server_mode_) {
    POINT target{};
    const auto map_position = [&] {
      return BuildAbsoluteMousePosition(devices_.display_info_list(), display,
                                        mouse.x, mouse.y, target);
    };
    // A first click may activate a higher-integrity window. Avoid hit testing and
    // copying the display list on the ordinary mouse-move path.
    const bool has_target = mouse.flag != MouseFlag::move &&
                            (mouse.relative ? GetPhysicalCursorPos(&target) != FALSE
                                            : map_position());
    std::string response;
    bool attempted_user_input = false;
    const bool delivered = DispatchDesktopInput(
        [&] {
          return ShouldTryUserDesktopInput(windows_consent_ui_.load(),
                                           local_service_available_.load(),
                                           WindowsInputKind::mouse,
                                           has_target ? &target : nullptr);
        },
        [&] {
          attempted_user_input = true;
          SetLastError(ERROR_SUCCESS);
          const bool sent = devices_.SendMouseCommand(remote_action, display);
          const DWORD error = GetLastError();
          const bool blocked =
              error == ERROR_ACCESS_DENIED || error == ERROR_GEN_FAILURE ||
              error == ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION;
          return DesktopInputResult{
              sent, IsDesktopTransitionInputError(error) || blocked, blocked};
        },
        [&]() -> DesktopInputResult {
          int x = 0, y = 0;
          if (mouse.relative) {
            if (mouse.flag == MouseFlag::move) {
              if (!std::isfinite(mouse.dx) || !std::isfinite(mouse.dy)) return {};
              x = std::lround(std::clamp(mouse.dx, -kMaxRelativeMouseDelta,
                                         kMaxRelativeMouseDelta));
              y = std::lround(std::clamp(mouse.dy, -kMaxRelativeMouseDelta,
                                         kMaxRelativeMouseDelta));
            }
          } else {
            if (!has_target && !map_position()) {
              LOG_WARN(
                  "Secure desktop mouse injection skipped, invalid display "
                  "mapping: display_index={}, x={}, y={}",
                  display, remote_action.m.x, remote_action.m.y);
              return {};
            }
            x = target.x;
            y = target.y;
          }

          response = devices_.SendServiceMouseCommand(x, y, mouse);
          auto json = nlohmann::json::parse(response, nullptr, false);
          const bool sent = json.is_object() && json.value("ok", false);
          static thread_local bool logged_service_input = false;
          if (sent && !logged_service_input) {
            logged_service_input = true;
            LOG_INFO("Secure desktop pointer injection succeeded: stage='{}', desktop='{}'",
                     WindowsInputStage(), json.value("desktop", ""));
          }
          const std::string error =
              json.is_object() ? json.value("error", "") : "";
          // An older service explicitly rejected the new command before injection.
          if (!attempted_user_input &&
              ((mouse.relative && error == "unknown_command") ||
               (IsSideButton(mouse.flag) && error == "invalid_mouse_flag")) &&
              PreferUserDesktopInput(IsCurrentSessionUserDesktopActive(),
                                     windows_consent_ui_.load()))
            return {devices_.SendMouseCommand(remote_action, display)};
          return {sent, IsDesktopInputSetupPending(error)};
        });
    if (!delivered && !response.empty()) {
      LogSecureDesktopInputBlocked(&last_local_secure_input_block_log_tick_,
                                   "local", WindowsInputStage().c_str());
      LOG_WARN(
          "Secure desktop mouse injection failed, x={}, y={}, wheel={}, "
          "flag={}, response={}",
          remote_action.m.x, remote_action.m.y, remote_action.m.s,
          static_cast<int>(remote_action.m.flag), response);
    }
    return delivered ? InputOutcome::applied : InputOutcome::failed;
  }
#endif
  uint64_t modifier_flags = 0;
#ifdef __APPLE__
  modifier_flags = keyboard_.RemotePointerModifierFlags(remote_id);
#endif
  return devices_.SendMouseCommand(remote_action, display, modifier_flags)
      ? InputOutcome::applied : InputOutcome::failed;
}

}  // namespace crossdesk
