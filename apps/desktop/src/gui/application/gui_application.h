/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _GUI_APPLICATION_H_
#define _GUI_APPLICATION_H_

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <remote_action.h>

#include "application/gamepad_control_policy.h"
#include "application/remote_update_reconnect.h"
#include "application/signal_connection_indicator.h"
#include "features/input/gamepad_capture_manager.h"
#include "rendering/video_geometry.h"
#include "runtime/cursor_state_provider.h"
#include "runtime/cursor_image.h"
#include "runtime/gui_runtime.h"
#if CROSSDESK_HAS_DEVICE_CLI
#include "cli/device_cli.h"
#endif

namespace crossdesk {

class UpdateChecker;
class UnattendedPower;
namespace updater {
class Controller;
struct RemoteUpdateSnapshot;
}
namespace feedback { enum class ExportError; }

// Slint application shell. GuiRuntime remains the owner of transport, media,
// device, clipboard, transfer and settings behavior.
class GuiApplication final : private GuiRuntime {
public:
  explicit GuiApplication(std::unique_ptr<ConfigCenter> config = nullptr);
  ~GuiApplication();

  int Run(bool login_launch = false);
#ifdef _WIN32
  int RunUnattended(void* stop_event, UnattendedPower& power);
#endif

private:
  struct SlintUi;
  struct StreamView;
  StreamView* FindStreamView(const std::string& id);
  struct CursorDeliveryState {
    CursorState last_sent{};
    int last_sent_remote_app_slot = -1;
    uint64_t connection_epoch = 0;
    CursorImageCache<bool> sent_images;
    bool has_sent = false;
    bool feedback_pending = false;
    std::chrono::steady_clock::time_point last_sent_time{};
  };

