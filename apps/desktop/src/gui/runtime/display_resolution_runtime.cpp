#include "runtime/gui_runtime.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <cstring>

#include "common/build_flavor.h"
#include "filesystem_utf8.h"
#include "rd_log.h"
#if !defined(__OHOS__)
#include "updater/update_core.h"
#endif

#ifdef _WIN32
#include "interactive_desktop.h"
#include "platform/windows/privacy/privacy_display_off.h"
#include "platform/windows/screen_capturer/display_resolution_win.h"
#elif defined(__APPLE__)
#include "platform/macos/privacy/privacy_capture_state.h"
#include "platform/macos/screen_capturer/display_resolution_mac.h"
#elif defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/screen_capturer/display_resolution_linux.h"
#include "platform/linux/screen_capturer/screen_capturer_x11.h"
#endif

namespace crossdesk {
namespace {
// Serialize native queries on transport threads with mode changes on the
// application thread (EnumDisplaySettings also caches its enumeration).
std::mutex native_display_resolution_mutex;

DisplayDpiStatus MakeWireDisplayDpiStatus(
    const DisplayDpiInfo &info, uint32_t request_id, bool accepted, bool failed,
    const std::string &reason_override = {}) {
  DisplayDpiStatus status{};
  status.display_id = info.display_id;
  status.display_key = info.display_key;
  status.supported = info.IsAdjustable();
  status.current_dpi_percent = info.current_percent;
  status.recommended_dpi_percent = info.recommended_percent;
  status.supported_dpi_scales = info.supported_scales;
  status.request_id = request_id;
  status.accepted = accepted;
  status.failed = failed;
  status.reason = !reason_override.empty() ? reason_override : info.reason;
  return status;
}
} // namespace

std::vector<DisplayResolutionInfo> GuiRuntime::QueryHostDisplayResolutions() {
#ifdef _WIN32
  std::lock_guard lock(native_display_resolution_mutex);
  return QueryWindowsDisplayResolutions(devices_.display_info_list());
#elif defined(__APPLE__)
  std::lock_guard lock(native_display_resolution_mutex);
  return QueryMacDisplayResolutions(devices_.display_info_list());
#elif defined(__linux__) && !defined(__OHOS__)
  std::lock_guard lock(native_display_resolution_mutex);
  return QueryLinuxDisplayResolutions(devices_.display_info_list());
#else
  return {};
#endif
}

void GuiRuntime::QueueDisplayResolutionChange(
    const std::string &id, PeerEventHandler *source,
    const DisplayResolutionChange &change) {
  const auto epoch = display_resolution_epoch_.load();
  const auto events = ControllerEvents(id);
  if (events.get() != source || !IsAuthorizedController(id))
    return;
  if (extended_display_.SuppressesDesktopVideo(id)) return;
  ClearDeferredAutoMatch(id);
  std::lock_guard lock(display_resolution_commands_mutex_);
  if (display_resolution_commands_.size() >= kMaxDisplayResolutionCommands) {
    LOG_WARN("Display resolution: request={} slot={} queue full", change.request_id, change.display_id);
    return;
  }
  display_resolution_commands_.push_back({id, events, change, epoch});
}

void GuiRuntime::QueueAutoMatchResolutionCommand(
    const std::string &id, PeerEventHandler *source,
    const AutoMatchResolutionCommand &command) {
  const auto epoch = display_resolution_epoch_.load();
  const auto events = ControllerEvents(id);
  if (events.get() != source || !IsAuthorizedController(id) ||
      UsesHostMirror(id))
    return;
  if (extended_display_.SuppressesDesktopVideo(id)) return;
  {
    std::lock_guard lock(auto_match_commands_mutex_);
    if (auto_match_commands_.size() >= kMaxDisplayResolutionCommands) {
      auto_match_commands_.pop_front();
    }
    auto_match_commands_.push_back({id, events, command, epoch});
  }
  if (command.enabled) {
    std::lock_guard lock(display_resolution_commands_mutex_);
    if (auto found = initial_display_resolutions_.find(id);
        found != initial_display_resolutions_.end()) {
      found->second.state.preferences.clear();
    }
  }
}

void GuiRuntime::QueueDisplayDpiCommand(const std::string &id,
                                        PeerEventHandler *source,
                                        const DisplayDpiCommand &command) {
  const auto epoch = display_resolution_epoch_.load();
  const auto events = ControllerEvents(id);
  if (events.get() != source || !IsAuthorizedController(id) ||
      UsesHostMirror(id)) {
    return;
  }
  if (command.action == DisplayDpiCommandAction::set) {
    std::shared_lock status_lock(connection_status_mutex_);
    if (privacy_sessions_.IsNoScreenOnly(id) ||
        privacy_sessions_.IsExtendedDisplayOnly(id)) {
      return;
    }
  }
  std::lock_guard lock(display_dpi_commands_mutex_);
  if (display_dpi_commands_.size() >= kMaxDisplayResolutionCommands) {
    display_dpi_commands_.pop_front();
  }
  display_dpi_commands_.push_back({id, events, command, epoch});
}

void GuiRuntime::ScheduleDisplayDpiAnnounce(const std::string &id) {
  std::lock_guard lock(display_dpi_commands_mutex_);
  if (id.empty()) {
    pending_dpi_announce_controllers_.insert("*");
  } else {
    pending_dpi_announce_controllers_.insert(id);
  }
}

void GuiRuntime::SendHostDisplayDpiStatus(const std::string &remote_id,
                                          const DisplayDpiStatus &status) {
  RemoteAction reply{};
  reply.type = ControlType::display_dpi_status;
  reply.display_dpi_st = status;
  const auto message = reply.to_json();
  if (message.empty()) return;
  const int ret = SendControllerData(remote_id, message.data(), message.size(),
                                     control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Display DPI status send failed: remote={} slot={} ret={}",
             remote_id, status.display_id, ret);
  }
}

GuiRuntime::HostRemoteUpdateCapabilities
GuiRuntime::QueryHostRemoteUpdateCapabilities() const {
  HostRemoteUpdateCapabilities caps{};
  const bool allow_remote_update =
      !config_center_ || config_center_->IsAllowRemoteUpdateEnabled();
#if CROSSDESK_HAS_UPDATER && !defined(__OHOS__)
  if (IsPortableBuild()) {
    caps.supported = false;
    caps.silent_capable = false;
    caps.requires_local_auth = false;
    caps.current_version = updater::CurrentUpdateVersion();
    caps.reason = allow_remote_update ? "portable_build" : "remote_update_disabled";
  } else {
    const auto native = updater::QueryRemoteUpdateCapability();
    caps.current_version = updater::CurrentUpdateVersion();
    caps.supported = native.supported && allow_remote_update;
    caps.silent_capable = caps.supported && native.silent_capable;
    caps.requires_local_auth = caps.supported && native.requires_local_auth;
    caps.reason = !allow_remote_update ? "remote_update_disabled" : native.reason;
  }
#elif !defined(__OHOS__)
  caps.supported = false;
  caps.silent_capable = false;
  caps.requires_local_auth = false;
  caps.current_version = updater::CurrentUpdateVersion();
  caps.reason = allow_remote_update ? "portable_build" : "remote_update_disabled";
#else
  caps.supported = false;
  caps.silent_capable = false;
  caps.requires_local_auth = false;
  caps.current_version = CROSSDESK_VERSION;
  caps.reason = allow_remote_update ? "unsupported_build" : "remote_update_disabled";
#endif
  return caps;
}

