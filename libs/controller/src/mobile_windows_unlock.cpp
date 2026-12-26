#include "mobile_windows_unlock.h"

#include <algorithm>
#include <deque>
#include <mutex>

#include "mobile_device_trust.h"
#include "mobile_direct_connection.h"
#include "remote_action.h"
#include "runtime/unlock_exchange.h"

namespace crossdesk::mobile_controller {
namespace {
using json = nlohmann::json;
using unlock::Clock;
using unlock::Step;

const char* OfferPlatform(const unlock::Offer& offer) {
  return offer.IsMacos() ? "macos" : offer.IsLinux() ? "linux" : "windows";
}

const char* UnlockTypeForPlatform(std::string_view platform) {
  if (platform == "macos") return unlock::kMacosType;
  if (platform == "linux") return unlock::kLinuxType;
  return unlock::kWindowsType;
}

bool IsUnlockType(std::string_view type) {
  return type == unlock::kWindowsType || type == unlock::kMacosType ||
         type == unlock::kLinuxType;
}

bool IsHexNonce64(std::string_view value) {
  return value.size() == 64 &&
         value.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

bool ContainsUnlockHint(std::string_view data) {
  return data.find(unlock::kWindowsType) != data.npos ||
         data.find(unlock::kMacosType) != data.npos ||
         data.find(unlock::kLinuxType) != data.npos ||
         data.find("windows_unlock_probe") != data.npos ||
         data.find("macos_unlock_probe") != data.npos ||
         data.find("linux_unlock_probe") != data.npos ||
         data.find("\"host_info\"") != data.npos ||
         data.find("\"screen_lock_status\"") != data.npos;
}

bool IsValidSubmitMode(std::string_view mode) {
  return mode.empty() || mode == "password" || mode == "pin";
}

bool IsValidPinText(std::string_view text) {
  if (text.empty() || text.size() > 512) return false;
  for (unsigned char c : text) {
    if (c < 0x20 || c == 0x7f) return false;
  }
  return true;
}

bool ParseOptionalBool(const json& obj, const char* key, bool fallback) {
  const auto it = obj.find(key);
  return (it != obj.end() && it->is_boolean()) ? it->get<bool>() : fallback;
}

uint64_t ParseOptionalUint64(const json& obj, const char* key, uint64_t fallback = 0) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) return fallback;
  if (it->is_number_unsigned()) return it->get<uint64_t>();
  const auto value = it->get<int64_t>();
  return value >= 0 ? static_cast<uint64_t>(value) : fallback;
}

std::string ParseOptionalString(const json& obj, const char* key, size_t max_len = 128) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_string()) return {};
  const auto& value = it->get_ref<const std::string&>();
  if (value.size() > max_len || value.find('\0') != std::string::npos) return {};
  return value;
}

void RememberPlatform(std::string& slot, std::string_view candidate) {
  if (candidate == "windows" || candidate == "macos" || candidate == "linux") {
    slot.assign(candidate.data(), candidate.size());
  }
}
}  // namespace

struct WindowsUnlock::Impl {
  std::mutex mutex;
  bool initialized = false;
  bool auto_enabled = false;
  bool manual_activated = false;
  bool lan = false;
  bool hello_sent = false;
  bool current_manual = false;
  bool pending_manual_request = false;
  std::string device, route, nonce, target, host_platform;
  unlock::Offer offer;
  Clock::time_point deadline{};
  Step step = Step::idle;
  std::deque<std::string> seen_unlock_nonces;

  bool Active() const { return initialized && (auto_enabled || manual_activated); }

  bool AlreadySeenNonce(const std::string& value) const {
    return std::find(seen_unlock_nonces.begin(), seen_unlock_nonces.end(), value) !=
           seen_unlock_nonces.end();
  }

  void RecordSeenNonce(const std::string& value) {
    if (AlreadySeenNonce(value)) return;
    if (seen_unlock_nonces.size() >= 64) {
      seen_unlock_nonces.pop_front();
    }
    seen_unlock_nonces.push_back(value);
  }
};

WindowsUnlock::WindowsUnlock() : impl_(std::make_unique<Impl>()) {}
WindowsUnlock::~WindowsUnlock() = default;

bool WindowsUnlock::IsCredentialRejectionReason(std::string_view reason) noexcept {
  return reason == "password_rejected" || reason == "pin_rejected" ||
         reason == "invalid_credentials" || reason == "bad_password";
}

