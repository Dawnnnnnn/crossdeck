#include "runtime/gui_runtime.h"
#ifdef _WIN32
#include "platform/windows/gui/application/device_registration.h"
#endif

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

#include <web_clipboard_protocol.h>
#include "localization.h"
#include "rd_log.h"
#include "screen_capturer.h"
#ifdef _WIN32
#include "platform/single_instance.h"
#include "platform/windows/executable_path.h"
#include "platform/windows/input/windows_input_injector.h"
#include "platform/windows/service/autostart_control.h"
#include "service_host.h"
#include "unattended_config.h"
#endif
#if defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/headless/headless_console.h"
#endif

namespace crossdesk {

GuiRuntime::GuiRuntime()
    : clipboard_(*this), devices_(*this), transfers_(*this), port_forward_(*this),
      remote_app_(*this), extended_display_(*this), settings_(*this), keyboard_(*this),
      remote_input_(
          [this](const std::string& id, const RemoteAction& action) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
#endif
            return ApplyRemoteInput(id, action);
          },
          [this](const std::string& id) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
            locked_mouse_motion_.erase(id);
#endif
            const bool keys_released =
                keyboard_.ReleaseRemotePressedKeys(id, "input_queue_reset");
            const bool touch_released = devices_.ReleaseTouch(id);
            const bool mouse_released = devices_.ReleaseRemoteMouseButtons(id);
            const bool ext_mouse_released =
                extended_display_.ReleaseHostMouseButtons(id);
            remote_app_.ResetDragAnchor(id);
            std::lock_guard lock(remote_pointer_input_mutex_);
            last_remote_pointer_input_time_.erase(id);
            return keys_released && mouse_released && ext_mouse_released &&
                           touch_released
                       ? InputOutcome::applied
                       : InputOutcome::failed;
          },
          [](const std::string& id, int64_t queued_ms, int64_t execution_ms,
             InputOutcome outcome) {
            LOG_DEBUG("Remote input result for peer={}", id);
            LOG_WARN(
                "Remote input result: queue_ms={} execution_ms={} result={}",
                queued_ms, execution_ms, InputOutcomeName(outcome));
          },
          [this] { return devices_.ResetToInitialDisplay(); },
          [this](const std::string& id, unsigned mask) {
#ifdef _WIN32
            ScopedUserDesktopInputThread input_thread;
#endif
            return devices_.ReleaseRemoteMouseButtons(id, mask)
                       ? InputOutcome::applied : InputOutcome::failed;
          }) {
  gamepad_host_.SetRumbleCallback(
      [this](const std::string& remote_id, const GamepadRumble& rumble) {
        SendGamepadRumble(remote_id, rumble);
      });
  gamepad_host_.SetStatusCallback(
      [this](const GamepadHostStatus& status) {
        BroadcastGamepadHostStatus(status);
      });
  shell_runtime_.SetSendCallback(
      [this](const std::string& remote_id, const char* data, std::size_t size) {
        return SendControllerData(remote_id, data, size, kShellStream);
      });
  shell_runtime_.SetAuditCallback([](bool warn, const std::string& message) {
    if (warn) {
      LOG_WARN("{}", message);
    } else {
      LOG_INFO("{}", message);
    }
  });
  shell_runtime_.SetPromptAuthorizer(
      [this](const std::string& remote_id, uint32_t, bool) {
        std::lock_guard lock(controller_trust_mutex_);
        const auto it = controller_trust_.find(remote_id);
        return it != controller_trust_.end() &&
               it->second.IsTrusted(trusted_devices_.get());
      });
}

GuiRuntime::~GuiRuntime() {
  {
    std::lock_guard lock(automation_mutex_);
    automation_closing_ = true;
    automation_tasks_.clear();
  }
  gamepad_host_.SetRumbleCallback({});
  gamepad_host_.SetStatusCallback({});
  gamepad_host_.ResetAll();
  remote_input_.Stop();
  extended_display_.Shutdown();
  remote_app_.Shutdown();
#if _WIN32
  windows_rdp_handoff_allowed_->store(false, std::memory_order_relaxed);
  windows_rdp_handoff_connected_->store(false, std::memory_order_relaxed);
  if (windows_service_worker_) windows_service_worker_->Reset();
#endif
  clipboard_.Shutdown();
  lan_.reset();
  transfers_.Shutdown();
  WaitForSessionCleanup();
  port_forward_.Shutdown();
  shell_runtime_.Shutdown();
  if (host_microphone_audio_acquired_.exchange(false)) {
    devices_.ReleaseAudioSubsystem();
  }
#ifdef _WIN32
  if (adaptive_display_matcher_) {
    adaptive_display_matcher_->Restore();
    adaptive_display_matcher_.reset();
  }
#endif
  RestoreHostDisplayResolutions(true);
}

std::vector<uint16_t> GuiRuntime::CollectReservedLoopbackPorts() const {
  std::vector<uint16_t> ports;
  if (lan_) {
    const auto active = lan_->ListeningPorts();
    ports.insert(ports.end(), active.begin(), active.end());
    const auto& settings = lan_->identity().settings();
    if (const auto map_it = settings.find("ports");
        map_it != settings.end() && map_it->is_object()) {
      for (const auto& [_, value] : map_it->items()) {
        if (value.is_number_unsigned()) {
          const auto port = value.get<uint64_t>();
          if (port >= 1 && port <= 65535) {
            ports.push_back(static_cast<uint16_t>(port));
          }
        }
      }
    }
  }
  if (config_center_ && config_center_->IsIpDirectEnabled()) {
    ports.push_back(52888);
  }
  const auto client_ports = port_forward_.ActiveClientBoundPorts();
  ports.insert(ports.end(), client_ports.begin(), client_ports.end());
  std::sort(ports.begin(), ports.end());
  ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
  return ports;
}

void GuiRuntime::SyncHostPortForwardPolicy(bool announce_capabilities) {
  const int raw_mode = config_center_ ? config_center_->GetPortForwardMode()
                                      : ConfigCenter::kDefaultPortForwardMode;
  const auto mode = PortForwardRuntime::ModeFromInt(raw_mode);
  const bool mode_changed = port_forward_.HostMode() != mode;
  port_forward_.SetHostPolicy(mode, CollectReservedLoopbackPorts(),
                              /*close_incompatible_streams=*/true);
  SyncHostRemoteShellPolicy(/*announce_capabilities=*/false);
  if (announce_capabilities && mode_changed) {
    RefreshHostCapabilities();
  }
}

std::size_t GuiRuntime::ActiveRemoteShellSessionCount() const {
  return shell_runtime_.ActiveSessionCount();
}

std::vector<GuiRuntime::RemoteShellSessionSummary>
GuiRuntime::GetActiveRemoteShellSessions() const {
  return shell_runtime_.GetActiveSessions();
}

uint64_t GuiRuntime::RemoteShellStatusRevision() const {
  return shell_runtime_.StatusRevision();
}

void GuiRuntime::DisconnectAllRemoteShellSessions(const std::string& reason) {
  shell_runtime_.DisconnectAll(reason);
}

void GuiRuntime::DisconnectRemoteShellSessionsForPeer(
    const std::string& remote_id, const std::string& reason) {
  shell_runtime_.RemovePeer(remote_id, reason);
}

void GuiRuntime::SyncHostRemoteShellPolicy(bool announce_capabilities) {
  const int raw_mode = config_center_ ? config_center_->GetRemoteShellMode()
                                      : ConfigCenter::kDefaultRemoteShellMode;
  const auto mode = ShellRuntime::ModeFromInt(raw_mode);
  const bool mode_changed = shell_runtime_.HostMode() != mode;
  shell_runtime_.SetHostPolicy(mode, /*close_active_when_disabled=*/true);
  if (announce_capabilities && mode_changed) {
    RefreshHostCapabilities();
  }
}

void GuiRuntime::TickRemoteShell() { shell_runtime_.Tick(); }

bool GuiRuntime::SupportsRemoteApp() const {
  if (!RemoteAppRuntime::HostPlatformSupportsRemoteApp(unattended_host_)) {
    return false;
  }
#if defined(_WIN32)
  if (!UserSessionFeaturesAvailable()) return false;
#elif defined(__linux__) && !defined(__OHOS__)
  if (devices_.UsesWaylandPointer()) return false;
#endif
  return true;
}

bool GuiRuntime::RequestRemoteAppList(const std::string& remote_id) {
  return remote_app_.RequestWindowList(remote_id);
}

bool GuiRuntime::SelectRemoteAppWindow(const std::string& remote_id,
                                       uint64_t window_id, int slot) {
  return remote_app_.SelectWindow(remote_id, window_id, slot);
}

bool GuiRuntime::ExitRemoteApp(const std::string& remote_id, int slot,
                               bool exit_all) {
  return remote_app_.ExitRemoteApp(remote_id, slot, exit_all);
}

bool GuiRuntime::RestoreRemoteAppWindow(const std::string& remote_id,
                                        uint64_t window_id, int slot) {
  return remote_app_.RestoreWindow(remote_id, window_id, slot);
}

bool GuiRuntime::MaximizeRemoteAppWindow(const std::string& remote_id,
                                         uint64_t window_id, int slot) {
  return remote_app_.MaximizeWindow(remote_id, window_id, slot);
}

bool GuiRuntime::SendRemoteAppMaximizeWindow(const std::string& remote_id,
                                             int slot) {
  return remote_app_.MaximizeWindow(remote_id, 0, slot);
}

bool GuiRuntime::SendRemoteAppRestoreWindow(const std::string& remote_id,
                                            int slot) {
  return remote_app_.RestoreWindow(remote_id, 0, slot);
}

void GuiRuntime::SetRemoteAppBeginLocalMoveCallback(
    RemoteAppRuntime::BeginLocalMoveCallback cb) {
  remote_app_.SetBeginLocalMoveCallback(std::move(cb));
}

bool GuiRuntime::HostSupportsExtendedVideoQuality(
    const std::string& remote_id) const {
  auto props = FindRemoteSession(remote_id);
  if (!props) return false;
  std::lock_guard lock(props->video_settings_mutex_);
  return props->host_supports_extended_video_quality_;
}

int GuiRuntime::ClampVideoQualityForSession(const std::string& remote_id,
                                            int quality) const {
  auto props = FindRemoteSession(remote_id);
  if (!props) {
    const int bounded = (std::clamp)(quality, kMinVideoQuality, kMaxVideoQuality);
    return static_cast<int>(
        ClampVideoQualityForHost(static_cast<uint8_t>(bounded), false));
  }
  std::lock_guard lock(props->video_settings_mutex_);
  return props->ClampVideoQualityLocked(quality);
}

void GuiRuntime::SetLocalImeEnabled(bool enabled) {
  devices_.SetLocalImeEnabled(enabled);
}

void GuiRuntime::SetLocalImeComposing(bool composing) {
  devices_.SetLocalImeComposing(composing);
}

bool GuiRuntime::IsLocalImeEnabled() const {
  return devices_.IsLocalImeEnabled();
}

bool GuiRuntime::IsLocalImeComposing() const {
  return devices_.IsLocalImeComposing();
}

bool GuiRuntime::FocusRemoteAppWindow(const std::string& remote_id,
                                      uint64_t window_id, int slot) {
  return remote_app_.FocusWindow(remote_id, window_id, slot);
}

bool GuiRuntime::CloseRemoteAppWindow(const std::string& remote_id,
                                      uint64_t window_id, int slot) {
  return remote_app_.CloseWindow(remote_id, window_id, slot);
}

bool GuiRuntime::ResizeRemoteAppWindow(const std::string& remote_id,
                                       uint64_t window_id, int width,
                                       int height, int slot) {
  return remote_app_.ResizeWindow(remote_id, window_id, width, height, slot);
}

RemoteAppSnapshot GuiRuntime::GetRemoteAppSnapshot(
    const std::string& remote_id) const {
  return remote_app_.GetSnapshot(remote_id);
}