  void InitializeLogger();
  bool InitializeSettings();
  void LoadHistoryWorkspace();
  bool InitializeSDL();
  void InitializeModules();
  void InitializeUi();
  void ApplyWindowThemes();
  void InitializeSystemTray();
  void PresentInitialMainWindow();
  void ShowMainWindow(const std::string& activation_token = {});
  bool MinimizeMainWindowToTray();
  void PurgeRecentPreviewCacheForTray();
  void TickIdleMemoryMaintenance();
  void EnsureWallWindow();
  void BindMainCallbacks(bool gallery_window = false);
  void BindTrustedDeviceCallbacks(bool gallery_window = false);
#ifndef __OHOS__
  bool HandleFileDrag(StreamView& view, int button, int kind, VideoPoint position);
  void FinishFileDrag(StreamView& view);
  void CancelFileDrag(StreamView& view, bool escape_pressed = false);
  void CancelRemoteDrag();
#endif
  void BindKeyboardMapping(StreamView& view);
  void BindStreamCallbacks(StreamView& view);
  void Tick();
  void UpdateTickInterval();
#if CROSSDESK_HAS_DEVICE_CLI
  friend device_cli::Result device_cli::RunStandalone(const device_cli::Command&, bool);
  std::unique_ptr<device_cli::Listener> device_listener_;
  std::optional<device_cli::Operation> device_operation_;
  std::optional<device_cli::Result> device_result_;
  std::chrono::steady_clock::time_point device_deadline_{};
  bool SharedDevice() const;
  void TickDeviceCli();
  void StartDeviceCommand(const device_cli::Command& command);
  void FinishDeviceCommand(device_cli::Code code);
  void FinishDeviceServerSwitch();
  device_cli::Result RunDeviceCommand(const device_cli::Command& command, bool machine);
#endif
#ifdef _WIN32
  bool stop_service_on_tray_exit_ = false;
  void TickLocalHost();
  // Host thread only. Preserve the original expiry across retries.
  struct DeferredRelay {
    nlohmann::json packet;
    uint64_t expires;
  };
  std::vector<DeferredRelay> deferred_relays_;
  uint64_t relay_generation_ = 0;
  void FinishHostProxySave(uint64_t request, bool accepted);
  uint64_t host_proxy_save_request_ = 0;
  bool host_proxy_save_gallery_ = false;
  int host_proxy_draft_version_ = 0;
  std::string previous_host_proxy_;
  void PollHostPresence(uint64_t now);
  std::unique_ptr<ServiceQueryWorker> host_presence_worker_;
  uint64_t next_host_presence_query_ = 0;
  std::optional<bool> service_host_online_;
  bool service_host_restarting_ = false;
  bool service_host_in_other_session_ = false;
#endif
  void PollUpdateCheck();
  void HandleHostRemoteUpdateCommands();
  void TickRemoteUpdateReconnect();
#if CROSSDESK_HAS_UPDATER
  void BroadcastHostRemoteUpdateSnapshot(const updater::RemoteUpdateSnapshot& snap);
#endif
  bool SessionWorkPending();
#if CROSSDESK_HAS_UPDATER
  bool IdleForUpdate();
#endif
  std::string DiagnosticReport(bool failure) const;
  void ExportDiagnosticLogs(bool gallery_window);
  void SaveDiagnosticLogs(std::string path);
  void FinishDiagnosticExport(feedback::ExportError error);
  void PollDiagnosticExport();
  void ShareLocalCursorState();
  bool RequestPasswordChange(const std::string &password);
  void HandlePasswordChangeResult();
  void HandleCredentialRecovery();
  void SyncMainWindow(bool force = false);
  void ManageInvite(bool lan, const std::string& action, int minutes = 0,
                    int uses = TemporaryPassword::unlimited);
  void SyncTemporaryPassword(bool sync_ui = true);
  void StartHomeRemoteUpdate(const std::string& remote_id);
  void RetryHomeRemoteUpdate();
  void TriggerHomeRemoteUpdateUpgrade();
  void PromoteHomeRemoteUpdateToDesktop();
  void DismissHomeRemoteUpdate(bool keep_session = false);
  void SyncHomeRemoteUpdateDialog();
  std::string ExtendedDisplaySignalPreferenceKey(
      const std::string& compact_id) const;
  std::string ExtendedDisplayLanPreferenceKey(
      const std::string& lan_record_id) const;
  ExtendedDisplayPreferences LoadExtendedDisplayPreferencesForDialog(
      bool is_lan, const std::string& target_id,
      const std::string& lan_address, unsigned lan_port,
      std::string* out_primary_key);
  void SaveExtendedDisplayPreferencesForSession(
      const RemoteSession& props, const ExtendedDisplayPreferences& prefs);
  void OpenExtendedDisplayConnectDialog(const std::string& remote_id);
  void ConfirmExtendedDisplayConnect(int placement, int resolution_index,
                                     const std::string& custom_width_text,
                                     const std::string& custom_height_text,
                                     int refresh_index, int dpi_index,
                                     bool allow_input,
                                     bool keep_custom_position);
  void CancelExtendedDisplayConnect();
  void OpenExtendedDisplayShareDialog();
  void RefreshExtendedDisplayShareStatus();
  bool invite_was_online_ = false;
  void ShowGalleryWindow();
  void CloseGalleryWindow();
  void SyncWindowGeometry(bool gallery_window);
  void ToggleGalleryFullscreen();
  void RestoreWindowGeometry(bool before_show = false,
                             bool gallery_window = false);
  void SyncGallery();
  bool SyncGalleryInputFocus();
  void GalleryAction(const std::string& action, const std::string& value,
                     bool gallery_window = true);
  bool AddGalleryDevice(const std::string& id, const std::string& password,
                        const std::string& group, bool remember_password, bool direct = false);
  bool ImportGalleryRecent(const std::string& group);
  void DeviceGroupAction(const std::string& action, const std::string& value,
                         bool gallery_window);
  bool SaveDeviceGroups(const std::string& new_group, bool gallery_window);
  bool RenameGroup(const std::string& old_name, const std::string& new_name,
                   bool gallery_window);
  bool DeleteGroup(const std::string& name);
  void ReleasePressedInput(bool preserve_local_ui = false);
  void ReleasePressedMouseButtons(bool relative = false, int only_button = 0);
  bool EnterGameMouseLock(StreamView& view);
  void ReleaseGameMouseLock(StreamView& view, bool align_pointer);
  void SyncSmartGameMouse(StreamView& view);
  void EndGameMouse(StreamView& view);
  bool FlushGameMouseMotion(StreamView& view, bool force = true);
  void SendAutoMatchResolution(StreamView& view, bool enabled);
  void SendDisplayDpiQuery(const std::shared_ptr<RemoteSession>& props,
                           int display_id);
  void SendDisplayDpiChange(StreamView& view, int target_dpi_percent);
  void SendRemoteUpdateCommand(StreamView& view, RemoteUpdateAction action);
#ifndef __OHOS__
  void UpdateRelativeMouseTimer();
  void PollRelativeMouseMotion();
#endif
  void SendGamepadState(const std::string& remote_id, const GamepadState& state,
                        bool reliable);
  void SyncGamepadCapture();
  void PollGamepadCapture();
  void UpdateGamepadPollTimer();
  void ReleaseGamepadForSession(const std::string& remote_id,
                                bool emit_disconnect);
  void ReleaseAllGamepadState(bool emit_disconnect);
  void ReleaseInput(bool preserve_local_ui = false);
  void ReleaseControl(bool preserve_local_ui = false);
  void SyncAudioPlayback();
  void SaveGalleryWindowState();
  void SyncAnnouncements();
  void SyncConnectionDialog();
  void SyncPlatformDialogs();
  void SyncStreamWindows();
  void SyncStreamLiveness(StreamView& view);
  void InitializeStreamWindow(StreamView& view);
  void SetStreamFullscreen(StreamView& view, bool fullscreen,
                           bool activate_window = false);
  void SyncStreamWindow(StreamView& view);
  void SyncStreamDisplayTabs(StreamView& view, bool connected);
  void SyncStreamRemoteApp(StreamView& view, bool connected,
                           HostPlatform remote_platform,
                           bool host_info_received);
  void SyncStreamExtendedDisplay(StreamView& view);
  void ApplyRemoteAppSeamlessMode(StreamView& view, bool enabled);
  void AdaptStreamWindowForRemoteApp(StreamView& view, int target_width,
                                     int target_height,
                                     bool force_after_restore = false);
  void SyncRemoteAppSubWindows(StreamView& view, const RemoteAppSnapshot& ra,
                               bool connected);
  bool OpenRemoteAppSubWindow(StreamView& view, int slot,
                              uint64_t target_window_id = 0);
  void CloseRemoteAppSubWindow(StreamView& view, int slot,
                               bool notify_host = true);
  void BindRemoteAppSubWindowInput(StreamView& view, int slot);
  void AdaptRemoteAppSubWindowSize(StreamView& view, int slot, int target_width,
                                   int target_height,
                                   bool force_after_restore = false);
  void HandleRemoteAppLocalResize(StreamView& view, const RemoteAppSnapshot& ra);
  void HandleRemoteAppBeginLocalMove(const std::string& remote_id, int slot,
                                     uint64_t window_id);
  void SyncLocalImeState();
  void SyncStreamLocalImeUi(StreamView& view, bool connected,
                            bool remote_app_active);
  void SyncDisplayWindows(StreamView& view);
  void BindDisplayWindowInput(StreamView& view, int slot);
  bool SwitchStreamDisplay(StreamView& view, int slot);
  void SyncSessionUnlock(StreamView& view);
  void SyncStreamCursor(StreamView& view);
  void SyncGameCursorPosition(StreamView& view);
  void ShowStreamWindow(const std::shared_ptr<RemoteSession>& session);
#if defined(__APPLE__)
  void ShowWindowForDockReopen();
#endif
  void SyncStreamVideoFrame(StreamView& view, std::optional<double> timer_lateness_ms);
  void SyncSessionVideoStats();
  void ScheduleNextVideoFrame();
  void PresentPendingVideoFrame(std::optional<double> timer_lateness_ms = std::nullopt);
  // Posted from a decoder thread when a frame becomes presentable. Coalesces
  // multiple wakeups into one event-loop task so a busy UI cannot queue work
  // faster than it drains it.
  void RequestVideoPresent();
  void UpdateVideoFrameScheduler();
  void SyncStreamKeyboardFocus();
  bool RequestWindowFullscreen(StreamView& view);
  bool WindowFullscreenKeyDown();
  void SetStreamKeyboardFocus(StreamView& view, bool focused, int slot = -1,
                              int remote_app_slot = -1);
  void CaptureClipboard(const std::shared_ptr<RemoteSession>& viewer,
                        RemoteSession::ClipboardTarget target);
  void RestoreClipboardFocus(RemoteSession& session);
  bool UpdateStreamKeyboardCapture(StreamView& view);
  void SyncKeyboardLocks();
  bool AcceptStreamInput(StreamView& view, int slot = -1,
                         int remote_app_slot = -1);
  void SyncIncomingControllers();
  void SyncTrustedDevices();
  void SyncFileTransferNotifications();
  void SyncClipboardNotification();
  void OpenFileManager(const std::string& remote, bool expand_tasks = false);
  void OpenFileManagerOrPrompt(const std::shared_ptr<RemoteSession>& session);
  void OpenLegacyFileSendDialog(const std::shared_ptr<RemoteSession>& session);
  bool HasActiveFileTransfers(const std::string& remote);
  void SyncFileTransferSessions();
  void OpenPortForwardingWindow(const std::string& remote);
  void OpenPortForwardingOrPrompt(const std::shared_ptr<RemoteSession>& session);
  bool HasVisiblePortForwardingWindow(const std::string& remote) const;
  void SyncPortForwardingSessions();
  void PromoteSessionToDesktop(const std::shared_ptr<RemoteSession>& session);
  std::string SessionDisplayName(const std::string& remote);
  void CancelFileTransfer(uint32_t file_id);
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  void SyncXWaylandWindowActivation();
#endif
  void UpdateLocalization();
  void ResetSettingsUi(bool gallery_window = false);
  void SyncFunctionShortcutsUi(bool gallery_window = false);
  bool HandleFunctionShortcutAction(const std::string& action_id,
                                    StreamView* active_view = nullptr);
  void ToggleBossKeyHideAllWindows();
  bool SaveGallerySettingsFromUi(bool gallery_window = false);
  void ApplyQualityPresetToSession(StreamView& view, int preset_index,
                                   bool show_toast = true);
  void RefreshStreamQualityPresetUi(StreamView& view);
  void ShowStreamActionToast(StreamView& view, const std::string& text);
  void ApplyStreamExtraStrings(const slint::ComponentHandle<ui::StreamWindow>& stream,
                               int language);
  void ToggleMiniWindow(StreamView& view);
  void SetMiniWindowOpacity(StreamView& view, int opacity_percent);
  void ApplyMiniWindowPlatformState(StreamView& view);
  void SyncActiveSessionPills();
  void FocusStreamSession(const std::string& remote_id);
  void SyncStreamFileConflict(StreamView& view);
  void ResolveStreamFileConflict(StreamView& view, uint32_t wire_file_id, int choice);
  void StartInSessionReconnect(StreamView& view, bool immediate = false);
  void TickInSessionReconnect(StreamView& view);
  void SyncStutterAttribution(StreamView& view, std::optional<double> rtt_ms,
                              double loss_pct, std::optional<double> video_latency_ms,
                              bool is_relay);
  void SendDroppedFilesToDefaultDirectory(const std::shared_ptr<RemoteSession>& session,
                                          const std::vector<std::string>& paths);
  bool SaveClipboardSyncSetting(bool enabled);
  bool ValidateSelfHostedSettingsFromUi(bool gallery_window = false);
  bool SaveSettingsFromUi(bool gallery_window = false);
  bool PersistSettingsFromUi(bool gallery_window);
  void StopIdConnections();
  bool CanChangeIpOnlyPolicy() const;
  bool SaveNetworkAccess(bool enable_ip, bool only);
  void SyncIpOnlyPolicyUi();
#if _WIN32
  uint64_t next_ip_only_conflict_check_ = 0;
  bool ip_only_conflict_ = false;
#endif
  void ApplySettingsFromConfig(bool reconnect);