void GuiRuntime::QueueRemoteUpdateCommand(const std::string &id,
                                          PeerEventHandler *source,
                                          const RemoteUpdateCommand &command) {
  const auto events = ControllerEvents(id);
  if (events.get() != source || !IsAuthorizedController(id) ||
      UsesHostMirror(id)) {
    return;
  }
  {
    std::shared_lock sessions_lock(remote_sessions_mutex_);
    if (const auto it = lan_controllers_.find(id);
        it != lan_controllers_.end() && it->second.session &&
        !it->second.session->invite_id.empty()) {
      RemoteUpdateStatus denied{};
      denied.stage = RemoteUpdateStage::failed;
      denied.request_id = command.request_id;
      denied.reason = "temporary_password_not_allowed";
      SendRemoteUpdateStatus(id, denied);
      LOG_WARN("Remote update rejected for temporary-password guest session: {}", id);
      return;
    }
  }
  {
    std::shared_lock status_lock(connection_status_mutex_);
    if (privacy_sessions_.IsNoScreenOnly(id) &&
        !privacy_sessions_.IsRemoteUpdateOnly(id)) {
      RemoteUpdateStatus denied{};
      denied.stage = RemoteUpdateStage::failed;
      denied.request_id = command.request_id;
      denied.reason = "unauthorized_session";
      SendRemoteUpdateStatus(id, denied);
      return;
    }
  }
  std::lock_guard lock(remote_update_commands_mutex_);
  if (remote_update_commands_.size() >= 8) {
    remote_update_commands_.pop_front();
  }
  remote_update_commands_.push_back({id, events, command});
}

void GuiRuntime::SendRemoteUpdateStatus(const std::string &remote_id,
                                        const RemoteUpdateStatus &status) {
  RemoteAction reply{};
  reply.type = ControlType::remote_update_status;
  reply.remote_update_st = status;
  const auto message = reply.to_json();
  if (message.empty()) return;
  const int ret = SendControllerData(remote_id, message.data(), message.size(),
                                     control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Remote update status send failed: remote={} stage={} ret={}",
             remote_id, RemoteUpdateStageName(status.stage), ret);
  }
}

void GuiRuntime::RestoreHostDisplayDpi(bool force) {
  const auto epoch = display_resolution_epoch_.load();
  const bool disconnected = epoch != handled_display_dpi_epoch_;
  if (!display_dpi_.IsInitialized() && !cache_path_.empty()) {
    display_dpi_.Initialize(PathFromUtf8(cache_path_));
  }
  if (!display_dpi_.HasPendingRestore()) {
    handled_display_dpi_epoch_ = epoch;
    return;
  }
  // Restore original display resolutions before evaluating relative DPI scales.
  if (!display_resolution_restoration_.Empty()) {
    return;
  }
  const auto now = SDL_GetTicks();
  bool has_interactive = false;
  {
    std::shared_lock status_lock(connection_status_mutex_);
    has_interactive = privacy_sessions_.HasInteractiveControllers();
  }
  if (!disconnected && !force &&
      (now < next_display_dpi_restore_ || has_interactive)) {
    return;
  }
  next_display_dpi_restore_ = now + 2000;
#ifdef _WIN32
  if (!IsCurrentSessionUserDesktopActive()) {
    return;
  }
#endif
  handled_display_dpi_epoch_ = epoch;
  const auto outcome = display_dpi_.RestoreAll();
  if (outcome.restored_count > 0) {
    LOG_INFO("Display DPI: restored={} skipped_local={} skipped_virtual={} pending={}",
             outcome.restored_count, outcome.skipped_local_change_count,
             outcome.skipped_virtual_removed_count, outcome.pending_count);
    next_display_resolution_poll_ = 0;
  } else if (!outcome.all_restored && (disconnected || force)) {
    LOG_WARN("Display DPI: restore deferred/incomplete pending={} reason={}",
             outcome.pending_count, outcome.reason);
  }
}

void GuiRuntime::HandleDisplayDpiChanges() {
  if (!display_dpi_.IsInitialized() && !cache_path_.empty()) {
    display_dpi_.Initialize(PathFromUtf8(cache_path_));
  }
  if (!display_dpi_startup_recovered_ && display_dpi_.IsInitialized()) {
    const auto now = SDL_GetTicks();
    if (now >= next_display_dpi_restore_) {
      const auto outcome = display_dpi_.RecoverOnStartup();
      if (outcome.all_restored || !display_dpi_.HasPendingRestore()) {
        display_dpi_startup_recovered_ = true;
        if (outcome.restored_count > 0) {
          LOG_INFO("Display DPI: startup crash recovery restored {} display(s)",
                   outcome.restored_count);
        }
      } else {
        next_display_dpi_restore_ = now + 2000;
        LOG_WARN("Display DPI: startup recovery deferred pending={} reason={}",
                 outcome.pending_count, outcome.reason);
      }
    }
  }
  RestoreHostDisplayDpi();

  std::set<std::string> announce_targets;
  {
    std::lock_guard lock(display_dpi_commands_mutex_);
    announce_targets.swap(pending_dpi_announce_controllers_);
  }
  if (!announce_targets.empty() && !stopping_) {
    const bool broadcast = announce_targets.count("*") > 0;
    const auto controllers = ConnectedControllers();
    std::vector<std::string> targets;
    for (const auto &id : controllers) {
      if ((broadcast || announce_targets.count(id) > 0) &&
          !UsesHostMirror(id) && IsAuthorizedController(id)) {
        targets.push_back(id);
      }
    }
    if (!targets.empty()) {
      const auto displays = devices_.display_info_list();
      const auto snapshots = display_dpi_.QueryAll(displays);
      for (const auto &id : targets) {
        for (const auto &info : snapshots) {
          SendHostDisplayDpiStatus(
              id, MakeWireDisplayDpiStatus(info, 0, true, false));
        }
      }
    }
  }

  for (size_t budget = kMaxDisplayResolutionCommands; budget > 0; --budget) {
    PendingDisplayDpiCommand item;
    {
      std::lock_guard lock(display_dpi_commands_mutex_);
      if (display_dpi_commands_.empty()) break;
      item = std::move(display_dpi_commands_.front());
      display_dpi_commands_.pop_front();
    }
    const auto source = item.source.lock();
    const bool active =
        !stopping_ && item.epoch == display_resolution_epoch_.load() &&
        source && source->IsActive() &&
        source == ControllerEvents(item.remote_id) &&
        IsAuthorizedController(item.remote_id) &&
        !UsesHostMirror(item.remote_id);
    if (!active) continue;

    const auto displays = devices_.display_info_list();
    if (item.command.action == DisplayDpiCommandAction::query) {
      const auto info = display_dpi_.QueryDisplay(displays, item.command.display_id);
      SendHostDisplayDpiStatus(
          item.remote_id,
          MakeWireDisplayDpiStatus(info, item.command.request_id, true, false));
      continue;
    }

    if (unattended_host_ || !UserSessionFeaturesAvailable() ||
        !DisplayDpiRuntime::PlatformSupportsRemoteDpi()) {
      DisplayDpiStatus denied{};
      denied.display_id = item.command.display_id;
      denied.display_key = item.command.display_key;
      denied.supported = false;
      denied.request_id = item.command.request_id;
      denied.accepted = false;
      denied.failed = true;
      denied.reason = "unsupported";
      SendHostDisplayDpiStatus(item.remote_id, denied);
      continue;
    }

    DisplayDpiChangeRequest req{};
    req.display_id = item.command.display_id;
    req.display_key = item.command.display_key;
    req.target_dpi_percent = item.command.dpi_percent;
    req.request_id = item.command.request_id;
    const auto outcome = display_dpi_.Apply(displays, req);
    const auto wire_status = MakeWireDisplayDpiStatus(
        outcome.display_info, item.command.request_id, outcome.accepted,
        !outcome.accepted, outcome.reason);
    LOG_INFO("Display DPI: request={} slot={} target={}% accepted={} changed={} applied={}% reason={}",
             req.request_id, req.display_id, req.target_dpi_percent,
             outcome.accepted, outcome.changed, outcome.applied_percent,
             outcome.reason);
    SendHostDisplayDpiStatus(item.remote_id, wire_status);
    if (outcome.changed) {
      devices_.RequestDesktopKeyframe();
      next_display_resolution_poll_ = 0;
      const auto broadcast_status =
          MakeWireDisplayDpiStatus(outcome.display_info, 0, true, false);
      for (const auto &other_id : ConnectedControllers()) {
        if (other_id != item.remote_id && !UsesHostMirror(other_id) &&
            IsAuthorizedController(other_id)) {
          SendHostDisplayDpiStatus(other_id, broadcast_status);
        }
      }
    }
  }
}