bool GuiRuntime::IsRemoteAppSupported(const std::string& remote_id) const {
  return remote_app_.GetSnapshot(remote_id).supported;
}

bool GuiRuntime::IsRemoteAppActive(const std::string& remote_id) const {
  const auto snap = remote_app_.GetSnapshot(remote_id);
  return snap.any_active || snap.active;
}

bool GuiRuntime::RemapCursorStateForController(
    const std::string& remote_id, const std::vector<DisplayInfo>& displays,
    CursorState* state, int* out_remote_app_slot) const {
  if (extended_display_.RemapCursorStateForController(remote_id, displays,
                                                      state)) {
    if (out_remote_app_slot) *out_remote_app_slot = -1;
    return true;
  }
  return remote_app_.RemapCursorStateForController(remote_id, displays, state,
                                                   out_remote_app_slot);
}

std::shared_ptr<gui_detail::RemoteSession>
GuiRuntime::FindActiveSessionForDevice(const std::string& remote_id,
                                       const std::string& lan_address,
                                       unsigned lan_port) const {
  if (auto direct = FindRemoteSession(remote_id);
      direct && !direct->closing_.load()) {
    const auto status = direct->connection_status_.load();
    if (status == MiniRtcConnectionConnected ||
        status == MiniRtcConnectionConnecting ||
        status == MiniRtcConnectionGathering) {
      return direct;
    }
  }
  if (!lan_address.empty() && lan_port > 0) {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, props] : remote_sessions_) {
      if (!props || props->closing_.load() || !props->lan_session_) continue;
      const auto status = props->connection_status_.load();
      if (status != MiniRtcConnectionConnected &&
          status != MiniRtcConnectionConnecting &&
          status != MiniRtcConnectionGathering) {
        continue;
      }
      if (props->lan_session_->target.address == lan_address &&
          props->lan_session_->target.port == lan_port) {
        return props;
      }
    }
  }
  return nullptr;
}

HeadlessRemoteUpdateConnectResult GuiRuntime::OpenHeadlessRemoteUpdateSession(
    const std::string& remote_id, const std::string& password,
    bool remember_password, bool is_lan, const std::string& lan_address,
    unsigned lan_port, bool bypass_presence_check) {
  HeadlessRemoteUpdateConnectResult result{};
  std::string resolved_lan_address = lan_address;
  unsigned resolved_lan_port = lan_port;
  if (is_lan && (resolved_lan_address.empty() || resolved_lan_port == 0) &&
      !remote_id.empty()) {
    for (const auto& [_, recent] : recent_connections_) {
      if (recent.remote_id == remote_id && !recent.lan.address.empty() &&
          recent.lan.port > 0) {
        resolved_lan_address = recent.lan.address;
        resolved_lan_port = recent.lan.port;
        break;
      }
    }
  }
  if (auto existing = FindActiveSessionForDevice(
          remote_id, resolved_lan_address, resolved_lan_port)) {
    result.ok = true;
    result.reused_existing_session = true;
    result.session_id = existing->remote_id_;
    return result;
  }

  RemoteSession::StartMode mode{};
  mode.remote_update = true;
  mode.load_saved_password = password.empty();

  if (is_lan) {
    if (resolved_lan_address.empty() || resolved_lan_port == 0) {
      result.error = "invalid_lan_target";
      return result;
    }
    if (!LanAvailable()) {
      result.error = lan_error_.empty() ? "lan_unavailable" : lan_error_;
      return result;
    }
    if (lan_connecting_ && !lan_connecting_->closing) {
      result.error = "lan_busy";
      return result;
    }
    std::string effective_password = password;
    bool effective_remember = remember_password;
    lan_expected_key_.clear();
    lan_saved_password_ = false;
    if (thumbnail_) {
      for (const auto& [_, recent] : recent_connections_) {
        if (recent.lan.address != resolved_lan_address ||
            recent.lan.port != resolved_lan_port) {
          continue;
        }
        lan_expected_key_ = recent.lan.fingerprint;
        if (effective_password.empty() && recent.remember_password) {
          effective_password = thumbnail_->LoadConnectionPassword(
              recent.remote_id, Thumbnail::ConnectionOrigin::Foreground,
              lan_expected_key_);
          if (!effective_password.empty()) {
            lan_saved_password_ = true;
            effective_remember = true;
          }
        }
        break;
      }
    }
    if (effective_password.empty()) {
      result.error = "password_required";
      return result;
    }
    ConnectLan(resolved_lan_address, resolved_lan_port,
               std::move(effective_password), effective_remember, mode);
    if (lan_connecting_ && !lan_connecting_->key.empty()) {
      result.ok = true;
      result.session_id = lan_connecting_->key;
    } else {
      result.error = lan_error_.empty() ? "lan_connect_failed" : lan_error_;
    }
    return result;
  }

  if (remote_id.empty()) {
    result.error = "invalid_remote_id";
    return result;
  }
  const int ret = ConnectTo(remote_id, password.c_str(), remember_password,
                            bypass_presence_check, mode);
  if (ret == 0) {
    result.ok = true;
    result.session_id = remote_id;
  } else {
    result.error = "connect_failed";
  }
  return result;
}

bool GuiRuntime::DowngradeHeadlessRemoteUpdateSession(
    const std::shared_ptr<RemoteSession>& props) {
  if (!props || !props->peer_ || props->closing_.load() ||
      !props->connection_established_.load(std::memory_order_acquire)) {
    return false;
  }
  // Keep stream_window_open_ == false and remote_update_only_ == true so UI
  // never pops a desktop stream window, while lifting file_transfer_only on
  // the legacy host and bracketing with paused PreviewSubscription(fps=0,
  // audio=false) so the legacy host never starts physical screen capture.
  auto send_paused_preview = [&]() {
    PreviewSubscription paused{};
    if (++props->preview_request_ == 0) ++props->preview_request_;
    paused.request_id = props->preview_request_;
    paused.fps = 0;
    paused.quality = 0;
    paused.frame_rate = 30;
    paused.preference = 0;
    paused.audio = false;
    paused.version = 1;
    props->preview_requested_ = paused;
    props->preview_needs_sync_ = false;
    const auto preview_msg = paused.ToJson().dump();
    return MiniRtcSendReliableDataFrame(props->peer_, preview_msg.data(),
                                        preview_msg.size(),
                                        props->control_data_label_.c_str()) ==
           0;
  };
  (void)send_paused_preview();

  auto info = BuildHostInformation(true, {});
  info["host_info"]["file_transfer_only"] = false;
  info["host_info"]["tunnel_only"] = false;
  info["host_info"].erase("remote_update_only");
  const auto info_msg = info.dump();
  if (MiniRtcSendReliableDataFrame(props->peer_, info_msg.data(),
                                   info_msg.size(),
                                   props->control_data_label_.c_str()) != 0) {
    LOG_WARN("Headless remote update legacy downgrade host_info send failed");
    return false;
  }

  if (!send_paused_preview()) {
    LOG_WARN("Headless remote update legacy pause subscription send failed");
  }
  props->remote_update_legacy_downgraded_.store(true,
                                                std::memory_order_release);
  LOG_INFO("Applied implicit legacy downgrade for headless remote update: "
           "remote={}",
           props->remote_id_);
  return true;
}

bool GuiRuntime::PromoteReusedNoScreenSessionForRemoteUpdate(
    const std::shared_ptr<RemoteSession>& props) {
  if (!props || !props->peer_ || props->closing_.load() ||
      !props->connection_established_.load(std::memory_order_acquire)) {
    return false;
  }
  auto info = BuildHostInformation(true, {});
  info["host_info"]["file_transfer_only"] = true;
  if (props->tunnel_only_.load()) {
    info["host_info"]["tunnel_only"] = true;
  }
  info["host_info"]["remote_update_only"] = true;
  const auto msg = info.dump();
  return MiniRtcSendReliableDataFrame(props->peer_, msg.data(), msg.size(),
                                      props->control_data_label_.c_str()) == 0;
}

bool GuiRuntime::RetryHeadlessRemoteUpdateAfterUnauthorized(
    const std::shared_ptr<RemoteSession>& props) {
  if (!props || !props->peer_ || props->closing_.load() ||
      !props->remote_update_only_.load()) {
    return false;
  }
  if (props->remote_update_legacy_downgraded_.exchange(
          true, std::memory_order_acq_rel)) {
    return false;
  }
  RemoteUpdateAction retry_action = RemoteUpdateAction::start_upgrade;
  uint32_t next_req_id = 0;
  {
    std::lock_guard lock(props->remote_update_mutex_);
    retry_action = props->last_remote_update_action_;
    if (++props->next_remote_update_request_id_ == 0) {
      ++props->next_remote_update_request_id_;
    }
    next_req_id = props->next_remote_update_request_id_;
    props->active_remote_update_request_id_ = next_req_id;
    props->remote_update_stage_ = RemoteUpdateStage::checking;
    props->remote_update_download_percent_ = 0;
    props->remote_update_reason_.clear();
  }
  // Reset flag temporarily so DowngradeHeadlessRemoteUpdateSession executes,
  // then sets it back to true.
  props->remote_update_legacy_downgraded_.store(false,
                                                std::memory_order_release);
  if (!DowngradeHeadlessRemoteUpdateSession(props)) {
    props->remote_update_legacy_downgraded_.store(true,
                                                  std::memory_order_release);
    return false;
  }
  RemoteAction action{};
  action.type = ControlType::remote_update_command;
  action.remote_update_cmd.action = retry_action;
  action.remote_update_cmd.request_id = next_req_id;
  const auto payload = action.to_json();
  if (payload.empty()) return false;
  return MiniRtcSendReliableDataFrame(props->peer_, payload.data(),
                                      payload.size(),
                                      props->control_data_label_.c_str()) == 0;
}

bool GuiRuntime::SendRemoteUpdateCommandToSession(
    const std::string& session_id, RemoteUpdateAction command_action) {
  auto props = FindRemoteSession(session_id);
  if (!props || !props->peer_ || props->closing_.load() ||
      props->view_only_.load() ||
      props->connection_status_.load() != MiniRtcConnectionConnected) {
    return false;
  }

  bool supported = false;
  {
    std::lock_guard lock(props->remote_update_mutex_);
    supported = props->remote_update_supported_;
  }
  if (!supported) return false;

  const bool headless_supported =
      props->supports_headless_remote_update_.load(std::memory_order_acquire);
  if (props->remote_update_only_.load()) {
    if (command_action == RemoteUpdateAction::start_upgrade &&
        !headless_supported &&
        !props->remote_update_legacy_downgraded_.load(
            std::memory_order_acquire)) {
      if (!DowngradeHeadlessRemoteUpdateSession(props)) {
        return false;
      }
    }
  } else if (props->IsNoScreenOnly() && headless_supported) {
    // Reusing an active file-transfer or port-forwarding session against a
    // headless-capable host: add remote_update_only while staying no-screen.
    PromoteReusedNoScreenSessionForRemoteUpdate(props);
  }

  RemoteAction action{};
  action.type = ControlType::remote_update_command;
  action.remote_update_cmd.action = command_action;
  {
    std::lock_guard lock(props->remote_update_mutex_);
    if (++props->next_remote_update_request_id_ == 0) {
      ++props->next_remote_update_request_id_;
    }
    action.remote_update_cmd.request_id =
        props->next_remote_update_request_id_;
    props->active_remote_update_request_id_ =
        action.remote_update_cmd.request_id;
    props->last_remote_update_action_ = command_action;
    props->remote_update_stage_ = RemoteUpdateStage::checking;
    props->remote_update_download_percent_ = 0;
    props->remote_update_reason_.clear();
  }
  const auto message = action.to_json();
  if (message.empty()) return false;
  const int ret = MiniRtcSendReliableDataFrame(
      props->peer_, message.data(), message.size(),
      props->control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Remote update command send failed: session={} action={} ret={}",
             session_id, RemoteUpdateActionName(command_action), ret);
    std::lock_guard lock(props->remote_update_mutex_);
    if (props->active_remote_update_request_id_ ==
        action.remote_update_cmd.request_id) {
      props->remote_update_stage_ = RemoteUpdateStage::failed;
      props->remote_update_reason_ = "send_failed";
    }
    return false;
  }
  return true;
}