  enum class SwitchState { Idle, Confirm, Connecting, Rejected, Tls, Failed, Busy, Storage, Recovery };
  enum class SwitchAction { Select, Reuse, Register };
  struct ServerTrial;
  struct ServerSwitch {
    SwitchState state = SwitchState::Idle;
    SignalServer target;
    std::string from, expected_id;
    SwitchAction action = SwitchAction::Select;
    uint64_t request = 0;
    bool sent = false;
    std::chrono::steady_clock::time_point deadline;
    std::shared_ptr<ServerTrial> trial;
  } server_switch_;
  uint64_t next_switch_request_ = 0;
  bool legacy_check_done_ = false;
  bool ServerBusy();
  void SwitchServer(SignalServer target, SwitchAction action = SwitchAction::Select,
                    std::string expected_id = {}, uint64_t request = 0);
  void CancelServerSwitch();
  void FinishServerSwitch(SwitchState state);
  void TickServerSwitch();
  void ResetServerDraft(bool gallery);
  void SelectDraftServer(bool gallery, int index);
  void SyncServerControls();
  std::vector<SignalServer> server_drafts_[2];
  std::string draft_server_key_[2];
  bool server_draft_dirty_[2]{};
  void EditDraftServer(bool gallery, int index);
  void RefreshServerDraft(bool gallery, int index);
  std::string ServerCommand(const std::string& command);
#if _WIN32
  void CheckPortableWindowsService();
  void StartPortableWindowsServiceInstall();
  void JoinPortableWindowsServiceInstallThread();
#endif
  void ConnectFromUi(const std::string &remote_id, bool view_only,
                     bool file_transfer = false, bool port_forward = false,
                     bool remote_app = false);
  void SetSessionViewOnly(const std::shared_ptr<RemoteSession>& session, bool view_only);
  void DisconnectSession(const std::string &remote_id,
                         bool preserve_remote_update_reconnect = false);
  // True defers disconnect until SyncStreamWindow consumes the lock result.
  bool TryRequestDisconnectLock(StreamView& view);
  uint32_t next_disconnect_lock_request_ = 0;
  void CloseDisconnectedSessions();
  void ResetPointerMotion();
  bool PrepareSensitivityCapture(StreamView& view, VideoPoint local, bool pressed);
  bool FlushSensitivityCapture(StreamView& view);
  void EndSensitivityCapture(StreamView& view, std::optional<VideoPoint> handoff = {},
                             std::optional<VideoEdge> edge = {}, bool keep_drag = false);
  std::optional<VideoPoint> MapRemotePointer(RemoteSession& session, float x, float y,
                                             bool apply_sensitivity = true,
                                             bool allow_extrapolation = false);
  void SyncPointerShift(bool shift);
  void FlushPointerMove();
  void SendPointerInput(int button, int kind, float x, float y, bool shift,
                        bool relative = false);
  void SendScrollInput(float delta_x, float delta_y, float x, float y, bool shift,
                       bool precise, bool relative = false);
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  KeyboardLayoutMode CurrentKeyboardLayoutMode(MappedTypingKeys& keys);
#endif
  void SendKeyInput(const std::string &text, bool pressed, bool control,
                    bool alt, bool shift, bool meta);
  void Cleanup();

