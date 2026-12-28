/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _GUI_RUNTIME_H_
#define _GUI_RUNTIME_H_

#include <atomic>
#include <functional>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <set>
#include <string>
#include <string_view>

#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
namespace crossdesk::unlock { struct HostExchange; }
#endif

#include "desktop_automation.h"
#include "features/clipboard/clipboard_controller.h"
#include "features/devices/session_device_manager.h"
#include "features/devices/microphone_capture.h"
#include "features/devices/virtual_microphone.h"
#include "features/file_transfer/file_transfer_manager.h"
#include "features/input/gamepad_host_manager.h"
#include "features/input/keyboard_controller.h"
#include "features/input/remote_input_dispatcher.h"
#include "features/settings/settings_manager.h"
#include "features/settings/remote_display_settings_store.h"
#include "network/lan/lan_session_manager.h"
#include "privacy_controller.h"
#include "runtime/gui_state.h"
#include "runtime/disconnect_lock_policy.h"
#include "runtime/display_dpi_runtime.h"
#include "runtime/display_resolution_restoration.h"
#include "application/remote_update_reconnect.h"
#include "runtime/announcement_inbox.h"
#include "runtime/extended_display_runtime.h"
#include "runtime/peer_event_handler.h"
#include "runtime/peer_transport.h"
#include "runtime/port_forward_runtime.h"
#include "runtime/remote_app_runtime.h"
#include "runtime/shell_runtime.h"
#include "runtime/roughtime.h"
#include "runtime/privacy_session_policy.h"
#include "runtime/trusted_devices.h"
#ifdef __APPLE__
#include "platform/macos/gui/runtime/mac_permission_migration.h"
#endif
#ifdef _WIN32
#include "local_host_channel.h"
#include "platform/windows/gui/application/id_session_router.h"
#include "platform/windows/gui/runtime/session_microphone_defaults.h"
#include "platform/windows/gui/runtime/vb_cable_setup.h"
#include "platform/windows/input/locked_mouse_motion.h"
#include "platform/windows/virtual_display/adaptive_display_matcher.h"
#include "runtime/host_ip_policy.h"
#include "runtime/local_host_status.h"
#endif

namespace crossdesk {

#ifdef _WIN32
class DeviceRegistration;
#endif

// Thread-safe snapshot of a remote-update session (either a dedicated headless
// remote_update_only session or a borrowed active session).
struct RemoteUpdateSessionSnapshot {
  bool session_exists = false;
  bool connected = false;
  bool connecting = false;
  bool closing = false;
  bool connection_established = false;
  MiniRtcConnectionStatus connection_status = MiniRtcConnectionClosed;
  bool host_info_received = false;
  bool remote_update_only = false;
  bool supports_headless_remote_update = false;
  bool remote_update_supported = false;
  bool silent_capable = false;
  bool requires_local_auth = false;
  bool legacy_downgraded = false;
  bool restarting_pending = false;
  bool password_required = false;
  bool auth_in_progress = false;
  int auth_retry_after = 0;
  std::string session_id;
  std::string current_version;
  std::string latest_version;
  RemoteUpdateStage stage = RemoteUpdateStage::idle;
  int download_percent = 0;
  int estimated_restart_seconds = 0;
  std::string reason;
  std::string join_error;
  HostPlatform remote_platform = HostPlatform::Unknown;
  bool is_lan = false;
  std::string lan_address;
  unsigned lan_port = 0;
};

struct HeadlessRemoteUpdateConnectResult {
  bool ok = false;
  bool reused_existing_session = false;
  std::string session_id;
  std::string error;
};

// Thread-safe snapshot of session lock-screen unlock capabilities and status.
struct SessionUnlockSnapshot {
  unlock::Step step = unlock::Step::idle;
  bool is_windows = false;
  bool is_linux = false;
  bool is_macos = false;
  bool allow_blank = false;
  std::string default_mode = unlock::kPasswordMode;
  bool password_supported = true;
  bool pin_supported = false;
  uint64_t cooldown_remaining_ms = 0;
  std::string submitted_mode = unlock::kPasswordMode;
  std::string result_reason;
  std::string notice;
  bool request_in_flight = false;
  bool manual_trigger = false;
  std::string offer_nonce;
};

// Thread-safe snapshot of cross-platform remote lock-screen detection state.
struct RemoteScreenLockSnapshot {
  bool received = false;
  bool locked = false;
  bool unlockable = false;
  bool password_supported = false;
  bool pin_supported = false;
  uint8_t default_mode = 0;  // 0 = password, 1 = pin
  uint32_t cooldown_remaining_ms = 0;
  uint32_t revision = 0;
  std::string platform;
  std::string reason;
  bool fallback_from_service_status = false;
};

// Shared GUI runtime. It owns subsystem controllers and cross-cutting session
// state, but no window lifecycle, UI view, or transport callback methods.
class GuiRuntime : protected gui_detail::GuiState {
 public:
  // Thread-safe controller APIs for headless home remote update.
  std::shared_ptr<gui_detail::RemoteSession> FindActiveSessionForDevice(
      const std::string& remote_id, const std::string& lan_address = {},
      unsigned lan_port = 0) const;
  HeadlessRemoteUpdateConnectResult OpenHeadlessRemoteUpdateSession(
      const std::string& remote_id, const std::string& password = {},
      bool remember_password = false, bool is_lan = false,
      const std::string& lan_address = {}, unsigned lan_port = 0,
      bool bypass_presence_check = true);
  bool SendRemoteUpdateCommandToSession(const std::string& session_id,
                                        RemoteUpdateAction command_action);
  RemoteUpdateSessionSnapshot GetRemoteUpdateSessionSnapshot(
      const std::string& session_id) const;
  void CloseHeadlessRemoteUpdateSession(const std::string& session_id);
  bool ConsumeRemoteUpdateRestartPending(
      const std::string& session_id,
      RemoteUpdateReconnectTracker::Target* out_target = nullptr);