RemoteUpdateSessionSnapshot GuiRuntime::GetRemoteUpdateSessionSnapshot(
    const std::string& session_id) const {
  RemoteUpdateSessionSnapshot snap{};
  auto props = FindRemoteSession(session_id);
  if (!props) return snap;
  snap.session_exists = true;
  snap.session_id = props->remote_id_;
  const bool established =
      props->connection_established_.load(std::memory_order_acquire);
  const auto conn = props->connection_status_.load(std::memory_order_acquire);
  snap.closing = props->closing_.load(std::memory_order_acquire);
  snap.connection_established = established;
  snap.connection_status = conn;
  snap.connected =
      established && conn == MiniRtcConnectionConnected && !snap.closing;
  snap.connecting =
      !snap.closing &&
      (conn == MiniRtcConnectionConnecting ||
       conn == MiniRtcConnectionGathering ||
       (conn == MiniRtcConnectionConnected && !established));
  snap.remote_update_only = props->remote_update_only_.load();
  snap.supports_headless_remote_update =
      props->supports_headless_remote_update_.load(std::memory_order_acquire);
  snap.legacy_downgraded =
      props->remote_update_legacy_downgraded_.load(std::memory_order_acquire);
  const auto auth = props->connection_auth_.Get();
  snap.password_required = !snap.closing && auth.password_required;
  snap.auth_retry_after = snap.closing ? 0 : auth.retry_after;
  snap.auth_in_progress =
      !snap.closing &&
      (auth.password_required || auth.retry_after > 0 || props->rejoin_ ||
       (auth.validating && conn == MiniRtcConnectionIncorrectPassword));
  if (props->join_error_ != nullptr) {
    snap.join_error = props->join_error_;
  }
  if (props->lan_session_) {
    snap.is_lan = true;
    snap.lan_address = props->lan_session_->target.address;
    snap.lan_port = props->lan_session_->target.port;
  }
  {
    std::lock_guard lock(props->remote_version_mutex_);
    snap.host_info_received = props->remote_host_info_received_;
    snap.remote_platform = props->remote_platform_;
    snap.current_version = props->remote_app_version_;
  }
  {
    std::lock_guard lock(props->remote_update_mutex_);
    snap.remote_update_supported = props->remote_update_supported_;
    snap.silent_capable = props->remote_update_silent_capable_;
    snap.requires_local_auth = props->remote_update_requires_local_auth_;
    if (!props->remote_update_current_version_.empty()) {
      snap.current_version = props->remote_update_current_version_;
    }
    snap.stage = props->remote_update_stage_;
    snap.latest_version = props->remote_update_latest_version_;
    snap.download_percent = props->remote_update_download_percent_;
    snap.estimated_restart_seconds =
        props->remote_update_estimated_restart_seconds_;
    snap.reason = props->remote_update_reason_;
    snap.restarting_pending = props->remote_update_restarting_pending_;
  }
  return snap;
}

void GuiRuntime::CloseHeadlessRemoteUpdateSession(
    const std::string& session_id) {
  auto props = FindRemoteSession(session_id);
  if (!props || props->closing_.load()) return;
  // Only close dedicated headless remote-update sessions; never disconnect a
  // borrowed desktop, DeskHub, file-transfer, port-forwarding, RemoteApp, or
  // extended-display session.
  if (!props->remote_update_only_.load()) return;
  CancelPendingConnection(session_id);
  CloseRemoteSession(props);
}

bool GuiRuntime::ConsumeRemoteUpdateRestartPending(
    const std::string& session_id,
    RemoteUpdateReconnectTracker::Target* out_target) {
  auto props = FindRemoteSession(session_id);
  if (!props) return false;
  std::string current_ver;
  std::string expected_ver;
  int restart_secs = 30;
  {
    std::lock_guard lock(props->remote_update_mutex_);
    if (!props->remote_update_restarting_pending_) return false;
    props->remote_update_restarting_pending_ = false;
    current_ver = props->remote_update_current_version_;
    expected_ver = props->remote_update_latest_version_;
    restart_secs = props->remote_update_estimated_restart_seconds_;
  }
  if (current_ver.empty()) {
    std::lock_guard lock(props->remote_version_mutex_);
    current_ver = props->remote_app_version_;
  }
  if (out_target != nullptr) {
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
    target.remote_update_only = props->remote_update_only_.load();
    target.previous_version = std::move(current_ver);
    target.expected_version = std::move(expected_ver);
    target.estimated_restart_seconds = restart_secs > 0 ? restart_secs : 30;
    *out_target = std::move(target);
  }
  return true;
}

bool GuiRuntime::SendExtendedDisplayCommand(const std::string& remote_id,
                                            ExtendedDisplayCommand cmd) {
  return extended_display_.SendCommand(remote_id, std::move(cmd));
}

bool GuiRuntime::UpdateExtendedDisplayLayout(
    const std::string& remote_id, ExtendedDisplayPlacement placement, int width,
    int height, int refresh_rate, bool allow_input, int dpi_percent,
    bool has_custom_position, int custom_left, int custom_top) {
  return extended_display_.UpdateLayout(
      remote_id, placement, width, height, refresh_rate, allow_input,
      dpi_percent, has_custom_position, custom_left, custom_top);
}

bool GuiRuntime::SetExtendedDisplayAllowInput(const std::string& remote_id,
                                              bool allow_input) {
  return extended_display_.SetAllowInput(remote_id, allow_input);
}

bool GuiRuntime::SetExtendedDisplayPlacement(
    const std::string& remote_id, ExtendedDisplayPlacement placement,
    bool clear_custom_position) {
  return extended_display_.SetPlacement(remote_id, placement,
                                        clear_custom_position);
}

bool GuiRuntime::SetExtendedDisplayDpiPercent(const std::string& remote_id,
                                              int dpi_percent) {
  return extended_display_.SetDpiPercent(remote_id, dpi_percent);
}

bool GuiRuntime::SetExtendedDisplayCustomPosition(const std::string& remote_id,
                                                  int custom_left,
                                                  int custom_top) {
  return extended_display_.SetCustomPosition(remote_id, custom_left,
                                             custom_top);
}

bool GuiRuntime::RequestExtendedDisplayDriverInstall(
    const std::string& remote_id) {
  return extended_display_.RequestDriverInstall(remote_id);
}

bool GuiRuntime::StopExtendedDisplay(const std::string& remote_id) {
  return extended_display_.Stop(remote_id);
}

bool GuiRuntime::GetCurrentExtendedDisplayStatus(
    const std::string& remote_id, ExtendedDisplayStatus* out_status) const {
  return extended_display_.GetCurrentStatus(remote_id, out_status);
}

ExtendedDisplayClientSnapshot GuiRuntime::GetExtendedDisplaySnapshot(
    const std::string& remote_id) const {
  return extended_display_.GetClientSnapshot(remote_id);
}

void GuiRuntime::SetExtendedDisplayStatusCallback(
    ExtendedDisplayRuntime::StatusCallback cb) {
  extended_display_.SetStatusCallback(std::move(cb));
}

ExtendedDisplayHostCapability
GuiRuntime::QueryHostExtendedDisplayCapability() const {
  return extended_display_.QueryHostCapability();
}

bool GuiRuntime::RemapHostExtendedDisplayCursor(const std::string& remote_id,
                                                double abs_x, double abs_y,
                                                float* norm_x, float* norm_y,
                                                bool* in_bounds) const {
  return extended_display_.RemapHostCursor(remote_id, abs_x, abs_y, norm_x,
                                           norm_y, in_bounds);
}

void GuiRuntime::TickExtendedDisplay() { extended_display_.TickHost(); }

void GuiRuntime::QueueMicrophoneRequest(const std::string& id,
                                        PeerEventHandler* source,
                                        MicrophoneControl request) {
  if (unattended_host_ || id.empty() || !source) return;
  auto events = ControllerEvents(id);
  if (!events || events.get() != source) return;
  std::lock_guard lock(pending_microphone_requests_mutex_);
  constexpr size_t kMaxPendingMicrophoneRequests = 64;
  if (pending_microphone_requests_.size() >= kMaxPendingMicrophoneRequests) {
    pending_microphone_requests_.pop_front();
  }
  pending_microphone_requests_.push_back({id, events, request});
}

void GuiRuntime::FlushPendingMicrophoneRequests() {
  std::deque<PendingMicrophoneRequest> batch;
  {
    std::lock_guard lock(pending_microphone_requests_mutex_);
    batch.swap(pending_microphone_requests_);
  }
  for (auto& item : batch) {
    auto source = item.source.lock();
    if (!source) continue;
    if (item.request.state != MicrophoneState::off) {
      EnsureHostMicrophoneAudioSubsystem();
    }
    HandleMicrophoneRequest(item.remote_id, source.get(), item.request);
    ReleaseHostMicrophoneAudioSubsystemIfIdle();
  }
}

void GuiRuntime::ClearPendingMicrophoneRequests(const std::string& id) {
  if (id.empty()) return;
  std::lock_guard lock(pending_microphone_requests_mutex_);
  std::erase_if(pending_microphone_requests_,
                [&](const PendingMicrophoneRequest& item) {
                  return item.remote_id == id;
                });
}

void GuiRuntime::EnsureHostMicrophoneAudioSubsystem() {
  if (!host_microphone_audio_acquired_.exchange(true)) {
    if (!devices_.AcquireAudioSubsystem()) {
      host_microphone_audio_acquired_.store(false);
    }
  }
}

void GuiRuntime::ReleaseHostMicrophoneAudioSubsystemIfIdle() {
  bool idle = false;
  {
    std::lock_guard lock(incoming_microphone_mutex_);
    idle = incoming_microphone_controller_.empty();
#ifdef _WIN32
    idle = idle && !pending_microphone_.has_value() && !vb_cable_job_.valid();
#endif
  }
  if (idle && host_microphone_audio_acquired_.exchange(false)) {
    devices_.ReleaseAudioSubsystem();
  }
}

void GuiRuntime::TickRemoteApp() { remote_app_.TickHost(); }

void GuiRuntime::TickGamepadHost() { gamepad_host_.Tick(); }

void GuiRuntime::HandleGamepadState(const std::string& remote_id,
                                    const GamepadState& state) {
  if (remote_id.empty() || UsesHostMirror(remote_id) ||
      !IsAuthorizedController(remote_id) || !ValidGamepadState(state)) {
    return;
  }
  bool interactive_connected = false;
  {
    std::shared_lock lock(connection_status_mutex_);
    const auto it = connection_status_.find(remote_id);
    interactive_connected =
        it != connection_status_.end() &&
        it->second == MiniRtcConnectionConnected &&
        !privacy_sessions_.IsNoScreenOnly(remote_id) &&
        privacy_sessions_.HasInteractiveControllers();
  }
  if (!interactive_connected) {
    return;
  }
  if (remote_app_.SuppressesDesktopVideo(remote_id) &&
      !remote_app_.HasActiveHostSession(remote_id)) {
    return;
  }
  if (extended_display_.SuppressesDesktopVideo(remote_id)) {
    return;
  }
  gamepad_host_.HandleGamepadState(remote_id, state);
}

void GuiRuntime::SendGamepadRumble(const std::string& remote_id,
                                   const GamepadRumble& rumble) {
  if (remote_id.empty() || UsesHostMirror(remote_id) ||
      !ValidGamepadRumble(rumble) || !IsAuthorizedController(remote_id)) {
    return;
  }
  RemoteAction action{};
  action.type = ControlType::gamepad_rumble;
  action.rumble = rumble;
  action.rumble.duration_ms = ClampGamepadRumbleDuration(rumble.duration_ms);
  const auto message = action.to_json();
  if (message.empty()) return;
  const int ret = SendControllerData(remote_id, message.data(), message.size(),
                                     control_data_label_.c_str());
  if (ret != 0) {
    LOG_DEBUG("Gamepad rumble send failed, ret={}", ret);
  }
}

