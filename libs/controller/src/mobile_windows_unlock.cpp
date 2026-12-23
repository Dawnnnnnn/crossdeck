#include "mobile_windows_unlock.h"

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

bool IsUnlockType(std::string_view type) {
  return type == unlock::kWindowsType || type == unlock::kMacosType ||
         type == unlock::kLinuxType;
}

bool ContainsUnlockHint(std::string_view data) {
  return data.find(unlock::kWindowsType) != data.npos ||
         data.find(unlock::kMacosType) != data.npos ||
         data.find(unlock::kLinuxType) != data.npos ||
         data.find("windows_unlock_probe") != data.npos ||
         data.find("macos_unlock_probe") != data.npos ||
         data.find("linux_unlock_probe") != data.npos;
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
}  // namespace

struct WindowsUnlock::Impl {
  std::mutex mutex;
  bool enabled = false, lan = false, hello_sent = false;
  std::string device, route, nonce, target;
  unlock::Offer offer;
  Clock::time_point deadline{};
  Step step = Step::idle;
};

WindowsUnlock::WindowsUnlock() : impl_(std::make_unique<Impl>()) {}
WindowsUnlock::~WindowsUnlock() = default;

void WindowsUnlock::Start(bool enabled, const std::string& server, int port,
                          const std::string& remote) {
  auto& s = *impl_;
  std::lock_guard lock(s.mutex);
  s.enabled = false;
  s.step = Step::idle;
  s.hello_sent = false;
  s.nonce.clear();
  s.target.clear();
  s.offer = {};
  if (!enabled) return;
  s.lan = remote.find(':') != std::string::npos;
  try {
    s.device = json::array({server, port, remote}).dump();
    const bool custom = server != "api.crossdesk.cn" || port != 9099;
    s.route = s.lan ? "" : json::array({"signal", custom, server, port, remote}).dump();
    s.enabled = true;
  } catch (const json::exception&) { /* Invalid endpoint encoding disables unlock only. */ }
}

bool WindowsUnlock::MayHandle(std::string_view data) {
  if (data.size() > 512 * 1024) return false;
  if (data.find("windows_unlock_probe") != data.npos ||
      data.find("macos_unlock_probe") != data.npos ||
      data.find("linux_unlock_probe") != data.npos) return true;
  return data.size() <= 2048 &&
         (data.find(unlock::kWindowsType) != data.npos ||
          data.find(unlock::kMacosType) != data.npos ||
          data.find(unlock::kLinuxType) != data.npos ||
          DeviceTrustIdentity::IsChallenge(data));
}

WindowsUnlock::Response WindowsUnlock::Handle(std::string_view data, const DeviceTrustIdentity& trust,
    const std::string& id, const std::string& name, const DirectConnection& direct) noexcept {
  Response out;
  if (data.empty() || data.size() > 512 * 1024) return out;
  try {
    auto& s = *impl_;
    std::lock_guard lock(s.mutex);
    auto* nonce = s.enabled && s.step == Step::idle ? &s.nonce : nullptr;
    if (auto proof = trust.ChallengeResponse(data, id, name, nonce)) {
      out.consumed = true;
      if (nonce && !proof->empty()) {
        auto proof_json = json::parse(*proof, nullptr, false);
        if (proof_json.is_object()) {
          proof_json["linux_unlock_version"] = 1;
          proof_json["macos_unlock_version"] = 1;
          out.reply = proof_json.dump();
          return out;
        }
      }
      out.reply = std::move(*proof);
      return out;
    }
    if (!s.enabled || !ContainsUnlockHint(data)) return out;
    const auto message = json::parse(data.begin(), data.end());
    if (message.at("type") == static_cast<int>(ControlType::host_infomation)) {
      // The first HostInfo may have preceded the host's connected callback.
      const bool macos_probe = message.value("macos_unlock_probe", json{}) == true;
      const bool linux_probe = message.value("linux_unlock_probe", json{}) == true;
      const bool windows_probe = message.value("windows_unlock_probe", json{}) == true;
      if (!s.hello_sent && s.step == Step::idle &&
          (macos_probe || linux_probe || windows_probe)) {
        const char* probe_type = macos_probe ? unlock::kMacosType
                               : linux_probe ? unlock::kLinuxType
                                             : unlock::kWindowsType;
        s.hello_sent = true;
        out.reply = json{{"type", probe_type}, {"op", "hello"}}.dump();
      }
      return out;  // Still deliver HostInfo to the normal control handler.
    }
    if (data.size() > 2048 || !message.contains("type") || !message.at("type").is_string()) {
      return out;
    }
    const auto& msg_type = message.at("type").get_ref<const std::string&>();
    if (!IsUnlockType(msg_type)) return out;
    out.consumed = true;
    if (s.nonce.empty() || message.at("nonce") != s.nonce) return out;
    const auto& signature = message.at("signature").get_ref<const std::string&>();
    if (message.at("op") == "offer" && s.step == Step::idle) {
      unlock::Offer offer;
      offer.nonce = s.nonce;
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
    } else if (message.at("op") == "result" && (s.step == Step::prompt || s.step == Step::submitted)) {
      if (msg_type != s.offer.MessageType()) return out;
      const auto& status = message.at("status").get_ref<const std::string&>();
      if (status != "expired" && (s.step != Step::submitted ||
          (status != "accepted" && status != "rejected"))) return out;
      if (!DeviceTrustIdentity::VerifySignature(s.offer.host_key, s.offer.Receipt(status), signature))
        return out;
      const bool timed_out = Clock::now() >= s.deadline;
      s.step = Step::done;
      out.event = timed_out ? "expired" : status;
      out.platform = OfferPlatform(s.offer);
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
    s.step = Step::submitted;
    s.deadline = Clock::now() + std::chrono::seconds(35);
    return packet.dump();
  } catch (const std::exception&) { return {}; }
}
}  // namespace crossdesk::mobile_controller