  // Thread-safe controller & host APIs for Extended Display mode.
  bool SendExtendedDisplayCommand(const std::string& remote_id,
                                  ExtendedDisplayCommand cmd);
  bool UpdateExtendedDisplayLayout(const std::string& remote_id,
                                   ExtendedDisplayPlacement placement,
                                   int width, int height, int refresh_rate,
                                   bool allow_input, int dpi_percent = 0,
                                   bool has_custom_position = false,
                                   int custom_left = 0, int custom_top = 0);
  bool SetExtendedDisplayAllowInput(const std::string& remote_id,
                                    bool allow_input);
  bool SetExtendedDisplayPlacement(const std::string& remote_id,
                                   ExtendedDisplayPlacement placement,
                                   bool clear_custom_position = true);
  bool SetExtendedDisplayDpiPercent(const std::string& remote_id,
                                    int dpi_percent);
  bool SetExtendedDisplayCustomPosition(const std::string& remote_id,
                                        int custom_left, int custom_top);
  bool RequestExtendedDisplayDriverInstall(const std::string& remote_id);
  bool StopExtendedDisplay(const std::string& remote_id);
  bool GetCurrentExtendedDisplayStatus(
      const std::string& remote_id, ExtendedDisplayStatus* out_status) const;
  ExtendedDisplayClientSnapshot GetExtendedDisplaySnapshot(
      const std::string& remote_id) const;
  void SetExtendedDisplayStatusCallback(
      ExtendedDisplayRuntime::StatusCallback cb);
  ExtendedDisplayHostCapability QueryHostExtendedDisplayCapability() const;
  bool RemapHostExtendedDisplayCursor(const std::string& remote_id,
                                      double abs_x, double abs_y,
                                      float* norm_x, float* norm_y,
                                      bool* in_bounds) const;
  void TickExtendedDisplay();

  // Thread-safe controller APIs for RemoteApp (application-level remote control).
  bool RequestRemoteAppList(const std::string& remote_id);
  bool SelectRemoteAppWindow(const std::string& remote_id, uint64_t window_id,
                             int slot = 0);
  bool ExitRemoteApp(const std::string& remote_id, int slot = 0,
                     bool exit_all = false);
  bool RestoreRemoteAppWindow(const std::string& remote_id,
                              uint64_t window_id = 0, int slot = 0);
  bool MaximizeRemoteAppWindow(const std::string& remote_id,
                               uint64_t window_id = 0, int slot = 0);
  bool SendRemoteAppMaximizeWindow(const std::string& remote_id, int slot = 0);
  bool SendRemoteAppRestoreWindow(const std::string& remote_id, int slot = 0);
  void SetRemoteAppBeginLocalMoveCallback(
      RemoteAppRuntime::BeginLocalMoveCallback cb);
  bool FocusRemoteAppWindow(const std::string& remote_id,
                            uint64_t window_id = 0, int slot = 0);
  bool CloseRemoteAppWindow(const std::string& remote_id,
                            uint64_t window_id = 0, int slot = 0);
  bool ResizeRemoteAppWindow(const std::string& remote_id,
                             uint64_t window_id, int width, int height,
                             int slot = 0);
  RemoteAppSnapshot GetRemoteAppSnapshot(const std::string& remote_id) const;
  bool IsRemoteAppSupported(const std::string& remote_id) const;
  bool IsRemoteAppActive(const std::string& remote_id) const;

  // Thread-safe controller helpers for extended 5-tier video quality, Windows
  // Hello PIN dual-track unlock, and Local IME keyboard capture routing.
  bool HostSupportsExtendedVideoQuality(const std::string& remote_id) const;
  int ClampVideoQualityForSession(const std::string& remote_id,
                                  int quality) const;
  SessionUnlockSnapshot GetSessionUnlockSnapshot(
      const std::string& remote_id) const;
  RemoteScreenLockSnapshot GetRemoteScreenLockSnapshot(
      const std::string& remote_id) const;
  bool RequestSessionUnlock(gui_detail::RemoteSession& session,
                            bool manual = true);
  bool RequestSessionUnlock(
      const std::shared_ptr<gui_detail::RemoteSession>& session,
      bool manual = true);
  bool RequestSessionUnlock(const std::string& remote_id, bool manual = true);
  bool SubmitWindowsUnlock(const std::string& remote_id,
                           std::string_view secret, bool remember,
                           bool blank = false,
                           std::string_view mode = unlock::kPasswordMode);
  bool SubmitWindowsUnlock(
      const std::shared_ptr<gui_detail::RemoteSession>& session,
      std::string_view secret, bool remember, bool blank = false,
      std::string_view mode = unlock::kPasswordMode);
  void SetLocalImeEnabled(bool enabled);
  void SetLocalImeComposing(bool composing);
  bool IsLocalImeEnabled() const;
  bool IsLocalImeComposing() const;

  // Host-side cursor coordinate remapping for controllers in RemoteApp mode.
  // Returns true if |state| was remapped into the active window's normalized
  // coordinates; returns false when |remote_id| is in desktop mode.
  bool RemapCursorStateForController(const std::string& remote_id,
                                     const std::vector<DisplayInfo>& displays,
                                     CursorState* state,
                                     int* out_remote_app_slot = nullptr) const;
  void TickRemoteApp();
  void TickGamepadHost();