void GuiRuntime::SendGamepadHostStatus(const std::string& remote_id,
                                       const GamepadHostStatus& status) {
  if (remote_id.empty() || UsesHostMirror(remote_id) ||
      !ValidGamepadHostStatus(status) || !IsAuthorizedController(remote_id)) {
    return;
  }
  RemoteAction action{};
  action.type = ControlType::gamepad_host_status;
  action.gamepad_status = status;
  const auto message = action.to_json();
  if (message.empty()) return;
  const int ret = SendControllerData(remote_id, message.data(), message.size(),
                                     control_data_label_.c_str());
  if (ret != 0) {
    LOG_DEBUG("Gamepad host status send failed, ret={}", ret);
  }
}

void GuiRuntime::BroadcastGamepadHostStatus(const GamepadHostStatus& status) {
  if (!ValidGamepadHostStatus(status)) return;
  const auto controllers = ConnectedControllers();
  for (const auto& id : controllers) {
    if (!UsesHostMirror(id) && IsAuthorizedController(id)) {
      SendGamepadHostStatus(id, status);
    }
  }
}

void GuiRuntime::SetControllerTrueColor444(const std::string& id, bool enabled,
                                           bool requested) {
  bool any_444 = false;
  bool any_hdr = false;
  {
    std::lock_guard lock(true_color_444_controllers_mutex_);
    if (enabled) {
      true_color_444_controllers_.insert(id);
      true_color_444_requested_controllers_.insert(id);
      hdr_10bit_controllers_.erase(id);
    } else {
      true_color_444_controllers_.erase(id);
      if (requested) {
        true_color_444_requested_controllers_.insert(id);
        hdr_10bit_controllers_.erase(id);
      } else {
        true_color_444_requested_controllers_.erase(id);
      }
    }
    any_444 = !true_color_444_controllers_.empty();
    any_hdr = !hdr_10bit_controllers_.empty();
  }
  desired_hdr_passthrough_.store(any_hdr, std::memory_order_relaxed);
  devices_.SetDesiredTrueColor444(any_444 && !any_hdr);
  if (!any_hdr && !stopping_) {
    if (auto* capturer = devices_.screen_capturer()) {
      if (capturer->IsHdrPassthroughEnabled()) {
        capturer->SetHdrPassthroughEnabled(false);
      }
      last_synced_hdr_passthrough_.store(false, std::memory_order_relaxed);
    }
  }
}

void GuiRuntime::MarkHostTrueColor444StateDirty() {
  host_true_color_444_state_dirty_.store(true, std::memory_order_release);
}

void GuiRuntime::TickHostTrueColor444State() {
  if (stopping_) return;
  const auto now = std::chrono::steady_clock::now();
  const bool dirty = host_true_color_444_state_dirty_.exchange(
      false, std::memory_order_acq_rel);
  if (!dirty &&
      last_host_444_poll_ != std::chrono::steady_clock::time_point{} &&
      now - last_host_444_poll_ < std::chrono::milliseconds(250)) {
    return;
  }
  last_host_444_poll_ = now;

  const auto controllers = ConnectedControllers();
  if (controllers.empty()) {
    bool had_444 = false;
    {
      std::lock_guard lock(true_color_444_controllers_mutex_);
      had_444 = !true_color_444_controllers_.empty() ||
                !true_color_444_requested_controllers_.empty();
      true_color_444_controllers_.clear();
      true_color_444_requested_controllers_.clear();
    }
    if (had_444) {
      devices_.SetDesiredTrueColor444(false);
    }
    return;
  }

  const bool capture_444_supported =
      devices_.RefreshTrueColor444CaptureSupport();

  if (!capture_444_supported) {
    std::vector<std::pair<std::string, VideoSettings>> downgrade_targets;
    {
      std::lock_guard lock(true_color_444_controllers_mutex_);
      for (const auto& id : true_color_444_controllers_) {
        VideoSettings vs = RemoteSession::kDefaultVideoSettings;
        if (const auto it = host_controller_video_settings_.find(id);
            it != host_controller_video_settings_.end()) {
          vs = it->second;
        }
        vs.accepted = true;
        vs.chroma_444 = false;
        host_controller_video_settings_[id] = vs;
        downgrade_targets.emplace_back(id, vs);
      }
      true_color_444_controllers_.clear();
    }
    devices_.SetDesiredTrueColor444(false);
    if (downgrade_targets.empty()) {
      return;
    }
    if (auto* capturer = devices_.screen_capturer()) {
      capturer->SetTrueColor444Enabled(false);
    }
    for (const auto& [id, vs] : downgrade_targets) {
      WithController(
          id, [](MiniRtcPeerPtr* bound_peer, const std::string& wire_id) {
            return MiniRtcUpdateVideoChromaFormat(
                bound_peer, wire_id.data(), wire_id.size(),
                MiniRtcVideoChroma420);
          });
      RemoteAction status{};
      status.type = ControlType::video_settings_status;
      status.vs = vs;
      const auto message = status.to_json();
      if (!message.empty()) {
        SendControllerData(id, message.data(), message.size(),
                           control_data_label_.c_str());
      }
      LOG_INFO(
          "Host 4:4:4 capture unavailable; downgraded controller={} to 4:2:0",
          id);
    }
    MiniRtcPeerPtr* peer = nullptr;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      peer = peer_;
    }
    if (peer) {
      MiniRtcUpdateVideoChromaFormat(peer, nullptr, 0, MiniRtcVideoChroma420);
    }
    return;
  }

  std::set<std::string> connected_set(controllers.begin(), controllers.end());
  std::vector<std::pair<std::string, VideoSettings>> upgrade_targets;
  {
    std::lock_guard lock(true_color_444_controllers_mutex_);
    if (!hdr_10bit_controllers_.empty() ||
        true_color_444_requested_controllers_.empty()) {
      return;
    }
    for (const auto& id : true_color_444_requested_controllers_) {
      if (connected_set.count(id) == 0 ||
          true_color_444_controllers_.count(id) != 0 ||
          hdr_10bit_controllers_.count(id) != 0) {
        continue;
      }
      VideoSettings vs = RemoteSession::kDefaultVideoSettings;
      if (const auto it = host_controller_video_settings_.find(id);
          it != host_controller_video_settings_.end()) {
        vs = it->second;
      }
      vs.accepted = true;
      vs.chroma_444 = true;
      vs.hdr_10bit = false;
      upgrade_targets.emplace_back(id, vs);
    }
  }
  if (upgrade_targets.empty()) return;

  if (!dll_log_path_.empty()) {
    MiniRtcSetLogDirectory(dll_log_path_.c_str());
  }
  MiniRtcVideoCapabilities caps{};
  caps.struct_size = sizeof(caps);
  const bool caps_ok = (MiniRtcQueryVideoCapabilities(&caps) == 0);
  if (!caps_ok || !caps.hevc_444_hw_encode ||
      !params_.hardware_acceleration) {
    return;
  }
  auto* capturer = devices_.screen_capturer();
  if (!capturer || !capturer->SupportsTrueColor444Capture() ||
      !capturer->SetTrueColor444Enabled(true)) {
    return;
  }
  devices_.SetDesiredTrueColor444(true);

  bool any_upgraded = false;
  for (auto& [id, vs] : upgrade_targets) {
    if (UsesHostMirror(id) || !IsAuthorizedController(id)) continue;
    const int ret = WithController(
        id, [](MiniRtcPeerPtr* bound_peer, const std::string& wire_id) {
          return MiniRtcUpdateVideoChromaFormat(
              bound_peer, wire_id.data(), wire_id.size(),
              MiniRtcVideoChroma444);
        });
    if (ret == 0) {
      bool commit = false;
      {
        std::lock_guard lock(true_color_444_controllers_mutex_);
        if (true_color_444_requested_controllers_.count(id) != 0 &&
            hdr_10bit_controllers_.empty()) {
          true_color_444_controllers_.insert(id);
          host_controller_video_settings_[id] = vs;
          commit = true;
        }
      }
      if (commit) {
        any_upgraded = true;
        RemoteAction status{};
        status.type = ControlType::video_settings_status;
        status.vs = vs;
        const auto message = status.to_json();
        if (!message.empty()) {
          SendControllerData(id, message.data(), message.size(),
                             control_data_label_.c_str());
        }
        LOG_INFO(
            "Host 4:4:4 capture restored; re-enabled 4:4:4 for controller={}",
            id);
      } else {
        WithController(
            id, [](MiniRtcPeerPtr* bound_peer, const std::string& wire_id) {
              return MiniRtcUpdateVideoChromaFormat(
                  bound_peer, wire_id.data(), wire_id.size(),
                  MiniRtcVideoChroma420);
            });
      }
    } else {
      std::lock_guard lock(true_color_444_controllers_mutex_);
      true_color_444_requested_controllers_.erase(id);
    }
  }

  bool any_active_444 = false;
  bool any_hdr = false;
  {
    std::lock_guard lock(true_color_444_controllers_mutex_);
    any_active_444 = !true_color_444_controllers_.empty();
    any_hdr = !hdr_10bit_controllers_.empty();
  }
  devices_.SetDesiredTrueColor444(any_active_444 && !any_hdr);
  if (!any_active_444 || any_hdr) {
    capturer->SetTrueColor444Enabled(false);
  } else if (any_upgraded) {
    devices_.RequestDesktopKeyframe();
  }
}

bool GuiRuntime::SetControllerHdr10Bit(const std::string& id, bool enabled) {
  bool had_hdr = false;
  bool any_hdr = false;
  bool any_444 = false;
  {
    std::lock_guard lock(true_color_444_controllers_mutex_);
    had_hdr = !hdr_10bit_controllers_.empty();
    if (enabled) {
      hdr_10bit_controllers_.insert(id);
      true_color_444_controllers_.erase(id);
      true_color_444_requested_controllers_.erase(id);
    } else {
      hdr_10bit_controllers_.erase(id);
    }
    any_hdr = !hdr_10bit_controllers_.empty();
    any_444 = !true_color_444_controllers_.empty();
  }
  desired_hdr_passthrough_.store(any_hdr, std::memory_order_relaxed);
  devices_.SetDesiredTrueColor444(any_444 && !any_hdr);
  if (!stopping_) {
    if (auto* capturer = devices_.screen_capturer()) {
      const bool applied = capturer->SetHdrPassthroughEnabled(any_hdr);
      last_synced_hdr_passthrough_.store(any_hdr ? applied : false,
                                         std::memory_order_relaxed);
      if (enabled && !applied) {
        {
          std::lock_guard lock(true_color_444_controllers_mutex_);
          hdr_10bit_controllers_.erase(id);
          any_hdr = !hdr_10bit_controllers_.empty();
          any_444 = !true_color_444_controllers_.empty();
        }
        desired_hdr_passthrough_.store(any_hdr, std::memory_order_relaxed);
        devices_.SetDesiredTrueColor444(any_444 && !any_hdr);
        if (!any_hdr && capturer->IsHdrPassthroughEnabled()) {
          capturer->SetHdrPassthroughEnabled(false);
        }
        return false;
      }
      if (any_hdr) {
        devices_.RequestDesktopKeyframe();
      }
    }
  }
  if (had_hdr && !any_hdr) {
    MiniRtcPeerPtr* peer = nullptr;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      peer = peer_;
    }
    if (peer) {
      MiniRtcUpdateVideoHdrMode(peer, false);
    }
  }
  return true;
}

void GuiRuntime::RememberHostControllerVideoSettings(
    const std::string& id, const VideoSettings& settings) {
  std::lock_guard lock(true_color_444_controllers_mutex_);
  host_controller_video_settings_[id] = settings;
}