void GuiRuntime::BeginDisplayResolutionStartup(const std::string &id,
                                               PeerEventHandler *source) {
  const auto events = ControllerEvents(id);
  if (events.get() != source) return;
  std::lock_guard lock(display_resolution_commands_mutex_);
  auto &initial = initial_display_resolutions_[id];
  if (initial.source.lock() != events) initial = {};
  initial.source = events;
  if (!initial.state.connected)
    initial.generation = ++next_display_resolution_startup_;
  initial.state.Begin(SDL_GetTicks());
}

void GuiRuntime::ReceiveDisplayResolutionStartup(
    const std::string &id, PeerEventHandler *source,
    std::vector<DisplayResolutionPreference> preferences) {
  const auto events = ControllerEvents(id);
  if (events.get() != source) return;
  // The Windows host service owns display modes for its mirrored sessions.
  if (UsesHostMirror(id)) preferences.clear();
  std::lock_guard lock(display_resolution_commands_mutex_);
  auto &initial = initial_display_resolutions_[id];
  if (initial.source.lock() != events) initial = {};
  initial.source = events;
  initial.state.Receive(std::move(preferences));
}

bool GuiRuntime::DisplayResolutionsReadyForCapture(const std::string &id) {
  std::lock_guard lock(display_resolution_commands_mutex_);
  const auto now = SDL_GetTicks();
  if (!id.empty()) {
    const auto found = initial_display_resolutions_.find(id);
    return found == initial_display_resolutions_.end() || found->second.state.Ready(now);
  }
  return std::all_of(initial_display_resolutions_.begin(),
      initial_display_resolutions_.end(), [&](const auto &entry) {
        return entry.second.state.Ready(now);
      });
}

bool GuiRuntime::ApplyHostDisplayResolution(const DisplayResolutionChange &change,
    std::optional<DisplayResolution> pixel_size, DisplayResolutionRestoration::Restore *rollback) {
  const auto available = QueryHostDisplayResolutions();
  const auto selected = std::find_if(available.begin(), available.end(),
      [&](const auto &info) { return SupportsDisplayResolution(info, change); });
  // Unsupported or stale requests must never create a restoration record.
  if (selected == available.end()) {
    if (change.request_id)
      LOG_WARN("Display resolution: request={} slot={} {}", change.request_id, change.display_id,
               FindResolutionDisplay(available, change) ? "unsupported mode" : "target unavailable or replaced");
    return false;
  }
  if (pixel_size && !selected->pixel_size) return false;
  if (selected->current == change.resolution &&
      (!pixel_size || selected->pixel_size == pixel_size)) return true;
  const auto displays = devices_.display_info_list();
  std::lock_guard lock(native_display_resolution_mutex);
#if defined(_WIN32) || (defined(__linux__) && !defined(__OHOS__))
  const auto prepare = [&](const DisplayModeRecord& record) {
    return display_resolution_restoration_.Prepare(change.display_key, record);
  };
#endif
#ifdef _WIN32
  if (!IsCurrentSessionUserDesktopActive()) {
    LOG_WARN("Display resolution: request={} user desktop inactive", change.request_id);
    return false;
  }
  bool attempted = false;
  const bool applied = display_resolution_restoration_.Apply(change.display_key,
      [&] { return CaptureWindowsDisplayResolution(displays, change); },
      [&] {
        attempted = true;
        return ApplyWindowsDisplayResolution(displays, change, prepare, rollback != nullptr);
      },
      rollback);
  if (!attempted)
    LOG_WARN("Display resolution: request={} cannot preserve original mode for restoration",
             change.request_id);
  return applied;
#elif defined(__APPLE__)
  return display_resolution_restoration_.Apply(change.display_key,
      [&] { return CaptureMacDisplayResolution(displays, change); },
      [&] { return ApplyMacDisplayResolution(displays, change, pixel_size); });
#elif defined(__linux__) && !defined(__OHOS__)
  return display_resolution_restoration_.Apply(change.display_key,
      [&] { return CaptureLinuxDisplayResolution(displays, change); },
      [&] { return ApplyLinuxDisplayResolution(displays, change, prepare); });
#else
  return false;
#endif
}

void GuiRuntime::RestoreHostDisplayResolutions(bool force) {
  const auto epoch = display_resolution_epoch_.load();
  const bool disconnected = epoch != handled_display_resolution_epoch_;
  if (display_resolution_restoration_.Empty()) {
    handled_display_resolution_epoch_ = epoch;
  } else {
    const auto now = SDL_GetTicks();
    bool has_interactive = false;
    {
      std::shared_lock status_lock(connection_status_mutex_);
      has_interactive = privacy_sessions_.HasInteractiveControllers();
    }
    // A disconnect boundary must survive a rapid reconnect. Otherwise retry
    // failed restoration only while no interactive controller is active.
    if (disconnected || force ||
        (now >= next_display_resolution_restore_ && !has_interactive)) {
      next_display_resolution_restore_ = now + 2000;
      std::lock_guard lock(native_display_resolution_mutex);
#ifdef _WIN32
      if (IsCurrentSessionUserDesktopActive()) {
        handled_display_resolution_epoch_ = epoch;
        if (display_resolution_restoration_.RestoreAll())
          LOG_INFO("Restored original display modes after remote control");
        else if (disconnected || force)
          LOG_WARN("Could not restore every display mode; will retry while idle");
        next_display_resolution_poll_ = 0;
      }
#else
      handled_display_resolution_epoch_ = epoch;
      if (display_resolution_restoration_.RestoreAll())
        LOG_INFO("Restored original display modes after remote control");
      else if (disconnected || force)
        LOG_WARN("Could not restore every display mode; will retry while idle");
      next_display_resolution_poll_ = 0;
#endif
    }
  }
  // Strictly restore display DPI only after display resolutions are restored
  // so Windows relative DPI indices match the restored native display mode.
  if (display_resolution_restoration_.Empty()) {
    RestoreHostDisplayDpi(force);
  }
}