  // Thread-safe host-side Remote Shell (CLI Shell) status and policy APIs.
  using RemoteShellSessionSummary = crossdesk::RemoteShellSessionSummary;
  std::size_t ActiveRemoteShellSessionCount() const;
  std::vector<RemoteShellSessionSummary> GetActiveRemoteShellSessions() const;
  uint64_t RemoteShellStatusRevision() const;
  void DisconnectAllRemoteShellSessions(
      const std::string& reason = "host_disconnected");
  void DisconnectRemoteShellSessionsForPeer(
      const std::string& remote_id,
      const std::string& reason = "host_disconnected");
  void SyncHostRemoteShellPolicy(bool announce_capabilities = true);
  void TickRemoteShell();

 protected:
  using FileTransferState = gui_detail::FileTransferState;
  using RemoteSession = gui_detail::RemoteSession;

  GuiRuntime();
  ~GuiRuntime();

  std::filesystem::path LanDirectory() const;
  void InitializeLan();
  void ApplyLanSettings();
  bool LanAvailable() const;
  void TickLan();
  void BeginShutdown();
  bool ShutdownDrained();
  void NotifyActivePeersNetworkChanged(bool has_active_network);
  void RegisterStreams(MiniRtcPeerPtr* peer, size_t display_count);
  void ConnectLan(const std::string& address, unsigned port,
                  std::string password, bool remember_password, RemoteSession::StartMode mode);
  int WithController(
      const std::string& id,
      const std::function<int(MiniRtcPeerPtr*, const std::string&)>& operation,
      bool require_trusted = true);
  int SendControllerData(const std::string& id, const char* data, size_t size,
                         const char* label);
  // Caller holds remote_sessions_mutex_.
  std::shared_ptr<PeerEventHandler> ControllerEventsLocked(const std::string& id);
  std::shared_ptr<PeerEventHandler> ControllerEvents(const std::string& id);
  std::vector<std::string> ConnectedControllers(uint64_t* newest_epoch = nullptr);
  std::unique_ptr<lan::SessionManager> lan_;
  std::string lan_error_, lan_expected_key_;
  bool lan_saved_password_ = false;