void GuiRuntime::ForgetHostControllerVideoSettings(const std::string& id) {
  std::lock_guard lock(true_color_444_controllers_mutex_);
  true_color_444_controllers_.erase(id);
  true_color_444_requested_controllers_.erase(id);
  host_controller_video_settings_.erase(id);
}

bool GuiRuntime::QueryHostDisplayHdrActive() const {
  if (stopping_) return false;
  if (auto* capturer = devices_.screen_capturer()) {
    const bool active = capturer->IsCurrentDisplayHdr();
    host_display_hdr_active_cached_.store(active, std::memory_order_relaxed);
    return active;
  }
  return host_display_hdr_active_cached_.load(std::memory_order_relaxed);
}

void GuiRuntime::MarkHostHdrStateDirty() {
  host_hdr_state_dirty_.store(true, std::memory_order_relaxed);
}

void GuiRuntime::ResetHostHdr10Bit() {
  {
    std::lock_guard lock(true_color_444_controllers_mutex_);
    true_color_444_controllers_.clear();
    true_color_444_requested_controllers_.clear();
    hdr_10bit_controllers_.clear();
    host_controller_video_settings_.clear();
  }
  devices_.SetDesiredTrueColor444(false);
  desired_hdr_passthrough_.store(false, std::memory_order_relaxed);
  last_synced_hdr_passthrough_.store(false, std::memory_order_relaxed);
  if (auto* capturer = devices_.screen_capturer()) {
    if (capturer->IsHdrPassthroughEnabled()) {
      capturer->SetHdrPassthroughEnabled(false);
    }
  }
  MiniRtcPeerPtr* peer = nullptr;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    peer = peer_;
  }
  if (peer) {
    MiniRtcUpdateVideoHdrMode(peer, false);
  }
}

void GuiRuntime::DowngradeHostHdrControllers(const char* reason) {
  std::vector<std::pair<std::string, VideoSettings>> targets;
  bool any_444 = false;
  {
    std::lock_guard lock(true_color_444_controllers_mutex_);
    for (const auto& id : hdr_10bit_controllers_) {
      VideoSettings vs = RemoteSession::kDefaultVideoSettings;
      if (const auto it = host_controller_video_settings_.find(id);
          it != host_controller_video_settings_.end()) {
        vs = it->second;
      }
      vs.accepted = true;
      vs.chroma_444 = false;
      vs.hdr_10bit = false;
      vs.hdr_reason[0] = '\0';
      if (reason && reason[0] != '\0') {
        const std::size_t len =
            (std::min)(std::strlen(reason), sizeof(vs.hdr_reason) - 1);
        std::memcpy(vs.hdr_reason, reason, len);
        vs.hdr_reason[len] = '\0';
      }
      host_controller_video_settings_[id] = vs;
      targets.emplace_back(id, vs);
    }
    hdr_10bit_controllers_.clear();
    any_444 = !true_color_444_controllers_.empty();
  }
  desired_hdr_passthrough_.store(false, std::memory_order_relaxed);
  last_synced_hdr_passthrough_.store(false, std::memory_order_relaxed);
  devices_.SetDesiredTrueColor444(any_444);
  if (!stopping_) {
    if (auto* capturer = devices_.screen_capturer()) {
      capturer->SetHdrPassthroughEnabled(false);
    }
  }
  for (const auto& [id, vs] : targets) {
    WithController(id, [](MiniRtcPeerPtr* bound_peer, const std::string& wire_id) {
      return MiniRtcUpdateVideoHdrModeForPeer(
          bound_peer, wire_id.data(), wire_id.size(), false);
    });
    RemoteAction status{};
    status.type = ControlType::video_settings_status;
    status.vs = vs;
    const auto message = status.to_json();
    if (!message.empty()) {
      SendControllerData(id, message.data(), message.size(),
                         control_data_label_.c_str());
    }
    LOG_INFO("Host HDR 10-bit automatically downgraded to 8-bit SDR for controller={}, reason={}",
             id, reason ? reason : "");
  }
  MiniRtcPeerPtr* peer = nullptr;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    peer = peer_;
  }
  if (peer) {
    MiniRtcUpdateVideoHdrMode(peer, false);
  }
}

void GuiRuntime::TickHostHdrState() {
  if (stopping_) return;
  TickHostTrueColor444State();
  const auto now = std::chrono::steady_clock::now();
  const bool dirty = host_hdr_state_dirty_.exchange(false, std::memory_order_relaxed);
  const bool want_hdr = desired_hdr_passthrough_.load(std::memory_order_relaxed);
  const bool synced_hdr = last_synced_hdr_passthrough_.load(std::memory_order_relaxed);
  if (!dirty && want_hdr == synced_hdr && !want_hdr &&
      last_host_hdr_poll_ != std::chrono::steady_clock::time_point{} &&
      now - last_host_hdr_poll_ < std::chrono::milliseconds(250)) {
    return;
  }
  last_host_hdr_poll_ = now;

  auto* capturer = devices_.screen_capturer();
  const auto controllers = ConnectedControllers();
  if (controllers.empty()) {
    bool had_hdr = false;
    {
      std::lock_guard lock(true_color_444_controllers_mutex_);
      had_hdr = !hdr_10bit_controllers_.empty();
      hdr_10bit_controllers_.clear();
      host_controller_video_settings_.clear();
    }
    desired_hdr_passthrough_.store(false, std::memory_order_relaxed);
    if (capturer) {
      const bool current_hdr = capturer->IsCurrentDisplayHdr();
      host_display_hdr_active_cached_.store(current_hdr, std::memory_order_relaxed);
      last_host_display_hdr_active_ = current_hdr;
      if (had_hdr || synced_hdr || capturer->IsHdrPassthroughEnabled()) {
        capturer->SetHdrPassthroughEnabled(false);
        last_synced_hdr_passthrough_.store(false, std::memory_order_relaxed);
      }
    } else {
      last_synced_hdr_passthrough_.store(false, std::memory_order_relaxed);
    }
    return;
  }

  if (!capturer) {
    last_synced_hdr_passthrough_.store(false, std::memory_order_relaxed);
    return;
  }

  const bool current_hdr = capturer->IsCurrentDisplayHdr();
  host_display_hdr_active_cached_.store(current_hdr, std::memory_order_relaxed);

  bool has_hdr_controllers = false;
  {
    std::lock_guard lock(true_color_444_controllers_mutex_);
    has_hdr_controllers = !hdr_10bit_controllers_.empty();
  }

  bool hdr_downgraded = false;
  if ((want_hdr || has_hdr_controllers) && !current_hdr) {
    DowngradeHostHdrControllers(kHdrReasonHostDisplaySdr);
    hdr_downgraded = true;
  } else if (want_hdr && current_hdr && !synced_hdr) {
    const bool ok = capturer->SetHdrPassthroughEnabled(true);
    last_synced_hdr_passthrough_.store(ok, std::memory_order_relaxed);
    if (ok) {
      devices_.RequestDesktopKeyframe();
    } else {
      DowngradeHostHdrControllers(kHdrReasonCodecUnsupported);
      hdr_downgraded = true;
    }
  } else if (!want_hdr && (synced_hdr || capturer->IsHdrPassthroughEnabled())) {
    capturer->SetHdrPassthroughEnabled(false);
    last_synced_hdr_passthrough_.store(false, std::memory_order_relaxed);
  }

  const bool hdr_state_changed =
      !last_host_display_hdr_active_.has_value()
          ? current_hdr
          : (*last_host_display_hdr_active_ != current_hdr);
  last_host_display_hdr_active_ = current_hdr;
  if (hdr_state_changed || hdr_downgraded) {
    RefreshHostCapabilities();
  }
}

bool GuiRuntime::EffectiveMuteLocalAudio() const {
  std::lock_guard lock(host_audio_mutex_);
  if (remote_mute_local_audio_override_.has_value()) {
    return *remote_mute_local_audio_override_;
  }
  return config_center_ && config_center_->IsMuteLocalAudio();
}

bool GuiRuntime::RemoteForceMuteLocalAudio() const {
  std::lock_guard lock(host_audio_mutex_);
  return remote_mute_local_audio_override_.value_or(false);
}

bool GuiRuntime::SupportsRemoteHostAudioMute() const {
  return !unattended_host_ && SpeakerCapturer::SupportsMutedOutput();
}

void GuiRuntime::RefreshHostSpeakerCaptureOptions() {
  auto controllers = ConnectedControllers();
  std::vector<std::string> interactive;
  {
    std::shared_lock lock(connection_status_mutex_);
    for (const auto& id : controllers) {
      if (!privacy_sessions_.IsNoScreenOnly(id) &&
          !extended_display_.SuppressesDesktopVideo(id)) {
        interactive.push_back(id);
      }
    }
  }
  devices_.UpdateSpeakerCaptureOptions(interactive);
}

void GuiRuntime::SendHostAudioStatus(const std::string& remote_id,
                                     const HostAudioStatus& status) {
  RemoteAction action{};
  action.type = ControlType::host_audio_status;
  action.has = status;
  const auto message = action.to_json();
  if (message.empty()) return;
  const int ret = SendControllerData(remote_id, message.data(), message.size(),
                                     control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Host audio status send failed, ret={}", ret);
  }
}

void GuiRuntime::SendCurrentHostAudioStatus(const std::string& remote_id) {
  if (!SupportsRemoteHostAudioMute() || !IsAuthorizedController(remote_id)) {
    return;
  }
  HostAudioStatus status{};
  {
    std::lock_guard lock(host_audio_mutex_);
    status.supported = true;
    status.muted = remote_mute_local_audio_override_.has_value()
                       ? *remote_mute_local_audio_override_
                       : (config_center_ && config_center_->IsMuteLocalAudio());
    status.revision = host_audio_status_revision_;
    status.failed = false;
    status.reason[0] = '\0';
  }
  SendHostAudioStatus(remote_id, status);
}

void GuiRuntime::BroadcastHostAudioStatus(const HostAudioStatus& status) {
  const auto controllers = ConnectedControllers();
  for (const auto& id : controllers) {
    if (IsAuthorizedController(id)) {
      SendHostAudioStatus(id, status);
    }
  }
}

void GuiRuntime::HandleHostAudioCommand(const std::string& remote_id,
                                        const HostAudioCommand& command) {
  if (remote_id.empty() || !IsAuthorizedController(remote_id)) return;
  bool no_screen_only = false;
  {
    std::shared_lock lock(connection_status_mutex_);
    no_screen_only = privacy_sessions_.IsNoScreenOnly(remote_id);
  }
  if (no_screen_only) return;

  if (!SupportsRemoteHostAudioMute()) {
    HostAudioStatus status{};
    status.supported = false;
    status.muted = false;
    {
      std::lock_guard lock(host_audio_mutex_);
      status.revision = ++host_audio_status_revision_;
    }
    status.failed = true;
    std::snprintf(status.reason, sizeof(status.reason), "%s", "unsupported");
    SendHostAudioStatus(remote_id, status);
    return;
  }

  HostAudioStatus status{};
  {
    std::lock_guard lock(host_audio_mutex_);
    remote_mute_local_audio_override_ = command.mute_local_output;
    status.supported = true;
    status.muted = *remote_mute_local_audio_override_;
    status.revision = ++host_audio_status_revision_;
    status.failed = false;
    status.reason[0] = '\0';
  }
  LOG_INFO("Host audio command: request={} mute_local_output={} revision={}",
           command.request_id, status.muted, status.revision);
  RefreshHostSpeakerCaptureOptions();
  BroadcastHostAudioStatus(status);
}

void GuiRuntime::ResetRemoteHostAudioOverride(bool refresh_capture) {
  bool had_override = false;
  {
    std::lock_guard lock(host_audio_mutex_);
    had_override = remote_mute_local_audio_override_.has_value();
    remote_mute_local_audio_override_.reset();
  }
  if (had_override) {
    LOG_INFO("Reset remote host audio mute override after interactive disconnect");
  }
  if (refresh_capture) {
    RefreshHostSpeakerCaptureOptions();
  }
}