bool WindowsUnlock::ShouldDeleteSavedCredential(std::string_view event,
                                                std::string_view reason) noexcept {
  if (event != "rejected") return false;
  if (reason.empty()) return true;  // Legacy hosts omit reason on explicit rejection.
  return IsCredentialRejectionReason(reason);
}

void WindowsUnlock::Start(bool enabled, const std::string& server, int port,
                          const std::string& remote) {
  auto& s = *impl_;
  std::lock_guard lock(s.mutex);
  s.initialized = false;
  s.auto_enabled = false;
  s.manual_activated = false;
  s.step = Step::idle;
  s.hello_sent = false;
  s.current_manual = false;
  s.pending_manual_request = false;
  s.nonce.clear();
  s.target.clear();
  s.host_platform.clear();
  s.offer = {};
  s.deadline = {};
  s.seen_unlock_nonces.clear();
  s.lan = remote.find(':') != std::string::npos;
  try {
    s.device = json::array({server, port, remote}).dump();
    const bool custom = server != "api.crossdesk.cn" || port != 9099;
    s.route = s.lan ? "" : json::array({"signal", custom, server, port, remote}).dump();
    s.initialized = true;
    s.auto_enabled = enabled;
  } catch (const json::exception&) { /* Invalid endpoint encoding disables unlock only. */ }
}

bool WindowsUnlock::MayHandle(std::string_view data) {
  if (data.size() > 512 * 1024) return false;
  if (data.find("windows_unlock_probe") != data.npos ||
      data.find("macos_unlock_probe") != data.npos ||
      data.find("linux_unlock_probe") != data.npos ||
      data.find("\"host_info\"") != data.npos ||
      data.find("\"screen_lock_status\"") != data.npos) {
    return true;
  }
  return data.size() <= 2048 &&
         (data.find(unlock::kWindowsType) != data.npos ||
          data.find(unlock::kMacosType) != data.npos ||
          data.find(unlock::kLinuxType) != data.npos ||
          DeviceTrustIdentity::IsChallenge(data));
}

std::string WindowsUnlock::RequestUnlock(std::string_view platform, bool manual) noexcept {
  try {
    auto& s = *impl_;
    std::lock_guard lock(s.mutex);
    if (!s.initialized) return {};
    if (manual) {
      s.manual_activated = true;
    } else if (!s.auto_enabled) {
      return {};
    }
    if (!platform.empty()) {
      RememberPlatform(s.host_platform, platform);
    }
    const std::string_view effective_platform =
        !platform.empty() ? platform : std::string_view(s.host_platform);
    const char* unlock_type = UnlockTypeForPlatform(effective_platform);
    if (s.step == Step::done ||
        (s.step != Step::idle && s.deadline != Clock::time_point{} &&
         Clock::now() >= s.deadline)) {
      s.step = Step::idle;
      s.offer = {};
      s.deadline = {};
    }
    s.pending_manual_request = manual;
    return json{{"type", unlock_type},
                {"op", "request"},
                {"trigger", manual ? "manual" : "auto"}}
        .dump();
  } catch (const std::exception&) {
    return {};
  }
}