#ifdef _WIN32
// Only a matching native mode in the reply confirms a live change. Returning
// false keeps the same command at the front of the queue for a later tick.
bool GuiRuntime::VerifyWindowsDisplayResolution(PendingDisplayResolution &command,
                                                RemoteAction &reply) {
  constexpr uint64_t kRetryMs = 100;
  auto &change = reply.resolution_change;
  const auto &displays = reply.display_resolutions;
  const auto *actual = FindResolutionDisplay(displays, change);
  change.accepted = actual && actual->current == change.resolution;
  if (change.accepted) {
    if (command.rollback) display_resolution_restoration_.Commit(change.display_key);
    return true;
  }

  const auto now = SDL_GetTicks();
  const bool expired = now >= command.verify_until;
  if (!command.next_check || expired) {
    const bool present = std::any_of(displays.begin(), displays.end(),
        [&](const auto &display) { return display.display_id == change.display_id; });
    LOG_INFO("Display resolution: request={} slot={} verification={} reason={} current={}x{}",
             change.request_id, change.display_id, expired ? "timeout" : "pending",
             actual ? "mode mismatch" : present ? "different device" : "output unavailable",
             actual ? actual->current.width : 0, actual ? actual->current.height : 0);
  }
  if (!expired) {
    command.next_check = std::min(now + kRetryMs, command.verify_until);
    return false;
  }

  if (!command.rollback) return true;
  if (!IsCurrentSessionUserDesktopActive()) {
    LOG_WARN("Display resolution: request={} skipping rollback on inactive desktop",
             change.request_id);
    return true;
  }
  // The saved callback checks the native identity again before restoring.
  {
    std::lock_guard lock(native_display_resolution_mutex);
    const bool restored = command.rollback();
    LOG_WARN("Display resolution: request={} rollback={}", change.request_id, restored);
  }
  reply.display_resolutions = QueryHostDisplayResolutions();
  return true;
}
#endif

void GuiRuntime::ClearDeferredAutoMatch(const std::string &remote_id) {
  std::lock_guard lock(auto_match_commands_mutex_);
  deferred_auto_match_.Cancel(remote_id);
  deferred_auto_match_sources_.erase(remote_id);
}

void GuiRuntime::ClearInitialDisplayResolutionsForAutoMatch(
    const std::string &extra_remote_id) {
  const auto current_epoch = display_resolution_epoch_.load();
  std::set<std::string> targets;
  if (!extra_remote_id.empty()) {
    targets.insert(extra_remote_id);
  }
  if (!auto_match_owner_remote_id_.empty() &&
      auto_match_owner_epoch_ == current_epoch) {
    const auto owner_source = auto_match_owner_source_.lock();
    if (owner_source && owner_source->IsActive() &&
        owner_source == ControllerEvents(auto_match_owner_remote_id_) &&
        IsAuthorizedController(auto_match_owner_remote_id_)) {
      targets.insert(auto_match_owner_remote_id_);
    }
  }
  std::vector<std::pair<std::string, std::weak_ptr<PeerEventHandler>>>
      candidates;
  {
    std::lock_guard lock(auto_match_commands_mutex_);
    for (const auto &item : auto_match_commands_) {
      if (item.command.enabled && item.epoch == current_epoch) {
        candidates.emplace_back(item.remote_id, item.source);
      }
    }
    for (const auto &entry : deferred_auto_match_.Entries()) {
      if (entry.second.epoch != current_epoch) continue;
      const auto src_it = deferred_auto_match_sources_.find(entry.first);
      if (src_it == deferred_auto_match_sources_.end()) continue;
      candidates.emplace_back(entry.first, src_it->second);
    }
  }
  for (const auto &[remote_id, weak_source] : candidates) {
    const auto src = weak_source.lock();
    if (src && src->IsActive() && src == ControllerEvents(remote_id) &&
        IsAuthorizedController(remote_id)) {
      targets.insert(remote_id);
    }
  }
  if (targets.empty()) return;
  std::lock_guard lock(display_resolution_commands_mutex_);
  for (const auto &remote_id : targets) {
    if (auto found = initial_display_resolutions_.find(remote_id);
        found != initial_display_resolutions_.end()) {
      found->second.state.preferences.clear();
    }
  }
}

void GuiRuntime::ForceRestoreAutoMatchDisplay() {
#ifdef _WIN32
  if (!adaptive_display_matcher_ ||
      !adaptive_display_matcher_->HasPendingRestore()) {
    return;
  }
  AdaptiveRestoreResult restored;
  {
    std::lock_guard lock(native_display_resolution_mutex);
    restored = adaptive_display_matcher_->Restore();
  }
  if (restored.restored) {
    LOG_INFO("Auto-match resolution: restored host display before lock/disconnect");
    auto_match_owner_remote_id_.clear();
    auto_match_owner_epoch_ = 0;
    auto_match_owner_source_.reset();
    next_display_resolution_poll_ = 0;
  }
#endif
}

void GuiRuntime::RestoreAutoMatchOwnerIfDisconnected() {
  // Restore automatically when the owning controller disconnects, when its
  // session epoch/source no longer matches (e.g. rapid reconnect by the same
  // controller ID), or when no interactive controllers remain.
  const auto controllers = ConnectedControllers();
  const auto current_epoch = display_resolution_epoch_.load();
  bool owner_still_connected = false;
  if (!auto_match_owner_remote_id_.empty()) {
    const auto owner_source = auto_match_owner_source_.lock();
    owner_still_connected =
        !stopping_ &&
        auto_match_owner_epoch_ == current_epoch &&
        owner_source && owner_source->IsActive() &&
        owner_source == ControllerEvents(auto_match_owner_remote_id_) &&
        IsAuthorizedController(auto_match_owner_remote_id_) &&
        std::find(controllers.begin(), controllers.end(),
                  auto_match_owner_remote_id_) != controllers.end();
  }
  bool has_interactive = false;
  {
    std::shared_lock lock(connection_status_mutex_);
    has_interactive = privacy_sessions_.HasInteractiveControllers();
  }
#ifdef _WIN32
  if (adaptive_display_matcher_ &&
      adaptive_display_matcher_->HasPendingRestore() &&
      (!owner_still_connected || !has_interactive)) {
    AdaptiveRestoreResult restored;
    {
      std::lock_guard lock(native_display_resolution_mutex);
      restored = adaptive_display_matcher_->Restore();
    }
    if (restored.restored) {
      LOG_INFO("Auto-match resolution: restored host display after controller disconnect");
      auto_match_owner_remote_id_.clear();
      auto_match_owner_epoch_ = 0;
      auto_match_owner_source_.reset();
      next_display_resolution_poll_ = 0;
      ScheduleDisplayDpiAnnounce("");
      devices_.RequestDesktopKeyframe();
    } else if (!restored.deferred) {
      LOG_WARN("Auto-match resolution: restore failed: {}", restored.reason);
    }
  } else if (!auto_match_owner_remote_id_.empty() &&
             (!owner_still_connected || !has_interactive) &&
             (!adaptive_display_matcher_ ||
              !adaptive_display_matcher_->HasPendingRestore())) {
    auto_match_owner_remote_id_.clear();
    auto_match_owner_epoch_ = 0;
    auto_match_owner_source_.reset();
  }
#else
  if (!auto_match_owner_remote_id_.empty() &&
      (!owner_still_connected || !has_interactive)) {
    auto_match_owner_remote_id_.clear();
    auto_match_owner_epoch_ = 0;
    auto_match_owner_source_.reset();
    RestoreHostDisplayResolutions(!has_interactive);
  }
#endif
}