void GuiRuntime::SyncHostAudioAfterLocalSettingChange() {
  const bool local_muted = config_center_ && config_center_->IsMuteLocalAudio();
  last_local_mute_audio_setting_ = local_muted;
  last_local_mute_audio_initialized_ = true;
  HostAudioStatus status{};
  {
    std::lock_guard lock(host_audio_mutex_);
    remote_mute_local_audio_override_.reset();
    status.supported = SupportsRemoteHostAudioMute();
    status.muted = status.supported && local_muted;
    status.revision = ++host_audio_status_revision_;
    status.failed = false;
    status.reason[0] = '\0';
  }
  RefreshHostSpeakerCaptureOptions();
  if (status.supported) {
    BroadcastHostAudioStatus(status);
  }
}

bool GuiRuntime::HandleLocalAudioMuteFailure() {
  bool was_remote_override = false;
  HostAudioStatus status{};
  {
    std::lock_guard lock(host_audio_mutex_);
    was_remote_override = remote_mute_local_audio_override_.has_value() &&
                          *remote_mute_local_audio_override_;
    remote_mute_local_audio_override_ = false;
    status.supported = SupportsRemoteHostAudioMute();
    status.muted = false;
    status.revision = ++host_audio_status_revision_;
    status.failed = true;
    std::snprintf(status.reason, sizeof(status.reason), "%s",
                  "mute_local_audio_failed");
  }
  if (was_remote_override) {
    LOG_WARN("Remote host local audio mute failed; reverted to unmuted output");
  }
  RefreshHostSpeakerCaptureOptions();
  BroadcastHostAudioStatus(status);
  return was_remote_override;
}

void GuiRuntime::SendRemoteInput(RemoteAction action, float wheel_delta, bool precise_scroll,
                                 const std::string& relay_target, KeyboardSource keyboard_source) {
  const bool mouse = action.type == ControlType::mouse;
  if (mouse && keyboard_.DeferPointerForPaste(action, wheel_delta, precise_scroll)) return;
  const bool text = action.type == ControlType::text_input;
  const bool keyboard = action.type == ControlType::keyboard ||
                        action.type == ControlType::keyboard_state;
  const bool mouse_move = mouse && action.m.flag == MouseFlag::move;
  if (!mouse && !keyboard && !text) return;
  const std::string& target_id = controlled_remote_id_;
  if (target_id.empty()) return;
  const bool group = gallery_group_control_id_ == target_id;
  if (!relay_target.empty() && (!text || group || relay_target != target_id)) return;
  const bool releasing =
      (mouse && IsMouseButtonUp(action.m.flag)) ||
      (action.type == ControlType::keyboard && action.k.flag == KeyFlag::key_up) ||
      (action.type == ControlType::keyboard_state && action.ks.pressed_count == 0 &&
       action.keyboard_locks.Empty());
  const auto available = [](const auto& props) {
    return props && props->peer_ && !props->closing_ &&
           props->connection_status_ == MiniRtcConnectionConnected;
  };
  std::shared_lock lock(remote_sessions_mutex_);
  const auto source = remote_sessions_.find(target_id);
  if (source != remote_sessions_.end() && source->second && source->second->view_only_) return;
  // A lost leader must stop new input, but its followers still need key/button
  // releases before group control is cleared by the UI.
  if (!releasing &&
      (source == remote_sessions_.end() || !available(source->second)))
    return;
  const bool wheel = mouse && (action.m.flag == MouseFlag::wheel_vertical ||
                               action.m.flag == MouseFlag::wheel_horizontal);
  if (mouse && !wheel) action.pointer_sequence = ++pointer_sequence_;
  const bool map_keys = keyboard && keyboard_source == KeyboardSource::Physical;
  auto message = (wheel || map_keys) ? std::string{} : action.to_json();
  const bool swap_macos_ctrl_cmd =
      MacosModifierSwap::kSupported && map_keys && config_center_ &&
      config_center_->IsSwapMacosCtrlCmd();
  for (const auto& [id, props] : remote_sessions_) {
    if ((!group && id != target_id) || !available(props) || props->view_only_) continue;
    if (!relay_target.empty()) {
      // A commit already resolved by the first controller can arrive after
      // requesting physical keys. Only the original Windows host may receive it.
      std::lock_guard version_lock(props->remote_version_mutex_);
      if (!props->control_mouse_ || props->remote_platform_ != HostPlatform::Windows ||
          !props->supports_text_input_) continue;
    } else if (text && props->keyboard_layout_mode_ == KeyboardLayoutMode::Physical) {
      continue;
    }
    if (mouse && action.m.relative && !props->relative_mouse_supported_) continue;
    if (mouse && IsSideButton(action.m.flag) && !props->side_buttons_supported_) continue;
    if (wheel) {
      const bool precise = precise_scroll && props->precise_wheel_supported_;
      const bool vertical = action.m.flag == MouseFlag::wheel_vertical;
      const auto& device = props->device_preference_key_;
      bool invert = vertical && config_center_->IsWheelInverted(device);
#if defined(_WIN32) || defined(__APPLE__)
      if (!vertical) {
        // Positive X moves content right in winit, but scrolls the viewport right on Windows.
        std::lock_guard version_lock(props->remote_version_mutex_);
        invert = props->remote_platform_ == HostPlatform::Windows;
      }
#endif
      const int amount = props->scroll_.Consume(vertical, invert ? -wheel_delta : wheel_delta,
          config_center_->GetWheelSensitivityPercent(device),
          ScrollAccumulator::Clock::now(), precise);
      if (amount == 0) continue;
      RemoteAction scaled{};
      scaled.type = ControlType::mouse;
      scaled.m = action.m;
      scaled.mouse_display = action.mouse_display;
      scaled.remote_app_slot = action.remote_app_slot;
      scaled.m.s = precise ? 0 : amount;
      scaled.m.wheel_delta = precise ? amount : 0;
      message = scaled.to_json();
    }
    if (map_keys) {
      // Map separately for every member of a group. Do not hold the metadata
      // mutex across transport calls, which may enter peer callbacks.
      std::vector<KeyboardMapper::Edge> edges;
      RemoteAction mapped{};
      mapped.type = action.type;
      {
        std::lock_guard version_lock(props->remote_version_mutex_);
        const bool swap = swap_macos_ctrl_cmd && MacosModifierSwap::AppliesTo(props->remote_platform_);
        if (action.type == ControlType::keyboard_state) {
          mapped.ks = action.ks;
          props->key_mapper_.Reconcile(mapped.ks, props->key_profile_, swap);
          // Focus can precede host information. Only Windows acts on the
          // optional snapshot. Respect independent lock mappings per peer.
          if (!action.keyboard_locks.Empty() &&
              (props->remote_platform_ == HostPlatform::Windows ||
               props->remote_platform_ == HostPlatform::Unknown)) {
            mapped.keyboard_locks = action.keyboard_locks;
            for (const auto& rule : props->key_profile_.rules) {
              for (int vk : {rule.from.key, rule.to.key}) {
                if (vk == kVkCapsLock) mapped.keyboard_locks.caps.reset();
                if (vk == kVkNumLock) mapped.keyboard_locks.num.reset();
                if (vk == kVkScrollLock) mapped.keyboard_locks.scroll.reset();
              }
            }
          }
        } else {
          const auto& k = action.k;
          edges = props->key_mapper_.Apply({k.key_value, k.scan_code, k.extended},
              k.flag == KeyFlag::key_down, props->key_profile_, swap);
        }
      }
      auto& legacy = props->legacy_display_input_;
      const bool use_legacy = legacy.Target() >= 0 && !props->display_input_supported_;
      if (use_legacy && !focus_on_stream_window_ && !releasing)
        legacy.Select(props->peer_, props->selected_display_);
      const auto send = [&mapped, &legacy, use_legacy, &session = *props] {
        const auto bytes = mapped.to_json();
        const int result = use_legacy ? legacy.Send(session.peer_, bytes, false, false)
            : MiniRtcSendReliableDataFrame(session.peer_, bytes.data(), bytes.size(),
                                           session.keyboard_label_.c_str());
        if (result != 0) LOG_WARN("Send remote keyboard input failed, ret={}", result);
      };
      if (action.type == ControlType::keyboard_state) send();
      for (const auto& [key, down] : edges) {
        mapped.k = {key.key_value, key.scan_code, key.extended, down ? key_down : key_up};
        send();
      }
      continue;
    }
    const auto& payload = message;
    if (mouse) {
      std::lock_guard cursor_lock(props->remote_cursor_state_mutex_);
      props->cursor_presentation_.NoteInput(SDL_GetTicks());
    }
    // Keep Shift transitions, clicks and wheel gestures in the same reliable
    // order. Relative deltas are additive, so keep them ordered with button
    // edges as well. Only absolute hover can be superseded by a later move.
    auto& legacy = props->legacy_display_input_;
    if (legacy.Target() >= 0 && !props->display_input_supported_) {
      // DeskHub shows the main stream, including when a group follower
      // previously had a detached window in the foreground.
      if (!focus_on_stream_window_ && !releasing) legacy.Select(props->peer_, props->selected_display_);
      // Older X11 and macOS hosts scroll at the current pointer location.
      if (wheel && !action.m.relative) {
        RemoteAction position{};
        position.type = ControlType::mouse;
        position.m.flag = MouseFlag::move;
        position.m.x = action.m.x;
        position.m.y = action.m.y;
        position.pointer_sequence = ++pointer_sequence_;
        if (legacy.Send(props->peer_, position.to_json(), false, true) != 0) continue;
      }
      legacy.Send(props->peer_, payload, text, mouse_move && !action.m.relative);
      continue;
    }
    const int result = mouse_move && !action.m.relative
        ? MiniRtcSendDataFrame(props->peer_, payload.data(), payload.size(),
                        props->data_label_.c_str())
        : MiniRtcSendReliableDataFrame(
              props->peer_, payload.data(), payload.size(),
              props->keyboard_label_.c_str());
    if (result != 0) LOG_WARN("Send remote input failed, ret={}", result);
    if (result == 0 && mouse && !action.m.relative && !releasing) {
      // Shape-only feedback deliberately omits coordinates while we drive the
      // pointer. Move its local display/position together until the host echoes it.
      std::lock_guard lock(props->remote_cursor_state_mutex_);
      auto& state = props->remote_cursor_state_;
      state.display_id = action.mouse_display >= 0 ? action.mouse_display : props->selected_display_.load();
      state.x = action.m.x;
      state.y = action.m.y;
      state.position_valid = true;
      props->remote_cursor_remote_app_slot_ = action.remote_app_slot;
    }
  }
}

#ifdef _WIN32
namespace {
bool StartSharedHostService(bool offer_repair, std::string& error) {
  const auto service = platform::SiblingExecutablePath(L"crossdeck_service.exe");
  DWORD query_error = ERROR_SUCCESS;
  switch (QueryCrossDeskServiceRegistration(service.wstring(), &query_error)) {
    case ServiceRegistrationState::current:
      if (StartAndWaitForCrossDeskService()) return true;
      error = "The CrossDeck service did not start or respond";
      return false;
    case ServiceRegistrationState::query_failed:
      error = "Cannot query the CrossDeck service registration (Windows error " +
              std::to_string(query_error) + ")";
      return false;
    case ServiceRegistrationState::not_installed:
    case ServiceRegistrationState::repair_required:
      break;
  }
  if (offer_repair && !service.empty()) {
    const std::wstring prompt =
        L"The shared device ID needs the Windows service from this folder. "
        L"Register and restart the service using the following program?\n\n" +
        service.wstring();
    if (MessageBoxW(nullptr, prompt.c_str(), L"CrossDeck",
                    MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION | MB_SETFOREGROUND) == IDYES) {
      platform::SingleInstanceGuard command;
      if (command.TryAcquire(platform::InstanceRole::kServiceCli, error) !=
          platform::InstanceResult::kAcquired) {
        if (error.empty()) error = "Another service configuration is in progress";
        return false;
      }
      if (RepairCrossDeskService(service.wstring())) return true;
    }
  }
  error = "Repair the service from this installation with CrossDeck.exe --service-repair";
  return false;
}
}  // namespace