WindowsUnlock::Response WindowsUnlock::Handle(std::string_view data, const DeviceTrustIdentity& trust,
    const std::string& id, const std::string& name, const DirectConnection& direct) noexcept {
  Response out;
  if (data.empty() || data.size() > 512 * 1024) return out;
  try {
    auto& s = *impl_;
    std::lock_guard lock(s.mutex);
    // Always capture the session trust challenge nonce once initialized so
    // manual on-demand unlock works even when Start(false, ...) was used.
    std::string captured_nonce;
    std::string* nonce_out =
        (s.initialized && s.nonce.empty()) ? &captured_nonce : nullptr;
    if (auto proof = trust.ChallengeResponse(data, id, name, nonce_out)) {
      out.consumed = true;
      if (!captured_nonce.empty()) {
        s.nonce = captured_nonce;
      }
      if (!proof->empty()) {
        auto proof_json = json::parse(*proof, nullptr, false);
        if (proof_json.is_object()) {
          if (s.initialized) {
            proof_json["unlock_reentrant"] = true;
          }
          if (s.Active()) {
            proof_json["windows_unlock_version"] = 2;
            proof_json["windows_blank_password"] = true;
            proof_json["linux_unlock_version"] = 1;
            proof_json["macos_unlock_version"] = 1;
          } else {
            // Avoid triggering unsolicited connect-time auto-unlock when
            // rememberPassword is off; manual RequestUnlock will activate on demand.
            proof_json.erase("windows_unlock_version");
            proof_json.erase("windows_blank_password");
          }
          out.reply = proof_json.dump();
          return out;
        }
      }
      out.reply = std::move(*proof);
      return out;
    }
    if (!s.initialized || !ContainsUnlockHint(data)) return out;
    const auto message = json::parse(data.begin(), data.end());
    if (message.contains("type") && message.at("type").is_number_integer()) {
      const int msg_int_type = message.at("type").get<int>();
      if (msg_int_type == static_cast<int>(ControlType::host_infomation)) {
        if (const auto hi = message.find("host_info");
            hi != message.end() && hi->is_object()) {
          RememberPlatform(s.host_platform, ParseOptionalString(*hi, "platform", 32));
        }
        // The first HostInfo may have preceded the host's connected callback.
        const bool macos_probe = message.value("macos_unlock_probe", json{}) == true;
        const bool linux_probe = message.value("linux_unlock_probe", json{}) == true;
        const bool windows_probe = message.value("windows_unlock_probe", json{}) == true;
        if (macos_probe) RememberPlatform(s.host_platform, "macos");
        else if (linux_probe) RememberPlatform(s.host_platform, "linux");
        else if (windows_probe) RememberPlatform(s.host_platform, "windows");
        if (s.Active() && !s.hello_sent && s.step == Step::idle &&
            (macos_probe || linux_probe || windows_probe)) {
          const char* probe_type = macos_probe ? unlock::kMacosType
                                 : linux_probe ? unlock::kLinuxType
                                               : unlock::kWindowsType;
          s.hello_sent = true;
          out.reply = json{{"type", probe_type}, {"op", "hello"}}.dump();
        }
        return out;  // Still deliver HostInfo to the normal control handler.
      }
      if (msg_int_type == static_cast<int>(ControlType::screen_lock_status)) {
        if (const auto st = message.find("screen_lock_status");
            st != message.end() && st->is_object()) {
          RememberPlatform(s.host_platform, ParseOptionalString(*st, "platform", 32));
        }
        return out;  // Always pass screen_lock_status through to normal handler.
      }
      return out;
    }
    if (!s.Active() || data.size() > 2048 || !message.contains("type") ||
        !message.at("type").is_string()) {
      return out;
    }
    const auto& msg_type = message.at("type").get_ref<const std::string&>();
    if (!IsUnlockType(msg_type)) return out;
    out.consumed = true;
    const std::string wire_nonce = ParseOptionalString(message, "nonce", 64);
    if (s.nonce.empty() || wire_nonce != s.nonce) return out;
    const std::string explicit_unlock_nonce =
        ParseOptionalString(message, "unlock_nonce", 64);
    const std::string effective_nonce =
        explicit_unlock_nonce.empty() ? wire_nonce : explicit_unlock_nonce;
    if (!IsHexNonce64(effective_nonce)) return out;
    const auto& signature = message.at("signature").get_ref<const std::string&>();
    const auto& op = message.at("op").get_ref<const std::string&>();
    if (op == "offer") {
      // Allow reentrant offers across rounds as long as the unlock_nonce is fresh
      // and we are not mid-flight on an active un-expired submission.
      const bool active_submission =
          s.step == Step::submitted && Clock::now() < s.deadline;
      if (active_submission || s.AlreadySeenNonce(effective_nonce)) return out;
      unlock::Offer offer;
      offer.nonce = effective_nonce;
      offer.host_key = message.at("host").get<std::string>();
      offer.recipient = message.at("recipient").get<std::string>();
      offer.account = message.at("account").get<std::string>();
      offer.allow_blank = message.value("blank_password", json{}) == true;
      if (msg_type != offer.MessageType() || !offer.ValidAccount() || offer.recipient.size() != 64 ||
          offer.recipient.find_first_not_of("0123456789abcdef") != std::string::npos) return out;
      if (s.lan) {
        auto binding = direct.UnlockChannelBinding();
        if (binding.empty()) return out;
        s.route = json::array({"lan", binding}).dump();
      }
      if (!DeviceTrustIdentity::VerifySignature(offer.host_key, offer.Transcript(s.route), signature))
        return out;
      const bool is_windows = !offer.IsMacos() && !offer.IsLinux();
      if (is_windows) {
        const std::string raw_default = ParseOptionalString(message, "default_mode", 32);
        offer.password_supported = ParseOptionalBool(message, "password_supported", true);
        offer.pin_supported = ParseOptionalBool(message, "pin_supported", false);
        offer.cooldown_remaining_ms = ParseOptionalUint64(message, "cooldown_remaining_ms", 0);
        offer.default_mode = ((raw_default == "pin" && offer.pin_supported) ||
                              (!offer.password_supported && offer.pin_supported))
                                 ? "pin"
                                 : "password";
      } else {
        offer.default_mode = "password";
        offer.password_supported = true;
        offer.pin_supported = false;
        offer.cooldown_remaining_ms = 0;
      }
      const std::string trigger = ParseOptionalString(message, "trigger", 16);
      const bool is_manual =
          trigger == "manual" || (trigger.empty() && s.pending_manual_request);
      s.pending_manual_request = false;
      s.current_manual = is_manual;
      s.RecordSeenNonce(effective_nonce);
      RememberPlatform(s.host_platform, OfferPlatform(offer));
      s.target = unlock::VaultTarget(offer, s.device);
      s.offer = std::move(offer);
      s.deadline = Clock::now() + std::chrono::minutes(2);
      s.step = Step::prompt;
      out.event = "offer";
      out.allow_blank = s.offer.allow_blank;
      out.platform = OfferPlatform(s.offer);
      out.default_mode = s.offer.default_mode;
      out.password_supported = s.offer.password_supported;
      out.pin_supported = s.offer.pin_supported;
      out.cooldown_remaining_ms = s.offer.cooldown_remaining_ms;
      out.unlock_nonce = s.offer.nonce;
      out.manual = is_manual;
    } else if (op == "result" && (s.step == Step::prompt || s.step == Step::submitted)) {
      if (msg_type != s.offer.MessageType() || effective_nonce != s.offer.nonce) return out;
      const auto& status = message.at("status").get_ref<const std::string&>();
      if (status != "expired" && (s.step != Step::submitted ||
          (status != "accepted" && status != "rejected"))) return out;
      if (!DeviceTrustIdentity::VerifySignature(s.offer.host_key, s.offer.Receipt(status), signature))
        return out;
      const bool timed_out = Clock::now() >= s.deadline;
      s.step = Step::done;
      out.event = timed_out ? "expired" : status;
      out.platform = OfferPlatform(s.offer);
      out.unlock_nonce = s.offer.nonce;
      out.manual = s.current_manual;
      if (!timed_out || status == "expired") {
        out.reason = ParseOptionalString(message, "reason", 128);
        out.cooldown_remaining_ms = ParseOptionalUint64(message, "cooldown_remaining_ms", 0);
      }
    }
    out.target = s.target;
  } catch (const std::exception&) { /* Ignore malformed or obsolete control messages. */ }
  return out;
}