  void OpenFileDialog(const std::string& title,
                      std::function<void(std::string)> completion);
#if _WIN32
  void PollWindowsPathDialog();
  void CancelWindowsPathDialog();
#endif
  bool OpenUrl(const std::string &url);

  std::unique_ptr<SlintUi> ui_;
  std::shared_ptr<std::function<void()>> drain_keyboard_;
  std::unique_ptr<UpdateChecker> update_checker_;
#if CROSSDESK_HAS_UPDATER
  std::unique_ptr<updater::Controller> updater_;
#endif
  std::string host_remote_update_requester_id_;
  uint32_t host_remote_update_request_id_ = 0;
  int host_remote_update_last_progress_ = -1;
  RemoteUpdateStage host_remote_update_last_stage_ = RemoteUpdateStage::idle;
  RemoteUpdateReconnectTracker remote_update_reconnect_;
  std::string remote_update_completed_remote_id_;
  std::string remote_update_completed_message_;
  bool remote_update_completed_succeeded_ = false;
  bool remote_update_completed_failed_ = false;
  std::chrono::steady_clock::time_point remote_update_completed_until_{};
  bool remote_update_reconnect_banner_active_ = false;
  CursorStateProvider cursor_state_provider_;
  std::unordered_map<std::string, CursorDeliveryState>
      cursor_delivery_states_;
  std::shared_ptr<const CapturedCursorImage> last_captured_cursor_image_;
  CursorImageCache<std::string> encoded_cursor_images_;
  uint64_t last_captured_cursor_image_id_ = 0;
  uint32_t cursor_state_sequence_ = 0;
  std::chrono::steady_clock::time_point next_video_frame_time_{};
  std::chrono::steady_clock::time_point last_video_frame_gap_log_time_{};
  std::atomic<bool> video_present_queued_{false};
  std::atomic<bool> video_present_enabled_{false};
  SignalConnectionIndicator signal_connection_indicator_;
  std::unique_ptr<GamepadCaptureManager> gamepad_capture_;
  GamepadControlGate gamepad_gate_;
  std::string gamepad_bound_remote_id_;
  std::string gamepad_target_remote_id_;
  std::chrono::steady_clock::time_point last_gamepad_menu_refresh_{};
  bool viewer_audio_subsystem_acquired_ = false;
  bool had_active_session_for_trim_ = false;
  bool session_idle_trimmed_ = false;
  bool tray_idle_trimmed_ = false;
  std::chrono::steady_clock::time_point sessions_idle_since_{};
  std::chrono::steady_clock::time_point tray_hidden_since_{};
  std::string last_focused_remote_app_peer_;
  int last_focused_remote_app_slot_ = -1;
  uint64_t last_focused_remote_app_window_id_ = 0;
  bool boss_key_hidden_ = false;
  bool boss_key_main_was_visible_ = false;
  bool boss_key_wall_was_visible_ = false;
  std::vector<std::string> boss_key_hidden_streams_;
#ifdef _WIN32
  void* local_ime_hwnd_ = nullptr;
  bool local_ime_hwnd_enabled_ = false;
  std::string local_ime_remote_id_;
#endif
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  bool use_xwayland_gui_ = false;
  bool use_x11_custom_titlebar_ = false;
#endif
};

} // namespace crossdesk

#endif