void GuiRuntime::HandleAutoMatchResolutionChanges() {
  const auto send_status = [&](const std::string &remote_id,
                               const AutoMatchResolutionStatus &status) {
    RemoteAction reply{};
    reply.type = ControlType::auto_match_resolution_status;
    reply.amrs = status;
    const auto message = reply.to_json();
    if (message.empty()) return;
    const int ret = SendControllerData(remote_id, message.data(), message.size(),
                                       control_data_label_.c_str());
    if (ret != 0) {
      LOG_WARN("Auto-match resolution status send failed, ret={}", ret);
    }
  };
  const auto copy_reason = [](char (&dst)[128], const std::string &src) {
    if (src.empty()) {
      dst[0] = '\0';
      return;
    }
    const size_t n = (std::min)(src.size(), sizeof(dst) - 1);
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
  };
  const auto probe_host_env = [&]() -> AutoMatchHostEnvironment {
    AutoMatchHostEnvironment env{};
#ifdef _WIN32
    env.user_desktop_active = IsCurrentSessionUserDesktopActive();
    env.defer_display_publication = DeferDisplayPublication();
    const auto privacy_state = GetWindowsPrivacyOutputState();
    env.privacy_active = (privacy_state != PrivacyOutputState::inactive);
    env.privacy_transitioning =
        (privacy_state == PrivacyOutputState::transitioning);
#elif defined(__APPLE__)
    const auto privacy_status = privacy_.Snapshot();
    const bool state_transitioning =
        privacy_status.state == PrivacyState::starting ||
        privacy_status.state == PrivacyState::stopping;
    const auto mac_privacy = ComputeMacAutoMatchPrivacyEnv(
        state_transitioning, privacy_status.overlay_active,
        privacy_status.physical_displays_off, privacy_.Engaged(),
        privacy_.PreparingDisplayOff(), GetMacPrivacyOutputState());
    env.user_desktop_active = true;
    env.defer_display_publication = false;
    env.privacy_active = mac_privacy.privacy_active;
    env.privacy_transitioning = mac_privacy.privacy_transitioning;
#else
    env.user_desktop_active = true;
    env.defer_display_publication = false;
    env.privacy_active = false;
    env.privacy_transitioning = false;
#endif
    return env;
  };
  const auto prune_deferred_epoch = [&](uint64_t current_epoch) {
    std::lock_guard lock(auto_match_commands_mutex_);
    deferred_auto_match_.PruneEpoch(current_epoch);
    for (auto it = deferred_auto_match_sources_.begin();
         it != deferred_auto_match_sources_.end();) {
      if (!deferred_auto_match_.HasPending(it->first)) {
        it = deferred_auto_match_sources_.erase(it);
      } else {
        ++it;
      }
    }
  };

  const auto execute_auto_match = [&](const std::string &remote_id,
                                      const std::shared_ptr<PeerEventHandler> &source,
                                      uint64_t epoch,
                                      const AutoMatchResolutionCommand &command,
                                      bool is_deferred_retry,
                                      const DeferredAutoMatchEntry *prior_deferred) {
    AutoMatchResolutionStatus status{};
    status.supported = !unattended_host_ && UserSessionFeaturesAvailable();
    status.request_id = command.request_id;

    if (!status.supported) {
      ClearDeferredAutoMatch(remote_id);
      status.failed = true;
      copy_reason(status.reason, "unsupported");
      send_status(remote_id, status);
      return;
    }

    const uint64_t now = SDL_GetTicks();
    const std::string previous_reason =
        prior_deferred ? prior_deferred->last_reason : std::string{};

    if (!command.enabled) {
      ClearDeferredAutoMatch(remote_id);
#ifdef _WIN32
      if (!adaptive_display_matcher_) {
        adaptive_display_matcher_ = std::make_unique<AdaptiveDisplayMatcher>(
            MakeWindowsAdaptiveDisplayBackend([this]() -> ScreenCapturer * {
              return devices_.screen_capturer();
            }));
      }
      AdaptiveRestoreResult restored;
      {
        std::lock_guard lock(native_display_resolution_mutex);
        restored = adaptive_display_matcher_->Restore();
      }
      if (auto_match_owner_remote_id_ == remote_id) {
        auto_match_owner_remote_id_.clear();
        auto_match_owner_epoch_ = 0;
        auto_match_owner_source_.reset();
      }
      status.active = false;
      status.mode = AutoMatchResolutionMode::off;
      status.failed = !restored.restored && !restored.deferred;
      copy_reason(status.reason, restored.reason);
      LOG_INFO("Auto-match resolution: disable request={} restored={} deferred={} reason={}",
               command.request_id, restored.restored, restored.deferred,
               restored.reason);
      if (restored.restored) {
        next_display_resolution_poll_ = 0;
        ScheduleDisplayDpiAnnounce("");
        devices_.RequestDesktopKeyframe();
      }
#else
      if (auto_match_owner_remote_id_ == remote_id) {
        auto_match_owner_remote_id_.clear();
        auto_match_owner_epoch_ = 0;
        auto_match_owner_source_.reset();
        RestoreHostDisplayResolutions(true);
        next_display_resolution_poll_ = 0;
        ScheduleDisplayDpiAnnounce("");
        devices_.RequestDesktopKeyframe();
      }
      status.active = false;
      status.mode = AutoMatchResolutionMode::off;
      status.failed = false;
#endif
      send_status(remote_id, status);
      return;
    }

    // Any enabled auto-match command overrides remembered startup modes and
    // supersedes an earlier deferred entry for this controller.
    ClearInitialDisplayResolutionsForAutoMatch(remote_id);
    if (!is_deferred_retry) {
      ClearDeferredAutoMatch(remote_id);
    }

    const auto defer_or_finalize = [&](const std::string &reason,
                                       const char *status_name) {
      const bool still_active =
          !stopping_ && epoch == display_resolution_epoch_.load() &&
          source && source->IsActive() &&
          source == ControllerEvents(remote_id) &&
          IsAuthorizedController(remote_id) &&
          !UsesHostMirror(remote_id) &&
          !extended_display_.SuppressesDesktopVideo(remote_id);
      if (!still_active) {
        ClearDeferredAutoMatch(remote_id);
        return;
      }
      DeferredAutoMatchEntry entry =
          prior_deferred ? *prior_deferred : DeferredAutoMatchEntry{};
      entry.remote_id = remote_id;
      entry.epoch = epoch;
      entry.request_id = command.request_id;
      entry.target_width = command.target_width;
      entry.target_height = command.target_height;
      entry.allow_virtual_display = command.allow_virtual_display;
      bool deferred = false;
      {
        std::lock_guard lock(auto_match_commands_mutex_);
        if (stopping_ || epoch != display_resolution_epoch_.load() ||
            !source->IsActive()) {
          deferred_auto_match_.Cancel(remote_id);
          deferred_auto_match_sources_.erase(remote_id);
          return;
        }
        deferred = deferred_auto_match_.Defer(std::move(entry), reason, now);
        if (deferred) {
          deferred_auto_match_sources_[remote_id] = source;
        } else {
          deferred_auto_match_sources_.erase(remote_id);
        }
      }
      const bool should_report =
          !is_deferred_retry || !deferred || reason != previous_reason;
      if (should_report) {
        LOG_INFO("Auto-match resolution: request={} target={}x{} status={} mode={} applied={}x{} reason={} deferred={} retry={}",
                 command.request_id, command.target_width, command.target_height,
                 status_name, static_cast<int>(status.mode),
                 status.applied_width, status.applied_height, reason,
                 deferred, is_deferred_retry);
        send_status(remote_id, status);
      }
    };

#ifdef _WIN32
    if (!adaptive_display_matcher_) {
      adaptive_display_matcher_ = std::make_unique<AdaptiveDisplayMatcher>(
          MakeWindowsAdaptiveDisplayBackend([this]() -> ScreenCapturer * {
            return devices_.screen_capturer();
          }));
    }

    const AutoMatchHostEnvironment env = probe_host_env();
    if (!env.user_desktop_active) {
      status.active = false;
      status.mode = AutoMatchResolutionMode::off;
      status.failed = true;
      copy_reason(status.reason, "user_desktop_inactive");
      defer_or_finalize("user_desktop_inactive", "desktop_unavailable");
      return;
    }
    if (env.defer_display_publication || env.privacy_transitioning) {
      status.active = false;
      status.mode = AutoMatchResolutionMode::off;
      status.failed = true;
      copy_reason(status.reason, "privacy_display_transitioning");
      defer_or_finalize("privacy_display_transitioning", "blocked_by_privacy");
      return;
    }

    AdaptiveMatchRequest request{};
    request.target_width = command.target_width;
    request.target_height = command.target_height;
    request.display_slot = selected_display_.load();
    request.allow_virtual_display = command.allow_virtual_display;
    request.allow_driver_install = false;
    AdaptiveMatchResult result;
    {
      std::lock_guard lock(native_display_resolution_mutex);
      result = adaptive_display_matcher_->Match(request);
    }
    status.active = result.Succeeded();
    if (result.status == AdaptiveMatchStatus::kMatchedVirtual ||
        result.active_mode == AdaptiveMatchMode::kVirtualDisplay) {
      status.mode = AutoMatchResolutionMode::virtual_display;
    } else if (result.status == AdaptiveMatchStatus::kMatchedPhysical ||
               result.active_mode == AdaptiveMatchMode::kPhysicalSwitched) {
      status.mode = AutoMatchResolutionMode::physical;
    } else if (result.status == AdaptiveMatchStatus::kAlreadyMatched) {
      status.mode = AutoMatchResolutionMode::unchanged;
    } else {
      status.mode = AutoMatchResolutionMode::off;
    }
    status.applied_width = result.applied_width;
    status.applied_height = result.applied_height;
    status.failed = !result.Succeeded();
    const std::string reason =
        result.reason.empty() ? AdaptiveMatchStatusName(result.status)
                              : result.reason;
    copy_reason(status.reason, reason);

    if (result.Succeeded()) {
      ClearDeferredAutoMatch(remote_id);
      if (result.active_mode != AdaptiveMatchMode::kInactive) {
        auto_match_owner_remote_id_ = remote_id;
        auto_match_owner_epoch_ = epoch;
        auto_match_owner_source_ = source;
      }
      if (result.active_mode != AdaptiveMatchMode::kInactive ||
          is_deferred_retry) {
        next_display_resolution_poll_ = 0;
        ScheduleDisplayDpiAnnounce("");
        devices_.RequestDesktopKeyframe();
      }
      LOG_INFO("Auto-match resolution: request={} target={}x{} status={} mode={} applied={}x{} reason={} retry={}",
               command.request_id, request.target_width, request.target_height,
               AdaptiveMatchStatusName(result.status),
               static_cast<int>(status.mode), status.applied_width,
               status.applied_height, status.reason, is_deferred_retry);
      send_status(remote_id, status);
      return;
    }

    defer_or_finalize(reason, AdaptiveMatchStatusName(result.status));
#else
#ifdef __APPLE__
    const AutoMatchHostEnvironment env = probe_host_env();
    if (env.defer_display_publication || env.privacy_transitioning) {
      status.active = false;
      status.mode = AutoMatchResolutionMode::off;
      status.failed = true;
      copy_reason(status.reason, "privacy_display_transitioning");
      defer_or_finalize("privacy_display_transitioning", "blocked_by_privacy");
      return;
    }
    if (GetMacPrivacyOutputState() == MacPrivacyOutputState::isolated) {
      status.active = false;
      status.mode = AutoMatchResolutionMode::off;
      status.failed = true;
      copy_reason(status.reason, "privacy_display_active");
      defer_or_finalize("privacy_display_active", "blocked_by_privacy");
      return;
    }
#endif
    const DisplayResolution target{command.target_width, command.target_height};
    const int slot = selected_display_.load();
    const auto available = QueryHostDisplayResolutions();
    const auto display = std::find_if(available.begin(), available.end(),
                                      [slot](const DisplayResolutionInfo &info) {
                                        return info.display_id == slot;
                                      });
    if (display == available.end()) {
      status.failed = true;
      copy_reason(status.reason, "display_unavailable");
      defer_or_finalize("display_unavailable", "display_unavailable");
      return;
    }
    if (display->current == target) {
      ClearDeferredAutoMatch(remote_id);
      status.active = true;
      status.mode = AutoMatchResolutionMode::unchanged;
      status.applied_width = target.width;
      status.applied_height = target.height;
      if (is_deferred_retry) {
        next_display_resolution_poll_ = 0;
        ScheduleDisplayDpiAnnounce("");
        devices_.RequestDesktopKeyframe();
      }
      send_status(remote_id, status);
      return;
    }
    if (std::find(display->modes.begin(), display->modes.end(), target) !=
        display->modes.end()) {
      const DisplayResolutionChange change{display->display_id,
                                           display->display_key, target,
                                           command.request_id, false};
      if (ApplyHostDisplayResolution(change)) {
        ClearDeferredAutoMatch(remote_id);
        auto_match_owner_remote_id_ = remote_id;
        auto_match_owner_epoch_ = epoch;
        auto_match_owner_source_ = source;
        status.active = true;
        status.mode = AutoMatchResolutionMode::physical;
        status.applied_width = target.width;
        status.applied_height = target.height;
        next_display_resolution_poll_ = 0;
        ScheduleDisplayDpiAnnounce("");
        devices_.RequestDesktopKeyframe();
        send_status(remote_id, status);
        return;
      }
      ClearDeferredAutoMatch(remote_id);
      status.failed = true;
      copy_reason(status.reason, "physical_switch_failed");
      send_status(remote_id, status);
      return;
    }
    ClearDeferredAutoMatch(remote_id);
    status.failed = true;
    copy_reason(status.reason, "physical_unsupported");
    send_status(remote_id, status);
#endif
  };

  // Process newly queued commands first so disable / newer enabled commands
  // cancel or replace any pending deferred item before it wakes.
  for (size_t budget = kMaxDisplayResolutionCommands; budget > 0; --budget) {
    PendingAutoMatchResolution item;
    {
      std::lock_guard lock(auto_match_commands_mutex_);
      if (auto_match_commands_.empty()) break;
      item = std::move(auto_match_commands_.front());
      auto_match_commands_.pop_front();
    }
    const auto source = item.source.lock();
    const bool active =
        !stopping_ && item.epoch == display_resolution_epoch_.load() &&
        source && source->IsActive() &&
        source == ControllerEvents(item.remote_id) &&
        IsAuthorizedController(item.remote_id);
    if (!active) continue;
    execute_auto_match(item.remote_id, source, item.epoch, item.command,
                       /*is_deferred_retry=*/false, nullptr);
  }

  // Wake any deferred items whose blocking condition has cleared on this tick.
  const auto current_epoch = display_resolution_epoch_.load();
  prune_deferred_epoch(current_epoch);
  bool has_deferred = false;
  {
    std::lock_guard lock(auto_match_commands_mutex_);
    has_deferred = !deferred_auto_match_.Empty();
  }
  if (!has_deferred || stopping_) return;

  const AutoMatchHostEnvironment env = probe_host_env();
  const uint64_t now = SDL_GetTicks();
  std::vector<std::pair<DeferredAutoMatchEntry, std::weak_ptr<PeerEventHandler>>>
      ready_items;
  {
    std::lock_guard lock(auto_match_commands_mutex_);
    auto ready = deferred_auto_match_.TakeAllReady(current_epoch, env, now);
    for (auto &entry : ready) {
      std::weak_ptr<PeerEventHandler> src;
      if (auto it = deferred_auto_match_sources_.find(entry.remote_id);
          it != deferred_auto_match_sources_.end()) {
        src = std::move(it->second);
        deferred_auto_match_sources_.erase(it);
      }
      ready_items.emplace_back(std::move(entry), std::move(src));
    }
    // Clean up sources for any expired backoff entries pruned by TakeAllReady.
    for (auto it = deferred_auto_match_sources_.begin();
         it != deferred_auto_match_sources_.end();) {
      if (!deferred_auto_match_.HasPending(it->first)) {
        it = deferred_auto_match_sources_.erase(it);
      } else {
        ++it;
      }
    }
  }

  for (const auto &[entry, weak_source] : ready_items) {
    const auto source = weak_source.lock();
    const bool active =
        !stopping_ && entry.epoch == display_resolution_epoch_.load() &&
        source && source->IsActive() &&
        source == ControllerEvents(entry.remote_id) &&
        IsAuthorizedController(entry.remote_id) &&
        !UsesHostMirror(entry.remote_id) &&
        !extended_display_.SuppressesDesktopVideo(entry.remote_id);
    if (!active) continue;
    AutoMatchResolutionCommand cmd{};
    cmd.enabled = true;
    cmd.target_width = entry.target_width;
    cmd.target_height = entry.target_height;
    cmd.allow_virtual_display = entry.allow_virtual_display;
    cmd.request_id = entry.request_id;
    execute_auto_match(entry.remote_id, source, entry.epoch, cmd,
                       /*is_deferred_retry=*/true, &entry);
  }
}

