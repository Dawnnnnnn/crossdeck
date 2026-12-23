#include "runtime/gui_runtime.h"

#include <openssl/crypto.h>

#include <algorithm>
#include <chrono>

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
        if (now >= state.deadline) state.unlock_requested = false;
        if (!state.unlock_requested) continue;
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
        if (!std::exchange(it->second.unlock_requested, false)) continue;
        if (!trusted_devices_) continue;
        const bool supports_blank = it->second.supports_blank_password;
#if defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
        const std::string expected_locked_session = it->second.locked_session;
#endif
        lock.unlock();
        auto console = host_unlock::CurrentLock();
#ifdef _WIN32
        if (!console.pid || console.sid.empty()) continue;
        const auto provider = windows_unlock::QueryUnlockProviderInfo(/*probe_service=*/true);
        std::string account;
        for (wchar_t c : console.sid) account.push_back(static_cast<char>(c));
#elif defined(__APPLE__)
        if (console.account.empty() || console.account != expected_locked_session) continue;
        auto account = console.account;
#else
        if (console.session.empty() || console.session != expected_locked_session) continue;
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
        current = std::make_shared<unlock::HostExchange>();
        current->console = std::move(console);
        current->recipient = unlock::Generate();
        current->route = Route(*events, *config_center_, client_id_);
        current->offer = {action.nonce, trusted_devices_->PublicKey(), current->recipient.encoded,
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
#else
        (void)supports_blank;
#endif
        const auto& offer = current->offer;
        message.update(
            json{{"op", "offer"},
                 {"host", offer.host_key},
                 {"recipient", offer.recipient},
                 {"account", offer.account},
                 {"signature", trusted_devices_->Sign(offer.Transcript(current->route))}});
        current->deadline = now + std::chrono::minutes(2);
        it->second.unlock = current;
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
  const auto nonce = message.at("nonce").get<std::string>();
  if (nonce.size() != 64) return;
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
          exchange.console, nonce, password.text, password.blank, unlock_mode);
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
  if (op == "offer" && state.step == Step::idle) {
    unlock::Offer offer{nonce, message.at("host"), message.at("recipient"), message.at("account")};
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
    state.target = unlock::VaultTarget(offer, session->device_preference_key_);
    state.route = std::move(route);
    state.offer = std::move(offer);
    state.result_reason.clear();
    state.submitted_mode = unlock::kPasswordMode;
    state.cooldown_remaining_ms = state.offer.cooldown_remaining_ms;
    state.cooldown_received_at = Clock::now();
    session->unlock_default_mode_ = state.offer.default_mode;
    session->unlock_password_supported_ = state.offer.password_supported;
    session->unlock_pin_supported_ = state.offer.pin_supported;
    session->unlock_cooldown_remaining_ms_ = state.cooldown_remaining_ms;
    session->unlock_result_reason_.clear();
    session->unlock_submitted_mode_ = unlock::kPasswordMode;
    state.deadline = Clock::now() + std::chrono::minutes(2);
    state.step = Step::offered;
  } else if (op == "result" && state.offer.nonce == nonce &&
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
      session->unlock_cooldown_remaining_ms_ = 0;
      state.step = Step::accepted;
    } else if (status == "rejected" && state.step == Step::submitted) {
      state.step = Step::rejected;
    } else if (status == "expired") {
      // Never delete saved credentials on expired or PIN anti-lockout cooldown.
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
      packet.update(
          json{{"type", state.offer.MessageType()}, {"op", "submit"}, {"nonce", state.offer.nonce}});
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