bool GuiRuntime::SetGuiAutostart(bool enabled, std::string& error) {
  // Saving unrelated preferences does not require reprovisioning an active
  // host. Enabling IP access separately already prepares the machine profile.
  if (enabled && SupportsServiceAutostart() && config_center_->IsIpDirectEnabled() &&
      (!shared_identity_ || !ServiceAutostartMatches(true)) &&
      !PrepareUnattendedLan()) {
    error = lan_error_;
    return false;
  }
  if (!enabled || shared_identity_ || !SupportsServiceAutostart())
    return config_center_->SetAutostart(enabled, error) == 0;
  if (settings_.Save() != 0) {
    error = "Cannot save local settings";
    return false;
  }

  std::unique_ptr<SharedHostIdentity> identity;
  const auto attach = [&](std::string& reason) {
    if (peer_) {
      CloseConnectionPeer();
      WaitForSessionCleanup();
    }
    bool retryable = false;
    identity = SharedHostIdentity::AttachGui(path_manager_->GetCachePath(),
        path_manager_->GetConfigPath() / "trusted-devices", false, reason, retryable);
    return identity != nullptr;
  };
  if (config_center_->SetAutostart(true, error, attach) != 0) return false;
  shared_identity_ = std::move(identity);
  managed_host_frontend_ = true;
  return true;
}

bool GuiRuntime::AttachExistingGuiIdentity(bool interactive, std::string& error) {
  const auto cache = path_manager_->GetCachePath();
  const auto trusted = path_manager_->GetConfigPath() / "trusted-devices";
  std::unique_ptr<SharedHostIdentity> identity;
  constexpr unsigned max_retries = 3;
  for (unsigned attempt = 0;; ++attempt) {
    bool retryable = false;
    if (!identity) {
      identity = SharedHostIdentity::AttachGui(cache, trusted, true,
                                              error, retryable);
    }
    if (identity) {
      if (config_center_->ApplySharedHostConfig(identity->HostConfig(), &retryable, true) == 0) {
        break;
      }
      error = retryable ? "Cannot save shared host configuration"
                        : "Invalid shared host configuration";
    }
    if (!retryable || attempt == max_retries) {
      LOG_ERROR("Cannot load the machine identity: {}", error);
      return false;
    }
    // Keep the GUI attached while retrying a config save. A process restart
    // would lose both the claim and the retry budget.
    std::this_thread::sleep_for(std::chrono::milliseconds(250u << attempt));
  }
  if (identity->OwnsRegistration()) {
    // The GUI owns RTC, but the installed service still assists secure desktops.
    // The standalone marker prevents the service from launching a second ID host.
    const auto service = platform::SiblingExecutablePath(L"crossdeck_service.exe");
    if (QueryCrossDeskServiceRegistration(service.wstring()) == ServiceRegistrationState::current &&
        !StartAndWaitForCrossDeskService())
      LOG_WARN("Desktop started without Windows secure desktop service assistance");
    shared_identity_ = std::move(identity);
    LOG_INFO("Manual desktop owns shared device registration");
    return true;
  }
  // Another owner holds the network lease, or unattended access is armed.
  // Never start a second registration if the frontend cannot attach.
  if (!StartSharedHostService(interactive, error)) {
    LOG_ERROR("Cannot attach to the shared host: {}", error);
    return false;
  }
  shared_identity_ = std::move(identity);
  managed_host_frontend_ = true;
  return true;
}
#endif

bool GuiRuntime::PublishSharedIdentity(bool include_config) {
#ifdef _WIN32
  if (managed_host_frontend_) {
    if (!include_config) return true;
    pending_local_config_ =
        {{"op", "config"}, {"config", config_center_->ExportSharedHostConfig()},
         {"keep_lan_policy", reconcile_host_lan_policy_},
         {"privacy_on_connect", config_center_->IsEnablePrivacyScreen()},
         {"privacy_display_off", config_center_->GetPrivacyScreenMode() == PrivacyScreenMode::display_off},
         {"request", ++next_local_config_request_}};
    local_config_sent_ = false;
    return true;  // Tick sends after startup/reattachment; errors return to the UI.
  }
  if (shared_identity_) {
    local_host_profile_dirty_ = true;
    std::string error;
    if (!shared_identity_->Publish(include_config ? config_center_->ExportSharedHostConfig()
                                                 : std::string{}, error)) {
      LOG_ERROR("Cannot synchronize the shared device identity: {}", error);
      return false;
    }
  }
#else
  (void)include_config;
#endif
  return true;
}

std::string GuiRuntime::DiagnosticDirectory() const {
  auto directory = path_manager_->GetConfigPath() / "diagnostics";
#ifdef _WIN32
  if (shared_identity_) directory = UnattendedDataPath() / "diagnostics";
#endif
  const auto utf8 = directory.u8string();
  return {utf8.begin(), utf8.end()};
}

bool GuiRuntime::UsesHostMirror(const std::string& id) const {
#ifdef _WIN32
  if (managed_host_frontend_ && !id.starts_with("lan/")) {
    std::lock_guard lock(endpoint_mutex_);
    return !endpoint_routes_.contains(id);
  }
#endif
  return false;
}

#ifdef _WIN32
int GuiRuntime::StartDeviceRegistration(const std::string& diagnostics, const std::string& announcements) {
  auto registration = std::make_shared<DeviceRegistration>(*this);
  registration_.store(registration);
  const int result = registration->Start(diagnostics, announcements);
  if (result != 0) registration_.store(nullptr);
  return result;
}
#endif

bool GuiRuntime::ApplyConnectionParams(const MiniRtcConnectionParams& params) {
  if (peer_ && PeerUpdateConnectionParams(peer_, params) != 0) return false;
#ifdef _WIN32
  // A prepared endpoint already has a settings snapshot. Active negotiations
  // retain their codec and transport until the next connection.
  for (const auto& [id, events] : endpoint_peers_)
    if (!events->endpoint_started_ &&
        MiniRtcUpdateConnectionParams(events->BoundPeer(nullptr), &params) != 0) return false;
#endif
  preferred_video_codec_ = params.video_codec;
  params_.hardware_acceleration = params.hardware_acceleration;
  params_.turn_mode = params.turn_mode;
  params_.desktop_encoding_mode = params.desktop_encoding_mode;
  return true;
}

void GuiRuntime::HideDeviceIdentity() {
  client_id_[0] = password_saved_[0] = 0;
  signal_connected_ = false;
  signal_status_ = MiniRtcSignalClosed;
  device_presence_cache_.SetSignalConnected(false);
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().SetIdentity("");
#endif
}

MiniRtcVideoCodec GuiRuntime::ResolvedPreferredVideoCodec() const {
  if (!config_center_) return MiniRtcVideoCodecH265;
  if (config_center_->GetVideoEncodeFormat() !=
      ConfigCenter::VIDEO_ENCODE_FORMAT::AUTO) {
    return config_center_->GetPreferredVideoCodec();
  }
  if (!dll_log_path_.empty()) {
    MiniRtcSetLogDirectory(dll_log_path_.c_str());
  }
  MiniRtcVideoCapabilities caps{};
  caps.struct_size = sizeof(caps);
  if (MiniRtcQueryVideoCapabilities(&caps) == 0) {
    return config_center_->ResolvePreferredVideoCodec(caps);
  }
  return config_center_->GetPreferredVideoCodec();
}

bool GuiRuntime::UpdateNetworkTime() {
  // A local host pipe must remain available even without internet access.
  // Never send independent UDP queries in IP-only mode or through a proxy policy.
  const bool want_roughtime =
      config_center_->IsRoughtimeEnabled() || roughtime_auto_triggered_;
  const bool enabled = want_roughtime && IdConnectionsAllowed() &&
                       config_center_->GetProxySettings().mode == ProxyMode::Off;
  network_time_ = roughtime_.Poll(enabled);
  return !enabled || network_time_ == NetworkTimeStatus::Ready;
}

int GuiRuntime::CreateConnectionPeer() {
  if (!managed_host_frontend_ && server_switching_) return 0;
  // A managed GUI uses the service registration for its cloud endpoint.
  if (!managed_host_frontend_ && !IdConnectionsAllowed()) return 0;
  if (!managed_host_frontend_ && !config_center_->HasValidSignalingProxy()) {
    signal_status_ = MiniRtcSignalFailed;
    return -1;
  }
  if (!UpdateNetworkTime() && !managed_host_frontend_) return 0;
  // Tick retries after the old peer's leave notification and socket shutdown.
  if (connection_peer_cleanup_.valid()) return 0;
  const auto server = config_center_->ActiveServer();
  if (!managed_host_frontend_ && config_center_->IsSelfHosted() &&
      (!SignalServer::Parse(server.host, server.port) ||
       (settings_.ActiveIdentity().empty() && (!settings_.UnassignedIdentity().empty() ||
                                               settings_.HasPendingPasswordChange())))) {
    HideDeviceIdentity();
    return 0;
  }
  {
    std::unique_lock lock(remote_sessions_mutex_);
    peer_events_ = std::make_shared<PeerEventHandler>(*this, unattended_host_ ? nullptr : thumbnail_);
    peer_events_->BindRegistration(server.Key(), ++registration_generation_);
  }
  params_.use_cfg_file = false;

  std::string signal_server_ip;
  int signal_server_port;

  if (config_center_->IsSelfHosted()) {
    signal_server_ip = config_center_->GetSignalServerHost();
    signal_server_port = config_center_->GetSignalServerPort();

    const bool use_cached_id = settings_.LoadCachedSelfHostedIdentity();
    if (use_cached_id && strlen(self_hosted_id_) > 0) {
      memset(&self_hosted_user_id_, 0, sizeof(self_hosted_user_id_));
      strncpy(self_hosted_user_id_, self_hosted_id_,
              sizeof(self_hosted_user_id_) - 1);
      self_hosted_user_id_[sizeof(self_hosted_user_id_) - 1] = '\0';
      params_.user_id = self_hosted_user_id_;
    } else {
      memset(&self_hosted_user_id_, 0, sizeof(self_hosted_user_id_));
      params_.user_id = self_hosted_user_id_;
      LOG_INFO(
          "Using empty id for self-hosted server, server will assign new id");
    }
  } else {
    signal_server_ip = config_center_->GetDefaultServerHost();
    signal_server_port = config_center_->GetDefaultSignalServerPort();
    settings_.ActivateCachedPublicIdentity();
    params_.user_id = client_id_with_password_;
  }

  const bool self_hosted = config_center_->IsSelfHosted();
  const std::string pending_identity =
      settings_.PendingPasswordChangeIdentity(
          self_hosted, signal_server_ip, signal_server_port);
  bool try_pending_identity = false;
  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    if (pending_identity.empty()) {
      credential_recovery_in_progress_ = false;
      credential_recovery_attempt_pending_ = false;
      credential_recovery_action_ = CredentialRecoveryAction::Idle;
    } else if (!credential_recovery_in_progress_) {
      credential_recovery_in_progress_ = true;
      credential_recovery_attempt_pending_ = true;
      LOG_INFO("Recovering an interrupted password change");
    }
    try_pending_identity = credential_recovery_in_progress_ &&
                           credential_recovery_attempt_pending_ &&
                           !pending_identity.empty();
  }

  const char *active_identity =
      self_hosted ? self_hosted_user_id_ : client_id_with_password_;
#if defined(__linux__) && !defined(__OHOS__)
  // Publish the committed identity; an unconfirmed recovery credential must
  // not be advertised as the current connection password.
  HeadlessConsole::Instance().SetIdentity(active_identity);
