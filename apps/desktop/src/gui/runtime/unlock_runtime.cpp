#include "runtime/gui_runtime.h"

#include <openssl/crypto.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "signal_server_settings.h"
#ifdef _WIN32
#include "platform/windows/unlock/windows_unlock.h"
#elif defined(__APPLE__)
#include "platform/macos/gui/runtime/mac_unlock.h"
#elif defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/linux_unlock.h"
#endif

namespace crossdesk {
namespace {
using json = nlohmann::json;
using unlock::Clock;
using unlock::Step;
#ifdef _WIN32
namespace host_unlock = windows_unlock;
constexpr auto kHostType = unlock::kWindowsType;
#elif defined(__APPLE__)
namespace host_unlock = macos_unlock;
constexpr auto kHostType = unlock::kMacosType;
#elif defined(__linux__) && !defined(__OHOS__)
namespace host_unlock = linux_unlock;
constexpr auto kHostType = unlock::kLinuxType;
#endif
const char* SubmitFailureNotice(const unlock::Offer& offer, bool is_pin = false) {
  if (is_pin && offer.IsWindows()) return "无法提交 Windows Hello PIN。";
  if (offer.IsMacos()) return "无法提交 macOS 密码。";
  if (offer.IsLinux()) return "无法提交 Linux 密码。";
  return "无法提交 Windows 密码。";
}
bool IsHexNonce64(std::string_view value) {
  return value.size() == 64 &&
         value.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
const char* UnlockTypeForPlatform(std::string_view platform,
                                  HostPlatform fallback_platform,
                                  const unlock::Offer& last_offer) {
  if (platform == "macos") return unlock::kMacosType;
  if (platform == "linux") return unlock::kLinuxType;
  if (platform == "windows") return unlock::kWindowsType;
  if (fallback_platform == HostPlatform::MacOS) return unlock::kMacosType;
  if (fallback_platform == HostPlatform::Linux) return unlock::kLinuxType;
  if (fallback_platform == HostPlatform::Windows) return unlock::kWindowsType;
  if (!last_offer.account.empty()) return last_offer.MessageType();
  return unlock::kWindowsType;
}
std::string Route(const PeerEventHandler& events, const ConfigCenter& config,
                  const std::string& host_id) {
  if (events.IsDirect()) {
    const auto binding = events.UnlockChannelBinding();
    if (binding.empty()) throw std::runtime_error("Missing LAN channel binding");
    return json::array({"lan", binding}).dump();
  }
  const auto [self_hosted, host, port] = GetSignalServerSettings(config);
  return json::array({"signal", self_hosted, host, port, host_id}).dump();
}
uint64_t RemainingCooldownMs(uint64_t recorded_ms, Clock::time_point received_at) {
  if (recorded_ms == 0 || received_at == Clock::time_point{}) return 0;
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - received_at).count();
  if (elapsed <= 0) return recorded_ms;
  const uint64_t elapsed_u64 = static_cast<uint64_t>(elapsed);
  return elapsed_u64 >= recorded_ms ? 0 : (recorded_ms - elapsed_u64);
}
bool HasConsumedNonce(const unlock::Viewer& state, const std::string& nonce) {
  return std::find(state.consumed_nonces.begin(), state.consumed_nonces.end(), nonce) !=
         state.consumed_nonces.end();
}
void RecordConsumedNonce(unlock::Viewer& state, const std::string& nonce) {
  if (HasConsumedNonce(state, nonce)) return;
  if (state.consumed_nonces.size() >= 64) {
    state.consumed_nonces.pop_front();
  }
  state.consumed_nonces.push_back(nonce);
}
}  // namespace

#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
struct unlock::HostExchange {
  host_unlock::LockedConsole console;
  unlock::Offer offer;
  unlock::Recipient recipient;
  std::string route;
  Clock::time_point deadline, next_check{};
  std::shared_ptr<host_unlock::HostRequest> request;
  std::string immediate_failure_reason;
};

void GuiRuntime::TickSessionUnlock() {
  struct Action {
    std::string id, nonce;
    PeerEventHandler* events;
    std::shared_ptr<unlock::HostExchange> exchange;
  };
  std::vector<Action> work;
  auto now = Clock::now();
  {
    std::lock_guard lock(controller_trust_mutex_);
    for (auto& [id, state] : controller_trust_) {
      if (state.closing || state.pending) {
        state.unlock.reset();
        continue;
      }
      if (state.unlock) {
        if (now < state.unlock->next_check) continue;
        state.unlock->next_check = now + std::chrono::milliseconds(250);
      } else {
        if (!state.unlock_requested) continue;
        if (state.unlock_retry_until != Clock::time_point{} && now >= state.unlock_retry_until) {
          state.unlock_requested = false;
          state.unlock_request_manual = false;
          continue;
        }
        // Wait for device_trust_proof verification before issuing a signed offer.
        if (!state.verified) continue;
        if (now < state.next_unlock_retry_at) continue;
      }
      work.push_back({id, state.nonce, state.events, state.unlock});
    }
  }
  for (auto& action : work) {
    auto events = ControllerEvents(action.id);
    if (!events || events.get() != action.events || !IsAuthorizedController(action.id)) continue;
    auto guard = events->EnterCallback();
    if (!guard) continue;
    try {
      auto current = action.exchange;
      json message{{"type", kHostType}, {"nonce", action.nonce}};
      std::unique_lock lock(controller_trust_mutex_);
      auto it = controller_trust_.find(action.id);
      if (it == controller_trust_.end() || it->second.nonce != action.nonce ||
          it->second.events != action.events || it->second.pending || it->second.closing ||
          (config_center_->IsTrustedDevicesOnly() && !it->second.IsTrusted(trusted_devices_.get())))
        continue;
      if (!current) {
        if (!it->second.verified || !it->second.unlock_requested) continue;
        if (!trusted_devices_) {
          it->second.unlock_requested = false;
          continue;
        }
        const bool is_manual = it->second.unlock_request_manual;
        const bool reentrant_supported = it->second.unlock_reentrant_supported;
        const bool supports_blank = it->second.supports_blank_password;
#ifdef _WIN32
        const auto retry_until = it->second.unlock_retry_until;
#endif
        it->second.unlock_requested = false;
        it->second.unlock_request_manual = false;
#if defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
        const std::string expected_locked_session = it->second.locked_session;
#endif
        lock.unlock();
        auto console = host_unlock::CurrentLock();
#ifdef _WIN32
        if (!console.pid || console.sid.empty()) {
          // On connect or right after lock, LogonUI / service pipe can be briefly
          // transient. Retry up to unlock_retry_until instead of dropping silently.
          if (windows_unlock::ConsoleLocked() && Clock::now() < retry_until) {
            lock.lock();
            it = controller_trust_.find(action.id);
            if (it != controller_trust_.end() && it->second.nonce == action.nonce &&
                it->second.events == action.events && !it->second.unlock) {
              it->second.unlock_requested = true;
              it->second.unlock_request_manual = is_manual;
              it->second.next_unlock_retry_at = Clock::now() + std::chrono::milliseconds(250);
            }
          }
          continue;
        }
        const auto provider = windows_unlock::QueryUnlockProviderInfo(/*probe_service=*/true);
        std::string account;
        for (wchar_t c : console.sid) account.push_back(static_cast<char>(c));
#elif defined(__APPLE__)
        if (console.account.empty() ||
            (!is_manual && !expected_locked_session.empty() &&
             console.account != expected_locked_session)) {
          continue;
        }
        auto account = console.account;
#else
        if (console.session.empty() ||
            (!is_manual && !expected_locked_session.empty() &&
             console.session != expected_locked_session)) {
          continue;
        }
        auto account = console.account;
#endif
        lock.lock();
        it = controller_trust_.find(action.id);
        if (it == controller_trust_.end() || it->second.nonce != action.nonce ||
            it->second.events != action.events || it->second.pending || it->second.closing ||
            it->second.unlock ||
            (config_center_->IsTrustedDevicesOnly() &&
             !it->second.IsTrusted(trusted_devices_.get()))) {
          continue;
        }
#if defined(__APPLE__)
        it->second.locked_session = console.account;
#elif defined(__linux__) && !defined(__OHOS__)
        it->second.locked_session = console.session;
#endif
        const bool use_fresh_nonce = reentrant_supported || is_manual;
        const std::string offer_nonce =
            use_fresh_nonce ? TrustedDevices::Nonce() : action.nonce;
        current = std::make_shared<unlock::HostExchange>();
        current->console = std::move(console);
        current->recipient = unlock::Generate();
        current->route = Route(*events, *config_center_, client_id_);
        current->offer = {offer_nonce, trusted_devices_->PublicKey(), current->recipient.encoded,
                          std::move(account)};
#ifdef _WIN32
        const bool password_supported =
            current->console.password_supported || provider.PasswordUnlockAvailable();
        const bool pin_supported =
            current->console.pin_supported || provider.pin_unlock_supported;
        const auto effective_mode = windows_unlock::ResolveEffectiveDefaultUnlockMode(
            provider.default_mode, password_supported, pin_supported);
        current->offer.default_mode = windows_unlock::UnlockModeToString(effective_mode);
        current->offer.password_supported = password_supported;
        current->offer.pin_supported = pin_supported;
        current->offer.cooldown_remaining_ms = provider.cooldown_remaining_ms;
        current->offer.allow_blank =
            supports_blank && current->console.local_account && password_supported;
        if (current->offer.allow_blank) message["blank_password"] = true;
        message["default_mode"] = current->offer.default_mode;
        message["password_supported"] = current->offer.password_supported;
        message["pin_supported"] = current->offer.pin_supported;
        message["cooldown_remaining_ms"] = current->offer.cooldown_remaining_ms;
        ScreenLockStatusAction ready_status{};
        ready_status.locked = true;
        ready_status.unlockable = password_supported || pin_supported;
        ready_status.password_supported = password_supported;
        ready_status.pin_supported = pin_supported;
        ready_status.default_mode =
            effective_mode == windows_unlock::UnlockMode::pin ? 1 : 0;
        ready_status.cooldown_remaining_ms = static_cast<uint32_t>(
            (std::min<uint64_t>)(provider.cooldown_remaining_ms, UINT32_MAX));
        std::strncpy(ready_status.platform, "windows", sizeof(ready_status.platform) - 1);
        if (!ready_status.unlockable) {
          std::strncpy(ready_status.reason, "provider_unavailable",
                       sizeof(ready_status.reason) - 1);
        } else if (ready_status.cooldown_remaining_ms > 0) {
          std::strncpy(ready_status.reason, "cooldown", sizeof(ready_status.reason) - 1);
        }
#else
        (void)supports_blank;
#endif
        if (use_fresh_nonce) {
          message["unlock_nonce"] = offer_nonce;
          message["trigger"] = is_manual ? "manual" : "auto";
        }
        const auto& offer = current->offer;
        message.update(
            json{{"op", "offer"},
                 {"host", offer.host_key},
                 {"recipient", offer.recipient},
                 {"account", offer.account},
                 {"signature", trusted_devices_->Sign(offer.Transcript(current->route))}});
        current->deadline = now + std::chrono::minutes(2);
        it->second.unlock = current;
        lock.unlock();
#ifdef _WIN32
        PublishHostScreenLockStatus(ready_status);
#endif
        SendTrustMessage(action.id, message);
        continue;
      } else {
        if (it->second.unlock != current) continue;
        using host_unlock::Outcome;
        std::string result_reason;
        uint64_t cooldown_remaining_ms = 0;
#ifdef _WIN32
        windows_unlock::PollResult poll{};
        if (current->request) {
          poll = windows_unlock::PollDetailed(current->request);
        } else {
          poll.outcome = Outcome::pending;
          poll.reason = current->immediate_failure_reason;
        }
        auto result = poll.outcome;
        result_reason = std::move(poll.reason);
        cooldown_remaining_ms = poll.cooldown_remaining_ms;
        if (result == Outcome::pending) {
          if (current->request) continue;
          if (current->immediate_failure_reason.empty() && now < current->deadline) {
            if (windows_unlock::ConsoleLocked()) continue;
          }
          result = Outcome::expired;
        }
#else
        auto result = current->request ? host_unlock::Poll(current->request) : Outcome::pending;
        if (result == Outcome::pending) {
          if (current->request) continue;
          if (now < current->deadline) {
#if defined(__APPLE__)
            current->next_check = now + std::chrono::seconds(1);
            if (macos_unlock::StillLocked(current->console)) continue;
#else
            current->next_check = now + std::chrono::seconds(1);
            if (linux_unlock::StillLocked(current->console)) continue;
#endif
          }
          result = Outcome::expired;
        }
#endif
        const std::string status = result == Outcome::accepted   ? "accepted"
                                   : result == Outcome::rejected ? "rejected"
                                                                 : "expired";
        if (current->offer.nonce != action.nonce) {
          message["unlock_nonce"] = current->offer.nonce;
        }
        message.update(json{{"op", "result"},
                            {"status", status},
                            {"signature", trusted_devices_->Sign(current->offer.Receipt(status))}});
        if (!result_reason.empty()) {
          message["reason"] = result_reason;
        }
        if (cooldown_remaining_ms > 0) {
          message["cooldown_remaining_ms"] = cooldown_remaining_ms;
        }
        it->second.unlock.reset();
      }
      lock.unlock();
      // SendTrustMessage uses the unchecked transport path after admission above.
      SendTrustMessage(action.id, message);
    } catch (const std::exception&) { /* An unavailable signing or encryption key disables this
                                         attempt. */
    }
  }
}
#endif

void GuiRuntime::HandleSessionUnlockMessage(const std::string& id, PeerEventHandler* events,
                                            const json& message) {
  const auto op = message.at("op").get<std::string>();
  if (op == "hello") {
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
    if (message.at("type") != kHostType) return;
    std::lock_guard lock(controller_trust_mutex_);
    const auto it = controller_trust_.find(id);
    if (it != controller_trust_.end() && it->second.events == events &&
        it->second.locked_on_connect)
      it->second.capable = true;
#endif
    return;
  }
  if (op == "request") {
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
    if (message.at("type") != kHostType) return;
    if (ControllerEvents(id).get() != events || !IsAuthorizedController(id)) return;
    std::string trigger = "manual";
    if (const auto trig_it = message.find("trigger");
        trig_it != message.end() && trig_it->is_string()) {
      const auto& val = trig_it->get_ref<const std::string&>();
      if (val != "manual" && val != "auto") return;
      trigger = val;
    }
    const bool manual = (trigger == "manual");
    const auto now = Clock::now();
    std::lock_guard lock(controller_trust_mutex_);
    auto it = controller_trust_.find(id);
    if (it == controller_trust_.end() || it->second.events != events ||
        it->second.pending || it->second.closing || it->second.invalid) {
      return;
    }
    if (config_center_->IsTrustedDevicesOnly() &&
        !it->second.IsTrusted(trusted_devices_.get())) {
      return;
    }
    auto& state = it->second;
    state.capable = true;
    state.unlock_reentrant_supported = true;
    // Do not interrupt an actively executing unlock request.
    if (state.unlock && state.unlock->request) {
      return;
    }
    // Do not clobber an active non-expired offer on an automatic trigger race.
    if (!manual && state.unlock && now < state.unlock->deadline) {
      return;
    }
    // Replace any idle/stale offer with a fresh reentrant round.
    state.unlock.reset();
    state.unlock_requested = true;
    state.unlock_request_manual = manual;
    state.unlock_retry_until = now + std::chrono::seconds(10);
    state.next_unlock_retry_at = {};
    if (!state.verified) {
      // Renew challenge window for mid-session on-demand unlock when trust-only
      // was off and the initial connect-time challenge window already elapsed.
      state.deadline = now + std::chrono::seconds(10);
      state.next_challenge = {};
    }
#endif
    return;
  }
  const auto nonce = message.at("nonce").get<std::string>();
  if (!IsHexNonce64(nonce)) return;
  std::string effective_nonce = nonce;
  if (const auto un_it = message.find("unlock_nonce"); un_it != message.end()) {
    if (!un_it->is_string()) return;
    const auto& un_val = un_it->get_ref<const std::string&>();
    if (!IsHexNonce64(un_val)) return;
    effective_nonce = un_val;
  }
  if (op == "submit") {
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
    if (message.at("type") != kHostType) return;
    if (ControllerEvents(id).get() != events || !IsAuthorizedController(id)) return;
    std::lock_guard lock(controller_trust_mutex_);
    auto it = controller_trust_.find(id);
    if (it == controller_trust_.end() || it->second.events != events || it->second.nonce != nonce ||
        it->second.pending || it->second.closing || !it->second.unlock ||
        (config_center_->IsTrustedDevicesOnly() && !it->second.IsTrusted(trusted_devices_.get())))
      return;
    auto& exchange = *it->second.unlock;
    if (exchange.offer.nonce != effective_nonce) return;
    if (Clock::now() >= exchange.deadline || !exchange.recipient.key) return;
    auto recipient =
        std::move(exchange.recipient);  // A submission consumes the ephemeral private key.
    exchange.deadline = Clock::now();
    unlock::Password password;
    if (!unlock::Open(recipient, exchange.offer, exchange.route, message, password)) return;
#ifdef _WIN32
    const auto unlock_mode = windows_unlock::ParseUnlockModeOrDefault(password.mode);
    if (unlock_mode == windows_unlock::UnlockMode::pin && !exchange.offer.pin_supported) {
      exchange.immediate_failure_reason = "pin_unlock_unsupported";
    } else if (unlock_mode == windows_unlock::UnlockMode::password &&
               !exchange.offer.password_supported) {
      exchange.immediate_failure_reason = "password_unlock_unsupported";
    } else {
      exchange.request = host_unlock::Request(
          exchange.console, effective_nonce, password.text, password.blank, unlock_mode);
      if (!exchange.request) {
        exchange.immediate_failure_reason =
            unlock_mode == windows_unlock::UnlockMode::pin
                ? "pin_unlock_unavailable"
                : "password_unlock_unavailable";
      }
    }
#else
    exchange.request = host_unlock::Request(exchange.console, password.text);
#endif
    if (!password.text.empty()) {
      OPENSSL_cleanse(password.text.data(), password.text.size());
      password.text.clear();
    }
#endif
    return;
  }
  auto session = FindRemoteSession(id);
  if (!session || session->peer_events_.get() != events || !session->CanPromptForSessionUnlock())
    return;
  auto& state = session->unlock_;
  std::lock_guard lock(state.mutex);
  if (state.expected_nonce != nonce) return;
  if (op == "offer") {
    const auto now = Clock::now();
    const bool busy = (state.step == Step::loading || state.step == Step::submitted) &&
                      now < state.deadline;
    if (busy || HasConsumedNonce(state, effective_nonce)) return;
    std::string trigger;
    if (const auto trig_it = message.find("trigger");
        trig_it != message.end() && trig_it->is_string()) {
      trigger = trig_it->get<std::string>();
    }
    const bool manual_offer =
        trigger == "manual" ||
        (trigger.empty() && state.request_pending && state.manual_trigger);
    if (!manual_offer) {
      if (!session->CanAutoSessionUnlock() || state.credentials_rejected_this_lock) {
        return;
      }
    }
    unlock::Offer offer{effective_nonce, message.at("host"), message.at("recipient"),
                        message.at("account")};
    offer.allow_blank = message.value("blank_password", json{}) == true;
    if (offer.IsWindows()) {
      if (const auto it = message.find("default_mode"); it != message.end() && it->is_string()) {
        offer.default_mode = unlock::NormalizeMode(it->get_ref<const std::string&>());
      }
      if (const auto it = message.find("password_supported");
          it != message.end() && it->is_boolean()) {
        offer.password_supported = it->get<bool>();
      }
      if (const auto it = message.find("pin_supported");
          it != message.end() && it->is_boolean()) {
        offer.pin_supported = it->get<bool>();
      }
      if (const auto it = message.find("cooldown_remaining_ms");
          it != message.end() && it->is_number_unsigned()) {
        offer.cooldown_remaining_ms = it->get<uint64_t>();
      }
    }
    if (message.at("type") != offer.MessageType() || offer.recipient.size() != 64 ||
        !offer.ValidAccount())
      return;
    auto route = Route(*events, *config_center_, session->remote_id_);
    if (!TrustedDevices::VerifySignature(offer.host_key, offer.Transcript(route),
                                         message.at("signature")))
      return;
    RecordConsumedNonce(state, effective_nonce);
    state.target = unlock::VaultTarget(offer, session->device_preference_key_);
    state.route = std::move(route);
    state.offer = std::move(offer);
    state.result_reason.clear();
    state.notice.clear();
    state.submitted_mode = unlock::kPasswordMode;
    state.cooldown_remaining_ms = state.offer.cooldown_remaining_ms;
    state.cooldown_received_at = now;
    state.request_pending = false;
    state.request_deadline = {};
    state.manual_trigger = manual_offer;
    if (!manual_offer && state.auto_attempted_lock_revision == 0) {
      state.auto_attempted_lock_revision = 1;
    }
    state.saved.reset();
    state.to_save.reset();
    session->unlock_default_mode_ = state.offer.default_mode;
    session->unlock_password_supported_ = state.offer.password_supported;
    session->unlock_pin_supported_ = state.offer.pin_supported;
    session->unlock_cooldown_remaining_ms_ = state.cooldown_remaining_ms;
    session->unlock_result_reason_.clear();
    session->unlock_submitted_mode_ = unlock::kPasswordMode;
    state.deadline = now + std::chrono::minutes(2);
    state.step = Step::offered;
  } else if (op == "result" && state.offer.nonce == effective_nonce &&
             message.at("type") == state.offer.MessageType()) {
    auto status = message.at("status").get<std::string>();
    if (!TrustedDevices::VerifySignature(state.offer.host_key, state.offer.Receipt(status),
                                         message.at("signature")))
      return;
    std::string reason;
    if (const auto it = message.find("reason");
        it != message.end() && it->is_string() && it->get_ref<const std::string&>().size() <= 128) {
      reason = it->get<std::string>();
    }
    uint64_t cooldown_ms = 0;
    if (const auto it = message.find("cooldown_remaining_ms");
        it != message.end() && it->is_number_unsigned()) {
      cooldown_ms = it->get<uint64_t>();
    }
    state.result_reason = reason;
    session->unlock_result_reason_ = reason;
    if (cooldown_ms > 0) {
      state.cooldown_remaining_ms = cooldown_ms;
      state.cooldown_received_at = Clock::now();
      session->unlock_cooldown_remaining_ms_ = cooldown_ms;
    }
    if (status == "accepted" && state.step == Step::submitted) {
      state.cooldown_remaining_ms = 0;
      state.cooldown_received_at = {};
      state.credentials_rejected_this_lock = false;
      state.auto_attempted_lock_revision = 0;
      session->unlock_cooldown_remaining_ms_ = 0;
      state.step = Step::accepted;
    } else if (status == "rejected" && state.step == Step::submitted) {
      if (unlock::ShouldDeleteSavedCredentialOnRejection(false, reason)) {
        state.credentials_rejected_this_lock = true;
      }
      state.step = Step::rejected;
    } else if (status == "expired") {
      // Never delete saved credentials on expired, focus/timeout, or PIN cooldown.
      if (state.result_reason == "pin_unlock_cooldown") {
        state.notice = "PIN 验证冷却中，请稍后再试。";
      } else if (state.step == Step::submitted &&
                 (state.offer.IsLinux() || state.offer.IsMacos() || state.submitted_blank ||
                  state.submitted_mode == unlock::kPinMode)) {
        state.notice = "请在远端登录界面完成解锁。";
      }
      state.to_save.reset();
      state.step = Step::done;
    }
  }
}

bool GuiRuntime::RequestSessionUnlock(gui_detail::RemoteSession& session, bool manual) {
  if (!session.peer_ || !session.peer_events_ ||
      session.connection_status_.load() != MiniRtcConnectionConnected ||
      !session.CanPromptForSessionUnlock()) {
    return false;
  }
  if (!manual && !session.CanAutoSessionUnlock()) {
    return false;
  }

  std::string platform_hint;
  {
    std::lock_guard lock(session.remote_screen_lock_mutex_);
    if (session.remote_screen_lock_received_ &&
        session.remote_screen_lock_status_.platform[0] != '\0') {
      platform_hint.assign(
          session.remote_screen_lock_status_.platform,
          strnlen(session.remote_screen_lock_status_.platform,
                  sizeof(session.remote_screen_lock_status_.platform)));
    }
  }
  HostPlatform remote_platform = HostPlatform::Unknown;
  {
    std::lock_guard lock(session.remote_version_mutex_);
    remote_platform = session.remote_platform_;
  }

  std::string payload;
  {
    auto& state = session.unlock_;
    std::lock_guard lock(state.mutex);
    const auto now = Clock::now();
    if ((state.step == Step::loading || state.step == Step::submitted) &&
        now < state.deadline) {
      return true;
    }
    if (state.step == Step::prompt && now < state.deadline) {
      if (manual) {
        state.manual_trigger = true;
        state.request_pending = false;
        state.request_deadline = {};
      }
      return true;
    }
    if (state.request_pending && now < state.request_deadline) {
      if (manual) state.manual_trigger = true;
      return true;
    }
    const char* unlock_type =
        UnlockTypeForPlatform(platform_hint, remote_platform, state.offer);
    payload = json{{"type", unlock_type},
                   {"op", "request"},
                   {"trigger", manual ? "manual" : "auto"}}
                  .dump();
    state.step = Step::idle;
    state.notice.clear();
    state.result_reason.clear();
    state.to_save.reset();
    state.request_pending = true;
    state.request_deadline = now + std::chrono::seconds(10);
    state.manual_trigger = manual;
  }

  const auto wire = session.peer_events_->WireId(session.remote_id_);
  if (PeerSendReliableDataFrameToPeer(session.peer_, payload.data(), payload.size(),
                                      control_data_label_.c_str(), wire.data(),
                                      wire.size()) != 0) {
    std::lock_guard lock(session.unlock_.mutex);
    session.unlock_.request_pending = false;
    session.unlock_.request_deadline = {};
    return false;
  }
  return true;
}

bool GuiRuntime::RequestSessionUnlock(
    const std::shared_ptr<gui_detail::RemoteSession>& session, bool manual) {
  return session && RequestSessionUnlock(*session, manual);
}

bool GuiRuntime::RequestSessionUnlock(const std::string& remote_id, bool manual) {
  return RequestSessionUnlock(FindRemoteSession(remote_id), manual);
}

void GuiRuntime::SubmitSessionUnlock(const std::shared_ptr<RemoteSession>& session,
                                     std::shared_ptr<unlock::Password> password, bool remember) {
  if (!session || !password) return;
  auto& state = session->unlock_;
  std::string message;
  {
    std::lock_guard lock(state.mutex);
    if (state.step != Step::prompt || !session->CanPromptForSessionUnlock() ||
        Clock::now() >= state.deadline || session->connection_status_ != MiniRtcConnectionConnected)
      return;
    if (state.saved && !unlock::IsCurrent(*state.saved)) {
      state.saved.reset();
      state.step = Step::offered;
      return;
    }
    password->mode = unlock::NormalizeMode(password->mode);
    if (!password->HasValue() && state.saved && state.saved->confirm &&
        !state.saved->password.blank &&
        password->mode == unlock::NormalizeMode(state.saved->password.mode)) {
      password->text = state.saved->password.text;
    }
    const bool is_pin = password->IsPin();
    if (is_pin && (!state.offer.IsWindows() || !state.offer.pin_supported)) {
      state.notice = SubmitFailureNotice(state.offer, true);
      return;
    }
    if (!is_pin && state.offer.IsWindows() && !state.offer.password_supported) {
      state.notice = SubmitFailureNotice(state.offer, false);
      return;
    }
    try {
      auto packet = unlock::Seal(state.offer, state.route, *password);
      packet.update(json{{"type", state.offer.MessageType()},
                         {"op", "submit"},
                         {"nonce", state.expected_nonce}});
      if (state.offer.nonce != state.expected_nonce) {
        packet["unlock_nonce"] = state.offer.nonce;
      }
      message = packet.dump();
    } catch (const std::exception&) {
      state.notice = SubmitFailureNotice(state.offer, is_pin);
      return;
    }
    state.step = Step::submitted;
    state.submitted_blank = password->blank;
    state.submitted_mode = password->mode;
    state.result_reason.clear();
    session->unlock_submitted_mode_ = password->mode;
    session->unlock_result_reason_.clear();
    state.deadline = Clock::now() + std::chrono::seconds(35);
    if (remember) state.to_save = std::move(password);
  }
  auto wire = session->peer_events_->WireId(session->remote_id_);
  if (PeerSendReliableDataFrameToPeer(session->peer_, message.data(), message.size(),
                                      control_data_label_.c_str(), wire.data(), wire.size()) != 0) {
    std::lock_guard lock(state.mutex);
    const bool is_pin = state.submitted_mode == unlock::kPinMode;
    state.to_save.reset();
    state.step = Step::done;
    state.notice = SubmitFailureNotice(state.offer, is_pin);
  }
}

SessionUnlockSnapshot GuiRuntime::GetSessionUnlockSnapshot(const std::string& remote_id) const {
  SessionUnlockSnapshot snap{};
  auto session = FindRemoteSession(remote_id);
  if (!session) return snap;
  auto& state = session->unlock_;
  std::lock_guard lock(state.mutex);
  const auto now = Clock::now();
  if (state.request_pending && now >= state.request_deadline) {
    state.request_pending = false;
    state.request_deadline = {};
  }
  snap.step = state.step;
  snap.is_windows = state.offer.IsWindows();
  snap.is_linux = state.offer.IsLinux();
  snap.is_macos = state.offer.IsMacos();
  snap.allow_blank = state.offer.allow_blank && state.offer.IsWindows();
  snap.default_mode = session->unlock_default_mode_;
  snap.password_supported = session->unlock_password_supported_;
  snap.pin_supported = session->unlock_pin_supported_;
  snap.cooldown_remaining_ms =
      RemainingCooldownMs(state.cooldown_remaining_ms, state.cooldown_received_at);
  session->unlock_cooldown_remaining_ms_ = snap.cooldown_remaining_ms;
  snap.submitted_mode = state.submitted_mode;
  snap.result_reason = state.result_reason;
  snap.notice = state.notice;
  snap.request_in_flight =
      state.request_pending ||
      ((state.step == Step::loading || state.step == Step::submitted) &&
       now < state.deadline);
  snap.manual_trigger = state.manual_trigger;
  snap.offer_nonce = state.offer.nonce;
  return snap;
}

bool GuiRuntime::SubmitWindowsUnlock(const std::shared_ptr<gui_detail::RemoteSession>& session,
                                     std::string_view secret, bool remember, bool blank,
                                     std::string_view mode) {
  if (!session || secret.size() > 1024 || !unlock::IsValidMode(mode)) return false;
  auto password = std::make_shared<unlock::Password>();
  password->mode = unlock::NormalizeMode(mode);
  password->blank = !password->IsPin() && blank;
  if (!password->blank) {
    password->text.assign(secret.data(), secret.size());
  }
  SubmitSessionUnlock(session, std::move(password), remember);
  std::lock_guard lock(session->unlock_.mutex);
  return session->unlock_.step == Step::submitted;
}

bool GuiRuntime::SubmitWindowsUnlock(const std::string& remote_id, std::string_view secret,
                                     bool remember, bool blank, std::string_view mode) {
  auto session = FindRemoteSession(remote_id);
  return SubmitWindowsUnlock(session, secret, remember, blank, mode);
}
}  // namespace crossdesk