  struct CloudInviteState {
    std::mutex mutex;
    TemporaryPassword active;
    std::string device, host, request, action;
    int port = 0;
    uint64_t sequence = 0;
    TemporaryPassword::Clock::time_point sent{};
    TemporaryPassword::WallClock::time_point wall_sent{};
    bool confirmed = false;
    bool error = false;
  } cloud_invite_;
  std::atomic<bool> refresh_cloud_invite_{true};
  void ReceiveCloudInvite(const nlohmann::json& message);
  std::shared_ptr<lan::Session> lan_connecting_;
  bool lan_stopping_ = false;
  bool lan_waiting_for_time_ = false;
  bool stopping_ = false;
  std::chrono::steady_clock::time_point shutdown_report_at_{};
  struct LanController {
    std::shared_ptr<lan::Session> session;
    std::shared_ptr<PeerEventHandler> events;
  };
  // Protected by remote_sessions_mutex_; snapshots acquire callback leases
  // before releasing that lock, so removal cannot race a raw Peer use.
  std::map<std::string, LanController> lan_controllers_;
  std::string DiagnosticDirectory() const;
  std::atomic<uint64_t> registration_generation_{0};
  std::atomic<bool> server_switching_{false};
  void HideDeviceIdentity();
  int CreateConnectionPeer();
  // Called only on the owning GUI/host thread. A managed frontend may keep
  // its registered host proxy while the network policy drains its ID peers.
  bool IdConnectionsAllowed() const;
  struct IdPeerClose {
    std::string transmission_id;
    std::function<void()> destroy;
    // An invalid future retains a failed teardown for the next policy change.
    std::shared_future<void> completion;
  };
  std::vector<IdPeerClose> id_peer_closes_;
  std::shared_future<void> QueueIdClose(std::function<void()> destroy, std::string transmission_id);
  std::shared_future<void> QueueIdPeerClose(MiniRtcPeerPtr* peer,
      std::shared_ptr<PeerEventHandler> events, std::string transmission_id);
  IdPeerClose* FindIdPeerClose(const std::string& id);
  void PollIdPeerCloses();
  void RetryFailedIdPeerCloses();
  bool IdPeerCleanupFailed() const;
  bool IdConnectionsStopped() const;
  bool DetachedHostFrontend() const {
#ifdef _WIN32
    return managed_host_frontend_ && local_host_ && !local_host_->Connected();
#else
    return false;
#endif
  }
  int ConnectTo(const std::string& remote_id, const char* password,
                bool remember_password, bool bypass_presence_check = false,
                RemoteSession::StartMode mode = {});
  void InitializeViewerPreferences(RemoteSession& session, std::string device);
  void SaveToolbarPreference(RemoteSession& session, bool ToolbarPreferences::*setting, bool enabled);
  // UI thread: mute this receiver without stopping audio for other controllers.
  void MuteRemoteAudio(const std::shared_ptr<RemoteSession>& props);
  void UnmuteRemoteAudio(const std::shared_ptr<RemoteSession>& props);
  bool EffectiveMuteLocalAudio() const;
  bool RemoteForceMuteLocalAudio() const;
  bool SupportsRemoteHostAudioMute() const;
  void HandleHostAudioCommand(const std::string& remote_id,
                              const HostAudioCommand& command);
  void HandleGamepadState(const std::string& remote_id,
                          const GamepadState& state);
  void SendGamepadRumble(const std::string& remote_id,
                         const GamepadRumble& rumble);
  void SendGamepadHostStatus(const std::string& remote_id,
                             const GamepadHostStatus& status);
  void BroadcastGamepadHostStatus(const GamepadHostStatus& status);
  void ResetRemoteHostAudioOverride(bool refresh_capture = true);
  void SyncHostAudioAfterLocalSettingChange();
  bool HandleLocalAudioMuteFailure();
  void SendHostAudioStatus(const std::string& remote_id,
                           const HostAudioStatus& status);
  void SendCurrentHostAudioStatus(const std::string& remote_id);
  void BroadcastHostAudioStatus(const HostAudioStatus& status);
  void RefreshHostSpeakerCaptureOptions();
  void ToggleMicrophone(const std::shared_ptr<RemoteSession>& session);
  void TickMicrophone();
  void StopMicrophone(RemoteSession::MicrophoneUi result = RemoteSession::MicrophoneUi::off);
  void HandleMicrophoneRequest(const std::string& id, PeerEventHandler* source,
                               MicrophoneControl request);
  void QueueMicrophoneRequest(const std::string& id, PeerEventHandler* source,
                              MicrophoneControl request);
  void FlushPendingMicrophoneRequests();
  void ClearPendingMicrophoneRequests(const std::string& id);
  void ReceiveMicrophoneAudio(const std::string& id, PeerEventHandler* source,
                              const char* data, size_t size, uint32_t ipc_request = 0);
  void ReleaseIncomingMicrophone(const std::string& id);
  void HandleMicrophoneDeviceRemoved(uint32_t device);
  void SendMicrophoneStatus(const std::string& id, MicrophoneControl status);
  void EnsureHostMicrophoneAudioSubsystem();
  void ReleaseHostMicrophoneAudioSubsystemIfIdle();
  struct PendingMicrophoneRequest {
    std::string remote_id;
    std::weak_ptr<PeerEventHandler> source;
    MicrophoneControl request{};
  };
  std::mutex pending_microphone_requests_mutex_;
  std::deque<PendingMicrophoneRequest> pending_microphone_requests_;
  std::atomic<bool> host_microphone_audio_acquired_{false};
  MicrophoneCapture microphone_capture_;
  std::shared_ptr<RemoteSession> microphone_target_;  // UI thread.
  uint32_t next_microphone_request_ = 0;
  std::chrono::steady_clock::time_point microphone_reply_deadline_{};
  bool microphone_capture_started_ = false;
  std::mutex incoming_microphone_mutex_;
  VirtualMicrophone virtual_microphone_;
#ifdef _WIN32
  // The setup job is shared by Settings and the authorized controller waiting for it.
  void RefreshVbCableEndpoint();
  void StartVbCableSetupLocked();
  void PollVbCableSetup();
  std::future<VbCableSetup> vb_cable_job_;
  std::atomic<VbCableSetup> vb_cable_state_{VbCableSetup::idle};
  SessionMicrophoneDefaults session_microphone_defaults_;
  struct PendingMicrophone {
    std::string controller;
    uint32_t request;
    std::weak_ptr<PeerEventHandler> source;
  };
  std::optional<PendingMicrophone> pending_microphone_;
#endif
  std::string incoming_microphone_controller_;
  uint32_t incoming_microphone_request_ = 0;
  mutable std::mutex host_audio_mutex_;
  std::optional<bool> remote_mute_local_audio_override_;
  uint32_t host_audio_status_revision_ = 0;
  bool last_local_mute_audio_setting_ = false;
  bool last_local_mute_audio_initialized_ = false;
  int RequestSingleDevicePresence(const std::string& remote_id,
                                  const char* password, bool remember_password,
                                  RemoteSession::StartMode mode);
  bool CanRegisterDevice();
  Roughtime roughtime_;
  bool roughtime_auto_triggered_ = false;
  NetworkTimeStatus network_time_ = NetworkTimeStatus::System;
  bool UpdateNetworkTime();
  MiniRtcVideoCodec ResolvedPreferredVideoCodec() const;
  void TickSignalReconnect();
  int ForceSignalReconnect(bool register_device = false);