void GuiRuntime::HandleDisplayResolutionChanges() {
  // 1. Recover previous-session baselines before applying any new session's
  //    preferences or auto-match requests.
  bool startup_recovery = false;
#if defined(_WIN32) || (defined(__linux__) && !defined(__OHOS__))
  if (!display_resolution_restoration_.Initialized() && !cache_path_.empty()) {
    const auto path = PathFromUtf8(cache_path_) / "display_mode_recovery.json";
#ifdef _WIN32
    display_resolution_restoration_.Load(path, RecoverWindowsDisplayResolution);
#else
    display_resolution_restoration_.Load(path, RecoverLinuxDisplayResolution);
#endif
    startup_recovery = true;
  }
#endif
  RestoreHostDisplayResolutions(startup_recovery);
  RestoreAutoMatchOwnerIfDisconnected();

  // 2. Any queued, deferred, or active auto-match(enabled=true) supersedes
  //    remembered startup modes for that controller.
  ClearInitialDisplayResolutionsForAutoMatch();

  // 3. Apply remembered startup display resolutions for remaining controllers.
  std::vector<std::pair<std::string, InitialDisplayResolutions>> initial;
  const auto startup_tick = SDL_GetTicks();
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    for (const auto &[id, startup] : initial_display_resolutions_) {
      if (!startup.state.NeedsApply(startup_tick)) continue;
      initial.emplace_back(id, startup);
    }
  }