#endif
  const std::string login_identity =
      try_pending_identity ? pending_identity : std::string(active_identity);
  std::memset(connection_login_identity_, 0,
              sizeof(connection_login_identity_));
  std::strncpy(connection_login_identity_, login_identity.c_str(),
               sizeof(connection_login_identity_) - 1);
  params_.user_id = connection_login_identity_;

  // self hosted server config
  strncpy(signal_server_ip_self_, config_center_->GetSignalServerHost().c_str(),
          sizeof(signal_server_ip_self_) - 1);
  signal_server_ip_self_[sizeof(signal_server_ip_self_) - 1] = '\0';
  int signal_port = config_center_->GetSignalServerPort();
  if (signal_port > 0) {
    strncpy(signal_server_port_self_, std::to_string(signal_port).c_str(),
            sizeof(signal_server_port_self_) - 1);
    signal_server_port_self_[sizeof(signal_server_port_self_) - 1] = '\0';
  } else {
    signal_server_port_self_[0] = '\0';
  }
  // peer config
  strncpy((char *)params_.signal_server_ip, signal_server_ip.c_str(),
          sizeof(params_.signal_server_ip) - 1);
  params_.signal_server_ip[sizeof(params_.signal_server_ip) - 1] = '\0';
  params_.signal_server_port = signal_server_port;
  // MiniRTC selects the available hardware backend and falls back to software.
  params_.hardware_acceleration = true;
#if defined(_WIN32) || (defined(__linux__) && !defined(__OHOS__)) || defined(__APPLE__)
  // Retain decoder textures or pooled planes for presentation. Snapshots and
  // renderers without native interop can still request packed CPU NV12.
  params_.native_video_output = true;
#else
  params_.native_video_output = false;
#endif
  if (!dll_log_path_.empty()) {
    MiniRtcSetLogDirectory(dll_log_path_.c_str());
  }
  preferred_video_codec_ = ResolvedPreferredVideoCodec();
  params_.turn_mode = static_cast<MiniRtcTurnMode>(config_center_->GetTurnMode());
  params_.direct_start_bitrate_bps = config_center_->GetDirectStartBitrateBps();
  params_.relay_start_bitrate_bps = config_center_->GetRelayStartBitrateBps();
  params_.disable_receiver_padding_probing =
      config_center_->IsReceiverPaddingProbingDisabled();
  params_.enable_srtp = config_center_->IsEnableSrtp();
  params_.desktop_encoding_mode = config_center_->GetDesktopEncodingMode();
  params_.video_content_type = MiniRtcVideoContentTypeScreenContent;
  // Bootstrap outgoing media with fixed defaults. Live overrides come only
  // from the authorized controller and apply to its connection on this host.
  params_.video_quality = MiniRtcVideoQualityHigh;
  params_.video_frame_rate = 60;
  params_.video_degradation_preference =
      MiniRtcVideoDegradationPreferenceMaintainResolution;
  params_.on_receive_video_buffer = nullptr;
  params_.on_receive_audio_buffer = PeerEventHandler::OnReceiveAudioBuffer;
  params_.on_receive_data_buffer = PeerEventHandler::OnReceiveDataBuffer;

  params_.on_signal_status = PeerEventHandler::OnSignalStatus;
  params_.on_signal_message = PeerEventHandler::OnSignalMessage;
  params_.on_signal_exchange = PeerEventHandler::OnSignalExchange;
  params_.on_connection_status = PeerEventHandler::OnConnectionStatus;
  params_.on_net_status_report = PeerEventHandler::OnNetStatusReport;

  params_.user_data = peer_events_.get();

  // The previous peer may have left a terminal status behind. Reset it before
  // Init() starts emitting callbacks for the newly selected server.
  signal_connected_ = false;
  device_presence_cache_.SetSignalConnected(false);
  need_to_send_recent_connections_ = true;
  signal_status_ = MiniRtcSignalConnecting;

  // Complete slow headless display setup before connecting to signaling.
#ifdef _WIN32
  if (unattended_host_) {
    if (devices_.EnsureCaptureReady() != 0) return -1;
    const auto cache = (path_manager_->GetCachePath() / "announcement_catalog").u8string();
    const int result = StartDeviceRegistration(DiagnosticDirectory(), {cache.begin(), cache.end()});
    if (result == 0) AnnounceEndpoint();
    return result;
  }
#endif
  {
    std::unique_lock lock(remote_sessions_mutex_);
    peer_ = config_center_->CreateIdPeer(&params_, dll_log_path_.c_str(), preferred_video_codec_);
    // Keep local settings/repair available when the managed host's proxy is invalid.
#ifdef _WIN32
    endpoint_transport_configured_ = peer_ != nullptr;
    if (!peer_ && managed_host_frontend_)
      peer_ = MiniRtcCreatePeerWithVideoCodec(&params_, dll_log_path_.c_str(), preferred_video_codec_);
#endif
  }
  if (peer_) {
#if CROSSDESK_HAS_DEVICE_CLI
    // One-shot device management needs signaling only. Never initialize
    // capture or accept a remote session from a CLI process.
    if (device_cli_only_) {
      return MiniRtcInitRegistration(peer_, [](const MiniRtcSessionSignal*, void*) { return -1; });
    }
#endif
    LOG_INFO("Create peer instance successful");
    LOG_DEBUG("Local client id: [{}]", client_id_);
#ifdef _WIN32
    if (managed_host_frontend_) {
      if (!local_host_) local_host_ = std::make_shared<LocalHostChannel>(false);
      std::weak_ptr<LocalHostChannel> channel = local_host_;
      initialized_endpoint_device_.clear();
      BindLocalPeer(peer_, [this](const std::string& id) { return UsesHostMirror(id); },
                    [this, channel](nlohmann::json message) {
        if (message.contains("id")) {
          std::lock_guard lock(local_host_state_mutex_);
          const auto found = mirrored_controllers_.find(message.at("id").get<std::string>());
          if (found == mirrored_controllers_.end()) return false;
          message["epoch"] = found->second;
        }
        const auto connection = channel.lock();
        return connection && connection->Send(message);
      }, {});
      SendLocalHostHello();
      LOG_INFO("GUI waiting for persistent host status");
      return 0;
    }
#endif

    // An incoming connection snapshots the stream names as soon as signaling
    // starts. Enumerate displays without instantiating heavy capture backends.
    const auto lightweight_displays = devices_.EnumerateDisplaysLightweight();
    RegisterStreams(peer_, (std::max)(size_t{1}, lightweight_displays.size()));
    MiniRtcAddDataStream(peer_, web_clipboard::kStream, true);
    MiniRtcSetDiagnosticDirectory(peer_, DiagnosticDirectory().c_str());
    const auto announcement_cache = path_manager_->GetCachePath() / "announcement_catalog";
    const auto utf8 = announcement_cache.u8string();
    MiniRtcSetAnnouncementCacheDirectory(peer_, std::string(utf8.begin(), utf8.end()).c_str());
    const int ret = MiniRtcInit(peer_);
    if (ret == 0) {
      LOG_INFO("Peer initialization finished");
    } else {
      CloseConnectionPeer();
      signal_status_ = MiniRtcSignalFailed;
    }
    return ret;
  }
  LOG_ERROR("Create peer instance failed");
  return -1;
}

void GuiRuntime::ReloadRecentConnections() {
  int ret = thumbnail_->LoadThumbnail(recent_connections_);
  if (!ret) {
    LOG_INFO("Load recent connection thumbnails");
  }
  reload_recent_connections_ = false;

  recent_connection_ids_.clear();
  for (const auto &conn : recent_connections_) {
    if (conn.second.controller_id.empty() && conn.second.lan.address.empty())
      recent_connection_ids_.push_back(conn.first);
  }
  need_to_send_recent_connections_ = true;
}

void GuiRuntime::QueueIncomingHistory(const IncomingHistory& history) {
  // Called under connection_status_mutex_. Several simultaneous LAN sessions
  // can originate from one IP address. Only the latest admission owns its row.
  auto& pending = pending_controller_history_[{history.store, history.record.remote_id}];
  if (pending.generation <= history.generation) pending = history;
}

void GuiRuntime::FlushIncomingHistory() {
  decltype(pending_controller_history_) pending;
  {
    std::unique_lock lock(connection_status_mutex_);
    pending.swap(pending_controller_history_);
  }
  for (const auto& [_, history] : pending) {
    if (history.store->SaveIncomingConnection(history.record, history.generation) != 0)
      LOG_ERROR("Failed to save incoming connection");
    else if (history.store == thumbnail_)
      reload_recent_connections_ = true;
  }
}

void GuiRuntime::HandleRecentConnections() {
  FlushIncomingHistory();
  if (thumbnail_ && session_cleanup_tasks_.empty()) {
    std::vector<std::shared_ptr<RemoteSession>> sessions;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (const auto& [_, props] : remote_sessions_)
        if (props && !props->closing_ && props->was_connected_ &&
            props->recent_connection_dirty_.exchange(false))
          sessions.push_back(props);
    }
    for (const auto& props : sessions) {
      std::string host_name;
      HostPlatform platform;
      {
        std::lock_guard lock(props->remote_version_mutex_);
        host_name = props->remote_host_name_;
        platform = props->recent_platform_;
      }
      // Record a successful connection before a preview or host info arrives.
      // The close path still updates its final thumbnail. Remember password
      // controls only credential storage, not whether this device is listed.
      const auto direct = props->lan_session_;
      const Thumbnail::LanTarget target =
          direct ? Thumbnail::LanTarget{direct->target.address,
                                        direct->target.port,
                                        direct->channel->peer_fingerprint}
                 : Thumbnail::LanTarget{};
      const auto& record_id = props->DeviceRecordId();
      if (props->history_store_ && props->history_store_->SaveToThumbnail(
              nullptr, 0, 0, record_id, host_name,
              props->remember_password_ ? props->remote_password_ : "",
              platform, direct ? &target : nullptr, props->history_generation_,
              props->history_password_revision_, props->used_temporary_password_,
              &props->password_save_failed_) == 0)
        reload_recent_connections_ = true;
      else
        LOG_ERROR("Failed to save recent connection");
      if (props->password_save_failed_ && !props->stream_window_open_ &&
          !props->password_save_warning_shown_) {
        password_save_warning_ = true;
        props->password_save_warning_shown_ = true;
      }
    }
  }
  if (session_cleanup_tasks_.empty() && reload_recent_connections_ && thumbnail_) {
    uint32_t now_time = SDL_GetTicks();
    if (now_time - recent_connection_image_save_time_ >= 50) {
      ReloadRecentConnections();
    }
  }
}

void GuiRuntime::NotifyActivePeersNetworkChanged(bool has_active_network) {
  std::vector<std::shared_ptr<gui_detail::RemoteSession>> active_sessions;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    active_sessions.reserve(remote_sessions_.size());
    for (const auto& [_, props] : remote_sessions_) {
      if (props && !props->closing_ && !props->lan_session_ && props->peer_) {
        active_sessions.push_back(props);
      }
    }
  }
  std::unordered_set<MiniRtcPeerPtr*> notified;
  for (const auto& props : active_sessions) {
    if (!props || props->closing_ || !props->peer_) continue;
    if (has_active_network &&
        props->connection_status_.load() == MiniRtcConnectionConnected) {
      std::lock_guard lock(props->privacy_status_mutex_);
      props->privacy_query_requested_ = true;
    }
    if (notified.insert(props->peer_).second) {
      const int ret =
          PeerNotifyNetworkChanged(props->peer_, has_active_network);
      if (ret != 0) {
        LOG_WARN("PeerNotifyNetworkChanged failed for session {} (ret={})",
                 props->remote_id_, ret);
      }
    }
  }
  if (peer_ && !IsLocalPeer(peer_) && notified.insert(peer_).second) {
    const int ret = PeerNotifyNetworkChanged(peer_, has_active_network);
    if (ret != 0) {
      LOG_WARN("PeerNotifyNetworkChanged failed for host peer (ret={})", ret);
    }
  }
}
} // namespace crossdesk