  void HandleRecentConnections();
  void QueueIncomingHistory(const IncomingHistory& history);
  void FlushIncomingHistory();
  void ReloadRecentConnections();
  void HandleConnectionStatusChange();
  void HandlePendingRejoins();
  void PollPendingIdJoins();
  void PollIdJoin(const std::shared_ptr<RemoteSession>& props);
  void CancelPendingConnection(const std::string& remote_id);
  void HandlePendingPresenceProbe();
  void HandlePresenceProbeTimeout();
  bool HasActiveSession();
  bool HasRegistration() const;
  bool ApplyConnectionParams(const MiniRtcConnectionParams& params);
  int SendRegistrationMessage(const char* data, size_t size);
  void HandleServerControllerDisconnected(const std::string& remote_id,
                                          const char* reason);
  void HandleWindowsServiceIntegration();
  void ProcessAutomationRequests();
  void HandlePrivacy();
  void SyncPrivacyScreenSettings();
  std::vector<uint16_t> CollectReservedLoopbackPorts() const;
  void SyncHostPortForwardPolicy(bool announce_capabilities = true);
  void HandleScreenLock();
  bool PrivacyDisplaysOff() const;
  bool HasOtherLockControllers() const {  // Caller holds connection_status_mutex_.
#ifdef _WIN32
    if (frontend_lan_controller_ || (unattended_host_ && id_router_.HasGuiSessions())) return true;
#endif
    return disconnect_lock_.HasMultipleControllers();
  }
  void QueueDisconnectLock(const std::string& id, PeerEventHandler* source, uint32_t request);
  void SendDisconnectLockResult(const std::string& id, uint32_t request, bool accepted);
  bool IsAuthorizedController(const std::string& remote_id);
  void InitializeTrustedDevices(const std::filesystem::path& directory);
  bool PublishSharedIdentity(bool include_config = false);
#ifdef _WIN32
  bool AttachExistingGuiIdentity(bool interactive, std::string& error);
  bool PrepareUnattendedLan();
  bool SetGuiAutostart(bool enabled, std::string& error);
#endif
  bool TrustedControllerAllowed(const std::string& remote_id);
  bool BeginControllerTrust(const std::string& remote_id, PeerEventHandler* events);
  void ForgetControllerTrust(const std::string& remote_id, PeerEventHandler* events);
  static nlohmann::json ParseLargeHostInfo(const char* data, size_t size);
  bool HandleDeviceTrustMessage(const std::string& remote_id, PeerEventHandler* events,
                               const char* data, size_t size);
  void TickControllerTrust();
  void HandleSessionUnlockMessage(const std::string& id, PeerEventHandler* events,
                                  const nlohmann::json& message);
  void SubmitSessionUnlock(const std::shared_ptr<RemoteSession>& session,
                           std::shared_ptr<unlock::Password> password, bool remember);
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  void TickSessionUnlock();
#endif
  std::optional<TrustedDevices::Device> VerifiedController(const std::string& remote_id);
  bool TrustController(const std::string& remote_id, const std::string& expected_key);
  bool AddTrustedDevice(const TrustedDevices::Device& device);
  bool RemoveTrustedDevice(const std::string& public_key);
  int SendTrustMessage(const std::string& remote_id, const nlohmann::json& message);
  std::unique_ptr<TrustedDevices> trusted_devices_;
  struct ControllerTrust {
    PeerEventHandler* events = nullptr;
    std::string nonce;
    std::optional<TrustedDevices::Device> verified;
    std::string early_host_info;
    const char* failure_reason = nullptr;
    std::chrono::steady_clock::time_point deadline{}, next_challenge{};
    std::optional<std::chrono::steady_clock::time_point> rejection_close_at;
    bool supports_rejection_notice = false;
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
    std::shared_ptr<unlock::HostExchange> unlock;
#if defined(__linux__) || defined(__APPLE__)
    std::string locked_session;
#endif
    bool locked_on_connect = false;
    bool unlock_requested = false;
    bool unlock_request_manual = false;
    bool unlock_reentrant_supported = false;
    bool supports_blank_password = false;
    std::chrono::steady_clock::time_point unlock_retry_until{};
    std::chrono::steady_clock::time_point next_unlock_retry_at{};
#endif
    bool pending = false, invalid = false, closing = false, capable = false;
    bool IsTrusted(const TrustedDevices* devices) const {
      return devices && !invalid && !closing && verified &&
             devices->Contains(verified->public_key);
    }
  };
  std::mutex controller_trust_mutex_;
  std::map<std::string, ControllerTrust> controller_trust_;
  void SetControllerPrivacySupport(const std::string& remote_id, bool supported);
  void SendPrivacyStatusToController(const std::string& remote_id);
  // Caller holds connection_status_mutex_ exclusively. Turns privacy off when
  // any connected controller lacks support, or on for the first automatic one.
  void ApplyPrivacyAdmission(bool automatic_enable);
  void QueuePrivacyCommand(const std::string& remote_id, const PrivacyCommand& command);
  std::vector<DisplayResolutionInfo> QueryHostDisplayResolutions();
  void QueueDisplayResolutionChange(const std::string& id,
                                    PeerEventHandler* source,
                                    const DisplayResolutionChange& change);
  void QueueAutoMatchResolutionCommand(
      const std::string& id, PeerEventHandler* source,
      const AutoMatchResolutionCommand& command);
  void QueueDisplayDpiCommand(const std::string& id, PeerEventHandler* source,
                              const DisplayDpiCommand& command);
  void ScheduleDisplayDpiAnnounce(const std::string& id);
  void HandleDisplayDpiChanges();
  void RestoreHostDisplayDpi(bool force = false);
  void SendHostDisplayDpiStatus(const std::string& remote_id,
                                const DisplayDpiStatus& status);
  struct HostRemoteUpdateCapabilities {
    bool supported = false;
    bool silent_capable = false;
    bool requires_local_auth = false;
    std::string current_version;
    std::string reason;
  };
  HostRemoteUpdateCapabilities QueryHostRemoteUpdateCapabilities() const;
  void QueueRemoteUpdateCommand(const std::string& id, PeerEventHandler* source,
                                const RemoteUpdateCommand& command);
  void SendRemoteUpdateStatus(const std::string& remote_id,
                              const RemoteUpdateStatus& status);
  void SetControllerTrueColor444(const std::string& id, bool enabled,
                                 bool requested = false);
  void MarkHostTrueColor444StateDirty();
  void TickHostTrueColor444State();
  bool SetControllerHdr10Bit(const std::string& id, bool enabled);
  void RememberHostControllerVideoSettings(const std::string& id,
                                           const VideoSettings& settings);
  void ForgetHostControllerVideoSettings(const std::string& id);
  bool QueryHostDisplayHdrActive() const;
  void MarkHostHdrStateDirty();
  void ResetHostHdr10Bit();
  void TickHostHdrState();
  void DowngradeHostHdrControllers(const char* reason);
  void HandleDisplayResolutionChanges();
  void HandleAutoMatchResolutionChanges();
  void RestoreAutoMatchOwnerIfDisconnected();
  void ForceRestoreAutoMatchDisplay();
  void ClearInitialDisplayResolutionsForAutoMatch(
      const std::string& extra_remote_id = {});
  void ClearDeferredAutoMatch(const std::string& remote_id);
  void RestoreHostDisplayResolutions(bool force = false);
  bool ApplyHostDisplayResolution(const DisplayResolutionChange& change,
                                  std::optional<DisplayResolution> pixel_size = std::nullopt,
                                  DisplayResolutionRestoration::Restore* rollback = nullptr);
  void BeginDisplayResolutionStartup(const std::string& id, PeerEventHandler* source);
  void ReceiveDisplayResolutionStartup(const std::string& id, PeerEventHandler* source,
      std::vector<DisplayResolutionPreference> preferences);
  bool DisplayResolutionsReadyForCapture(const std::string& id = {});