#ifdef _WIN32
  // Keep the startup preferences for the next unlocked desktop. Capture can
  // start at its own deadline so the controller can interact with the lock screen.
  if (!initial.empty() && !IsCurrentSessionUserDesktopActive()) initial.clear();
#endif
  for (const auto &entry : initial) {
    const auto &id = entry.first;
    const auto &startup = entry.second;
    const auto source = startup.source.lock();
    const auto active = [&] {
      if (stopping_ || !source || !source->IsActive() ||
          source != ControllerEvents(id) || !IsAuthorizedController(id))
        return false;
      std::lock_guard lock(display_resolution_commands_mutex_);
      const auto found = initial_display_resolutions_.find(id);
      return found != initial_display_resolutions_.end() &&
             found->second.generation == startup.generation &&
             found->second.source.lock() == source;
    };
    // Connected and metadata callbacks can interleave with this tick. Keep
    // early preferences pending until admission has actually been committed.
    if (!active()) continue;
    std::vector<DisplayResolutionPreference> remaining;
    bool applied = false;
    for (const auto &preference : startup.state.preferences) {
      RestoreHostDisplayResolutions();
      if (!active()) break;
      const auto available = QueryHostDisplayResolutions();
      const auto display = std::find_if(available.begin(), available.end(),
          [&](const auto &info) { return info.display_key == preference.display_key; });
      // Resolve a fresh slot from the native identity: hotplug can reorder the
      // list, and another display must never inherit the remembered mode.
      if (display != available.end() &&
          ApplyHostDisplayResolution({display->display_id, display->display_key,
                                      preference.resolution}, preference.pixel_size)) {
        applied = true;
      } else {
        remaining.push_back(preference);
      }
    }
    RestoreHostDisplayResolutions();
    {
      std::lock_guard lock(display_resolution_commands_mutex_);
      const auto found = initial_display_resolutions_.find(id);
      if (found != initial_display_resolutions_.end() &&
          found->second.source.lock() == source &&
          found->second.generation == startup.generation) {
        if (!remaining.empty() && startup.state.retry_deadline != 0 &&
            startup_tick >= startup.state.retry_deadline)
          LOG_INFO("Remembered display resolution is unavailable; keeping current mode");
        found->second.state.RetryPending(std::move(remaining), startup_tick);
      }
    }
    if (applied && active())
      AnnounceHostCapabilities(id);
  }
  // 4. Execute queued and newly-ready deferred auto-match resolution requests,
  //    then handle DPI updates (including announcements triggered by auto-match).
  HandleAutoMatchResolutionChanges();
  HandleDisplayDpiChanges();
