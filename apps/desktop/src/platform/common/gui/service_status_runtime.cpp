#include "runtime/gui_runtime.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <shared_mutex>

#include "rd_log.h"
#ifdef _WIN32
#include "platform/windows/unlock/windows_unlock.h"
#elif defined(__APPLE__)
#include "platform/macos/gui/runtime/mac_unlock.h"
#elif defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/linux_unlock.h"
#endif

namespace crossdesk {
namespace {

bool ScreenLockStatusEquivalent(const ScreenLockStatusAction& a,
                                const ScreenLockStatusAction& b) {
  const bool a_cooling = a.cooldown_remaining_ms > 0;
  const bool b_cooling = b.cooldown_remaining_ms > 0;
  return a.locked == b.locked &&
         a.unlockable == b.unlockable &&
         a.password_supported == b.password_supported &&
         a.pin_supported == b.pin_supported &&
         a.default_mode == b.default_mode &&
         a_cooling == b_cooling &&
         std::strncmp(a.platform, b.platform, sizeof(a.platform)) == 0 &&
         std::strncmp(a.reason, b.reason, sizeof(a.reason)) == 0;
}

void CopyFixed(char* dst, size_t cap, std::string_view src) {
  if (!dst || cap == 0) return;
  const size_t n = (std::min)(src.size(), cap - 1);
  if (n > 0) std::memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

}  // namespace

void GuiRuntime::ResetRemoteServiceStatus(RemoteSession& props) {
  const bool interactive = props.connection_status_ == MiniRtcConnectionConnected &&
      props.stream_window_open_ && !props.view_only_ && !props.wall_managed_;
  const auto toolbar = interactive
      ? remote_display_settings_.GetToolbarPreferences(props.device_preference_key_)
      : ToolbarPreferences{};
  props.microphone_restore_pending_ = toolbar.microphone;
  {
    std::lock_guard lock(props.privacy_status_mutex_);
    props.privacy_status_ = {};
    props.privacy_status_received_ = false;
    props.privacy_desktop_available_ = true;
    props.privacy_request_ = {};
    props.privacy_restore_pending_ = toolbar.privacy_screen;
    props.privacy_status_tick_ = 0;
    props.privacy_last_query_tick_ = 0;
    props.privacy_query_requested_ = false;
  }
  {
    std::lock_guard lock(props.remote_screen_lock_mutex_);
    props.remote_screen_lock_status_ = {};
    props.remote_screen_lock_received_ = false;
    props.remote_screen_lock_tick_ = 0;
    props.remote_service_interactive_stage_.clear();
  }
  std::lock_guard lock(props.remote_version_mutex_);
  props.remote_service_available_.reset();
}

void GuiRuntime::ApplyRemoteServiceStatus(RemoteSession& props,
                                          const ServiceStatus& status) {
  const std::string stage(
      status.interactive_stage,
      strnlen(status.interactive_stage, sizeof(status.interactive_stage)));
  {
    std::lock_guard lock(props.privacy_status_mutex_);
    props.privacy_desktop_available_ = stage != "lock-screen" &&
        stage != "credential-ui" && stage != "secure-desktop";
  }
  {
    std::lock_guard lock(props.remote_screen_lock_mutex_);
    props.remote_service_interactive_stage_ = stage;
  }
  std::lock_guard lock(props.remote_version_mutex_);
  props.remote_service_available_ = status.available;
}

void GuiRuntime::ApplyRemoteScreenLockStatus(
    RemoteSession& props, const ScreenLockStatusAction& status) {
  const uint64_t now_tick = SDL_GetTicks();
  bool accepted_update = false;
  {
    std::lock_guard lock(props.remote_screen_lock_mutex_);
    if (!props.remote_screen_lock_received_ || status.revision == 0 ||
        static_cast<int32_t>(status.revision -
                             props.remote_screen_lock_status_.revision) >= 0) {
      props.remote_screen_lock_status_ = status;
      props.remote_screen_lock_received_ = true;
      props.remote_screen_lock_tick_ = now_tick;
      accepted_update = true;
    }
  }
  if (!accepted_update) return;

  bool trigger_auto_unlock = false;
  {
    std::lock_guard lock(props.unlock_.mutex);
    if (!status.locked) {
      props.unlock_.credentials_rejected_this_lock = false;
      props.unlock_.auto_attempted_lock_revision = 0;
      props.unlock_.request_pending = false;
      props.unlock_.request_deadline = {};
      if (props.unlock_.step == unlock::Step::offered ||
          props.unlock_.step == unlock::Step::prompt) {
        props.unlock_.to_save.reset();
        props.unlock_.step = unlock::Step::done;
      }
    } else if (status.unlockable && status.cooldown_remaining_ms == 0 &&
               props.CanAutoSessionUnlock() &&
               !props.unlock_.credentials_rejected_this_lock &&
               !props.unlock_.request_pending) {
      const uint32_t lock_cycle = status.revision != 0 ? status.revision : 1;
      const bool idle_or_done =
          props.unlock_.step == unlock::Step::idle ||
          props.unlock_.step == unlock::Step::done;
      if (idle_or_done && props.unlock_.auto_attempted_lock_revision != lock_cycle) {
        props.unlock_.auto_attempted_lock_revision = lock_cycle;
        trigger_auto_unlock = true;
      }
    }
  }
  if (trigger_auto_unlock) {
    (void)RequestSessionUnlock(props, /*manual=*/false);
  }
}

RemoteScreenLockSnapshot GuiRuntime::GetRemoteScreenLockSnapshot(
    const std::string& remote_id) const {
  RemoteScreenLockSnapshot snap{};
  auto props = FindRemoteSession(remote_id);
  if (!props) return snap;
  std::lock_guard lock(props->remote_screen_lock_mutex_);
  if (props->remote_screen_lock_received_) {
    const auto& st = props->remote_screen_lock_status_;
    snap.received = true;
    snap.locked = st.locked;
    snap.unlockable = st.unlockable;
    snap.password_supported = st.password_supported;
    snap.pin_supported = st.pin_supported;
    snap.default_mode = st.default_mode;
    snap.revision = st.revision;
    snap.platform.assign(st.platform, strnlen(st.platform, sizeof(st.platform)));
    snap.reason.assign(st.reason, strnlen(st.reason, sizeof(st.reason)));
    if (st.cooldown_remaining_ms > 0) {
      const uint64_t now_tick = SDL_GetTicks();
      const uint64_t elapsed =
          now_tick >= props->remote_screen_lock_tick_
              ? (now_tick - props->remote_screen_lock_tick_)
              : 0;
      snap.cooldown_remaining_ms =
          elapsed >= st.cooldown_remaining_ms
              ? 0u
              : static_cast<uint32_t>(st.cooldown_remaining_ms - elapsed);
    }
    return snap;
  }
  if (props->remote_service_interactive_stage_ == "lock-screen" ||
      props->remote_service_interactive_stage_ == "credential-ui") {
    snap.received = false;
    snap.locked = true;
    snap.unlockable = false;
    snap.platform = "windows";
    snap.fallback_from_service_status = true;
  }
  return snap;
}

void GuiRuntime::PublishHostScreenLockStatus(const ScreenLockStatusAction& status,
                                             bool force) {
  ScreenLockStatusAction next = status;
  bool should_broadcast = false;
  {
    std::lock_guard lock(host_screen_lock_mutex_);
    if (!host_screen_lock_initialized_ || force ||
        !ScreenLockStatusEquivalent(host_screen_lock_status_, next)) {
      if (++host_screen_lock_revision_ == 0) {
        ++host_screen_lock_revision_;
      }
      next.revision = host_screen_lock_revision_;
      host_screen_lock_status_ = next;
      host_screen_lock_initialized_ = true;
      should_broadcast = true;
    }
  }
  if (!should_broadcast) return;
  RemoteAction action{};
  action.type = ControlType::screen_lock_status;
  action.screen_lock_st = next;
  const auto message = action.to_json();
  if (message.empty()) return;
  for (const auto& id : ConnectedControllers()) {
    if (UsesHostMirror(id) || !IsAuthorizedController(id)) continue;
    const int ret = SendControllerData(id, message.data(), message.size(),
                                       control_data_label_.c_str());
    if (ret != 0) {
      LOG_WARN("Screen lock status broadcast failed, ret={}", ret);
    }
  }
}

void GuiRuntime::SendCurrentScreenLockStatusToController(
    const std::string& remote_id) {
  if (UsesHostMirror(remote_id) || !IsAuthorizedController(remote_id)) return;
  ScreenLockStatusAction current{};
  bool have_status = false;
  {
    std::lock_guard lock(host_screen_lock_mutex_);
    have_status = host_screen_lock_initialized_;
    current = host_screen_lock_status_;
  }
  if (!have_status) {
#ifdef __APPLE__
    macos_unlock::EnsureLockNotificationObserver();
    const auto sampled = macos_unlock::QueryLockStatus();
    current.locked = sampled.locked;
    current.unlockable = sampled.unlockable;
    current.password_supported = sampled.unlockable;
    current.pin_supported = false;
    current.default_mode = 0;
    current.cooldown_remaining_ms = sampled.cooldown_remaining_ms;
    CopyFixed(current.platform, sizeof(current.platform), "macos");
    CopyFixed(current.reason, sizeof(current.reason), sampled.reason);
#elif defined(__linux__) && !defined(__OHOS__)
    const auto sampled = linux_unlock::QueryLockStatus();
    current.locked = sampled.locked;
    current.unlockable = sampled.unlockable;
    current.password_supported = sampled.unlockable;
    current.pin_supported = false;
    current.default_mode = 0;
    current.cooldown_remaining_ms = sampled.cooldown_remaining_ms;
    CopyFixed(current.platform, sizeof(current.platform), "linux");
    CopyFixed(current.reason, sizeof(current.reason), sampled.reason);
#elif defined(_WIN32)
    const bool consent_ui = windows_consent_ui_.load(std::memory_order_relaxed);
    const bool locked = !consent_ui && windows_unlock::ConsoleLocked();
    current.locked = locked;
    CopyFixed(current.platform, sizeof(current.platform), "windows");
    if (locked) {
      const auto console = windows_unlock::CurrentLock();
      const auto provider = windows_unlock::QueryUnlockProviderInfo(/*probe_service=*/true);
      const bool pwd_ok = console.password_supported || provider.PasswordUnlockAvailable();
      const bool pin_ok = console.pin_supported || provider.pin_unlock_supported;
      current.password_supported = pwd_ok;
      current.pin_supported = pin_ok;
      current.unlockable = (pwd_ok || pin_ok) && (console.pid != 0);
      current.default_mode =
          windows_unlock::ResolveEffectiveDefaultUnlockMode(
              provider.default_mode, pwd_ok, pin_ok) ==
                  windows_unlock::UnlockMode::pin
              ? 1
              : 0;
      current.cooldown_remaining_ms = static_cast<uint32_t>(
          (std::min<uint64_t>)(provider.cooldown_remaining_ms, UINT32_MAX));
      if (!current.unlockable) {
        CopyFixed(current.reason, sizeof(current.reason), "provider_unavailable");
      } else if (current.cooldown_remaining_ms > 0) {
        CopyFixed(current.reason, sizeof(current.reason), "cooldown");
      }
    }
#else
    return;
#endif
    std::lock_guard lock(host_screen_lock_mutex_);
    if (!host_screen_lock_initialized_) {
      if (++host_screen_lock_revision_ == 0) ++host_screen_lock_revision_;
      current.revision = host_screen_lock_revision_;
      host_screen_lock_status_ = current;
      host_screen_lock_initialized_ = true;
    } else {
      current = host_screen_lock_status_;
    }
  }
  RemoteAction action{};
  action.type = ControlType::screen_lock_status;
  action.screen_lock_st = current;
  const auto message = action.to_json();
  if (message.empty()) return;
  const int ret = SendControllerData(remote_id, message.data(), message.size(),
                                     control_data_label_.c_str());
  if (ret != 0) {
    LOG_WARN("Initial screen lock status send failed, ret={}", ret);
  }
}

void GuiRuntime::TickHostScreenLockStatus() {
#if defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  if (!is_server_mode_) return;
  const bool has_connected_remote = [&] {
    std::shared_lock lock(connection_status_mutex_);
    return std::any_of(connection_status_.begin(), connection_status_.end(),
                       [](const auto& entry) {
                         return entry.second == MiniRtcConnectionConnected;
                       });
  }();
  if (!has_connected_remote) {
    last_host_screen_lock_poll_ = {};
    std::lock_guard lock(host_screen_lock_mutex_);
    host_screen_lock_initialized_ = false;
    host_screen_lock_status_ = {};
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  bool poll_due =
      last_host_screen_lock_poll_ == std::chrono::steady_clock::time_point{} ||
      (now - last_host_screen_lock_poll_) >= std::chrono::seconds(1);

#ifdef __APPLE__
  macos_unlock::EnsureLockNotificationObserver();
  const uint64_t gen = macos_unlock::LockNotificationGeneration();
  if (gen != mac_last_lock_notification_gen_) {
    mac_last_lock_notification_gen_ = gen;
    poll_due = true;
  }
#endif

  if (!poll_due) return;
  last_host_screen_lock_poll_ = now;

  ScreenLockStatusAction status{};
#ifdef __APPLE__
  const auto sampled = macos_unlock::QueryLockStatus();
  status.locked = sampled.locked;
  status.unlockable = sampled.unlockable;
  status.password_supported = sampled.unlockable;
  status.pin_supported = false;
  status.default_mode = 0;
  status.cooldown_remaining_ms = sampled.cooldown_remaining_ms;
  CopyFixed(status.platform, sizeof(status.platform), "macos");
  CopyFixed(status.reason, sizeof(status.reason), sampled.reason);
#else
  const auto sampled = linux_unlock::QueryLockStatus();
  status.locked = sampled.locked;
  status.unlockable = sampled.unlockable;
  status.password_supported = sampled.unlockable;
  status.pin_supported = false;
  status.default_mode = 0;
  status.cooldown_remaining_ms = sampled.cooldown_remaining_ms;
  CopyFixed(status.platform, sizeof(status.platform), "linux");
  CopyFixed(status.reason, sizeof(status.reason), sampled.reason);
#endif
  PublishHostScreenLockStatus(status);
#endif
}

#if !defined(_WIN32)
void GuiRuntime::HandleWindowsServiceIntegration() {
  TickHostScreenLockStatus();
}
#endif

}  // namespace crossdesk