  void CloseRemoteSession(std::shared_ptr<RemoteSession> props);
  void CloseAllRemoteSessions();
  void CloseConnectionPeer();
  void CloseServerController(const std::string& remote_id);
  void ResetRemoteSessionResources(std::shared_ptr<RemoteSession> props);
  void HandleSessionCleanup();
  void WaitForSessionCleanup();
  std::shared_ptr<RemoteSession> FindRemoteSession(
      const std::string& remote_id) const;
  bool DowngradeHeadlessRemoteUpdateSession(
      const std::shared_ptr<RemoteSession>& props);
  bool PromoteReusedNoScreenSessionForRemoteUpdate(
      const std::shared_ptr<RemoteSession>& props);
  bool RetryHeadlessRemoteUpdateAfterUnauthorized(
      const std::shared_ptr<RemoteSession>& props);
  enum class KeyboardSource { Physical, RemoteCommand };
  // UI thread: send mapped mouse/keyboard input to the current control target,
  // or every connected session while that target leads DeskHub group control.
  void SendRemoteInput(RemoteAction action, float wheel_delta = 0,
                       bool precise_scroll = false, const std::string& relay_target = {},
                       KeyboardSource source = KeyboardSource::Physical);
  InputOutcome ApplyRemoteInput(const std::string& remote_id, const RemoteAction& action);
  void HandleAutomation(const std::string& remote_id, const nlohmann::json& request);
  DesktopAutomation desktop_automation_;
  std::mutex automation_mutex_;
  std::deque<std::function<void()>> automation_tasks_;
  bool automation_closing_ = false;
  InputOutcome InjectRemoteMouse(const std::string& remote_id, RemoteAction action, int display,
                                 bool remote_app_mapped = false);
  std::string gallery_group_control_id_;
  uint64_t pointer_sequence_ = 0;  // UI thread, shared by group-control recipients.

  void ResetRemoteServiceStatus(RemoteSession& props);
  void ApplyRemoteServiceStatus(RemoteSession& props,
                                const ServiceStatus& status);
  void ApplyRemoteScreenLockStatus(RemoteSession& props,
                                   const ScreenLockStatusAction& status);
  void PublishHostScreenLockStatus(const ScreenLockStatusAction& status,
                                   bool force = false);
  void SendCurrentScreenLockStatusToController(const std::string& remote_id);
  void TickHostScreenLockStatus();
#if _WIN32
  void ResetLocalWindowsServiceState(bool clear_pending_sas);
  std::string WindowsInputStage() const {
    std::lock_guard lock(windows_input_stage_mutex_);
    return windows_input_stage_;
  }
  void PublishWindowsInputStage() {
    std::lock_guard lock(windows_input_stage_mutex_);
    windows_input_stage_ = local_service_status_received_
                               ? local_interactive_stage_ : std::string{};
  }
#endif

#ifdef __APPLE__
  void StartMacPermissionMigration(bool retry);
  std::future<MacPermissionMigrationResult> mac_permission_migration_task_;
  bool mac_permission_migration_failed_ = false;
  bool mac_permission_dialog_dismissed_ = false;
  bool mac_permission_dialog_requested_ = false;
  enum class MacMicrophoneState { missing, restart_required, ready };
  MacMicrophoneState mac_microphone_state_ = MacMicrophoneState::missing;
  bool mac_microphone_installer_available_ = false;
  void OpenMacMicrophoneInstaller();
  bool CheckScreenRecordingPermission();
  bool CheckAccessibilityPermission();
  void OpenScreenRecordingPreferences();
  void OpenAccessibilityPreferences();
  void RefreshMacPermissionStatus(bool force);
  bool EnsureMacScreenRecordingPermission();
  bool EnsureMacAccessibilityPermission();
#endif