std::string WindowsUnlock::Submit(const std::string& target, std::string_view password,
                                  bool blank, std::string_view mode) noexcept {
  try {
    auto& s = *impl_;
    std::lock_guard lock(s.mutex);
    if (!IsValidSubmitMode(mode)) return {};
    const bool is_pin = (mode == "pin");
    const bool is_windows = !s.offer.IsMacos() && !s.offer.IsLinux();
    if (s.step != Step::prompt || s.target != target || Clock::now() >= s.deadline) return {};
    if (is_pin) {
      if (!is_windows || !s.offer.pin_supported || blank || !IsValidPinText(password)) return {};
    } else {
      if (password.size() > 1024 || (blank && (!s.offer.allow_blank || !is_windows))) return {};
    }
    unlock::Password value;
    value.text.assign(password);
    value.blank = blank;
    value.mode = is_pin ? "pin" : "password";
    auto packet = unlock::Seal(s.offer, s.route, value);
    packet.update(json{{"type", s.offer.MessageType()}, {"op", "submit"}, {"nonce", s.nonce}});
    if (s.offer.nonce != s.nonce) {
      packet["unlock_nonce"] = s.offer.nonce;
    }
    s.step = Step::submitted;
    s.deadline = Clock::now() + std::chrono::seconds(35);
    return packet.dump();
  } catch (const std::exception&) { return {}; }
}
}  // namespace crossdesk::mobile_controller