#ifdef _WIN32
  // Startup preferences must finish so capture can start. Queue live mode
  // changes and withhold geometry polls until the isolated frame is confirmed.
  if (DeferDisplayPublication()) return;
#elif defined(__APPLE__)
  // Avoid racing display mode changes or geometry polls while macOS privacy
  // screen is starting or stopping.
  const auto mac_privacy_status = privacy_.Snapshot();
  if (ComputeMacAutoMatchPrivacyEnv(
          mac_privacy_status.state == PrivacyState::starting ||
              mac_privacy_status.state == PrivacyState::stopping,
          mac_privacy_status.overlay_active,
          mac_privacy_status.physical_displays_off, privacy_.Engaged(),
          privacy_.PreparingDisplayOff(), GetMacPrivacyOutputState())
          .privacy_transitioning) {
    return;
  }
#endif
  // Keep requests ordered while the Windows driver settles. Never sleep on
  // the application thread or repeat a successful ChangeDisplaySettingsExW.
  std::optional<std::vector<DisplayResolutionInfo>> latest;
  const auto poll_epoch = display_resolution_epoch_.load();
  for (size_t budget = kMaxDisplayResolutionCommands; budget > 0; --budget) {
    PendingDisplayResolution command;
    {
      std::lock_guard lock(display_resolution_commands_mutex_);
      if (display_resolution_commands_.empty()) break;
      if (SDL_GetTicks() < display_resolution_commands_.front().next_check) return;
      command = std::move(display_resolution_commands_.front());
      display_resolution_commands_.pop_front();
    }
    RestoreHostDisplayResolutions();
    const auto source = command.source.lock();
    const auto active = [&] {
      return !stopping_ && command.epoch == display_resolution_epoch_.load() &&
             source && source->IsActive() && source == ControllerEvents(command.remote_id) &&
             IsAuthorizedController(command.remote_id);
    };
    if (!active()) continue;
    RemoteAction reply;
    reply.type = ControlType::display_resolution_status;
    auto &change = reply.resolution_change;
    change = command.change;
    if (!command.next_check) {
      LOG_INFO("Display resolution: request={} slot={} requested={}x{}", change.request_id,
               change.display_id, change.resolution.width, change.resolution.height);
#ifdef _WIN32
      constexpr uint64_t kVerificationTimeoutMs = 1500;
      change.accepted = ApplyHostDisplayResolution(change, std::nullopt, &command.rollback);
      if (change.accepted) command.verify_until = SDL_GetTicks() + kVerificationTimeoutMs;
#else
      change.accepted = ApplyHostDisplayResolution(change);
#endif
      if (change.accepted) {
        // An explicit change wins over a remembered mode or deferred auto-match.
        ClearDeferredAutoMatch(command.remote_id);
        std::lock_guard lock(display_resolution_commands_mutex_);
        for (auto &[_, startup] : initial_display_resolutions_) {
          std::erase_if(startup.state.preferences, [&](const auto &preference) {
            return preference.display_key == change.display_key;
          });
        }
      }
    }
    reply.display_resolutions = QueryHostDisplayResolutions();
    if (!active()) continue;
#ifdef _WIN32
    if (command.verify_until && !VerifyWindowsDisplayResolution(command, reply)) {
      std::lock_guard lock(display_resolution_commands_mutex_);
      display_resolution_commands_.push_front(std::move(command));
      return;
    }
#endif
    const auto *actual = FindResolutionDisplay(reply.display_resolutions, change);
    const auto message = reply.to_json();
    const int result = SendControllerData(command.remote_id, message.data(), message.size(),
                                          control_data_label_.c_str());
    LOG_INFO("Display resolution: request={} slot={} accepted={} present={} current={}x{} send={}",
             change.request_id, change.display_id, change.accepted, actual != nullptr,
             actual ? actual->current.width : 0, actual ? actual->current.height : 0, result);
    if (result != 0)
      LOG_WARN("Display resolution: request={} status send failed, ret={}", change.request_id, result);
    latest = std::move(reply.display_resolutions);
    next_display_resolution_poll_ = 0;
  }
  // The transport can disconnect while a synchronous native mode switch is
  // in progress. Restore that change on this tick as well.
  RestoreHostDisplayResolutions();
  const auto now = SDL_GetTicks();
  bool geometry_changed = false;
#if defined(__linux__) && !defined(__OHOS__)
  const auto generation = ScreenCapturerX11::DisplayGeneration();
  if (now < next_display_resolution_poll_ && generation == last_randr_generation_)
    return;
  last_randr_generation_ = generation;
  next_display_resolution_poll_ = now + 30000;
#else
#ifdef _WIN32
  geometry_changed = display_geometry_changed_.exchange(false);
#endif
  if (!geometry_changed && now < next_display_resolution_poll_)
    return;
  next_display_resolution_poll_ = now + 2000;
#endif
  const auto controllers = ConnectedControllers();
  if (controllers.empty())
    return;
#ifdef _WIN32
  if (DeferDisplayPublication()) return;
#elif defined(__APPLE__)
  const auto mac_poll_privacy = privacy_.Snapshot();
  if (ComputeMacAutoMatchPrivacyEnv(
          mac_poll_privacy.state == PrivacyState::starting ||
              mac_poll_privacy.state == PrivacyState::stopping,
          mac_poll_privacy.overlay_active,
          mac_poll_privacy.physical_displays_off, privacy_.Engaged(),
          privacy_.PreparingDisplayOff(), GetMacPrivacyOutputState())
          .privacy_transitioning) {
    return;
  }
#endif
  // Polling and host information must not sample different modes during a
  // topology transition. Reuse the verified reply when one was just sent.
  auto current = latest && poll_epoch == display_resolution_epoch_.load()
      ? std::move(*latest) : QueryHostDisplayResolutions();
  if (!geometry_changed && current == last_display_resolutions_) return;
  last_display_resolutions_ = std::move(current);
  // Re-advertise after local changes/hotplug as well as remote requests. The
  // optional host-info extension is harmless to pre-feature controllers.
  const auto message = BuildHostInformation(false, {}, &last_display_resolutions_);
  for (const auto &id : controllers) {
    if (IsAuthorizedController(id))
      SendHostInformation(id, message);
  }
  ScheduleDisplayDpiAnnounce("");
}

} // namespace crossdesk