  PrivacyController privacy_;
  // Set before initializing callbacks; immutable for the process lifetime.
  bool unattended_host_ = false;
#if CROSSDESK_HAS_DEVICE_CLI
  bool UpdateMaintenanceActive() const;
  bool device_cli_only_ = false;
#endif
  bool managed_host_frontend_ = false;
  bool UsesHostMirror(const std::string& id) const;
#ifdef _WIN32
  enum class EndpointState { Prepared, Active };
  struct EndpointRoute {
    uint64_t epoch;
    EndpointState state;
    std::string device;
    uint64_t audio_tx = 0, audio_rx = 0, file_tx = 0, file_rx = 0;
  };
  mutable std::mutex endpoint_mutex_;
  friend class IdSessionRouter;
  friend class DeviceRegistration;
  std::atomic<std::shared_ptr<DeviceRegistration>> registration_;
  int StartDeviceRegistration(const std::string& diagnostics, const std::string& announcements);
  IdSessionRouter id_router_{*this};
  std::map<std::string, EndpointRoute> endpoint_routes_;
  bool endpoint_transport_configured_ = false;
  uint64_t endpoint_attachment_ = 0, endpoint_pipe_generation_ = 0;
  std::atomic<bool> endpoint_reset_requested_{false};
  bool frontend_supports_endpoint_ = false;  // Host thread; reset on pipe loss.
  void AnnounceEndpoint();
  std::string ready_endpoint_device_, initialized_endpoint_device_;
  std::atomic<bool> has_endpoint_routes_{false};
  static std::string SignalRecipient(const nlohmann::json& signal, const std::string& device);
  static int SendEndpointSignal(const char* wire, size_t size, void* context);
  bool HandleEndpointMessage(const nlohmann::json& message);
  void ResetEndpointRoutes();
  // UI thread owns the map. Mutations take remote_sessions_mutex_ exclusively
  // so ControllerEventsLocked can look up a peer on transport workers.
  std::map<std::string, std::shared_ptr<PeerEventHandler>> endpoint_peers_;
  void TickEndpointPeers();
  bool CreateEndpointPeer(const std::string& id, uint64_t epoch, const std::string& device);
  void DeliverEndpointInput(EndpointInput input);
  void RetireEndpointPeer(const std::string& id, bool aborted = false);
  void ResetEndpointPeers();
  void EndpointClosed(const std::string& id, uint64_t epoch, bool aborted);
  void UpdateEndpointReadiness();
  void CountEndpointPayload(const std::string& id, uint64_t epoch, bool tx, bool audio, size_t bytes);
#endif
  static HostPlatform ClientPlatform();
  bool SupportsClipboardWriteAck() const;
  bool SupportsRemoteApp() const;
  nlohmann::json BuildHostInformation(bool advertise_trust = false,
      const std::vector<DisplayResolutionPreference>& preferences = {},
      const std::vector<DisplayResolutionInfo>* resolutions = nullptr);
  void RefreshHostCapabilities();
  void AnnounceHostCapabilities(const std::string& id);
  void SendHostInformation(const std::string& id, nlohmann::json information);
  std::mutex host_information_mutex_;
#ifdef __APPLE__
  void SyncMacKeyboardInput(const std::vector<std::string>& controllers);
#endif
#ifdef _WIN32
  bool WaitingForPrivacyDisplay();
  bool DeferDisplayPublication();
  std::atomic<bool> display_publication_pending_{false};
  std::atomic<bool> frontend_auto_display_off_{false};
  std::atomic<bool> frontend_preparing_display_off_{false};
  std::optional<bool> local_display_off_pending_sent_;
  // Accessed only by the serialized remote input worker.
  std::unordered_map<std::string, LockedMouseMotion> locked_mouse_motion_;
  std::shared_ptr<LocalHostChannel> local_host_;
  std::atomic<bool> local_gui_ready_{false};
  // The service relays clipboard writes to the attached user's desktop.
  std::atomic<bool> frontend_clipboard_sync_{false};
  std::optional<bool> reported_clipboard_sync_;
  // The persistent host and its user-session frontend can each own LAN connections.
  std::atomic<bool> frontend_lan_controller_{false};
  std::optional<bool> reported_lan_controller_;
  std::mutex local_host_state_mutex_;
  std::map<std::string, nlohmann::json> local_controller_info_;
  std::map<std::string, uint64_t> mirrored_controllers_;
  std::map<std::string, uint64_t> retired_mirrors_;  // UI thread, current attachment only.
  std::map<std::string, std::pair<uint64_t, IncomingHistory>> detached_mirror_history_;
  uint64_t next_controller_epoch_ = 0;
  uint64_t next_local_host_status_ = 0;
  uint64_t local_reconnect_request_ = 0;
  uint64_t local_reconnect_deadline_ = 0;
  bool local_reconnect_on_attach_ = false;
  uint64_t local_status_deadline_ = 0;
  LocalHostStatus local_host_status_;
  std::atomic<bool> local_host_profile_dirty_{true};
  nlohmann::json pending_local_config_;
  HostIpPolicy host_ip_policy_;
  bool reconcile_host_lan_policy_ = false;
  uint64_t host_ip_policy_deadline_ = 0;
  uint64_t next_local_config_request_ = 0;
  bool local_config_sent_ = false;
  std::optional<bool> local_cursor_hidden_sent_;
  std::optional<bool> local_cursor_request_sent_;
  bool local_cursor_policy_ready_ = false;
  bool host_cursor_default_ = true, host_cursor_preference_ = true;
  std::atomic<uint64_t> host_capture_tick_{0};
  bool ForwardUserSessionData(const std::string& id, const std::string& stream,
                              const char* data, size_t size, bool trusted);
  void PublishLocalHostStatus();
  void SendLocalHostHello();
  bool SendLocalHostCommand(nlohmann::json message);
#endif
  bool UserSessionFeaturesAvailable() const {
#ifdef _WIN32
    return !unattended_host_ || local_gui_ready_.load();
#else
    return !unattended_host_;
#endif
  }
  AnnouncementInbox announcements_;
  PrivacySessionPolicy privacy_sessions_;
  DisconnectLockPolicy disconnect_lock_;
#ifdef _WIN32
  std::shared_ptr<void> privacy_restore_hold_;  // connection_status_mutex_
#endif
  struct PendingDisconnectLock {
    std::string id;
    uint32_t request;
    uint64_t epoch;
    std::chrono::steady_clock::time_point deadline;
  };
  std::optional<PendingDisconnectLock> pending_disconnect_lock_;  // connection_status_mutex_
  std::optional<std::pair<bool, bool>> advertised_disconnect_policy_;  // application thread
  std::mutex privacy_commands_mutex_;
  std::deque<std::pair<std::string, PrivacyCommand>> privacy_commands_;
  struct PendingDisplayResolution {
    std::string remote_id;
    std::weak_ptr<PeerEventHandler> source;
    DisplayResolutionChange change;
    uint64_t epoch;
    uint64_t next_check = 0;
#ifdef _WIN32
    uint64_t verify_until = 0;
    DisplayResolutionRestoration::Restore rollback;
#endif
  };
#ifdef _WIN32
  bool VerifyWindowsDisplayResolution(PendingDisplayResolution& command, RemoteAction& reply);
#endif
  static constexpr size_t kMaxDisplayResolutionCommands = 32;
  std::mutex display_resolution_commands_mutex_;
  std::deque<PendingDisplayResolution> display_resolution_commands_;
  struct PendingAutoMatchResolution {
    std::string remote_id;
    std::weak_ptr<PeerEventHandler> source;
    AutoMatchResolutionCommand command;
    uint64_t epoch;
  };
  std::mutex auto_match_commands_mutex_;
  std::deque<PendingAutoMatchResolution> auto_match_commands_;
  AutoMatchDeferredState deferred_auto_match_;
  std::map<std::string, std::weak_ptr<PeerEventHandler>>
      deferred_auto_match_sources_;
  std::string auto_match_owner_remote_id_;
  uint64_t auto_match_owner_epoch_ = 0;
  std::weak_ptr<PeerEventHandler> auto_match_owner_source_;
  struct PendingDisplayDpiCommand {
    std::string remote_id;
    std::weak_ptr<PeerEventHandler> source;
    DisplayDpiCommand command;
    uint64_t epoch;
  };
  std::mutex display_dpi_commands_mutex_;
  std::deque<PendingDisplayDpiCommand> display_dpi_commands_;
  std::set<std::string> pending_dpi_announce_controllers_;
  DisplayDpiRuntime display_dpi_;
  bool display_dpi_startup_recovered_ = false;
  uint64_t handled_display_dpi_epoch_ = 0;
  uint64_t next_display_dpi_restore_ = 0;
  struct PendingRemoteUpdateCommand {
    std::string remote_id;
    std::weak_ptr<PeerEventHandler> source;
    RemoteUpdateCommand command;
  };
  std::mutex remote_update_commands_mutex_;
  std::deque<PendingRemoteUpdateCommand> remote_update_commands_;
#ifdef _WIN32
  std::unique_ptr<AdaptiveDisplayMatcher> adaptive_display_matcher_;
#endif
  std::mutex true_color_444_controllers_mutex_;
  std::set<std::string> true_color_444_controllers_;
  std::set<std::string> true_color_444_requested_controllers_;
  std::set<std::string> hdr_10bit_controllers_;
  std::map<std::string, VideoSettings> host_controller_video_settings_;
  std::atomic<bool> host_true_color_444_state_dirty_{true};
  std::chrono::steady_clock::time_point last_host_444_poll_{};
  std::atomic<bool> desired_hdr_passthrough_{false};
  std::atomic<bool> last_synced_hdr_passthrough_{false};
  mutable std::atomic<bool> host_display_hdr_active_cached_{false};
  std::atomic<bool> host_hdr_state_dirty_{true};
  std::optional<bool> last_host_display_hdr_active_;
  std::chrono::steady_clock::time_point last_host_hdr_poll_{};
  struct InitialDisplayResolutions {
    std::weak_ptr<PeerEventHandler> source;
    DisplayResolutionStartup state;
    uint64_t generation = 0;
  };
  std::map<std::string, InitialDisplayResolutions> initial_display_resolutions_;
  uint64_t next_display_resolution_startup_ = 0;
  std::vector<DisplayResolutionInfo> last_display_resolutions_;
  uint64_t next_display_resolution_poll_ = 0;
#ifdef _WIN32
  std::atomic<bool> display_geometry_changed_{false};
#endif
#if defined(__linux__) && !defined(__OHOS__)
  uint64_t last_randr_generation_ = 0;
#endif
  // Incremented when the last incoming controller disconnects. Keep the
  // boundary even if a new connection arrives before the application tick.
  std::atomic<uint64_t> display_resolution_epoch_{0};
  uint64_t handled_display_resolution_epoch_ = 0;
  uint64_t next_display_resolution_restore_ = 0;
  DisplayResolutionRestoration display_resolution_restoration_;
  bool privacy_settings_changed_ = false;
  uint32_t last_privacy_revision_ = 0;
  uint64_t last_privacy_status_tick_ = 0;
  ClipboardController clipboard_;
  SessionDeviceManager devices_;
  FileTransferManager transfers_;
  PortForwardRuntime port_forward_;
  ShellRuntime shell_runtime_;
  RemoteAppRuntime remote_app_;
  ExtendedDisplayRuntime extended_display_;
  SettingsManager settings_;
  RemoteDisplaySettingsStore remote_display_settings_;
  KeyboardController keyboard_;
  GamepadHostManager gamepad_host_;
  RemoteInputDispatcher remote_input_;
  std::shared_ptr<PeerEventHandler> peer_events_;
  // Wakes the UI thread so a decoded frame is presented immediately instead of
  // waiting for the next fallback timer tick. Set once by the application shell
  // (macOS uses its display scheduler, other platforms post to the Slint event
  // loop) and cleared during shutdown.
  std::shared_ptr<const std::function<void()>> video_frame_wakeup_;
  void NotifyVideoFrameReady(RemoteSession& session) {
    session.frame_dirty_ = true;
    if (auto wake = std::atomic_load_explicit(&video_frame_wakeup_,
                                              std::memory_order_acquire))
      (*wake)();
  }

 private:
  friend class ClipboardController;
  friend class SessionDeviceManager;
  friend class FileTransferManager;
  friend class PortForwardRuntime;
  friend class RemoteAppRuntime;
  friend class ExtendedDisplayRuntime;
  friend class SettingsManager;
  friend class KeyboardController;
  friend class PeerEventHandler;
};

}  // namespace crossdesk

#endif
